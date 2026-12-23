#include "playback/debug_audio.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sstream>

#include <fcntl.h>
#include <unistd.h>

#include "stream/stream_config.h"

namespace audio_stream {

DebugAudioFiles::DebugAudioFiles(const std::string& session_id, const StreamParams& params)
    : m_prefix(session_id), m_sample_rate(params.playback_input_rate) {
    if (std::strcmp(params.stream_name, STREAM_DEFAULT_NAME) != 0) {
        m_prefix += "_";
        m_prefix += params.stream_name;
    }
    m_prefix += "_";
}

DebugAudioFiles::~DebugAudioFiles() {
    for (const auto& fileName : m_files) {
        std::remove(fileName.c_str());
    }
}

// WAV fields and PCM samples use host byte order; supported deployments are little-endian.
std::string DebugAudioFiles::createWavFromRaw(const std::string& rawAudio) const {
    const uint16_t numChannels = 1;
    const uint16_t bitsPerSample = 16;
    const uint16_t audioFormat = 1;
    const uint32_t formatChunkSize = 16;
    const uint32_t byteRate = m_sample_rate * numChannels * bitsPerSample / 8;
    const uint16_t blockAlign = numChannels * bitsPerSample / 8;
    const uint32_t dataSize = static_cast<uint32_t>(rawAudio.size());
    const uint32_t chunkSize = 36 + dataSize;

    std::ostringstream wavStream;

    wavStream.write("RIFF", 4);
    wavStream.write(reinterpret_cast<const char *>(&chunkSize), 4);
    wavStream.write("WAVE", 4);

    wavStream.write("fmt ", 4);
    wavStream.write(reinterpret_cast<const char *>(&formatChunkSize), 4);
    wavStream.write(reinterpret_cast<const char *>(&audioFormat), 2);
    wavStream.write(reinterpret_cast<const char *>(&numChannels), 2);
    wavStream.write(reinterpret_cast<const char *>(&m_sample_rate), 4);
    wavStream.write(reinterpret_cast<const char *>(&byteRate), 4);
    wavStream.write(reinterpret_cast<const char *>(&blockAlign), 2);
    wavStream.write(reinterpret_cast<const char *>(&bitsPerSample), 2);

    wavStream.write("data", 4);
    wavStream.write(reinterpret_cast<const char *>(&dataSize), 4);
    wavStream.write(rawAudio.data(), dataSize);

    return wavStream.str();
}

std::string DebugAudioFiles::save(const std::string& rawAudio, const char *log_id) {
    std::string filePath = std::string(SWITCH_GLOBAL_dirs.temp_dir) + SWITCH_PATH_SEPARATOR + m_prefix +
                           std::to_string(m_next_file++) + ".tmp.wav";

    // The file holds call audio and lives in a possibly shared temp dir: create it exclusively
    // with owner-only permissions, without following symlinks or overwriting existing files
    int fd = open(filePath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) saveDebugAudioFile - cannot create %s: %s\n",
                          log_id, filePath.c_str(), strerror(errno));
        return "";
    }
    // Track the file as soon as it exists so cleanup removes it even on a failed write
    m_files.insert(filePath);

    std::string wavData = createWavFromRaw(rawAudio);
    size_t written = 0;
    while (written < wavData.size()) {
        ssize_t n = write(fd, wavData.data() + written, wavData.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                              "(%s) saveDebugAudioFile - write to %s failed: %s\n", log_id, filePath.c_str(),
                              strerror(errno));
            close(fd);
            return "";
        }
        written += static_cast<size_t>(n);
    }
    close(fd);
    return filePath;
}

} // namespace audio_stream
