#include "openai_audio_streamer_glue.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <ixwebsocket/IXWebSocket.h>
#include <switch_buffer.h>
#include <switch_json.h>

#include "base64.h"
#include "playback_queue.h"
#include "stream_protocol.h"

// Connection settings of one stream: from its start config=, or from channel variables for a default
// stream started without one. Named streams without config= keep these defaults.
struct stream_config {
    const stream_protocol::Protocol *protocol = &stream_protocol::REALTIME;
    int heartbeat_seconds = 0;
    bool suppress_log = false;
    int capture_packet_count = 1;
    bool disable_reconnect = false;
    std::string tls_ca_file;
    std::string tls_key_file;
    std::string tls_cert_file;
    bool disable_tls_hostname_validation = false;
    bool disable_audio_files = false;
    ix::WebSocketHttpHeaders extra_headers;
};

namespace {

// A 20 ms mono PCM16 frame at 8 kHz contains 160 samples, or 320 bytes.
constexpr std::size_t FRAME_SIZE_8000 = 320;
constexpr std::size_t MAX_AUDIO_CHUNK_SAMPLES = 16384;
constexpr std::size_t MAX_PLAYBACK_QUEUE_SECONDS = 180;
// Continuous audio arrives in real time, so whatever stays queued delays the rest of the call.
constexpr std::size_t CONTINUOUS_BACKLOG_TARGET_MS = 200;
constexpr std::size_t CONTINUOUS_BACKLOG_MAX_MS = 2000;
constexpr int SILENCE_PEAK = 64; // about -54 dBFS
constexpr int MAX_JSON_DEPTH = 128;
constexpr int MAX_STREAM_BUFFER_MS = 1000;
constexpr int MAX_HEARTBEAT_SECONDS = 3600;
constexpr std::size_t MEDIA_BUG_STEREO_BUFFER_BYTES = SWITCH_RECOMMENDED_BUFFER_SIZE * 2U;
// Overload guard: peer messages beyond this are dropped before copying/parsing.
constexpr std::size_t MAX_WS_MESSAGE_BYTES = std::size_t{8} * 1024U * 1024U;
constexpr std::size_t PLAYBACK_BUFFER_BYTES = 128000;

struct StreamParams {
    // Pointers are borrowed only for the synchronous stream_data_init construction path;
    // AudioStreamer copies every value it needs and never retains the pointers.
    const char *stream_name;
    const char *bug_name;
    bool send_audio;
    bool receive_audio;
    const char *websocket_uri;
    uint32_t capture_input_rate;
    uint32_t capture_output_rate;
    uint32_t playback_input_rate;
    uint32_t playback_output_rate;
    int channels;
    responseHandler_t response_handler;
    bool start_muted;
    bool raw_audio_mode;
    stream_config settings;
};

// Persistent buffers for stream_frame to avoid per-frame heap allocations
struct StreamBuffers {
    std::vector<uint8_t> flush_buffer;
    std::vector<spx_int16_t> resample_buffer;
    std::vector<uint8_t> data_buf;

    StreamBuffers() {
        flush_buffer.reserve(SWITCH_RECOMMENDED_BUFFER_SIZE);
        resample_buffer.reserve(SWITCH_RECOMMENDED_BUFFER_SIZE / sizeof(spx_int16_t));
        // switch_core_media_bug_read checks buflen before doubling output for SMBF_STEREO.
        data_buf.resize(MEDIA_BUG_STEREO_BUFFER_BYTES);
    }
};

bool is_silence(const std::vector<int16_t>& audio) {
    return std::all_of(audio.begin(), audio.end(), [](int sample) { return std::abs(sample) <= SILENCE_PEAK; });
}

class AudioStreamer {
  public:
    AudioStreamer(const char *session_id, const StreamParams& params, private_t *context)
        : m_sessionId(session_id), m_streamName(params.stream_name), m_logId(m_sessionId + "/" + m_streamName),
          m_notify(params.response_handler), m_suppress_log(params.settings.suppress_log), m_playFile(0),
          m_playback_input_rate(params.playback_input_rate), m_playback_output_rate(params.playback_output_rate),
          m_playback_queue(static_cast<std::size_t>(params.playback_output_rate) * MAX_PLAYBACK_QUEUE_SECONDS,
                           MAX_AUDIO_CHUNK_SAMPLES),
          // A file per message is only useful for bounded responses.
          m_disable_audiofiles(params.settings.disable_audio_files || params.settings.protocol->continuous_audio),
          m_raw_audio_mode(params.raw_audio_mode), m_protocol(params.settings.protocol), m_context(context) {

        const stream_config& settings = params.settings;
        ix::SocketTLSOptions tlsOptions;

        reset_accepts_audio();

        webSocket.setUrl(params.websocket_uri);

        // NONE disables certificate validation; SYSTEM selects the platform CA bundle.
        if (!settings.tls_ca_file.empty()) {
            tlsOptions.caFile = settings.tls_ca_file;
        }

        tlsOptions.keyFile = settings.tls_key_file;
        tlsOptions.certFile = settings.tls_cert_file;
        tlsOptions.disable_hostname_validation = settings.disable_tls_hostname_validation;
        webSocket.setTLSOptions(tlsOptions);

        // Keep idle connections alive through intermediaries that enforce inactivity timeouts.
        if (settings.heartbeat_seconds)
            webSocket.setPingInterval(settings.heartbeat_seconds);

        if (!settings.extra_headers.empty())
            webSocket.setExtraHeaders(settings.extra_headers);

        // The GPT-Live endpoint answers 403 to server connections that send Origin.
        if (m_protocol == &stream_protocol::LIVE)
            webSocket.setDisabledDefaultHeaders({"Origin"});

        if (settings.disable_reconnect)
            webSocket.disableAutomaticReconnection();

        webSocket.setOnMessageCallback(
            [this](const ix::WebSocketMessagePtr& message) { handleWebSocketMessage(message); });

        if (params.receive_audio && m_playback_input_rate != m_playback_output_rate) {
            int err = 0;
            m_resampler =
                speex_resampler_init(1, m_playback_input_rate, m_playback_output_rate, SWITCH_RESAMPLE_QUALITY, &err);
            if (!m_resampler || err != RESAMPLER_ERR_SUCCESS) {
                // convertRawAudio drops incoming audio in this state rather than playing it at the wrong rate
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                  "(%s) Error initializing playback resampler %u -> %u: %s\n", m_logId.c_str(),
                                  m_playback_input_rate, m_playback_output_rate, speex_resampler_strerror(err));
            }
        }
    }

    ~AudioStreamer() {
        disconnect();
        deleteFiles();
        if (m_resampler) {
            speex_resampler_destroy(m_resampler);
            m_resampler = nullptr;
        }
    }

