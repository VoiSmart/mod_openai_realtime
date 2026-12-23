#ifndef STREAM_JSON_H
#define STREAM_JSON_H

#include "openai_audio_streamer_glue.h"

#include <string>
#include <switch_json.h>

#pragma GCC visibility push(hidden)
namespace audio_stream {

constexpr int MAX_JSON_DEPTH = 128;

// Decodes one complete JSON value from structurally valid Base64. Logs start with operation, name the
// failed check and include payload text only when log_details allows it. The caller deletes the tree.
cJSON *parse_base64_json(switch_core_session_t *session, const char *base64_input, std::string& decoded,
                         const char *operation, bool log_details, stream_error_t *error);

} // namespace audio_stream
#pragma GCC visibility pop

#endif // STREAM_JSON_H
