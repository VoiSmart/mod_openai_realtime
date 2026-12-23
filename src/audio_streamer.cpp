#include "audio_streamer.h"

#include <cstdlib>
#include <cstring>
#include <exception>
#include <utility>

#include "base64.h"
#include "stream/stream_config.h"
#include "stream/stream_json.h"

namespace audio_stream {
namespace {

constexpr std::size_t MAX_AUDIO_CHUNK_SAMPLES = 16384;
constexpr std::size_t MAX_PLAYBACK_QUEUE_SECONDS = 180;
// Continuous audio arrives in real time, so whatever stays queued delays the rest of the call.
constexpr std::size_t CONTINUOUS_BACKLOG_TARGET_MS = 200;
constexpr std::size_t CONTINUOUS_BACKLOG_SECONDS = 2;
constexpr std::size_t CONTINUOUS_CHUNK_MS = 20;
// Overload guard: peer messages beyond this are dropped before copying/parsing.
constexpr std::size_t MAX_WS_MESSAGE_BYTES = std::size_t{8} * 1024U * 1024U;

} // namespace

AudioStreamer::AudioStreamer(const char *session_id, const StreamParams& params, private_t *context)
    : m_sessionId(session_id), m_streamName(params.stream_name), m_logId(m_sessionId + "/" + m_streamName),
      m_notify(params.response_handler), m_suppress_log(params.settings.suppress_log),
      m_debug_files(m_sessionId, params), m_decoder(params, m_logId.c_str()),
      // Keep the write thread from moving a large continuous delta into the playback
      // buffer in one pop, beyond the reach of the queue's backlog limit.
      m_playback_queue(m_decoder.output_rate() * (params.settings.protocol->continuous_audio
                                                      ? CONTINUOUS_BACKLOG_SECONDS
                                                      : MAX_PLAYBACK_QUEUE_SECONDS),
                       params.settings.protocol->continuous_audio ? m_decoder.output_rate() * CONTINUOUS_CHUNK_MS / 1000
                                                                  : MAX_AUDIO_CHUNK_SAMPLES),
      // A file per message is only useful for bounded responses.
      m_disable_audiofiles(params.settings.disable_audio_files || params.settings.protocol->continuous_audio),
      m_capture(*params.settings.protocol), m_raw_audio_mode(params.raw_audio_mode),
      m_protocol(params.settings.protocol), m_context(context) {

    const stream_config& settings = params.settings;
    ix::SocketTLSOptions tlsOptions;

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

    webSocket.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) { handleWebSocketMessage(message); });
}

AudioStreamer::~AudioStreamer() {
    disconnect();
}

bool AudioStreamer::start() {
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

bool AudioStreamer::sendAudio(const uint8_t *buffer, size_t len) {
    // The socket may have received session.closed while this frame was being captured.
    if (!m_capture.can_send()) {
        return true;
    }
    const bool sent = m_raw_audio_mode ? writeBinary(buffer, len) : writeAudioDelta(buffer, len);
    if (!sent) {
        if (!m_send_failure_logged.exchange(true)) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                              "(%s) sendAudio: send failed or not connected, dropping caller audio\n", m_logId.c_str());
        }
    } else if (m_send_failure_logged.exchange(false)) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "(%s) sendAudio: sending recovered\n", m_logId.c_str());
    }
    return sent;
}

bool AudioStreamer::writeText(const char *text) {
    if (!isConnected())
        return false;
    return webSocket.sendUtf8Text(ix::IXWebSocketSendData(text, strlen(text))).success;
}

bool AudioStreamer::consume_playback_clear() {
    const uint64_t gen = m_playback_clear_gen.load(std::memory_order_acquire);
    if (gen == m_playback_clear_gen_seen) {
        return false;
    }
    m_playback_clear_gen_seen = gen;
    return true;
}

void AudioStreamer::openai_speech_started(switch_core_session_t *session) {
    m_openai_speaking = true;
    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) OpenAI started speaking\n",
                      m_logId.c_str());
    const char *payload = "{\"status\":\"started\"}";
    m_notify(session, m_streamName.c_str(), EVENT_OPENAI_SPEECH_STARTED, payload);
}

void AudioStreamer::openai_speech_stopped(switch_core_session_t *session) {
    m_openai_speaking = false;
    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) OpenAI stopped speaking\n",
                      m_logId.c_str());
    const char *payload = "{\"status\":\"stopped\"}";
    m_notify(session, m_streamName.c_str(), EVENT_OPENAI_SPEECH_STOPPED, payload);
}

void AudioStreamer::disconnect() noexcept {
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

void AudioStreamer::handleWebSocketMessage(const ix::WebSocketMessagePtr& message) {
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

void AudioStreamer::handleDataMessage(const ix::WebSocketMessagePtr& message) {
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
            m_decoder.reset(m_logId.c_str());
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
    auto converted = m_decoder.decode(message->str, m_disable_audiofiles ? nullptr : &aligned_audio);
    if (!m_disable_audiofiles && !aligned_audio.empty()) {
        const auto path = m_debug_files.save(aligned_audio, m_logId.c_str());
        if (!path.empty()) {
            notifyPlaybackFile(path);
        }
    }
    if (!converted.empty()) {
        m_response_audio_done = false;
        push_audio_queue(std::move(converted));
    }
}

void AudioStreamer::handleConnectionOpen() {
    m_connected = true;
    m_oversized_message_logged = false;
    m_unexpected_binary_logged = false;
    // A new connection starts a new PCM stream.
    m_decoder.reset(m_logId.c_str());

    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "status", "connected");
    }
    dispatchConnectionEvent(CONNECT_SUCCESS, root);
}