    bool start() {
        // start_capture publishes the media bug and channel private before callbacks can run.
        try {
            webSocket.start();
            m_started = true;
            return true;
        } catch (const std::exception& e) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) failed to start WebSocket thread: %s\n",
                              m_logId.c_str(), e.what());
            return false;
        }
    }

    bool pop_audio_queue(std::vector<int16_t>& out_audio) {
        return m_playback_queue.pop(out_audio);
    }

    bool isConnected() const {
        return (webSocket.getReadyState() == ix::ReadyState::Open);
    }

    bool sendAudio(const uint8_t *buffer, size_t len) {
        if (!m_accepts_audio) {
            return true; // the backend rejects audio before its session starts, and later it would be stale
        }
        const bool sent = m_raw_audio_mode ? writeBinary(buffer, len) : writeAudioDelta(buffer, len);
        if (!sent) {
            if (!m_send_failure_logged.exchange(true)) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                                  "(%s) sendAudio: send failed or not connected, dropping caller audio\n",
                                  m_logId.c_str());
            }
        } else if (m_send_failure_logged.exchange(false)) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "(%s) sendAudio: sending recovered\n",
                              m_logId.c_str());
        }
        return sent;
    }

    bool writeText(const char *text) {
        if (!isConnected())
            return false;
        return webSocket.sendUtf8Text(ix::IXWebSocketSendData(text, strlen(text))).success;
    }

    bool capture_reset_pending() const {
        return m_capture_reset_pending.load(std::memory_order_acquire);
    }

    // Returns true once per pending reset request; media (stream_frame) thread only.
    bool consume_capture_reset() {
        return m_capture_reset_pending.exchange(false, std::memory_order_acq_rel);
    }

    // Returns true once per pending clear request; media (write_frame) thread only
    bool consume_playback_clear() {
        const uint64_t gen = m_playback_clear_gen.load(std::memory_order_acquire);
        if (gen == m_playback_clear_gen_seen) {
            return false;
        }
        m_playback_clear_gen_seen = gen;
        return true;
    }

    bool is_openai_speaking() const {
        return m_openai_speaking;
    }

    bool suppress_log() const {
        return m_suppress_log;
    }

    // Without an end-of-speech event the module cannot tell when the backend is speaking.
    bool reports_speaking() const {
        return m_protocol->audio_done != nullptr;
    }

    bool is_response_audio_done() const {
        return m_response_audio_done;
    }

    bool is_terminally_closed() const {
        return m_terminal_close;
    }

    void openai_speech_started(switch_core_session_t *session) {
        m_openai_speaking = true;
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) OpenAI started speaking\n",
                          m_logId.c_str());
        const char *payload = "{\"status\":\"started\"}";
        m_notify(session, m_streamName.c_str(), EVENT_OPENAI_SPEECH_STARTED, payload);
    }

    void openai_speech_stopped(switch_core_session_t *session) {
        m_openai_speaking = false;
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) OpenAI stopped speaking\n",
                          m_logId.c_str());
        const char *payload = "{\"status\":\"stopped\"}";
        m_notify(session, m_streamName.c_str(), EVENT_OPENAI_SPEECH_STOPPED, payload);
    }

    void disconnect() noexcept {
        if (!m_started.exchange(false)) {
            return;
        }
        try {
            webSocket.stop();
            if (m_connected) {
                // stop() can end the library thread before it reports the close.
                handleConnectionClose({ix::WebSocketCloseConstants::kNormalClosureCode,
                                       ix::WebSocketCloseConstants::kNormalClosureMessage, false});
            }
        } catch (const std::exception& e) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) failed to stop WebSocket thread: %s\n",
                              m_logId.c_str(), e.what());
        }
    }

  private:
    void handleWebSocketMessage(const ix::WebSocketMessagePtr& message) {
        switch (message->type) {
            case ix::WebSocketMessageType::Message:
                handleDataMessage(message);
                break;
            case ix::WebSocketMessageType::Open:
                handleConnectionOpen();
                break;
            case ix::WebSocketMessageType::Error:
                handleConnectionError(message->errorInfo);
                break;
            case ix::WebSocketMessageType::Close:
                handleConnectionClose(message->closeInfo);
                break;
            default:
                break;
        }
    }

    void handleDataMessage(const ix::WebSocketMessagePtr& message) {
        if (message->str.size() > MAX_WS_MESSAGE_BYTES) {
            if (!m_oversized_message_logged) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                  "(%s) Dropping oversized %s WebSocket message (%zu bytes, max %zu); "
                                  "further oversized-message logs suppressed until reconnect\n",
                                  m_logId.c_str(), message->binary ? "binary" : "text", message->str.size(),
                                  MAX_WS_MESSAGE_BYTES);
                m_oversized_message_logged = true;
            }
            if (message->binary && m_raw_audio_mode) {
                resetPlaybackDecoderState();
            }
            return;
        }

        if (!message->binary) {
            if (message->str.find('\0') != std::string::npos) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                  "(%s) Dropping text WebSocket message containing a NUL byte\n", m_logId.c_str());
                return;
            }
            eventCallback(MESSAGE, message->str.c_str());
            return;
        }

        if (!m_context->receive_audio) {
            return;
        }

        if (!m_raw_audio_mode) {
            if (!m_unexpected_binary_logged) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                                  "(%s) Received binary WebSocket frame (%zu bytes) but raw audio mode is not enabled, "
                                  "ignoring; further binary-frame logs suppressed until reconnect\n",
                                  m_logId.c_str(), message->str.size());
                m_unexpected_binary_logged = true;
            }
            return;
        }

        std::string aligned_audio;
        auto converted = convertRawAudio(message->str, m_disable_audiofiles ? nullptr : &aligned_audio);
        if (!m_disable_audiofiles && !aligned_audio.empty()) {
            saveDebugAudioFile(aligned_audio, true);
        }
        if (!converted.empty()) {
            m_response_audio_done = false;
            push_audio_queue(std::move(converted));
        }
    }

    void handleConnectionOpen() {
        m_connected = true;
        m_oversized_message_logged = false;
        m_unexpected_binary_logged = false;
        // A new connection starts a new PCM stream.
        resetPlaybackDecoderState();

        cJSON *root = cJSON_CreateObject();
        if (root) {
            cJSON_AddStringToObject(root, "status", "connected");
        }
        dispatchConnectionEvent(CONNECT_SUCCESS, root);
    }

    void handleConnectionError(const ix::WebSocketErrorInfo& error) {
        const char *reason = error.reason.empty() ? "unknown error" : error.reason.c_str();
        if (m_suppress_log) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                              "(%s) WebSocket connection error (details suppressed)\n", m_logId.c_str());
        } else {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                              "(%s) WebSocket connection error: %s (HTTP status %d, retries %u, retry wait %g ms)\n",
                              m_logId.c_str(), reason, error.http_status, error.retries, error.wait_time);
        }

        cJSON *root = cJSON_CreateObject();
        if (root) {
            cJSON_AddStringToObject(root, "status", "error");
            cJSON *message = cJSON_CreateObject();
            if (message) {
                cJSON_AddNumberToObject(message, "retries", error.retries);
                cJSON_AddStringToObject(message, "error", reason);
                cJSON_AddNumberToObject(message, "wait_time", error.wait_time);
                cJSON_AddNumberToObject(message, "http_status", error.http_status);
                cJSON_AddItemToObject(root, "message", message);
            }
        }
        dispatchConnectionEvent(CONNECT_ERROR, root);
    }

    void handleConnectionClose(const ix::WebSocketCloseInfo& close) {
        m_connected = false;
        cJSON *root = cJSON_CreateObject();
        if (root) {
            cJSON_AddStringToObject(root, "status", "disconnected");
            cJSON *message = cJSON_CreateObject();
            if (message) {
                cJSON_AddNumberToObject(message, "code", close.code);
                cJSON_AddStringToObject(message, "reason", close.reason.c_str());
                cJSON_AddItemToObject(root, "message", message);
            }
        }
        dispatchConnectionEvent(CONNECTION_DROPPED, root);
    }

    void dispatchConnectionEvent(notifyEvent_t event, cJSON *payload) {
        // Takes ownership of payload. On OOM the event is still fired without a JSON body.
        char *json = payload ? cJSON_PrintUnformatted(payload) : nullptr;
        eventCallback(event, json);
        cJSON_Delete(payload);
        switch_safe_free(json);
    }

    inline void request_media_bug_close() {
        // The context outlives the WebSocket thread. Targeting it directly means a late callback
        // can only close its own generation, never a newer bug found through the channel private.
        if (m_context) {
            switch_atomic_set(&m_context->close_requested, 1);
        }
    }

    void eventCallback(notifyEvent_t event, const char *message) {
        switch_core_session_t *psession = switch_core_session_locate(m_sessionId.c_str());
        if (psession) {
            switch (event) {
                case CONNECT_SUCCESS:
                    m_notify(psession, m_streamName.c_str(), EVENT_CONNECT, message);
                    break;
                case CONNECTION_DROPPED:
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_INFO, "(%s) connection closed\n",
                                      m_logId.c_str());
                    m_notify(psession, m_streamName.c_str(), EVENT_DISCONNECT, message);
                    break;
                case CONNECT_ERROR:
                    m_notify(psession, m_streamName.c_str(), EVENT_ERROR, message);
                    break;
                case MESSAGE: {
                    std::string msg(message);
                    if (processMessage(psession, msg) != SWITCH_TRUE) {
                        m_notify(psession, m_streamName.c_str(), EVENT_JSON, msg.c_str());
                    }

                    if (!m_suppress_log && !msg.empty()) {
                        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_DEBUG,
                                          "(%s) Received message: %s\n", m_logId.c_str(), msg.c_str());
                    }
                    break;
                }
            }
            switch_core_session_rwunlock(psession);
        }

        if (event == CONNECTION_DROPPED) {
            reset_accepts_audio();
            // Any aggregated capture residue belongs to the dropped connection: have the
            // media thread discard it instead of mixing it with audio sent after a reconnect.
            request_capture_reset();
            if (!webSocket.isAutomaticReconnectionEnabled()) {
                // No more audio can arrive: let write_frame drain the tail, then tear down.
                m_response_audio_done = true;
                m_terminal_close = true;
                if (!m_context->receive_audio) {
                    request_media_bug_close();
                }
            }
        } else if (event == CONNECT_ERROR) {
            request_capture_reset();
            if (!webSocket.isAutomaticReconnectionEnabled()) {
                request_media_bug_close();
            }
        }
    }

    std::vector<int16_t> convertRawAudio(const std::string& input_raw, std::string *aligned_raw = nullptr) {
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
            if (m_playback_input_rate != m_playback_output_rate) {
                // the playback resampler failed to initialize: dropping the audio is safer
                // than feeding the channel at the wrong rate
                return {};
            }
            std::vector<int16_t> buffer(in_samples);
            std::memcpy(buffer.data(), data, size);
            return buffer;
        }

        double scaled = static_cast<double>(in_samples) * m_playback_output_rate / m_playback_input_rate;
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

    // WAV fields and PCM samples use host byte order; supported deployments are little-endian.
    std::string createWavFromRaw(const std::string& rawAudio) {
        const uint16_t numChannels = 1;
        const uint16_t bitsPerSample = 16;
        const uint16_t audioFormat = 1;
        const uint32_t formatChunkSize = 16;
        const uint32_t byteRate = m_playback_input_rate * numChannels * bitsPerSample / 8;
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
        wavStream.write(reinterpret_cast<const char *>(&m_playback_input_rate), 4);
        wavStream.write(reinterpret_cast<const char *>(&byteRate), 4);
        wavStream.write(reinterpret_cast<const char *>(&blockAlign), 2);
        wavStream.write(reinterpret_cast<const char *>(&bitsPerSample), 2);

        wavStream.write("data", 4);
        wavStream.write(reinterpret_cast<const char *>(&dataSize), 4);
        wavStream.write(rawAudio.data(), dataSize);

        return wavStream.str();
    }

    // Returns the created file path, or an empty string on failure (no event is fired then)
    std::string saveDebugAudioFile(const std::string& rawAudio, bool notifyPlaybackEvent = false) {
        // Build the path as a std::string so a long temp dir or session id cannot be truncated
        // into a colliding name by a fixed-size buffer
        std::string filePath = std::string(SWITCH_GLOBAL_dirs.temp_dir) + SWITCH_PATH_SEPARATOR + m_sessionId +
                               (m_streamName == STREAM_DEFAULT_NAME ? "" : "_" + m_streamName) + "_" +
                               std::to_string(m_playFile++) + ".tmp.wav";

        // The file holds call audio and lives in a possibly shared temp dir: create it exclusively
        // with owner-only permissions, without following symlinks or overwriting existing files
        int fd = open(filePath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) saveDebugAudioFile - cannot create %s: %s\n",
                              m_logId.c_str(), filePath.c_str(), strerror(errno));
            return "";
        }
        // Track the file as soon as it exists so cleanup removes it even on a failed write
        m_Files.insert(filePath);

        std::string wavData = createWavFromRaw(rawAudio);
        size_t written = 0;
        while (written < wavData.size()) {
            ssize_t n = write(fd, wavData.data() + written, wavData.size() - written);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                                  "(%s) saveDebugAudioFile - write to %s failed: %s\n", m_logId.c_str(),
                                  filePath.c_str(), strerror(errno));
                close(fd);
                return "";
            }
            written += static_cast<size_t>(n);
        }
        close(fd);

        if (notifyPlaybackEvent) {
            switch_core_session_t *psession = switch_core_session_locate(m_sessionId.c_str());
            if (!psession) {
                return filePath;
            }
            cJSON *payload = cJSON_CreateObject();
            if (payload) {
                cJSON_AddStringToObject(payload, "file", filePath.c_str());
                char *jsonString = cJSON_PrintUnformatted(payload);
                if (jsonString) {
                    m_notify(psession, m_streamName.c_str(), EVENT_PLAY, jsonString);
                    std::free(jsonString);
                }
                cJSON_Delete(payload);
            }
            switch_core_session_rwunlock(psession);
        }

        return filePath;
    }

    void handleSpeechStarted(switch_core_session_t *session) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                          "(%s) processMessage - user speech started, stopping openai audio playback\n",
                          m_logId.c_str());
        m_playback_queue.clear();
        request_playback_clear();
        m_response_audio_done = true;
        resetPlaybackDecoderState();
    }

    switch_bool_t handleAudioDelta(switch_core_session_t *session, cJSON *json, std::string& message) {
        const char *json_audio = cJSON_GetObjectCstr(json, "delta");
        if (!json_audio || *json_audio == '\0') {
            resetPlaybackDecoderState();
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "(%s) processMessage - %s no audio data\n", m_logId.c_str(), m_protocol->audio_delta);
            return SWITCH_FALSE;
        }

        std::string raw_audio;
        try {
            raw_audio = base64_decode_strict(json_audio);
        } catch (const std::exception& e) {
            resetPlaybackDecoderState();
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "(%s) processMessage - base64 decode error: %s\n", m_logId.c_str(), e.what());
            return SWITCH_FALSE;
        }

        // The audio payload was already decoded: strip the base64 from the copies used for
        // events and logs (the README documents EVENT_PLAY as replacing it with the file path).
        for (cJSON *item = json->child; item;) {
            cJSON *next = item->next;
            if (item->string && strcasecmp(item->string, "delta") == 0) {
                cJSON_Delete(cJSON_DetachItemViaPointer(json, item));
            }
            item = next;
        }

        std::string aligned_audio;
        auto resampled = convertRawAudio(raw_audio, m_disable_audiofiles ? nullptr : &aligned_audio);
        bool notify_play = false;
        if (!m_disable_audiofiles && !aligned_audio.empty()) {
            const std::string file_path = saveDebugAudioFile(aligned_audio);
            if (!file_path.empty()) {
                cJSON *json_file = cJSON_CreateString(file_path.c_str());
                if (json_file) {
                    cJSON_AddItemToObject(json, "file", json_file);
                    notify_play = true;
                }
            }
        }

        char *serialized = cJSON_PrintUnformatted(json);
        if (serialized) {
            if (notify_play) {
                m_notify(session, m_streamName.c_str(), EVENT_PLAY, serialized);
            }
            message.assign(serialized);
            std::free(serialized);
        }

        if (resampled.empty()) {
            return SWITCH_FALSE;
        }
        m_response_audio_done = false;
        push_audio_queue(std::move(resampled));
        return SWITCH_TRUE;
    }

    switch_bool_t processMessage(switch_core_session_t *session, std::string& message) {
        if (stream_protocol::json_depth_exceeded(message.c_str(), MAX_JSON_DEPTH)) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "(%s) processMessage - dropping JSON nested deeper than %d levels\n", m_logId.c_str(),
                              MAX_JSON_DEPTH);
            return SWITCH_TRUE; // handled: do not forward the untrusted payload
        }

        cJSON *json = cJSON_ParseWithOpts(message.c_str(), nullptr, 1);
        if (!json) {
            return SWITCH_FALSE;
        }

        switch_bool_t status = SWITCH_FALSE;
        const char *json_type = cJSON_GetObjectCstr(json, "type");
        if (!m_suppress_log) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) processMessage type: %s\n",
                              m_logId.c_str(), json_type ? json_type : "null");
        }

        switch (stream_protocol::classify_json_message(*m_protocol, json_type)) {
            case stream_protocol::JsonMessageType::Error:
                if (m_suppress_log) {
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                                      "(%s) WebSocket error response received (payload suppressed)\n", m_logId.c_str());
                } else {
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                                      "(%s) WebSocket error response: %s\n", m_logId.c_str(), message.c_str());
                }
                break;
            case stream_protocol::JsonMessageType::SessionStarted:
                m_accepts_audio = true;
                break;
            case stream_protocol::JsonMessageType::SpeechStarted:
                if (m_context->receive_audio) {
                    handleSpeechStarted(session);
                }
                break;
            case stream_protocol::JsonMessageType::SpeechStopped:
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                                  "(%s) processMessage - user speech stopped\n", m_logId.c_str());
                break;
            case stream_protocol::JsonMessageType::AudioDelta:
                if (m_context->receive_audio) {
                    status = handleAudioDelta(session, json, message);
                } else {
                    // Discard disabled audio before decoding, events, files or payload logging.
                    message.clear();
                    status = SWITCH_TRUE;
                }
                break;
            case stream_protocol::JsonMessageType::AudioDone:
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                                  "(%s) processMessage - audio done\n", m_logId.c_str());
                m_response_audio_done = true;
                resetPlaybackDecoderState();
                break;
            case stream_protocol::JsonMessageType::Unhandled:
                break;
        }

        cJSON_Delete(json);
        return status;
    }

    void reset_accepts_audio() {
        m_accepts_audio = m_protocol->session_started == nullptr;
    }

    std::size_t playback_backlog_ms() {
        return m_playback_queue.queued_samples() * 1000 / m_playback_output_rate;
    }

    void push_audio_queue(std::vector<int16_t> audio_data) {
        if (m_protocol->continuous_audio) {
            if (switch_atomic_read(&m_context->audio_paused)) {
                return; // stale by the time the stream resumes
            }
            std::vector<int16_t> oldest;
            while (playback_backlog_ms() > CONTINUOUS_BACKLOG_MAX_MS && m_playback_queue.pop(oldest)) {
            }
            if (playback_backlog_ms() > CONTINUOUS_BACKLOG_TARGET_MS && is_silence(audio_data)) {
                return;
            }
        }
        const auto result = m_playback_queue.push(std::move(audio_data));
        if (result == audio_stream::PlaybackQueue::PushResult::OverflowStarted) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                              "(%s) push_audio_queue: playback queue reached its %zu-second capacity; dropping "
                              "incoming audio that does not fit\n",
                              m_logId.c_str(), MAX_PLAYBACK_QUEUE_SECONDS);
        }
    }

    void resetPlaybackDecoderState() {
        m_pending_raw_byte = 0;
        m_has_pending_raw_byte = false;
        if (m_resampler) {
            const int result = speex_resampler_reset_mem(m_resampler);
            if (result != RESAMPLER_ERR_SUCCESS) {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "(%s) failed to reset playback resampler: %s\n",
                                  m_logId.c_str(), speex_resampler_strerror(result));
            }
        }
    }

    // For all write methods, success means the payload was accepted by the WebSocket client while
    // connected; delivery to the server is not confirmed.
    bool writeAudioDelta(const uint8_t *buffer, size_t len) {
        if (!isConnected())
            return false;

        std::string base64Audio = base64_encode(buffer, len, false);
        if (base64Audio.empty())
            return false;

        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", m_protocol->input_audio);
        cJSON_AddStringToObject(root, "audio", base64Audio.c_str());

        char *jsonStr = cJSON_PrintUnformatted(root);
        const bool sent = jsonStr && webSocket.sendUtf8Text(ix::IXWebSocketSendData(jsonStr, strlen(jsonStr))).success;

        cJSON_Delete(root);
        switch_safe_free(jsonStr);
        return sent;
    }

    bool writeBinary(const uint8_t *buffer, size_t len) {
        if (!isConnected())
            return false;
        return webSocket.sendBinary(ix::IXWebSocketSendData(reinterpret_cast<const char *>(buffer), len)).success;
    }

    void deleteFiles() {
        for (const auto& fileName : m_Files) {
            std::remove(fileName.c_str());
        }
    }

    void request_playback_clear() {
        m_playback_clear_gen.fetch_add(1, std::memory_order_release);
    }

    void request_capture_reset() {
        m_capture_reset_pending.store(true, std::memory_order_release);
    }
    std::string m_sessionId;
    std::string m_streamName;
    std::string m_logId;
    responseHandler_t m_notify;
    ix::WebSocket webSocket;
    bool m_suppress_log;
    int m_playFile;
    std::unordered_set<std::string> m_Files;

    uint32_t m_playback_input_rate;
    uint32_t m_playback_output_rate;
    SpeexResamplerState *m_resampler = nullptr;
    audio_stream::PlaybackQueue m_playback_queue;
    std::atomic<uint64_t> m_playback_clear_gen{0};
    uint64_t m_playback_clear_gen_seen = 0; // media (write_frame) thread only
    bool m_disable_audiofiles = false;
    bool m_openai_speaking = false; // media (write_frame) thread only
    std::atomic<bool> m_response_audio_done{false};
    std::atomic<bool> m_terminal_close{false};        // connection closed and no reconnection will be attempted
    std::atomic<bool> m_send_failure_logged{false};   // rate-limits the dropped-audio warning to once per episode
    std::atomic<bool> m_capture_reset_pending{false}; // discard capture predating the next successful connection
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_connected{false};     // the connect event still needs its disconnect
    std::atomic<bool> m_accepts_audio{false}; // the backend accepts audio on this connection
    bool m_raw_audio_mode = false;
    const stream_protocol::Protocol *m_protocol;
    private_t *m_context = nullptr;      // owner context; valid until the WebSocket thread has been joined
    uint8_t m_pending_raw_byte = 0;      // trailing odd PCM16 byte carried to the next playback message
    bool m_has_pending_raw_byte = false; // WebSocket thread only
    // WebSocket-thread-only latches, reset for each connection.
    bool m_oversized_message_logged = false;
    bool m_unexpected_binary_logged = false;
};

