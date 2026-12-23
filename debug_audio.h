#ifndef DEBUG_AUDIO_H
#define DEBUG_AUDIO_H

#include <cstdint>
#include <string>
#include <unordered_set>

#pragma GCC visibility push(hidden)
namespace audio_stream {

struct StreamParams;

// One owner per stream. The WebSocket thread writes files until disconnect joins it.
class DebugAudioFiles {
  public:
    DebugAudioFiles(const std::string& session_id, const StreamParams& params);
    ~DebugAudioFiles();
    DebugAudioFiles(const DebugAudioFiles&) = delete;
    DebugAudioFiles& operator=(const DebugAudioFiles&) = delete;

    // Returns the file path on success, or an empty string on failure.
    std::string save(const std::string& rawAudio, const char *log_id);

  private:
    std::string createWavFromRaw(const std::string& rawAudio) const;

    std::string m_prefix;
    const uint32_t m_sample_rate;
    unsigned int m_next_file = 0;
    std::unordered_set<std::string> m_files;
};

} // namespace audio_stream
#pragma GCC visibility pop

#endif // DEBUG_AUDIO_H
