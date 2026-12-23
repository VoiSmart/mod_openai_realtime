#include "stream/stream_media.h"

#include <algorithm>
#include <cstring>

#include <switch_buffer.h>

#include "openai_audio_streamer_glue.h"

using audio_stream::audio_streamer;
using audio_stream::AudioStreamer;
using audio_stream::flush_capture_residue;
using audio_stream::reset_capture_resampler;
using audio_stream::stream_runtime;
using audio_stream::StreamBuffers;
using audio_stream::StreamRuntime;

namespace {

bool capture_is_stopped(private_t *tech_pvt) {
    return switch_atomic_read(&tech_pvt->audio_paused) ||
           (switch_atomic_read(&tech_pvt->user_audio_muted) && !tech_pvt->mute_sends_silence);
}

// Observe the reset without consuming it: only stream_frame can also flush the media-bug source.
// Callers are serialized by tech_pvt->mutex.
bool discard_stale_capture(private_t *tech_pvt, AudioStreamer *streamer) {
    if (streamer && !streamer->capture_ready()) {
        if (tech_pvt->sbuffer) {
            switch_buffer_zero(tech_pvt->sbuffer);
        }
        return true;
    }
    return false;
}

} // namespace

namespace audio_stream {

bool reset_capture_resampler(private_t *tech_pvt) {
    if (!tech_pvt->resampler) {
        return true;
    }
    const int result = speex_resampler_reset_mem(tech_pvt->resampler);
    if (result == RESAMPLER_ERR_SUCCESS) {
        return true;
    }
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "%s: Failed to reset capture resampler: %s\n",
                      tech_pvt->sessionId, speex_resampler_strerror(result));
    return false;
}

// Send any residual aggregated capture audio, then clear the aggregator.
// Returns true if the connection or session no longer accepts it. Caller must hold tech_pvt->mutex.
bool flush_capture_residue(private_t *tech_pvt) {
    if (!tech_pvt->send_audio) {
        return false;
    }
    StreamRuntime *runtime = stream_runtime(tech_pvt);
    AudioStreamer *streamer = runtime ? &runtime->streamer : nullptr;
    if (discard_stale_capture(tech_pvt, streamer)) {
        return true;
    }
    if (!tech_pvt->sbuffer) {
        return false;
    }
    switch_size_t inuse = switch_buffer_inuse(tech_pvt->sbuffer);
    if (inuse == 0) {
        return false;
    }
    if (streamer && streamer->isConnected()) {
        StreamBuffers& buffers = runtime->buffers;
        buffers.flush_buffer.resize(inuse);
        switch_buffer_read(tech_pvt->sbuffer, buffers.flush_buffer.data(), inuse);
        streamer->sendAudio(buffers.flush_buffer.data(), inuse);
    }
    switch_buffer_zero(tech_pvt->sbuffer);
    return false;
}

} // namespace audio_stream

