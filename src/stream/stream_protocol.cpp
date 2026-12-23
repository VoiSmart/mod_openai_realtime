#include "stream/stream_protocol.h"

#include <cctype>
#include <cstring>
#include <initializer_list>

namespace stream_protocol {

const Protocol REALTIME = {
    /*name=*/"realtime",
    /*input_audio=*/"input_audio_buffer.append",
    /*audio_delta=*/"response.output_audio.delta",
    /*audio_done=*/"response.output_audio.done",
    /*session_started=*/nullptr,
    /*session_closed=*/nullptr,
    /*continuous_audio=*/false,
};

const Protocol REALTIME_BETA = {
    /*name=*/"realtime-beta",
    /*input_audio=*/"input_audio_buffer.append",
    /*audio_delta=*/"response.audio.delta",
    /*audio_done=*/"response.audio.done",
    /*session_started=*/nullptr,
    /*session_closed=*/nullptr,
    /*continuous_audio=*/false,
};

const Protocol LIVE = {
    /*name=*/"live",
    /*input_audio=*/"session.input_audio.append",
    /*audio_delta=*/"session.output_audio.delta",
    /*audio_done=*/nullptr,
    /*session_started=*/"session.started",
    /*session_closed=*/"session.closed",
    /*continuous_audio=*/true,
};

namespace {

bool is_event(const char *type, const char *name) {
    return name && std::strcmp(type, name) == 0;
}

} // namespace

const Protocol *find_protocol(const char *name) {
    for (const Protocol *protocol : {&REALTIME, &REALTIME_BETA, &LIVE}) {
        if (std::strcmp(name, protocol->name) == 0) {
            return protocol;
        }
    }
    return nullptr;
}

JsonMessageType classify_json_message(const Protocol& protocol, const char *type) {
    if (!type) {
        return JsonMessageType::Unhandled;
    }
    if (std::strstr(type, "error")) {
        return JsonMessageType::Error;
    }
    if (is_event(type, protocol.session_started)) {
        return JsonMessageType::SessionStarted;
    }
    if (is_event(type, protocol.session_closed)) {
        return JsonMessageType::SessionClosed;
    }
    if (is_event(type, "input_audio_buffer.speech_started")) {
        return JsonMessageType::SpeechStarted;
    }
    if (is_event(type, "input_audio_buffer.speech_stopped")) {
        return JsonMessageType::SpeechStopped;
    }
    if (is_event(type, protocol.audio_delta)) {
        return JsonMessageType::AudioDelta;
    }
    if (is_event(type, protocol.audio_done)) {
        return JsonMessageType::AudioDone;
    }
    return JsonMessageType::Unhandled;
}

bool json_depth_exceeded(const char *json, int max_depth) {
    if (!json || max_depth < 0) {
        return true;
    }

    // Bound nesting before FreeSWITCH's recursive cJSON parser uses the calling thread's stack.
    int depth = 0;
    bool in_string = false;
    for (; *json; ++json) {
        const char c = *json;
        if (in_string) {
            if (c == '\\' && json[1]) {
                ++json;
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) {
                return true;
            }
        } else if (c == '}' || c == ']') {
            if (depth > 0) {
                --depth;
            }
        }
    }
    return false;
}

bool validate_ws_uri(const char *url, char *destination, std::size_t destination_size) {
    if (!url || !destination || destination_size == 0 || std::strpbrk(url, "\r\n")) {
        return false;
    }

    const char *host_start = nullptr;
    const char *host_end = nullptr;

    if (std::strncmp(url, "ws://", 5) == 0) {
        host_start = url + 5;
    } else if (std::strncmp(url, "wss://", 6) == 0) {
        host_start = url + 6;
    } else {
        return false;
    }

    if (*host_start == '[') {
        host_end = host_start + 1;
        while (*host_end && *host_end != ']') {
            const unsigned char c = static_cast<unsigned char>(*host_end);
            if (!std::isxdigit(c) && *host_end != ':' && *host_end != '.') {
                return false;
            }
            ++host_end;
        }
        if (*host_end != ']' || host_end == host_start + 1) {
            return false;
        }
        ++host_end;
    } else {
        host_end = host_start;
        while (*host_end && *host_end != ':' && *host_end != '/' && *host_end != '?') {
            const unsigned char c = static_cast<unsigned char>(*host_end);
            if (!std::isalnum(c) && *host_end != '-' && *host_end != '.') {
                return false;
            }
            ++host_end;
        }
        if (host_start == host_end) {
            return false;
        }
    }

    if (*host_end == ':') {
        const char *port_start = host_end + 1;
        const char *p = port_start;
        long port = 0;
        while (*p && *p != '/' && *p != '?') {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (!std::isdigit(c)) {
                return false;
            }
            port = port * 10 + (*p - '0');
            if (port > 65535) {
                return false;
            }
            ++p;
        }
        if (p == port_start || port == 0) {
            return false;
        }
        host_end = p;
    }

    if (*host_end != '\0' && *host_end != '/' && *host_end != '?') {
        return false;
    }

    const std::size_t length = std::strlen(url);
    const std::size_t extra_slash = *host_end == '?' ? 1 : 0;
    if (length >= destination_size - extra_slash) {
        return false;
    }
    if (extra_slash) {
        // The pinned IXWebSocket parser needs a path before the query.
        const std::size_t authority_length = static_cast<std::size_t>(host_end - url);
        std::memcpy(destination, url, authority_length);
        destination[authority_length] = '/';
        std::memcpy(destination + authority_length + 1, host_end, length - authority_length + 1);
    } else {
        std::memcpy(destination, url, length + 1);
    }
    return true;
}

bool is_valid_utf8(const char *text) {
    if (!text) {
        return false;
    }

    const auto *bytes = reinterpret_cast<const unsigned char *>(text);
    while (*bytes) {
        const unsigned char lead = bytes[0];
        if (lead <= 0x7F) {
            ++bytes;
        } else if (lead >= 0xC2 && lead <= 0xDF) {
            if ((bytes[1] & 0xC0) != 0x80) {
                return false;
            }
            bytes += 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            const unsigned char second = bytes[1];
            if ((second & 0xC0) != 0x80 || (bytes[2] & 0xC0) != 0x80 || (lead == 0xE0 && second < 0xA0) ||
                (lead == 0xED && second > 0x9F)) {
                return false;
            }
            bytes += 3;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            const unsigned char second = bytes[1];
            if ((second & 0xC0) != 0x80 || (bytes[2] & 0xC0) != 0x80 || (bytes[3] & 0xC0) != 0x80 ||
                (lead == 0xF0 && second < 0x90) || (lead == 0xF4 && second > 0x8F)) {
                return false;
            }
            bytes += 4;
        } else {
            return false;
        }
    }
    return true;
}

} // namespace stream_protocol