class StreamRuntime {
  public:
    StreamRuntime(const char *session_id, const StreamParams& params, private_t *owner)
        : m_streamer(new AudioStreamer(session_id, params, owner)) {}

    AudioStreamer *streamer() {
        return m_streamer.get();
    }

    StreamBuffers& buffers() {
        return m_buffers;
    }

  private:
    // Members are destroyed in reverse order: the WebSocket-owning streamer stops before
    // the callback/media scratch buffers disappear.
    StreamBuffers m_buffers;
    std::unique_ptr<AudioStreamer> m_streamer;
};

StreamRuntime *stream_runtime(private_t *data) {
    return data ? static_cast<StreamRuntime *>(data->cpp_context) : nullptr;
}

AudioStreamer *audio_streamer(private_t *data) {
    StreamRuntime *runtime = stream_runtime(data);
    return runtime ? runtime->streamer() : nullptr;
}

using LifecycleMutex = std::mutex;

struct LifecycleLockHandle {
    std::string session_id;
    std::shared_ptr<LifecycleMutex> mutex;
    std::unique_lock<LifecycleMutex> lock;

    LifecycleLockHandle(std::string id, std::shared_ptr<LifecycleMutex> session_mutex)
        : session_id(std::move(id)), mutex(std::move(session_mutex)), lock(*mutex) {}
};

