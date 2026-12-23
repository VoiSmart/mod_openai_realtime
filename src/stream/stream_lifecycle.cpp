#include "stream/stream_lifecycle.h"

#include <cstddef>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include <switch_buffer.h>

#include "stream/stream_config.h"
#include "stream/stream_media.h"

using audio_stream::audio_streamer;
using audio_stream::AudioStreamer;
using audio_stream::find_session_context;
using audio_stream::flush_capture_residue;
using audio_stream::SessionContext;
using audio_stream::stream_runtime;
using audio_stream::StreamParams;
using audio_stream::StreamRuntime;

namespace {

// A 20 ms mono PCM16 frame at 8 kHz contains 160 samples, or 320 bytes.
constexpr std::size_t FRAME_SIZE_8000 = 320;
constexpr std::size_t PLAYBACK_BUFFER_BYTES = 128000;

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

bool is_detached(private_t *tech_pvt) {
    switch_mutex_lock(tech_pvt->mutex);
    const bool detached = tech_pvt->bug == nullptr;
    switch_mutex_unlock(tech_pvt->mutex);
    return detached;
}

} // namespace

namespace audio_stream {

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

} // namespace audio_stream

extern "C" {
void *stream_session_lifecycle_lock(switch_core_session_t *session) {
    return acquire_lifecycle_lock(session);
}

void stream_session_lifecycle_unlock(void *handle) {
    release_lifecycle_lock(static_cast<LifecycleLockHandle *>(handle));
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
} // extern "C"
