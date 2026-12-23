#include "stream/stream_config.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <unordered_set>

#include "stream/stream_json.h"

namespace {

constexpr int MAX_STREAM_BUFFER_MS = 1000;
constexpr int MAX_HEARTBEAT_SECONDS = 3600;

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

namespace audio_stream {

switch_status_t resolve_stream_config(switch_core_session_t *session, const stream_start_options_t *options,
                                      StreamParams& params, stream_error_t *error) {
    switch_channel_t *channel = switch_core_session_get_channel(session);
    const bool default_stream = std::strcmp(options->name, STREAM_DEFAULT_NAME) == 0;
    bool raw_audio_mode = options->raw_audio != SWITCH_FALSE;
    stream_config& settings = params.settings;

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

    params.raw_audio_mode = raw_audio_mode;
    return SWITCH_STATUS_SUCCESS;
}

} // namespace audio_stream

extern "C" {

switch_status_t stream_config_parse(switch_core_session_t *session, const char *encoded, stream_config_t **config,
                                    stream_error_t *error) {
    *config = nullptr;
    try {
        // The decoded text carries credentials: never log it, whatever the suppression settings.
        std::string decoded;
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
            audio_stream::parse_base64_json(session, encoded, decoded, "start config", false, nullptr), cJSON_Delete);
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

} // extern "C"