std::mutex lifecycle_registry_mutex;
std::unordered_map<std::string, std::weak_ptr<LifecycleMutex>> lifecycle_mutexes;

LifecycleLockHandle *acquire_lifecycle_lock(switch_core_session_t *session) noexcept {
    try {
        const char *uuid = session ? switch_core_session_get_uuid(session) : nullptr;
        if (!uuid || !*uuid) {
            return nullptr;
        }

        std::shared_ptr<LifecycleMutex> session_mutex;
        {
            std::lock_guard<std::mutex> registry_lock(lifecycle_registry_mutex);
            auto& weak_mutex = lifecycle_mutexes[uuid];
            session_mutex = weak_mutex.lock();
            if (!session_mutex) {
                session_mutex = std::make_shared<LifecycleMutex>();
                weak_mutex = session_mutex;
            }
        }
        return new LifecycleLockHandle(uuid, std::move(session_mutex));
    } catch (const std::exception& e) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "failed to create stream lifecycle lock: %s\n",
                          e.what());
        return nullptr;
    }
}

void release_lifecycle_lock(LifecycleLockHandle *handle) noexcept {
    if (!handle) {
        return;
    }

    handle->lock.unlock();
    {
        std::lock_guard<std::mutex> registry_lock(lifecycle_registry_mutex);
        auto it = lifecycle_mutexes.find(handle->session_id);
        if (it != lifecycle_mutexes.end() && handle->mutex.use_count() == 1 && it->second.lock() == handle->mutex) {
            lifecycle_mutexes.erase(it);
        }
    }
    delete handle;
}

switch_status_t stream_data_init(private_t *tech_pvt, switch_core_session_t *session, const StreamParams& params) {
    int err = RESAMPLER_ERR_SUCCESS;

    switch_memory_pool_t *pool = switch_core_session_get_pool(session);

    memset(tech_pvt, 0, sizeof(private_t));

    strncpy(tech_pvt->sessionId, switch_core_session_get_uuid(session), MAX_SESSION_ID - 1);
    tech_pvt->sessionId[MAX_SESSION_ID - 1] = '\0';
    switch_copy_string(tech_pvt->bug_name, params.bug_name, sizeof(tech_pvt->bug_name));
    tech_pvt->send_audio = params.send_audio ? SWITCH_TRUE : SWITCH_FALSE;
    tech_pvt->receive_audio = params.receive_audio ? SWITCH_TRUE : SWITCH_FALSE;
    tech_pvt->mute_sends_silence = params.settings.protocol->continuous_audio ? SWITCH_TRUE : SWITCH_FALSE;
    tech_pvt->sampling = params.capture_output_rate;
    tech_pvt->rtp_packets = params.settings.capture_packet_count;
    tech_pvt->channels = params.channels;
    switch_atomic_set(&tech_pvt->audio_paused, 0);
    switch_atomic_set(&tech_pvt->user_audio_muted, params.start_muted ? 1 : 0);
    switch_atomic_set(&tech_pvt->openai_audio_muted, 0);
    switch_atomic_set(&tech_pvt->close_requested, 0);

    const size_t buflen = static_cast<size_t>(FRAME_SIZE_8000) * params.capture_output_rate / 8000 * params.channels *
                          params.settings.capture_packet_count;
    if (params.receive_audio &&
        switch_buffer_create(pool, &tech_pvt->playback_buffer, PLAYBACK_BUFFER_BYTES) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s: Error creating playback buffer.\n", tech_pvt->sessionId);
        return SWITCH_STATUS_FALSE;
    }

    // The allocations can throw: contain any exception here so it never crosses the extern "C"
    // boundary. tech_pvt was memset to zero, so the caller's destroy_tech_pvt() safely tears down
    // whatever was already built.
    try {
        tech_pvt->cpp_context = static_cast<void *>(new StreamRuntime(tech_pvt->sessionId, params, tech_pvt));
    } catch (const std::exception& e) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s: failed to initialize stream context: %s\n", tech_pvt->sessionId, e.what());
        return SWITCH_STATUS_FALSE;
    }

    if (switch_mutex_init(&tech_pvt->mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s: Error creating mutex.\n",
                          tech_pvt->sessionId);
        return SWITCH_STATUS_FALSE;
    }

    // API lifecycle serialization makes the first registry creation exclusive. It survives all streams.
    switch_channel_t *channel = switch_core_session_get_channel(session);
    auto *registry = static_cast<stream_registry_t *>(switch_channel_get_private(channel, STREAM_REGISTRY));
    if (!registry) {
        registry = static_cast<stream_registry_t *>(switch_core_session_alloc(session, sizeof(stream_registry_t)));
        registry->head = nullptr;
        if (switch_mutex_init(&registry->mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "Error creating stream registry mutex.\n");
            return SWITCH_STATUS_FALSE;
        }
        switch_channel_set_private(channel, STREAM_REGISTRY, registry);
    }
    tech_pvt->registry = registry;

    if (params.send_audio && switch_buffer_create(pool, &tech_pvt->sbuffer, buflen) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s: Error creating switch buffer.\n",
                          tech_pvt->sessionId);
        return SWITCH_STATUS_FALSE;
    }

    if (params.send_audio && params.capture_output_rate != params.capture_input_rate) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) resampling from %u to %u\n",
                          tech_pvt->sessionId, params.capture_input_rate, params.capture_output_rate);
        tech_pvt->resampler = speex_resampler_init(params.channels, params.capture_input_rate,
                                                   params.capture_output_rate, SWITCH_RESAMPLE_QUALITY, &err);
        if (0 != err) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "Error initializing resampler: %s.\n", speex_resampler_strerror(err));
            return SWITCH_STATUS_FALSE;
        }
    } else {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                          "(%s) no resampling needed for this call\n", tech_pvt->sessionId);
    }

    return SWITCH_STATUS_SUCCESS;
}

void destroy_tech_pvt(private_t *tech_pvt) {
    if (tech_pvt->cpp_context) {
        delete stream_runtime(tech_pvt);
        tech_pvt->cpp_context = nullptr;
    }
    if (tech_pvt->resampler) {
        speex_resampler_destroy(tech_pvt->resampler);
        tech_pvt->resampler = nullptr;
    }
    // The session pool owns the mutex: a command may have read this context just
    // before CLOSE detached it and still be waiting to observe the closed state.
}

bool capture_is_stopped(private_t *tech_pvt) {
    return switch_atomic_read(&tech_pvt->audio_paused) ||
           (switch_atomic_read(&tech_pvt->user_audio_muted) && !tech_pvt->mute_sends_silence);
}

