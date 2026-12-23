#include "openai_audio_streamer_glue.h"
#include "stream_config.h"
#include "stream_json.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

using audio_stream::StreamParams;

namespace {

// A 20 ms mono PCM16 frame at 8 kHz contains 160 samples, or 320 bytes.
constexpr std::size_t FRAME_SIZE_8000 = 320;
constexpr std::size_t MAX_AUDIO_CHUNK_SAMPLES = 16384;
constexpr std::size_t MAX_PLAYBACK_QUEUE_SECONDS = 180;
// Continuous audio arrives in real time, so whatever stays queued delays the rest of the call.
constexpr std::size_t CONTINUOUS_BACKLOG_TARGET_MS = 200;
constexpr std::size_t CONTINUOUS_BACKLOG_SECONDS = 2;
constexpr std::size_t CONTINUOUS_CHUNK_MS = 20;
constexpr std::size_t MEDIA_BUG_STEREO_BUFFER_BYTES = SWITCH_RECOMMENDED_BUFFER_SIZE * 2U;
// Overload guard: peer messages beyond this are dropped before copying/parsing.
constexpr std::size_t MAX_WS_MESSAGE_BYTES = std::size_t{8} * 1024U * 1024U;
constexpr std::size_t PLAYBACK_BUFFER_BYTES = 128000;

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

class AudioStreamer {
    // The WebSocket thread can suspend capture at any time. Only the media thread can
    // transition from ResetPending to Ready, while holding the capture mutex.
    enum class CaptureState : uint8_t { WaitingForSession, ResetPending, Ready };

  public:
    AudioStreamer(const char *session_id, const StreamParams& params, private_t *context)
        : m_sessionId(session_id), m_streamName(params.stream_name), m_logId(m_sessionId + "/" + m_streamName),
          m_notify(params.response_handler), m_suppress_log(params.settings.suppress_log), m_playFile(0),
          m_playback_input_rate(params.playback_input_rate), m_playback_output_rate(params.playback_output_rate),
          // Keep the write thread from moving a large continuous delta into the playback
          // buffer in one pop, beyond the reach of the queue's backlog limit.
          m_playback_queue(
              m_playback_output_rate * (params.settings.protocol->continuous_audio ? CONTINUOUS_BACKLOG_SECONDS
                                                                                   : MAX_PLAYBACK_QUEUE_SECONDS),
              params.settings.protocol->continuous_audio ? m_playback_output_rate * CONTINUOUS_CHUNK_MS / 1000
                                                         : MAX_AUDIO_CHUNK_SAMPLES),
          // A file per message is only useful for bounded responses.
          m_disable_audiofiles(params.settings.disable_audio_files || params.settings.protocol->continuous_audio),
          m_raw_audio_mode(params.raw_audio_mode), m_protocol(params.settings.protocol), m_context(context) {

        const stream_config& settings = params.settings;
        ix::SocketTLSOptions tlsOptions;

        if (m_protocol->session_started) {
            m_capture_state = CaptureState::WaitingForSession;
        }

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
        // A session can close during capture. Realtime mute may still send synthetic
        // silence while the media thread has a reconnect reset pending.
        if (m_protocol->session_started && !capture_ready()) {
            return true;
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

    bool capture_ready() const {
        return m_capture_state == CaptureState::Ready;
    }

    // Do not reopen a session that closed while the media thread was checking its state.
    bool consume_capture_reset() {
        auto expected = CaptureState::ResetPending;
        return m_capture_state.compare_exchange_strong(expected, CaptureState::Ready);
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

    void request_media_bug_close(stream_close_state state) {
        // The context outlives the WebSocket thread. Targeting it directly means a late callback
        // can only close its own generation, never a newer bug found through the channel private.
        if (m_context) {
            switch_atomic_set(&m_context->close_state, state);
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
            reset_capture();
            if (!webSocket.isAutomaticReconnectionEnabled()) {
                // No more audio can arrive: let write_frame drain the tail, then tear down.
                m_response_audio_done = true;
                request_media_bug_close(m_context->receive_audio ? STREAM_CLOSE_DRAINING : STREAM_CLOSE_READY);
            }
        } else if (event == CONNECT_ERROR) {
            reset_capture();
            if (!webSocket.isAutomaticReconnectionEnabled()) {
                request_media_bug_close(STREAM_CLOSE_READY);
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
        if (stream_protocol::json_depth_exceeded(message.c_str(), audio_stream::MAX_JSON_DEPTH)) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                              "(%s) processMessage - dropping JSON nested deeper than %d levels\n", m_logId.c_str(),
                              audio_stream::MAX_JSON_DEPTH);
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
                m_capture_state = CaptureState::ResetPending;
                break;
            case stream_protocol::JsonMessageType::SessionClosed:
                m_capture_state = CaptureState::WaitingForSession;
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

    void reset_capture() {
        m_capture_state = m_protocol->session_started ? CaptureState::WaitingForSession : CaptureState::ResetPending;
    }

    void push_audio_queue(std::vector<int16_t> audio_data) {
        if (m_protocol->continuous_audio) {
            if (!switch_atomic_read(&m_context->audio_paused)) {
                m_playback_queue.push_continuous(std::move(audio_data),
                                                 m_playback_output_rate * CONTINUOUS_BACKLOG_TARGET_MS / 1000);
            }
            return;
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
    std::atomic<bool> m_send_failure_logged{false}; // rate-limits the dropped-audio warning to once per episode
    std::atomic<CaptureState> m_capture_state{CaptureState::Ready};
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_connected{false}; // the connect event still needs its disconnect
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
    switch_atomic_set(&tech_pvt->close_state, STREAM_CLOSE_NONE);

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
bool discard_stale_capture(private_t *tech_pvt, AudioStreamer *streamer) {
    if (streamer && !streamer->capture_ready()) {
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
// Returns true if the connection or session no longer accepts it. Caller must hold tech_pvt->mutex.
bool flush_capture_residue(private_t *tech_pvt) {
    if (!tech_pvt->send_audio) {
        return false;
    }
    StreamRuntime *runtime = stream_runtime(tech_pvt);
    AudioStreamer *streamer = runtime ? runtime->streamer() : nullptr;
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
    cJSON *json_obj = audio_stream::parse_base64_json(session, base64_input, decoded_str, "stream_session_send_json",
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
    StreamParams params{};
    if (audio_stream::resolve_stream_config(session, options, params, error) != SWITCH_STATUS_SUCCESS) {
        return SWITCH_STATUS_FALSE;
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
    params.start_muted = options->start_muted != SWITCH_FALSE;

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

    StreamBuffers& buffers = runtime->buffers();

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
