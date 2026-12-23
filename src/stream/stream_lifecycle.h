#ifndef STREAM_LIFECYCLE_H
#define STREAM_LIFECYCLE_H

#include "openai_audio_streamer_glue.h"

#pragma GCC visibility push(hidden)
namespace audio_stream {

// API operations keep the bug and streamer alive while CLOSE waits on the context mutex.
struct SessionContext {
    SessionContext() = default;
    SessionContext(const SessionContext&) = delete;
    SessionContext& operator=(const SessionContext&) = delete;

    switch_media_bug_t *bug = nullptr;
    private_t *data = nullptr;

    ~SessionContext() {
        if (data) {
            switch_mutex_unlock(data->mutex);
        }
    }
};

bool find_session_context(switch_core_session_t *session, const char *bug_name, const char *operation,
                          SessionContext& context, stream_error_t *error);

} // namespace audio_stream
#pragma GCC visibility pop

#endif // STREAM_LIFECYCLE_H