// Observe the reset without consuming it: only stream_frame can also flush the media-bug source.
// Callers are serialized by tech_pvt->mutex.
bool discard_capture_residue_on_pending_reset(private_t *tech_pvt, AudioStreamer *streamer) {
    if (streamer && streamer->capture_reset_pending()) {
        if (tech_pvt->sbuffer) {
            switch_buffer_zero(tech_pvt->sbuffer);
        }
        return true;
    }
    return false;
}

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
// Returns true when a connection reset discarded the residue. Caller must hold tech_pvt->mutex.
bool flush_capture_residue(private_t *tech_pvt) {
    if (!tech_pvt->send_audio) {
        return false;
    }
    StreamRuntime *runtime = stream_runtime(tech_pvt);
    AudioStreamer *streamer = runtime ? runtime->streamer() : nullptr;
    if (discard_capture_residue_on_pending_reset(tech_pvt, streamer)) {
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
        StreamBuffers& buffers = runtime->buffers();
        buffers.flush_buffer.resize(inuse);
        switch_buffer_read(tech_pvt->sbuffer, buffers.flush_buffer.data(), inuse);
        streamer->sendAudio(buffers.flush_buffer.data(), inuse);
    }
    switch_buffer_zero(tech_pvt->sbuffer);
    return false;
}

// API operations keep the bug and streamer alive while CLOSE waits on the context mutex.
struct SessionContext {
    SessionContext() = default;
    SessionContext(const SessionContext&) = delete;
    SessionContext& operator=(const SessionContext&) = delete;

    switch_media_bug_t *bug = nullptr;
    private_t *data = nullptr;

    ~SessionContext() {
        if (data) {
            switch_mutex_unlock(data->mutex);
        }
    }
};

bool is_detached(private_t *tech_pvt) {
    switch_mutex_lock(tech_pvt->mutex);
    const bool detached = tech_pvt->bug == nullptr;
    switch_mutex_unlock(tech_pvt->mutex);
    return detached;
}

bool find_session_context(switch_core_session_t *session, const char *bug_name, const char *operation,
                          SessionContext& context, stream_error_t *error) {
    if (!session) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "%s failed: no session found.\n", operation);
        stream_fail(error, "Channel not found");
        return false;
    }

    switch_channel_t *channel = switch_core_session_get_channel(session);
    if (!channel) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s failed: no channel found.\n",
                          operation);
        stream_fail(error, "Channel not found");
        return false;
    }

    context.data = static_cast<private_t *>(switch_channel_get_private(channel, bug_name));
    if (context.data) {
        switch_mutex_lock(context.data->mutex);
        context.bug = context.data->bug;
    }
    if (!context.bug) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s failed: no media bug found for stream %s.\n", operation, stream_name_from_bug(bug_name));
        stream_fail(error, "Stream not found");
        return false;
    }
    return true;
}

// Decodes one complete JSON value from structurally valid Base64. Logs start with operation, name the
// failed check and include payload text only when log_details allows it. The caller deletes the tree.
cJSON *parse_base64_json(switch_core_session_t *session, const char *base64_input, std::string& decoded,
                         const char *operation, bool log_details, stream_error_t *error) {
    if (!base64_input || !*base64_input) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s failed: input is empty.\n",
                          operation);
        stream_fail(error, "JSON payload is empty");
        return nullptr;
    }
    try {
        decoded = base64_decode_strict(base64_input);
    } catch (const std::exception& e) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s failed: base64 decode error: %s\n",
                          operation, e.what());
        stream_fail(error, "Invalid Base64 JSON payload");
        return nullptr;
    }
    if (decoded.empty()) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s base64 decode failed.\n",
                          operation);
        stream_fail(error, "JSON payload is empty");
        return nullptr;
    }
    if (decoded.find('\0') != std::string::npos) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s failed: decoded JSON contains a NUL byte.\n", operation);
        stream_fail(error, "JSON payload contains a NUL byte");
        return nullptr;
    }
    if (!stream_protocol::is_valid_utf8(decoded.c_str())) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s failed: decoded JSON contains invalid UTF-8.\n", operation);
        stream_fail(error, "JSON payload is not valid UTF-8");
        return nullptr;
    }
    if (stream_protocol::json_depth_exceeded(decoded.c_str(), MAX_JSON_DEPTH)) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "%s failed: JSON nested deeper than %d levels.\n", operation, MAX_JSON_DEPTH);
        stream_fail(error, "JSON payload exceeds maximum nesting depth");
        return nullptr;
    }

    const char *parse_end = decoded.c_str();
    cJSON *json = cJSON_ParseWithOpts(decoded.c_str(), &parse_end, 1);
    if (!json) {
        if (log_details) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "%s failed: invalid JSON. Error near: %s\n", operation,
                              parse_end ? parse_end : "unknown");
        } else {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "%s failed: invalid JSON (details suppressed).\n", operation);
        }
        stream_fail(error, "Payload is not a complete JSON value");
    }
    return json;
}

// Start config errors name schema keys only: values and unknown keys may contain credentials.
bool config_fail(stream_error_t *error, const char *detail) {
    if (error) {
        switch_snprintf(error->message, sizeof(error->message), "Invalid start config: %s", detail);
    }
    return false;
}

bool config_key_fail(stream_error_t *error, const char *key, const char *requirement) {
    if (error) {
        switch_snprintf(error->message, sizeof(error->message), "Invalid start config: %s %s", key, requirement);
    }
    return false;
}

// Every key must be known and appear once. The error names the table entry, never the input key.
bool check_config_keys(const cJSON *object, std::initializer_list<const char *> known, const char *unknown,
                       stream_error_t *error) {
    std::unordered_set<std::string> seen;
    for (const cJSON *item = object->child; item; item = item->next) {
        const auto key = std::find_if(known.begin(), known.end(), [item](const char *name) {
            return item->string && std::strcmp(name, item->string) == 0;
        });
        if (key == known.end()) {
            return config_fail(error, unknown);
        }
        if (!seen.insert(*key).second) {
            return config_key_fail(error, *key, "is duplicated");
        }
    }
    return true;
}

// The readers leave value unchanged when the key is absent.
bool read_config_bool(const cJSON *object, const char *key, bool& value, stream_error_t *error) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!item) {
        return true;
    }
    if (!cJSON_IsBool(item)) {
        return config_key_fail(error, key, "must be a boolean");
    }
    value = cJSON_IsTrue(item) != 0;
    return true;
}

bool read_config_string(const cJSON *object, const char *key, std::string& value, stream_error_t *error) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!item) {
        return true;
    }
    if (!cJSON_IsString(item) || !*item->valuestring) {
        return config_key_fail(error, key, "must be a non-empty string");
    }
    value = item->valuestring;
    return true;
}

bool read_config_int(const cJSON *object, const char *key, int step, int max, int& value, const char *requirement,
                     stream_error_t *error) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!item) {
        return true;
    }
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= step && item->valuedouble <= max) ||
        std::fmod(item->valuedouble, step) != 0.0) {
        return config_key_fail(error, key, requirement);
    }
    value = static_cast<int>(item->valuedouble);
    return true;
}

