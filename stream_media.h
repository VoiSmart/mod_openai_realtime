#ifndef STREAM_MEDIA_H
#define STREAM_MEDIA_H

#include "audio_streamer.h"

#include <cstdint>
#include <vector>

#pragma GCC visibility push(hidden)
namespace audio_stream {

// Persistent buffers for stream_frame to avoid per-frame heap allocations
struct StreamBuffers {
    std::vector<uint8_t> flush_buffer;
    std::vector<spx_int16_t> resample_buffer;
    std::vector<uint8_t> data_buf;

    StreamBuffers() {
        constexpr std::size_t MEDIA_BUG_STEREO_BUFFER_BYTES = SWITCH_RECOMMENDED_BUFFER_SIZE * 2U;
        flush_buffer.reserve(SWITCH_RECOMMENDED_BUFFER_SIZE);
        resample_buffer.reserve(SWITCH_RECOMMENDED_BUFFER_SIZE / sizeof(spx_int16_t));
        // switch_core_media_bug_read checks buflen before doubling output for SMBF_STEREO.
        data_buf.resize(MEDIA_BUG_STEREO_BUFFER_BYTES);
    }
};

// Stored in private_t::cpp_context. Destruction stops the WebSocket before freeing the buffers.
struct StreamRuntime {
    StreamRuntime(const char *session_id, const StreamParams& params, private_t *owner)
        : streamer(session_id, params, owner) {}

    StreamBuffers buffers;
    AudioStreamer streamer;
};

inline StreamRuntime *stream_runtime(private_t *data) {
    return data ? static_cast<StreamRuntime *>(data->cpp_context) : nullptr;
}

inline AudioStreamer *audio_streamer(private_t *data) {
    StreamRuntime *runtime = stream_runtime(data);
    return runtime ? &runtime->streamer : nullptr;
}

// Callers hold the context mutex while muting, stopping or closing a stream.
bool reset_capture_resampler(private_t *tech_pvt);
bool flush_capture_residue(private_t *tech_pvt);

} // namespace audio_stream
#pragma GCC visibility pop

#endif // STREAM_MEDIA_H
