#ifndef AUDIO_STREAMER_H
#define AUDIO_STREAMER_H

#include "mod_openai_audio_stream.h"
#include "playback/debug_audio.h"
#include "playback/playback_decoder.h"
#include "playback/playback_queue.h"
#include "stream/capture_state.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <ixwebsocket/IXWebSocket.h>
#include <switch_json.h>

#pragma GCC visibility push(hidden)
namespace audio_stream {

struct StreamParams;

// One connection per stream. The WebSocket callbacks own decoding and incoming
// events. FreeSWITCH media callbacks send capture and consume the playback queue.
class AudioStreamer {
  public:
    AudioStreamer(const char *session_id, const StreamParams& params, private_t *context);
    ~AudioStreamer();

    bool start();
    void disconnect() noexcept;
    bool isConnected() const {
        return webSocket.getReadyState() == ix::ReadyState::Open;
    }
    bool suppress_log() const {
        return m_suppress_log;
    }

    bool writeText(const char *text);
    bool sendAudio(const uint8_t *buffer, size_t len);
    bool capture_ready() const {
        return m_capture.ready();
    }
    bool consume_capture_reset() {
        return m_capture.consume_reset();
    }

    // Playback is consumed only by write_frame on the media thread.
    bool pop_audio_queue(std::vector<int16_t>& out_audio) {
        return m_playback_queue.pop(out_audio);
    }
    bool consume_playback_clear();
    bool is_openai_speaking() const {
        return m_openai_speaking;
    }
    bool reports_speaking() const {
        return m_protocol->audio_done != nullptr;
    }
    bool is_response_audio_done() const {
        return m_response_audio_done;
    }
    void openai_speech_started(switch_core_session_t *session);
    void openai_speech_stopped(switch_core_session_t *session);

  private:
    void handleWebSocketMessage(const ix::WebSocketMessagePtr& message);
    void handleDataMessage(const ix::WebSocketMessagePtr& message);
    void handleConnectionOpen();
    void handleConnectionError(const ix::WebSocketErrorInfo& error);
    void handleConnectionClose(const ix::WebSocketCloseInfo& close);
    void dispatchConnectionEvent(notifyEvent_t event, cJSON *payload);
    void request_media_bug_close(stream_close_state state);
    void eventCallback(notifyEvent_t event, const char *message);

    void notifyPlaybackFile(const std::string& filePath);
    void handleSpeechStarted(switch_core_session_t *session);
    switch_bool_t handleAudioDelta(switch_core_session_t *session, cJSON *json, std::string& message);
    switch_bool_t processMessage(switch_core_session_t *session, std::string& message);
    void push_audio_queue(std::vector<int16_t> audio_data);

    // For all write methods, success means the payload was accepted by the WebSocket client while
    // connected; delivery to the server is not confirmed.
    bool writeAudioDelta(const uint8_t *buffer, size_t len);
    bool writeBinary(const uint8_t *buffer, size_t len);
    void request_playback_clear() {
        m_playback_clear_gen.fetch_add(1, std::memory_order_release);
    }

    std::string m_sessionId;
    std::string m_streamName;
    std::string m_logId;
    responseHandler_t m_notify;
    ix::WebSocket webSocket;
    bool m_suppress_log;
    DebugAudioFiles m_debug_files;

    PlaybackDecoder m_decoder;
    PlaybackQueue m_playback_queue;
    std::atomic<uint64_t> m_playback_clear_gen{0};
    uint64_t m_playback_clear_gen_seen = 0; // media (write_frame) thread only
    bool m_disable_audiofiles = false;
    bool m_openai_speaking = false; // media (write_frame) thread only
    std::atomic<bool> m_response_audio_done{false};
    std::atomic<bool> m_send_failure_logged{false}; // rate-limits the dropped-audio warning to once per episode
    CaptureState m_capture;
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_connected{false}; // the connect event still needs its disconnect
    bool m_raw_audio_mode = false;
    const stream_protocol::Protocol *m_protocol;
    private_t *m_context = nullptr; // owner context; valid until the WebSocket thread has been joined
    // WebSocket-thread-only latches, reset for each connection.
    bool m_oversized_message_logged = false;
    bool m_unexpected_binary_logged = false;
};

} // namespace audio_stream
#pragma GCC visibility pop

#endif // AUDIO_STREAMER_H