// cJSON decodes \u0000 and malformed \u escapes to a terminator, silently truncating the key or value.
bool has_truncating_escape(const std::string& json) {
    for (std::size_t i = json.find('\\'); i != std::string::npos; i = json.find('\\', i + 2)) {
        if (json.compare(i, 2, "\\u") != 0) {
            continue;
        }
        const std::string digits = json.substr(i + 2, 4);
        if (digits.size() < 4 || digits == "0000" ||
            digits.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool has_line_break(const char *text) {
    return std::strpbrk(text, "\r\n") != nullptr;
}

bool parse_config_headers(const cJSON *headers, ix::WebSocketHttpHeaders& result, stream_error_t *error) {
    if (!cJSON_IsObject(headers)) {
        return config_fail(error, "headers must be an object of string values");
    }
    for (const cJSON *header = headers->child; header; header = header->next) {
        if (!header->string || !*header->string || !cJSON_IsString(header) || !header->valuestring) {
            return config_fail(error, "headers must map non-empty names to string values");
        }
        if (has_line_break(header->string) || has_line_break(header->valuestring)) {
            return config_fail(error, "header names and values must not contain CR or LF");
        }
        // The header map compares names case-insensitively, as HTTP does.
        if (!result.emplace(header->string, header->valuestring).second) {
            return config_fail(error, "duplicate header name");
        }
    }
    return true;
}

bool parse_config_tls(const cJSON *tls, stream_config& config, stream_error_t *error) {
    if (!cJSON_IsObject(tls)) {
        return config_fail(error, "tls must be an object");
    }
    if (!check_config_keys(tls, {"ca_file", "cert_file", "key_file", "disable_hostname_validation"},
                           "unknown tls key; expected ca_file, cert_file, key_file or disable_hostname_validation",
                           error) ||
        !read_config_string(tls, "ca_file", config.tls_ca_file, error) ||
        !read_config_string(tls, "cert_file", config.tls_cert_file, error) ||
        !read_config_string(tls, "key_file", config.tls_key_file, error) ||
        !read_config_bool(tls, "disable_hostname_validation", config.disable_tls_hostname_validation, error)) {
        return false;
    }
    if (config.tls_cert_file.empty() != config.tls_key_file.empty()) {
        return config_fail(error, "tls cert_file and key_file must be given together");
    }
    return true;
}

// The schema is closed: unknown keys, wrong types and duplicates fail rather than leaving a stream
// silently unauthenticated or misconfigured.
bool parse_start_config(const cJSON *root, stream_config& config, stream_error_t *error) {
    if (!cJSON_IsObject(root)) {
        return config_fail(error, "expected a JSON object");
    }
    std::string protocol = config.protocol->name;
    std::string api_key;
    int buffer_ms = 20;
    if (!check_config_keys(root,
                           {"protocol", "api_key", "headers", "tls", "heart_beat", "buffer_ms", "no_reconnect",
                            "suppress_log", "disable_audiofiles"},
                           "unknown key; expected protocol, api_key, headers, tls, heart_beat, buffer_ms, "
                           "no_reconnect, suppress_log or disable_audiofiles",
                           error) ||
        !read_config_string(root, "protocol", protocol, error) ||
        !read_config_string(root, "api_key", api_key, error) ||
        !read_config_int(root, "heart_beat", 1, MAX_HEARTBEAT_SECONDS, config.heartbeat_seconds,
                         "must be an integer from 1 to 3600", error) ||
        !read_config_int(root, "buffer_ms", 20, MAX_STREAM_BUFFER_MS, buffer_ms,
                         "must be a multiple of 20 from 20 to 1000", error) ||
        !read_config_bool(root, "no_reconnect", config.disable_reconnect, error) ||
        !read_config_bool(root, "suppress_log", config.suppress_log, error) ||
        !read_config_bool(root, "disable_audiofiles", config.disable_audio_files, error)) {
        return false;
    }
    config.protocol = stream_protocol::find_protocol(protocol.c_str());
    if (!config.protocol) {
        return config_key_fail(error, "protocol", "must be realtime, realtime-beta or live");
    }
    config.capture_packet_count = buffer_ms / 20;
    const cJSON *headers = cJSON_GetObjectItemCaseSensitive(root, "headers");
    const cJSON *tls = cJSON_GetObjectItemCaseSensitive(root, "tls");
    if ((headers && !parse_config_headers(headers, config.extra_headers, error)) ||
        (tls && !parse_config_tls(tls, config, error))) {
        return false;
    }
    if (!api_key.empty()) {
        if (has_line_break(api_key.c_str())) {
            return config_fail(error, "api_key must not contain CR or LF");
        }
        if (config.extra_headers.count("Authorization")) {
            return config_fail(error, "use either api_key or an Authorization header");
        }
        config.extra_headers["Authorization"] = "Bearer " + api_key;
    }
    return true;
}

// Channel variables configure the default stream started without config=. Unlike config=, invalid values
// are ignored with a warning; only an unknown protocol or a line break in the headers or API key fails the start.
bool read_channel_config(switch_core_session_t *session, switch_channel_t *channel, stream_config& config,
                         stream_error_t *error) {
    const char *protocol = switch_channel_get_variable(channel, "STREAM_PROTOCOL");
    if (protocol) {
        config.protocol = stream_protocol::find_protocol(protocol);
        if (!config.protocol) {
            stream_fail(error, "STREAM_PROTOCOL must be realtime, realtime-beta or live");
            return false;
        }
    }
    config.disable_reconnect = switch_channel_var_true(channel, "STREAM_NO_RECONNECT");
    config.disable_tls_hostname_validation = switch_channel_var_true(channel, "STREAM_TLS_DISABLE_HOSTNAME_VALIDATION");
    const char *tls_ca_file = switch_channel_get_variable(channel, "STREAM_TLS_CA_FILE");
    const char *tls_key_file = switch_channel_get_variable(channel, "STREAM_TLS_KEY_FILE");
    const char *tls_cert_file = switch_channel_get_variable(channel, "STREAM_TLS_CERT_FILE");
    config.tls_ca_file = tls_ca_file ? tls_ca_file : "";
    config.tls_key_file = tls_key_file ? tls_key_file : "";
    config.tls_cert_file = tls_cert_file ? tls_cert_file : "";

    const char *heart_beat = switch_channel_get_variable(channel, "STREAM_HEART_BEAT");
    if (heart_beat) {
        char *endptr;
        long value = strtol(heart_beat, &endptr, 10);
        if (*endptr == '\0' && endptr != heart_beat && value > 0 && value <= MAX_HEARTBEAT_SECONDS) {
            config.heartbeat_seconds = (int)value;
        } else {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                              "%s: STREAM_HEART_BEAT of %s is not between 1 and %d seconds. Ignoring.\n",
                              switch_channel_get_name(channel), heart_beat, MAX_HEARTBEAT_SECONDS);
        }
    }

    const char *buffer_size = switch_channel_get_variable(channel, "STREAM_BUFFER_SIZE");
    if (buffer_size) {
        char *endptr;
        long bSize = strtol(buffer_size, &endptr, 10);
        if (*endptr != '\0' || endptr == buffer_size || bSize < 20 || bSize > MAX_STREAM_BUFFER_MS || bSize % 20 != 0) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                              "%s: Buffer size of %s is not a multiple of 20ms between 20 and %d. Using default "
                              "20ms.\n",
                              switch_channel_get_name(channel), buffer_size, MAX_STREAM_BUFFER_MS);
        } else {
            config.capture_packet_count = (int)(bSize / 20);
        }
    }

    const char *openai_api_key = switch_channel_get_variable(channel, "STREAM_OPENAI_API_KEY");
    const char *configured_extra = switch_channel_get_variable(channel, "STREAM_EXTRA_HEADERS");
    if (configured_extra) {
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> headers_json(cJSON_Parse(configured_extra), cJSON_Delete);
        if (!headers_json || headers_json->type != cJSON_Object) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session),
                              openai_api_key ? SWITCH_LOG_WARNING : SWITCH_LOG_ERROR,
                              "STREAM_EXTRA_HEADERS is not a valid JSON object, ignoring it.\n");
        } else {
            for (cJSON *header = headers_json->child; header; header = header->next) {
                if (header->type != cJSON_String || !header->valuestring || !header->string || !*header->string) {
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                                      "Skipping extra header with invalid name or non-string value\n");
                    continue;
                }
                if (has_line_break(header->string) || has_line_break(header->valuestring)) {
                    stream_fail(error, "STREAM_EXTRA_HEADERS names and values must not contain CR or LF");
                    return false;
                }
                config.extra_headers[header->string] = header->valuestring;
            }
        }
    }

    if (openai_api_key) {
        if (has_line_break(openai_api_key)) {
            stream_fail(error, "STREAM_OPENAI_API_KEY must not contain CR or LF");
            return false;
        }
        // IXWebSocket compares header names case-insensitively; the API key takes precedence.
        config.extra_headers["Authorization"] = "Bearer " + std::string(openai_api_key);
    } else if (config.extra_headers.find("Authorization") == config.extra_headers.end()) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                          "STREAM_OPENAI_API_KEY is not set; no Authorization header configured.\n");
    }
    return true;
}

bool legacy_raw_audio_mode(switch_core_session_t *session, switch_channel_t *channel, bool api_raw_audio) {
    if (!switch_channel_var_true(channel, "STREAM_RAW_AUDIO")) {
        return api_raw_audio;
    }
    if (api_raw_audio) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                          "STREAM_RAW_AUDIO is deprecated and unnecessary when using uuid_raw_audio_stream. "
                          "Remove the channel variable; raw audio mode is already enabled by the API.\n");
    } else {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                          "STREAM_RAW_AUDIO is deprecated and will be removed in the next major release. "
                          "Use uuid_raw_audio_stream <uuid> start ... to enable raw audio mode.\n");
    }
    return true;
}

// Variables that configure only the default stream started without config=. The privacy variables
// STREAM_SUPPRESS_LOG and STREAM_DISABLE_AUDIOFILES are absent: they apply to every stream.
const char *const DEFAULT_STREAM_VARIABLES[] = {
    "STREAM_PROTOCOL",
    "STREAM_OPENAI_API_KEY",
    "STREAM_EXTRA_HEADERS",
    "STREAM_TLS_CA_FILE",
    "STREAM_TLS_KEY_FILE",
    "STREAM_TLS_CERT_FILE",
    "STREAM_TLS_DISABLE_HOSTNAME_VALIDATION",
    "STREAM_HEART_BEAT",
    "STREAM_BUFFER_SIZE",
    "STREAM_NO_RECONNECT",
    "STREAM_RAW_AUDIO",
};

void warn_ignored_channel_variables(switch_core_session_t *session, switch_channel_t *channel, const char *name) {
    std::string ignored;
    for (const char *variable : DEFAULT_STREAM_VARIABLES) {
        if (switch_channel_get_variable(channel, variable)) {
            ignored += ignored.empty() ? "" : ", ";
            ignored += variable;
        }
    }
    if (!ignored.empty()) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                          "Stream %s has no config=; ignoring default-stream channel variables: %s\n", name,
                          ignored.c_str());
    }
}

} // namespace

extern "C" {
void *stream_session_lifecycle_lock(switch_core_session_t *session) {
    return acquire_lifecycle_lock(session);
}

void stream_session_lifecycle_unlock(void *handle) {
    release_lifecycle_lock(static_cast<LifecycleLockHandle *>(handle));
}

int validate_ws_uri(const char *url, char *wsUri) {
    return stream_protocol::validate_ws_uri(url, wsUri, MAX_WS_URI) ? 1 : 0;
}

switch_status_t stream_config_parse(switch_core_session_t *session, const char *encoded, stream_config_t **config,
                                    stream_error_t *error) {
    *config = nullptr;
    try {
        // The decoded text carries credentials: never log it, whatever the suppression settings.
        std::string decoded;
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
            parse_base64_json(session, encoded, decoded, "start config", false, nullptr), cJSON_Delete);
        if (!root) {
            return stream_fail(error, "Invalid start config: not valid Base64-encoded JSON");
        }
        std::unique_ptr<stream_config> parsed(new stream_config());
        stream_error_t config_error = {};
        const bool valid = has_truncating_escape(decoded)
                               ? config_fail(&config_error, "\\u0000 and malformed \\u escapes are not allowed")
                               : parse_start_config(root.get(), *parsed, &config_error);
        if (!valid) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s\n", config_error.message);
            return stream_fail(error, config_error.message);
        }
        *config = parsed.release();
        return SWITCH_STATUS_SUCCESS;
    } catch (const std::exception& e) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Failed to parse start config: %s\n",
                          e.what());
        return stream_fail(error, "Failed to parse start config");
    }
}

