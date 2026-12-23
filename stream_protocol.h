#ifndef STREAM_PROTOCOL_H
#define STREAM_PROTOCOL_H

#include <cstddef>
#include <cstdint>

namespace stream_protocol {

enum class JsonMessageType : std::uint8_t {
    Error,
    SessionStarted,
    SessionClosed,
    SpeechStarted,
    SpeechStopped,
    AudioDelta,
    AudioDone,
    Unhandled,
};

// Event names and audio flow of a backend API. The module handles every other event alike.
struct Protocol {
    const char *name;
    const char *input_audio; // client event that carries channel audio
    const char *audio_delta;
    const char *audio_done;      // nullptr if the backend does not mark the end of its speech
    const char *session_started; // no audio may be sent before this event; nullptr if it may
    const char *session_closed;  // stop capture even if the socket stays open
    bool continuous_audio;       // audio flows in real time in both directions, silence included
};

extern const Protocol REALTIME;      // OpenAI Realtime, the default
extern const Protocol REALTIME_BETA; // OpenAI Realtime before GA, still spoken by compatible backends
extern const Protocol LIVE;          // OpenAI GPT-Live

// Returns nullptr when no protocol has exactly this name.
const Protocol *find_protocol(const char *name);
JsonMessageType classify_json_message(const Protocol& protocol, const char *type);
bool json_depth_exceeded(const char *json, int max_depth);
bool validate_ws_uri(const char *url, char *destination, std::size_t destination_size);
bool is_valid_utf8(const char *text);

} // namespace stream_protocol

#endif // STREAM_PROTOCOL_H
