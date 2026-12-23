#include "openai_audio_streamer_glue.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "stream/stream_json.h"
#include "stream/stream_lifecycle.h"
#include "stream/stream_media.h"
#include "stream/stream_protocol.h"

using audio_stream::audio_streamer;
using audio_stream::AudioStreamer;
using audio_stream::find_session_context;
using audio_stream::flush_capture_residue;
using audio_stream::reset_capture_resampler;
using audio_stream::SessionContext;

extern "C" {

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

} // extern "C"