void stream_config_free(stream_config_t *config) {
    delete config;
}

switch_status_t stream_session_list(switch_core_session_t *session, const char *bug_name, char **json,
                                    stream_error_t *error) {
    *json = nullptr;
    switch_stream_handle_t result;
    SWITCH_STANDARD_STREAM(result);
    switch_status_t status = result.write_function(&result, "[");
    bool found = false;
    switch_channel_t *channel = switch_core_session_get_channel(session);
    auto *registry = static_cast<stream_registry_t *>(switch_channel_get_private(channel, STREAM_REGISTRY));
    if (registry) {
        // CLOSE unlinks under this mutex before destroying the streamer. Never take a context mutex here.
        switch_mutex_lock(registry->mutex);
        for (private_t *data = registry->head; data && status == SWITCH_STATUS_SUCCESS; data = data->next_stream) {
            if (bug_name && strcmp(data->bug_name, bug_name) != 0) {
                continue;
            }
            const char *name = stream_name_from_bug(data->bug_name);
            const char *direction = data->send_audio ? (data->receive_audio ? "both" : "send") : "recv";
            // Names are validated ASCII identifiers; all other values are fixed strings or booleans.
            status = result.write_function(
                &result,
                "%s{\"name\":\"%s\",\"direction\":\"%s\",\"connected\":%s,\"paused\":%s,"
                "\"send_muted\":%s,\"recv_muted\":%s}",
                found ? "," : "", name, direction, audio_streamer(data)->isConnected() ? "true" : "false",
                switch_atomic_read(&data->audio_paused) ? "true" : "false",
                data->send_audio && switch_atomic_read(&data->user_audio_muted) ? "true" : "false",
                data->receive_audio && switch_atomic_read(&data->openai_audio_muted) ? "true" : "false");
            found = true;
        }
        switch_mutex_unlock(registry->mutex);
    }
    if (status == SWITCH_STATUS_SUCCESS && bug_name && !found) {
        switch_safe_free(result.data);
        return stream_fail(error, "Stream not found");
    }
    if (status == SWITCH_STATUS_SUCCESS) {
        status = result.write_function(&result, "]");
    }
    if (status != SWITCH_STATUS_SUCCESS) {
        switch_safe_free(result.data);
        return stream_fail(error, "Failed to build stream list");
    }
    *json = static_cast<char *>(result.data);
    return SWITCH_STATUS_SUCCESS;
}

// C API commands take the session and stream key before the payload.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
switch_status_t stream_session_send_json(switch_core_session_t *session, const char *bug_name, const char *base64_input,
                                         stream_error_t *error) {
    SessionContext context{};
    if (!find_session_context(session, bug_name, "stream_session_send_json", context, error)) {
        return SWITCH_STATUS_FALSE;
    }

    AudioStreamer *streamer = audio_streamer(context.data);
    if (!streamer) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "stream_session_send_json failed: stream %s is closing.\n", stream_name_from_bug(bug_name));
        return stream_fail(error, "Stream is closing");
    }

    std::string decoded_str;
    cJSON *json_obj = parse_base64_json(session, base64_input, decoded_str, "stream_session_send_json",
                                        !streamer->suppress_log(), error);
    if (!json_obj) {
        return SWITCH_STATUS_FALSE;
    }
    cJSON_Delete(json_obj);

    // The payload can carry sensitive data (instructions, base64 audio): honor STREAM_SUPPRESS_LOG
    if (!streamer->suppress_log()) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                          "stream_session_send_json [%s]: sending JSON: %s\n", stream_name_from_bug(bug_name),
                          decoded_str.c_str());
    }
    if (!streamer->isConnected()) {
        return stream_fail(error, "WebSocket is not connected");
    }
    return streamer->writeText(decoded_str.c_str()) ? SWITCH_STATUS_SUCCESS
                                                    : stream_fail(error, "WebSocket did not accept the JSON message");
}

switch_status_t stream_session_pauseresume(switch_core_session_t *session, const char *bug_name, int pause,
                                           stream_error_t *error) {
    SessionContext context{};
    if (!find_session_context(session, bug_name, "stream_session_pauseresume", context, error)) {
        return SWITCH_STATUS_FALSE;
    }

    switch_core_media_bug_flush(context.bug);
    switch_atomic_set(&context.data->audio_paused, pause ? 1 : 0);
    return SWITCH_STATUS_SUCCESS;
}

switch_status_t stream_session_set_user_mute(switch_core_session_t *session, const char *bug_name, int mute,
                                             stream_error_t *error) {
    SessionContext context{};
    switch_status_t status = SWITCH_STATUS_FALSE;
    if (!find_session_context(session, bug_name, "stream_session_set_user_mute", context, error)) {
        return status;
    }
    private_t *tech_pvt = context.data;
    if (!tech_pvt->send_audio) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "stream %s has no send audio capability\n", stream_name_from_bug(bug_name));
        return stream_fail(error, "Send audio is disabled for this stream");
    }

    status = SWITCH_STATUS_SUCCESS;
    switch_core_media_bug_flush(context.bug);
    const uint32_t new_state = mute ? 1 : 0;
    const uint32_t last_state = switch_atomic_read(&tech_pvt->user_audio_muted);
    switch_atomic_set(&tech_pvt->user_audio_muted, new_state);
    if (last_state == new_state) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                          "mod_openai_audio_stream [%s]: send audio is already %s\n", stream_name_from_bug(bug_name),
                          new_state ? "muted" : "unmuted");
        return status;
    }

    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                      "mod_openai_audio_stream [%s]: send audio %s\n", stream_name_from_bug(bug_name),
                      new_state ? "muted" : "unmuted");

    if (new_state) {
        // Deliver the residual pre-mute speech before injecting silence, instead of dropping it
        flush_capture_residue(tech_pvt);
        if (!reset_capture_resampler(tech_pvt)) {
            status = stream_fail(error, "User audio muted; failed to reset the capture resampler");
        }

        if (tech_pvt->mute_sends_silence) {
            return status; // stream_frame keeps sending, with silence in place of the caller
        }

        AudioStreamer *streamer = audio_streamer(tech_pvt);
        if (streamer && streamer->isConnected()) {
            const size_t channels = tech_pvt->channels > 0 ? static_cast<size_t>(tech_pvt->channels) : 1;
            // Official OpenAI Realtime uses 24 kHz; compatible backends may configure another rate.
            const size_t sample_rate = tech_pvt->sampling > 0 ? static_cast<size_t>(tech_pvt->sampling) : size_t{24000};
            const size_t bytes = channels * sample_rate * sizeof(int16_t);
            std::vector<uint8_t> silence(bytes, 0);
            if (streamer->sendAudio(silence.data(), silence.size())) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                                  "mod_openai_audio_stream [%s]: sent %zu bytes of silence after muting\n",
                                  stream_name_from_bug(bug_name), silence.size());
            } else {
                status = stream_fail(error, "User audio muted; WebSocket did not accept mute silence");
            }
        } else {
            status = stream_fail(error, "User audio muted; WebSocket is not connected");
        }
    }

    return status;
}

switch_status_t stream_session_set_openai_mute(switch_core_session_t *session, const char *bug_name, int mute,
                                               stream_error_t *error) {
    SessionContext context{};
    if (!find_session_context(session, bug_name, "stream_session_set_openai_mute", context, error)) {
        return SWITCH_STATUS_FALSE;
    }
    private_t *tech_pvt = context.data;
    if (!tech_pvt->receive_audio) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "stream %s has no receive audio capability\n", stream_name_from_bug(bug_name));
        return stream_fail(error, "Receive audio is disabled for this stream");
    }

    const uint32_t new_state = mute ? 1 : 0;
    const uint32_t last_state = switch_atomic_read(&tech_pvt->openai_audio_muted);
    switch_atomic_set(&tech_pvt->openai_audio_muted, new_state);
    if (last_state == new_state) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                          "mod_openai_audio_stream [%s]: recv audio is already %s\n", stream_name_from_bug(bug_name),
                          new_state ? "muted" : "unmuted");
    } else {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                          "mod_openai_audio_stream [%s]: recv audio %s\n", stream_name_from_bug(bug_name),
                          new_state ? "muted" : "unmuted");
    }

    return SWITCH_STATUS_SUCCESS;
}

