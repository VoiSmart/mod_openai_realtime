#include "playback/playback_decoder.h"

#include <cstring>

#include "stream/stream_config.h"

namespace audio_stream {

PlaybackDecoder::PlaybackDecoder(const StreamParams& params, const char *log_id)
    : m_input_rate(params.playback_input_rate), m_output_rate(params.playback_output_rate) {
    if (params.receive_audio && m_input_rate != m_output_rate) {
        int err = 0;
        m_resampler = speex_resampler_init(1, m_input_rate, m_output_rate, SWITCH_RESAMPLE_QUALITY, &err);
        if (!m_resampler || err != RESAMPLER_ERR_SUCCESS) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                              "(%s) Error initializing playback resampler %u -> %u: %s\n", log_id, m_input_rate,
                              m_output_rate, speex_resampler_strerror(err));
        }
    }
}

PlaybackDecoder::~PlaybackDecoder() {
    if (m_resampler) {
        speex_resampler_destroy(m_resampler);
    }
}

std::vector<int16_t> PlaybackDecoder::decode(const std::string& input_raw, std::string *aligned_raw) {
    if (aligned_raw) {
        aligned_raw->clear();
    }
    // Frames are segments of a continuous PCM16 stream: an odd frame length must not shift
    // the sample alignment of the following frames, so carry the trailing byte over
    const char *data = input_raw.data();
    size_t size = input_raw.size();
    std::string stitched;
    if (m_has_pending_raw_byte) {
        stitched.reserve(size + 1);
        stitched.push_back(static_cast<char>(m_pending_raw_byte));
        stitched.append(input_raw);
        data = stitched.data();
        size = stitched.size();
        m_has_pending_raw_byte = false;
    }
    if (size % 2 != 0) {
        m_pending_raw_byte = static_cast<uint8_t>(data[size - 1]);
        m_has_pending_raw_byte = true;
        --size;
    }
    if (size == 0) {
        return {};
    }
    if (aligned_raw) {
        aligned_raw->assign(data, size);
    }
    size_t in_samples = size / 2;

    if (!m_resampler) {
        if (m_input_rate != m_output_rate) {
            // the playback resampler failed to initialize: dropping the audio is safer
            // than feeding the channel at the wrong rate
            return {};
        }
        std::vector<int16_t> buffer(in_samples);
        std::memcpy(buffer.data(), data, size);
        return buffer;
    }

    double scaled = static_cast<double>(in_samples) * m_output_rate / m_input_rate;
    size_t out_samples = static_cast<size_t>(scaled) + 1;

    if (in_samples > UINT32_MAX || out_samples > UINT32_MAX) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Too many samples to resample: in=%zu, out=%zu\n",
                          in_samples, out_samples);
        return {};
    }

    std::vector<int16_t> in_buffer(in_samples);
    std::vector<int16_t> out_buffer(out_samples);

    std::memcpy(in_buffer.data(), data, size);

    spx_uint32_t in_len = static_cast<spx_uint32_t>(in_samples);
    spx_uint32_t out_len = static_cast<spx_uint32_t>(out_samples);

    int err = speex_resampler_process_int(m_resampler, 0, in_buffer.data(), &in_len, out_buffer.data(), &out_len);

    if (err != RESAMPLER_ERR_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Resampling failed with error code: %d\n", err);
        return {};
    }

    out_buffer.resize(out_len);
    return out_buffer;
}

void PlaybackDecoder::reset(const char *log_id) {
    m_pending_raw_byte = 0;
    m_has_pending_raw_byte = false;
    if (m_resampler) {
        const int result = speex_resampler_reset_mem(m_resampler);
        if (result != RESAMPLER_ERR_SUCCESS) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) failed to reset playback resampler: %s\n",
                              log_id, speex_resampler_strerror(result));
        }
    }
}

} // namespace audio_stream