void AudioStreamer::handleConnectionError(const ix::WebSocketErrorInfo& error) {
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

void AudioStreamer::handleConnectionClose(const ix::WebSocketCloseInfo& close) {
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

void AudioStreamer::dispatchConnectionEvent(notifyEvent_t event, cJSON *payload) {
    // Takes ownership of payload. On OOM the event is still fired without a JSON body.
    char *json = payload ? cJSON_PrintUnformatted(payload) : nullptr;
    eventCallback(event, json);
    cJSON_Delete(payload);
    switch_safe_free(json);
}

void AudioStreamer::request_media_bug_close(stream_close_state state) {
    // The context outlives the WebSocket thread. Targeting it directly means a late callback
    // can only close its own generation, never a newer bug found through the channel private.
    if (m_context) {
        switch_atomic_set(&m_context->close_state, state);
    }
}

void AudioStreamer::eventCallback(notifyEvent_t event, const char *message) {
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
        m_capture.reset_connection();
        if (!webSocket.isAutomaticReconnectionEnabled()) {
            // No more audio can arrive: let write_frame drain the tail, then tear down.
            m_response_audio_done = true;
            request_media_bug_close(m_context->receive_audio ? STREAM_CLOSE_DRAINING : STREAM_CLOSE_READY);
        }
    } else if (event == CONNECT_ERROR) {
        m_capture.reset_connection();
        if (!webSocket.isAutomaticReconnectionEnabled()) {
            request_media_bug_close(STREAM_CLOSE_READY);
        }
    }
}

void AudioStreamer::notifyPlaybackFile(const std::string& filePath) {
    switch_core_session_t *psession = switch_core_session_locate(m_sessionId.c_str());
    if (!psession) {
        return;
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

void AudioStreamer::handleSpeechStarted(switch_core_session_t *session) {
    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO,
                      "(%s) processMessage - user speech started, stopping openai audio playback\n", m_logId.c_str());
    m_playback_queue.clear();
    request_playback_clear();
    m_response_audio_done = true;
    m_decoder.reset(m_logId.c_str());
}

switch_bool_t AudioStreamer::handleAudioDelta(switch_core_session_t *session, cJSON *json, std::string& message) {
    const char *json_audio = cJSON_GetObjectCstr(json, "delta");
    if (!json_audio || *json_audio == '\0') {
        m_decoder.reset(m_logId.c_str());
        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                          "(%s) processMessage - %s no audio data\n", m_logId.c_str(), m_protocol->audio_delta);
        return SWITCH_FALSE;
    }

    std::string raw_audio;
    try {
        raw_audio = base64_decode_strict(json_audio);
    } catch (const std::exception& e) {
        m_decoder.reset(m_logId.c_str());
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
    auto resampled = m_decoder.decode(raw_audio, m_disable_audiofiles ? nullptr : &aligned_audio);
    bool notify_play = false;
    if (!m_disable_audiofiles && !aligned_audio.empty()) {
        const std::string file_path = m_debug_files.save(aligned_audio, m_logId.c_str());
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

switch_bool_t AudioStreamer::processMessage(switch_core_session_t *session, std::string& message) {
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
            // Audio already queued still plays, but the new session is a new PCM stream.
            m_decoder.reset(m_logId.c_str());
            m_capture.session_started();
            break;
        case stream_protocol::JsonMessageType::SessionClosed:
            m_capture.session_closed();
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
            m_decoder.reset(m_logId.c_str());
            break;
        case stream_protocol::JsonMessageType::Unhandled:
            break;
    }

    cJSON_Delete(json);
    return status;
}

void AudioStreamer::push_audio_queue(std::vector<int16_t> audio_data) {
    if (m_protocol->continuous_audio) {
        if (!switch_atomic_read(&m_context->audio_paused)) {
            m_playback_queue.push_continuous(std::move(audio_data),
                                             m_decoder.output_rate() * CONTINUOUS_BACKLOG_TARGET_MS / 1000);
        }
        return;
    }
    const auto result = m_playback_queue.push(std::move(audio_data));
    if (result == PlaybackQueue::PushResult::OverflowStarted) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                          "(%s) push_audio_queue: playback queue reached its %zu-second capacity; dropping "
                          "incoming audio that does not fit\n",
                          m_logId.c_str(), MAX_PLAYBACK_QUEUE_SECONDS);
    }
}

bool AudioStreamer::writeAudioDelta(const uint8_t *buffer, size_t len) {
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

bool AudioStreamer::writeBinary(const uint8_t *buffer, size_t len) {
    if (!isConnected())
        return false;
    return webSocket.sendBinary(ix::IXWebSocketSendData(reinterpret_cast<const char *>(buffer), len)).success;
}

} // namespace audio_stream
