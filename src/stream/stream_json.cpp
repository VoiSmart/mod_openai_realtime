#include "stream/stream_json.h"

#include <exception>

#include "base64.h"
#include "stream/stream_protocol.h"

namespace audio_stream {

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

} // namespace audio_stream
