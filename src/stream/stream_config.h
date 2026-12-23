#ifndef STREAM_CONFIG_H
#define STREAM_CONFIG_H

#include "openai_audio_streamer_glue.h"
#include "stream/stream_protocol.h"

#include <string>

#include <ixwebsocket/IXWebSocketHttpHeaders.h>

// Connection settings of one stream: from its start config=, or from channel variables for a default
// stream started without one. Named streams without config= keep these defaults.
struct stream_config {
    const stream_protocol::Protocol *protocol = &stream_protocol::REALTIME;
    int heartbeat_seconds = 0;
    bool suppress_log = false;
    int capture_packet_count = 1;
    bool disable_reconnect = false;
    std::string tls_ca_file;
    std::string tls_key_file;
    std::string tls_cert_file;
    bool disable_tls_hostname_validation = false;
    bool disable_audio_files = false;
    ix::WebSocketHttpHeaders extra_headers;
};

#pragma GCC visibility push(hidden)
namespace audio_stream {

struct StreamParams {
    // Startup copies the names and URI. The callback and protocol must remain valid for the stream's lifetime.
    const char *stream_name;
    const char *bug_name;
    bool send_audio;
    bool receive_audio;
    const char *websocket_uri;
    uint32_t capture_input_rate;
    uint32_t capture_output_rate;
    uint32_t playback_input_rate;
    uint32_t playback_output_rate;
    int channels;
    responseHandler_t response_handler;
    bool start_muted;
    bool raw_audio_mode;
    stream_config settings;
};

// Resolve channel defaults, explicit config and privacy settings before allocating a stream.
switch_status_t resolve_stream_config(switch_core_session_t *session, const stream_start_options_t *options,
                                      StreamParams& params, stream_error_t *error);

} // namespace audio_stream
#pragma GCC visibility pop

#endif // STREAM_CONFIG_H
