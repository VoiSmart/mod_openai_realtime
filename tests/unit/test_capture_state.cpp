#include "stream/capture_state.h"
#include "test_support.h"

namespace {

void live_waits_for_a_fresh_session_on_each_connection() {
    audio_stream::CaptureState capture(stream_protocol::LIVE);
    for (int attempt = 0; attempt < 2; ++attempt) {
        CHECK(!capture.ready());
        CHECK(!capture.consume_reset());
        CHECK(!capture.can_send());

        capture.session_started();
        CHECK(!capture.can_send());
        CHECK(capture.consume_reset());
        CHECK(!capture.consume_reset());
        CHECK(capture.ready());
        CHECK(capture.can_send());
        capture.reset_connection();
    }
}

void close_cancels_a_pending_reset() {
    audio_stream::CaptureState capture(stream_protocol::LIVE);
    capture.session_started();
    capture.session_closed();
    CHECK(!capture.consume_reset());
    CHECK(!capture.ready());
    CHECK(!capture.can_send());

    capture.session_started();
    CHECK(capture.consume_reset());
    CHECK(capture.can_send());
    capture.session_closed();
    CHECK(!capture.can_send());
}

void realtime_allows_mute_silence_while_discarding_old_samples() {
    for (const auto *protocol : {&stream_protocol::REALTIME, &stream_protocol::REALTIME_BETA}) {
        audio_stream::CaptureState capture(*protocol);
        CHECK(capture.ready());
        CHECK(capture.can_send());
        CHECK(!capture.consume_reset());
        capture.reset_connection();
        CHECK(!capture.ready());
        CHECK(capture.can_send());
        CHECK(capture.consume_reset());
        CHECK(capture.ready());
        CHECK(!capture.consume_reset());
    }
}

} // namespace

int main() {
    int failures = 0;
    failures += run_test("Live session boundaries", live_waits_for_a_fresh_session_on_each_connection);
    failures += run_test("close during capture reset", close_cancels_a_pending_reset);
    failures += run_test("Realtime reconnect and mute", realtime_allows_mute_silence_while_discarding_old_samples);
    return failures == 0 ? 0 : 1;
}