extern "C" {

switch_bool_t stream_frame(switch_media_bug_t *bug) {
    auto *tech_pvt = static_cast<private_t *>(switch_core_media_bug_get_user_data(bug));
    if (!tech_pvt || !tech_pvt->send_audio || capture_is_stopped(tech_pvt))
        return SWITCH_TRUE;

    // READ holds the media bug's read_mutex; control commands hold this mutex before flushing the bug.
    // A blocking lock here would invert that order and deadlock capture against pause or user mute.
    if (switch_mutex_trylock(tech_pvt->mutex) != SWITCH_STATUS_SUCCESS) {
        return SWITCH_TRUE;
    }

    // A control command may have changed state after the lock-free fast-path check above.
    if (capture_is_stopped(tech_pvt)) {
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    StreamRuntime *runtime = stream_runtime(tech_pvt);
    AudioStreamer *streamer = runtime ? &runtime->streamer : nullptr;

    if (!streamer || !streamer->isConnected()) {
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    // Keep draining the source while waiting. The first READ after session.started
    // also discards any pre-session samples retained by the aggregator and resampler.
    if (discard_stale_capture(tech_pvt, streamer)) {
        switch_core_media_bug_flush(bug);
        if (streamer->consume_capture_reset()) {
            reset_capture_resampler(tech_pvt);
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
                              "(%s) discarded stale capture before starting audio\n", tech_pvt->sessionId);
        }
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    StreamBuffers& buffers = runtime->buffers;

    auto send_or_buffer_audio = [tech_pvt, streamer](const uint8_t *data, size_t length) {
        if (discard_stale_capture(tech_pvt, streamer)) {
            return false;
        }

        if (tech_pvt->rtp_packets == 1) {
            streamer->sendAudio(data, length);
            return true;
        }

        while (length > 0) {
            switch_size_t free_space = switch_buffer_freespace(tech_pvt->sbuffer);
            if (free_space == 0) {
                if (flush_capture_residue(tech_pvt)) {
                    return false;
                }
                free_space = switch_buffer_freespace(tech_pvt->sbuffer);
                if (free_space == 0) {
                    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                      "%s: Audio buffer has no free space after flush\n", tech_pvt->sessionId);
                    return false;
                }
            }

            switch_size_t write_len = std::min<switch_size_t>(length, free_space);
            if (switch_buffer_write(tech_pvt->sbuffer, data, write_len) == 0) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "%s: Failed to write audio to stream buffer\n",
                                  tech_pvt->sessionId);
                return false;
            }

            data += write_len;
            length -= write_len;
            if (switch_buffer_freespace(tech_pvt->sbuffer) == 0) {
                if (flush_capture_residue(tech_pvt)) {
                    return false;
                }
            }
        }

        return true;
    };

    switch_frame_t frame{};
    frame.data = buffers.data_buf.data();
    frame.buflen = SWITCH_RECOMMENDED_BUFFER_SIZE;

    // Mute commands hold the mutex taken above, so this cannot change while frames are read.
    const bool muted = switch_atomic_read(&tech_pvt->user_audio_muted) != 0;
    bool capture_aborted = false;
    while (!capture_aborted && switch_core_media_bug_read(bug, &frame, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
        if (frame.datalen == 0 || frame.samples == 0) {
            continue;
        }
        if (muted) {
            memset(frame.data, 0, frame.datalen);
        }

        if (!tech_pvt->resampler) {
            if (!send_or_buffer_audio(static_cast<const uint8_t *>(frame.data), frame.datalen)) {
                break;
            }
            continue;
        }

        spx_uint32_t input_rate = 0;
        spx_uint32_t output_rate = 0;
        speex_resampler_get_rate(tech_pvt->resampler, &input_rate, &output_rate);
        if (input_rate == 0 || output_rate == 0) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "%s: Invalid resampler rate %u -> %u\n",
                              tech_pvt->sessionId, input_rate, output_rate);
            continue;
        }

        const uint64_t estimated_output =
            (static_cast<uint64_t>(frame.samples) * output_rate + input_rate - 1) / input_rate;
        const spx_uint32_t output_capacity = static_cast<spx_uint32_t>(estimated_output + 1);
        buffers.resample_buffer.resize(static_cast<size_t>(output_capacity) * tech_pvt->channels);

        const auto *input = static_cast<const spx_int16_t *>(frame.data);
        spx_uint32_t remaining_samples = frame.samples;
        while (remaining_samples > 0) {
            spx_uint32_t in_len = remaining_samples;
            spx_uint32_t out_len = output_capacity;
            int result;

            if (tech_pvt->channels == 1) {
                result = speex_resampler_process_int(tech_pvt->resampler, 0, input, &in_len,
                                                     buffers.resample_buffer.data(), &out_len);
            } else {
                result = speex_resampler_process_interleaved_int(tech_pvt->resampler, input, &in_len,
                                                                 buffers.resample_buffer.data(), &out_len);
            }

            if (result != RESAMPLER_ERR_SUCCESS) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "%s: Resampling failed: %s\n",
                                  tech_pvt->sessionId, speex_resampler_strerror(result));
                break;
            }

            size_t bytes_written = static_cast<size_t>(out_len) * tech_pvt->channels * sizeof(spx_int16_t);
            if (bytes_written > 0 &&
                !send_or_buffer_audio(reinterpret_cast<const uint8_t *>(buffers.resample_buffer.data()),
                                      bytes_written)) {
                capture_aborted = true;
                break;
            }

            if (in_len == 0 && out_len == 0) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                  "%s: Resampler made no progress with %u input samples remaining\n",
                                  tech_pvt->sessionId, remaining_samples);
                break;
            }

            input += static_cast<size_t>(in_len) * tech_pvt->channels;
            remaining_samples -= in_len;
        }
        if (capture_aborted) {
            break;
        }
    }

    switch_mutex_unlock(tech_pvt->mutex);
    return SWITCH_TRUE;
}