switch_status_t stream_session_init(switch_core_session_t *session, responseHandler_t responseHandler,
                                    uint32_t samples_per_second, const stream_start_options_t *options,
                                    void **ppUserData, stream_error_t *error) {
    switch_channel_t *channel = switch_core_session_get_channel(session);
    const bool default_stream = std::strcmp(options->name, STREAM_DEFAULT_NAME) == 0;
    bool raw_audio_mode = options->raw_audio != SWITCH_FALSE;
    stream_config settings;
    StreamParams params{};

    // Keep allocation failures inside the C++ boundary.
    try {
        if (options->config) {
            settings = *options->config;
            // Ignoring this variable changes the wire format, so warn about it.
            if (!raw_audio_mode && switch_channel_var_true(channel, "STREAM_RAW_AUDIO")) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
                                  "STREAM_RAW_AUDIO is ignored for a stream started with config=; using JSON audio. "
                                  "Use uuid_raw_audio_stream for raw audio.\n");
            }
        } else if (default_stream) {
            if (!read_channel_config(session, channel, settings, error)) {
                return SWITCH_STATUS_FALSE;
            }
            raw_audio_mode = legacy_raw_audio_mode(session, channel, raw_audio_mode);
        } else {
            warn_ignored_channel_variables(session, channel, options->name);
        }
    } catch (const std::exception& e) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "Failed to read connection settings: %s\n", e.what());
        return stream_fail(error, "Failed to read connection settings");
    }

    if (settings.protocol == &stream_protocol::LIVE) {
        const int rate = options->send_audio ? options->send_rate : options->playback_rate;
        const bool one_rate = !options->receive_audio || options->playback_rate == rate;
        if (raw_audio_mode || options->channels != 1 || !one_rate || (rate != 16000 && rate != 24000)) {
            return stream_fail(error, "The live protocol requires single-channel JSON audio, all at 16k or all at 24k");
        }
    }

    // Channel privacy restrictions apply to every stream: combining them can only hide more.
    if (switch_channel_var_true(channel, "STREAM_SUPPRESS_LOG")) {
        settings.suppress_log = true;
    }
    if (switch_channel_var_true(channel, "STREAM_DISABLE_AUDIOFILES")) {
        settings.disable_audio_files = true;
    }
    if (settings.disable_audio_files) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Audio files will not be saved.\n");
    }
    if (settings.protocol != &stream_protocol::REALTIME) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "Stream %s uses the %s protocol.\n",
                          options->name, settings.protocol->name);
    }
    if (raw_audio_mode) {
        const char *raw_audio_source = options->raw_audio ? "API" : "deprecated channel variable";
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                          "Raw audio mode enabled via %s, bypassing JSON+base64 encoding.\n", raw_audio_source);
    }

    auto *tech_pvt = static_cast<private_t *>(switch_core_session_alloc(session, sizeof(private_t)));

    if (!tech_pvt) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "error allocating memory!\n");
        return SWITCH_STATUS_FALSE;
    }
    // The playback path replaces frames on the write side: resample to the write codec rate, which
    // can differ from the read rate on asymmetric sessions
    uint32_t playback_target_rate = samples_per_second;
    switch_codec_t *write_codec = switch_core_session_get_write_codec(session);
    if (write_codec && write_codec->implementation) {
        playback_target_rate = write_codec->implementation->actual_samples_per_second;
    }
    if (playback_target_rate != samples_per_second) {
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                          "playback target rate %u differs from read rate %u\n", playback_target_rate,
                          samples_per_second);
    }

    params.stream_name = options->name;
    params.bug_name = options->bug_name;
    params.send_audio = options->send_audio != SWITCH_FALSE;
    params.receive_audio = options->receive_audio != SWITCH_FALSE;
    params.websocket_uri = options->ws_uri;
    params.capture_input_rate = samples_per_second;
    params.capture_output_rate = options->send_rate;
    params.playback_input_rate = options->playback_rate;
    params.playback_output_rate = playback_target_rate;
    params.channels = options->channels;
    params.response_handler = responseHandler;
    params.settings = std::move(settings);
    params.start_muted = options->start_muted != SWITCH_FALSE;
    params.raw_audio_mode = raw_audio_mode;

    if (stream_data_init(tech_pvt, session, params) != SWITCH_STATUS_SUCCESS) {
        destroy_tech_pvt(tech_pvt);
        return SWITCH_STATUS_FALSE;
    }

    *ppUserData = tech_pvt;

    return SWITCH_STATUS_SUCCESS;
}

void stream_session_release(void *pUserData) {
    if (pUserData) {
        destroy_tech_pvt(static_cast<private_t *>(pUserData));
    }
}

switch_status_t stream_session_start(void *pUserData) {
    if (!pUserData) {
        return SWITCH_STATUS_FALSE;
    }
    auto *tech_pvt = static_cast<private_t *>(pUserData);
    AudioStreamer *streamer = audio_streamer(tech_pvt);
    if (!streamer) {
        return SWITCH_STATUS_FALSE;
    }
    // The caller holds this new context's mutex and has already attached its media bug.
    switch_mutex_lock(tech_pvt->registry->mutex);
    tech_pvt->next_stream = tech_pvt->registry->head;
    tech_pvt->registry->head = tech_pvt;
    switch_mutex_unlock(tech_pvt->registry->mutex);
    return streamer->start() ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}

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
    AudioStreamer *streamer = runtime ? runtime->streamer() : nullptr;

    if (!streamer || !streamer->isConnected()) {
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    // Drop every layer that can retain capture from the previous connection.
    if (streamer->consume_capture_reset()) {
        if (tech_pvt->sbuffer) {
            switch_buffer_zero(tech_pvt->sbuffer);
        }
        switch_core_media_bug_flush(bug);
        reset_capture_resampler(tech_pvt);
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
                          "(%s) discarded stale capture state after WebSocket reconnect\n", tech_pvt->sessionId);
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    StreamBuffers& buffers = runtime->buffers();

    auto send_or_buffer_audio = [tech_pvt, streamer](const uint8_t *data, size_t length) {
        if (discard_capture_residue_on_pending_reset(tech_pvt, streamer)) {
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

    AudioStreamer *as = audio_streamer(tech_pvt);
    if (switch_atomic_read(&tech_pvt->audio_paused)) {
        // A paused stream cannot drain queued playback. Once a non-reconnecting peer is gone,
        // keeping the media bug alive would leave the session permanently unable to restart.
        if (as && as->is_terminally_closed()) {
            switch_atomic_set(&tech_pvt->close_requested, 1);
        }
        return SWITCH_TRUE;
    }

    switch_frame_t *frame = switch_core_media_bug_get_write_replace_frame(bug);
    auto codec = switch_core_session_get_write_codec(session);
    if (!frame || !codec || !codec->implementation) {
        return SWITCH_TRUE;
    }

    // No isConnected() check: queued audio must keep draining after the connection drops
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
    const bool terminal_close = as->is_terminally_closed();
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
        if (terminal_close) {
            // Nothing left to play and no new audio can arrive: tear down the stream
            switch_atomic_set(&tech_pvt->close_requested, 1);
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

switch_bool_t stream_session_close(switch_core_session_t *session, void *user_data) {
    auto *tech_pvt = static_cast<private_t *>(user_data);
    switch_channel_t *channel = switch_core_session_get_channel(session);

    // FreeSWITCH can invoke CLOSE under bug_rwlock. Never acquire the API lifecycle
    // lock here: start/stop hold it while entering FreeSWITCH's media-bug functions.
    switch_mutex_lock(tech_pvt->mutex);
    if (!tech_pvt->bug) {
        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_FALSE;
    }
    flush_capture_residue(tech_pvt);
    if (switch_channel_get_private(channel, tech_pvt->bug_name) == tech_pvt) {
        switch_channel_set_private(channel, tech_pvt->bug_name, nullptr);
    }
    if (switch_channel_get_private(channel, STREAM_PLAYBACK_OWNER) == tech_pvt) {
        switch_channel_set_private(channel, STREAM_PLAYBACK_OWNER, nullptr);
    }
    // Finish any list read before destroying callback-visible C++ state.
    switch_mutex_lock(tech_pvt->registry->mutex);
    private_t **entry = &tech_pvt->registry->head;
    while (*entry && *entry != tech_pvt) {
        entry = &(*entry)->next_stream;
    }
    if (*entry) {
        *entry = tech_pvt->next_stream;
    }
    tech_pvt->next_stream = nullptr;
    switch_mutex_unlock(tech_pvt->registry->mutex);
    tech_pvt->bug = nullptr;
    destroy_tech_pvt(tech_pvt);
    switch_mutex_unlock(tech_pvt->mutex);
    return SWITCH_TRUE;
}

switch_status_t stream_session_cleanup(switch_core_session_t *session, const char *bug_name, const char *text,
                                       stream_error_t *error) {
    // The API lifecycle lock serializes stop with start. CLOSE instead uses the
    // context mutex, which must be released before acquiring FreeSWITCH bug_rwlock.
    private_t *tech_pvt;
    switch_atomic_t was_paused;
    switch_status_t status = SWITCH_STATUS_SUCCESS;
    stream_error_t payload_error = {};
    {
        SessionContext context{};
        if (!find_session_context(session, bug_name, "stream_session_cleanup", context, error)) {
            return SWITCH_STATUS_FALSE;
        }
        tech_pvt = context.data;
        // Keep capture stopped after releasing the mutex: no audio may follow the final JSON.
        was_paused = switch_atomic_read(&tech_pvt->audio_paused);
        switch_atomic_set(&tech_pvt->audio_paused, 1);
        flush_capture_residue(tech_pvt);
        if (text && *text) {
            status = stream_session_send_json(session, bug_name, text, &payload_error);
        }
        // Wait for the closing handshake here: in CLOSE it would hold bug_rwlock and stall audio for the
        // whole channel, including its other streams.
        if (AudioStreamer *streamer = audio_streamer(tech_pvt)) {
            streamer->disconnect();
        }
    }

    // Removal by function avoids dereferencing a bug that a concurrent hangup may
    // already have destroyed. API serialization prevents removing a new stream.
    switch_core_media_bug_remove_all_function(session, bug_name);
    // After a terminal close, the read thread may have unlinked the bug already without finishing CLOSE.
    bool removed = is_detached(tech_pvt);
    for (int attempt = 0; !removed && attempt < 100; ++attempt) {
        switch_yield(5000);
        removed = is_detached(tech_pvt);
    }
    if (!removed) {
        switch_atomic_set(&tech_pvt->audio_paused, was_paused);
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "stream_session_cleanup: failed to remove media bug\n");
        return stream_fail(error, "Failed to stop stream");
    }
    if (status != SWITCH_STATUS_SUCCESS && error) {
        switch_snprintf(error->message, sizeof(error->message), "Stream stopped; final message failed: %s",
                        payload_error.message);
    }
    return status;
}
}
