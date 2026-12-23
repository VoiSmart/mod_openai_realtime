#ifndef CAPTURE_STATE_H
#define CAPTURE_STATE_H

#include "stream/stream_protocol.h"

#include <atomic>
#include <cstdint>

#pragma GCC visibility push(hidden)
namespace audio_stream {

// The WebSocket thread can suspend capture at any time. Only the media thread
// may accept samples again after flushing the previous session's buffers.
class CaptureState {
  public:
    explicit CaptureState(const stream_protocol::Protocol& protocol)
        : m_requires_session(protocol.session_started != nullptr),
          m_state(m_requires_session ? State::WaitingForSession : State::Ready) {}

    bool ready() const {
        return m_state == State::Ready;
    }

    // Realtime mute can send synthetic silence while a reconnect reset is pending.
    bool can_send() const {
        return !m_requires_session || ready();
    }

    void reset_connection() {
        m_state = m_requires_session ? State::WaitingForSession : State::ResetPending;
    }

    void session_started() {
        m_state = State::ResetPending;
    }

    void session_closed() {
        m_state = State::WaitingForSession;
    }

    // Called under the capture mutex. Do not reopen a session that closed during the flush.
    bool consume_reset() {
        auto expected = State::ResetPending;
        return m_state.compare_exchange_strong(expected, State::Ready);
    }

  private:
    enum class State : std::uint8_t { WaitingForSession, ResetPending, Ready };
    const bool m_requires_session;
    std::atomic<State> m_state;
};

} // namespace audio_stream
#pragma GCC visibility pop

#endif // CAPTURE_STATE_H