switch_bool_t write_frame(switch_core_session_t *session, switch_media_bug_t *bug) {
    private_t *tech_pvt = static_cast<private_t *>(switch_core_media_bug_get_user_data(bug));
    if (!tech_pvt) {
        return SWITCH_TRUE;
    }

    if (switch_atomic_read(&tech_pvt->audio_paused)) {
        return SWITCH_TRUE;
    }

    switch_frame_t *frame = switch_core_media_bug_get_write_replace_frame(bug);
    auto codec = switch_core_session_get_write_codec(session);
    if (!frame || !codec || !codec->implementation) {
        return SWITCH_TRUE;
    }

    // No isConnected() check: queued audio must keep draining after the connection drops
    AudioStreamer *as = audio_streamer(tech_pvt);
    if (!as) {
        return SWITCH_TRUE;
    }

    if (frame->samples == 0 || frame->datalen == 0) {
        return SWITCH_TRUE;
    }

    uint32_t bytes_needed = frame->datalen;
    uint32_t bytes_per_sample = frame->datalen / frame->samples;

    if (bytes_needed > frame->buflen) {
        bytes_needed = frame->buflen;
    }

    uint32_t inuse = switch_buffer_inuse(tech_pvt->playback_buffer);

    if (as->consume_playback_clear()) {
        switch_buffer_zero(tech_pvt->playback_buffer);
        inuse = 0;
        // barge-in interrupts the response: close the speaking state so the next one emits a new start
        if (as->is_openai_speaking()) {
            as->openai_speech_stopped(session);
        }
    }
    bool chunk_enqueued = false;
    // Snapshot before the pop attempt: if the close is already visible here, all audio was already pushed
    const bool draining = switch_atomic_read(&tech_pvt->close_state) == STREAM_CLOSE_DRAINING;
    while (inuse < bytes_needed * 2) {
        std::vector<int16_t> chunk;
        if (!as->pop_audio_queue(chunk)) {
            break;
        }
        if (switch_buffer_write(tech_pvt->playback_buffer, chunk.data(), chunk.size() * sizeof(int16_t)) == 0) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "write_frame: playback buffer full, dropping audio chunk\n");
            break;
        }
        inuse = switch_buffer_inuse(tech_pvt->playback_buffer);
        chunk_enqueued = true;
    }
    if (!chunk_enqueued && inuse == 0) {
        // A completed response stops speaking only after its final queued sample drains.
        if (as->is_openai_speaking() && as->is_response_audio_done()) {
            as->openai_speech_stopped(session);
        }
        if (draining) {
            // Nothing left to play and no new audio can arrive: tear down the stream
            switch_atomic_set(&tech_pvt->close_state, STREAM_CLOSE_READY);
        }
        return SWITCH_TRUE;
    }

    if (inuse > bytes_needed) {
        inuse = bytes_needed;
    }

    if (switch_atomic_read(&tech_pvt->openai_audio_muted)) {
        switch_buffer_toss(tech_pvt->playback_buffer, inuse);
    } else {
        switch_byte_t *data = static_cast<switch_byte_t *>(frame->data);

        switch_buffer_read(tech_pvt->playback_buffer, data, inuse);
        if (inuse < bytes_needed) {
            // preserve the frame duration for the encoder/RTP path: pad the missing tail
            // with silence instead of emitting a short frame
            memset(data + inuse, 0, bytes_needed - inuse);
        }

        if (as->reports_speaking() && !as->is_openai_speaking()) {
            as->openai_speech_started(session);
        }

        frame->datalen = bytes_needed;
        frame->samples = bytes_needed / bytes_per_sample;

        switch_core_media_bug_set_write_replace_frame(bug, frame);
    }

    return SWITCH_TRUE;
}

} // extern "C"
