#ifndef STREAM_PROTOCOL_H
#define STREAM_PROTOCOL_H

#include <cstddef>
#include <cstdint>

namespace stream_protocol {

enum class JsonMessageType : std::uint8_t {
    Error,
    SpeechStarted,
    SpeechStopped,
    AudioDelta,
    AudioDone,
    Unhandled,
};

// Event names that differ between backends. The module handles every other event alike.
struct Protocol {
    const char *name;
    const char *audio_delta;
    const char *audio_done;
};

extern const Protocol REALTIME;      // OpenAI Realtime, the default
extern const Protocol REALTIME_BETA; // OpenAI Realtime before GA, still spoken by compatible backends

// Returns nullptr when no protocol has exactly this name.
const Protocol *find_protocol(const char *name);
JsonMessageType classify_json_message(const Protocol& protocol, const char *type);
bool json_depth_exceeded(const char *json, int max_depth);
bool validate_ws_uri(const char *url, char *destination, std::size_t destination_size);
bool is_valid_utf8(const char *text);

} // namespace stream_protocol

#endif // STREAM_PROTOCOL_H
