#ifndef PLAYBACK_DECODER_H
#define PLAYBACK_DECODER_H

#include <cstdint>
#include <string>
#include <vector>

#include <speex/speex_resampler.h>

#pragma GCC visibility push(hidden)
namespace audio_stream {

struct StreamParams;

// WebSocket thread only. Binary frames and JSON deltas use the same PCM16 stream.
class PlaybackDecoder {
  public:
    PlaybackDecoder(const StreamParams& params, const char *log_id);
    ~PlaybackDecoder();
    PlaybackDecoder(const PlaybackDecoder&) = delete;
    PlaybackDecoder& operator=(const PlaybackDecoder&) = delete;

    uint32_t output_rate() const {
        return m_output_rate;
    }

    // Optionally keep the aligned input at the original rate for debug WAV files.
    std::vector<int16_t> decode(const std::string& input_raw, std::string *aligned_raw);
    void reset(const char *log_id);

  private:
    const uint32_t m_input_rate;
    const uint32_t m_output_rate;
    SpeexResamplerState *m_resampler = nullptr;
    uint8_t m_pending_raw_byte = 0;
    bool m_has_pending_raw_byte = false;
};

} // namespace audio_stream
#pragma GCC visibility pop

#endif // PLAYBACK_DECODER_H
