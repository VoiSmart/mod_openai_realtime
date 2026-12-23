"""The selected protocol decides which backend events carry playback audio."""

import json
import time
from pathlib import Path

from audio import AUDIBLE_SAMPLE_THRESHOLD, PCM16_BYTES_PER_SAMPLE, tone_durations
from esl import JSON_EVENT, PLAY_EVENT, SPEECH_START_EVENT, SPEECH_STOP_EVENT, FreeSwitchEventSocket
from test_module import (
    MOCK_URL,
    NAMED_STREAM_CONFIG,
    ModuleIntegrationBase,
    api,
    assert_error,
    assert_ok,
    encode_json,
    mock_events,
    wait_for_event,
    wait_for_realtime_playback,
)

BETA_URL = f"{MOCK_URL}/realtime-beta"
BETA_CONFIG = {**NAMED_STREAM_CONFIG, "protocol": "realtime-beta"}
LIVE_CONFIG = {**NAMED_STREAM_CONFIG, "protocol": "live"}


class ProtocolTest(ModuleIntegrationBase):
    def assert_response_is_played(self, url, scenario, stream=None, **start_options):
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.start_stream(url, stream=stream, **start_options)
            self.start_recording(scenario)
            sent = self.trigger_response("audio-response-sent", stream=stream)
            # The stop event needs both the audio and its done event to be recognized.
            self.assertIsNotNone(socket.wait_for(SPEECH_STOP_EVENT), f"playback did not end: {socket.seen_events}")
            self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], sent["duration_seconds"])
        self.stop_stream(stream=stream)

    def test_beta_protocol_selected_by_config(self):
        self.assert_response_is_played(BETA_URL, "beta-config", stream="bot", config=BETA_CONFIG)

    def test_beta_protocol_selected_by_channel_variable(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_PROTOCOL realtime-beta")
        self.assert_response_is_played(BETA_URL, "beta-variable")

    def test_named_streams_do_not_inherit_the_channel_protocol(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_PROTOCOL realtime-beta")
        for config in (NAMED_STREAM_CONFIG, None):
            with self.subTest(config=config):
                self.assert_response_is_played(MOCK_URL, "named-default-protocol", stream="bot", config=config)
        warnings = [line for line in self.module_log_lines() if "has no config=" in line]
        self.assertEqual(len(warnings), 1, warnings)
        self.assertIn("STREAM_PROTOCOL", warnings[0])

    def test_unknown_protocol_variable_fails_the_start(self):
        before = len(mock_events())
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_PROTOCOL beta")
        self.expect_module_errors("Error initializing mod_openai_audio_stream session")
        assert_error(
            self,
            f"uuid_openai_audio_stream {self.uuid} start {MOCK_URL} mono",
            "STREAM_PROTOCOL must be realtime, realtime-beta or live [stream=default]",
        )
        self.assertEqual(self.list_streams(), [])
        self.assertEqual(mock_events()[before:], [])


class LiveProtocolTest(ModuleIntegrationBase):
    BUFFER_MS = 600

    def send(self, payload):
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} send_json {encode_json(payload)} stream=live")

    def send_session_command(self, payload, expected_type):
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.send(payload)
            reply = socket.wait_for(
                JSON_EVENT,
                predicate=lambda event: event.get("Stream-Name") == "live"
                and json.loads(event["_body"]).get("type") == expected_type,
            )
            self.assertIsNotNone(reply, f"{expected_type} was not forwarded")

    def start_session(self, rate=24000):
        session = {"model": "gpt-live-1.2", "audio": {"format": {"type": "audio/pcm", "rate": rate}}}
        self.send_session_command({"type": "session.start", "session": session}, "session.started")

    def close_session(self):
        self.send_session_command({"type": "session.close"}, "session.closed")

    def start_live_stream(self, **options):
        self.start_stream(f"{MOCK_URL}/live", stream="live", config=LIVE_CONFIG, **options)
        self.start_session()

    def play(self, tone_seconds, *, prefix_seconds=0, prefix_amplitude=20, single_delta=False, partial_sample=False):
        payload = {
            "type": "integration.live_audio",
            "prefix_seconds": prefix_seconds,
            "prefix_amplitude": prefix_amplitude,
            "tone_seconds": tone_seconds,
            "single_delta": single_delta,
            "partial_sample": partial_sample,
        }
        return self.trigger_response("live-audio-sent", payload, stream="live")

    def received_audio(self, start_index):
        return [event for event in mock_events()[start_index:] if event.get("event") == "audio-received"]

    def assert_caller_is_heard(self, start_index):
        heard = wait_for_event(
            lambda event: event.get("event") == "audio-received" and event["peak_amplitude"] > AUDIBLE_SAMPLE_THRESHOLD,
            start_index,
        )
        self.assertIsNotNone(heard, "caller audio did not reach the backend")

    def test_audio_waits_for_the_session_on_every_connection(self):
        self.start_read_tone()
        config = {**LIVE_CONFIG, "no_reconnect": False}
        before = len(mock_events())
        connected = self.start_stream(f"{MOCK_URL}/live-reconnect", stream="live", start_muted=False, config=config)
        self.assertIsNone(connected["origin"], "GPT-Live rejects connections that send Origin")
        time.sleep(0.3)
        self.assertEqual(self.received_audio(before), [], "audio preceded session.start")
        self.start_session()
        self.assert_caller_is_heard(before)

        before = len(mock_events())
        self.send({"type": "integration.close"})
        reconnected = wait_for_event(lambda event: event.get("event") == "connected", before)
        self.assertIsNotNone(reconnected, "stream did not reconnect")
        connected_at = mock_events().index(reconnected, before)
        time.sleep(0.3)
        self.assertEqual(self.received_audio(connected_at), [], "audio preceded session.start after a reconnect")
        self.start_session()
        self.assert_caller_is_heard(connected_at)
        self.stop_stream(stream="live")

    def test_pre_session_audio_is_discarded_before_aggregation(self):
        tone = self.start_read_tone()
        config = {**LIVE_CONFIG, "buffer_ms": 1000}
        self.start_stream(f"{MOCK_URL}/live", stream="live", start_muted=False, config=config)
        # End the tone before session.start, within the first aggregation window.
        time.sleep(0.35)
        assert_ok(self, f"uuid_displace {self.uuid} stop {tone}")
        time.sleep(0.2)
        self.start_session()
        first = wait_for_event(lambda event: event.get("event") == "audio-received", self.event_start)
        self.assertIsNotNone(first)
        self.assertEqual(first["size"], 24000 * PCM16_BYTES_PER_SAMPLE)
        self.assertLess(first["peak_amplitude"], AUDIBLE_SAMPLE_THRESHOLD)
        self.stop_stream(stream="live")

    def test_session_closed_stops_capture_while_socket_is_open(self):
        self.start_read_tone()
        self.start_live_stream(start_muted=False)
        self.assert_caller_is_heard(self.event_start)
        self.close_session()
        time.sleep(0.1)  # Allow packets already in flight to arrive.
        before = len(mock_events())
        time.sleep(0.4)
        self.assertTrue(self.list_streams(stream="live")[0]["connected"])
        self.stop_stream(stream="live")
        self.assertEqual(self.received_audio(before), [], "capture continued after session.closed")

    def first_buffered_packet(self):
        before = len(mock_events())
        self.start_session(rate=16000)
        packet = wait_for_event(lambda e: e.get("event") == "audio-received" and e["path"] == "/live", before)
        self.assertIsNotNone(packet, "no audio after session.started")
        self.assertEqual(packet["size"], 16000 * self.BUFFER_MS // 1000 * PCM16_BYTES_PER_SAMPLE)
        return packet

    def close_session_with_buffered_audio(self):
        tone = self.start_read_tone()
        self.start_stream(
            f"{MOCK_URL}/live",
            stream="live",
            start_muted=False,
            send_rate="16k",
            playback_rate="16k",
            config={**LIVE_CONFIG, "buffer_ms": self.BUFFER_MS},
        )
        packet = self.first_buffered_packet()
        self.assertGreater(packet["peak_amplitude"], AUDIBLE_SAMPLE_THRESHOLD)
        time.sleep(0.18)  # Leave a partial packet of tone in the next aggregation window.
        self.close_session()
        return tone, packet["connection_number"]

    def test_second_session_on_same_socket_discards_buffered_audio(self):
        tone, connection = self.close_session_with_buffered_audio()
        assert_ok(self, f"uuid_displace {self.uuid} stop {tone}")
        time.sleep(0.2)  # Let the caller's tone drain before reopening the session.
        packet = self.first_buffered_packet()
        self.assertEqual(packet["connection_number"], connection)
        self.assertLess(packet["peak_amplitude"], AUDIBLE_SAMPLE_THRESHOLD)
        self.stop_stream(stream="live")

    def test_second_session_on_same_socket_starts_on_a_sample_boundary(self):
        self.start_live_stream()
        self.play(tone_seconds=0.2, partial_sample=True)
        wait_for_realtime_playback(0.2)
        self.close_session()
        self.start_session()
        self.start_recording("live-second-session")
        sent = self.play(tone_seconds=0.6)
        wait_for_realtime_playback(0.6)
        rate, samples = self.stop_recording()
        # Misaligned samples stay audible, with the same duration and period: only the shape of the tone is lost.
        tone = tone_durations(samples, rate, (sent["frequency"],))[sent["frequency"]]
        self.assertAlmostEqual(tone, 0.6, delta=0.1)
        self.stop_stream(stream="live")

    def test_stop_after_session_closed_does_not_flush_partial_packet(self):
        self.close_session_with_buffered_audio()
        before = len(mock_events())
        self.stop_stream(stream="live")
        self.assertEqual(self.received_audio(before), [], "stop flushed audio from the closed session")

    def test_live_16k_and_realtime_capture_are_independent(self):
        self.start_stream(MOCK_URL, stream="observer", direction="send", start_muted=False)
        self.start_stream(
            f"{MOCK_URL}/live",
            stream="live",
            config=LIVE_CONFIG,
            send_rate="16k",
            playback_rate="16k",
            start_muted=False,
        )
        before = len(mock_events())
        self.start_session(rate=16000)
        for path, rate in (("/", 24000), ("/live", 16000)):
            packet = wait_for_event(lambda e: e.get("event") == "audio-received" and e["path"] == path, before)
            self.assertIsNotNone(packet, path)
            self.assertEqual(packet["size"], rate // 50 * PCM16_BYTES_PER_SAMPLE)
        self.start_recording("live-16k")
        sent = self.play(tone_seconds=0.6)
        wait_for_realtime_playback(0.6)
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")
        self.stop_stream(stream="observer")

    def test_playback_has_no_speaking_events_or_debug_files(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES false")
        self.start_live_stream()
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.start_recording("live-playback")
            sent = self.play(tone_seconds=0.6)
            wait_for_realtime_playback(0.6)
            self.stop_recording()
            self.assertEqual(list(Path(api("global_getvar temp_dir")).glob(f"{self.uuid}_*.tmp.wav")), [])
            self.assertIsNone(socket.wait_for(JSON_EVENT, timeout=0.1), "audio was forwarded as a JSON event")
            seen = {event for _, event in socket.seen_events}
        self.assertFalse(seen & {SPEECH_START_EVENT, SPEECH_STOP_EVENT, PLAY_EVENT}, seen)
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")

    def test_mute_keeps_sending_silence(self):
        self.start_read_tone()
        self.start_live_stream(start_muted=False)
        self.assert_caller_is_heard(self.event_start)
        before = len(mock_events())
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} mute stream=live")
        time.sleep(0.1)  # Audio sent before the command may still arrive.
        muted = len(mock_events())
        time.sleep(0.5)
        silent = [event["all_zero"] for event in self.received_audio(muted)]
        self.assertTrue(all(silent), "muted caller audio reached the backend")
        # Mute must neither stop the audio nor add a block of silence to it.
        seconds = sum(event["size"] for event in self.received_audio(before)) / (24000 * PCM16_BYTES_PER_SAMPLE)
        self.assertAlmostEqual(seconds, 0.6, delta=0.3)
        before = len(mock_events())
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} unmute stream=live")
        self.assert_caller_is_heard(before)
        self.stop_stream(stream="live")

    def test_backlog_is_recovered_by_skipping_silence(self):
        self.start_live_stream()
        self.start_recording("live-backlog")
        # Below the 2-second limit, so only skipping silence can bring the tone inside the recording.
        sent = self.play(prefix_seconds=1.3, tone_seconds=0.6)
        wait_for_realtime_playback(0.4 + 0.6)
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")

    def test_backlog_drops_only_the_oldest_audio(self):
        self.start_live_stream()
        for single_delta in (False, True):
            with self.subTest(single_delta=single_delta):
                self.start_recording(f"live-limit-{single_delta}")
                self.play(prefix_seconds=3, prefix_amplitude=12000, tone_seconds=0, single_delta=single_delta)
                time.sleep(0.1)  # Let playback start: what it takes from the queue can no longer be dropped.
                self.play(tone_seconds=2, single_delta=single_delta)
                time.sleep(3)
                rate, samples = self.stop_recording()
                durations = tone_durations(samples, rate, (700, 1000))
                self.assertLess(durations[700], 0.5)
                self.assertAlmostEqual(durations[1000], 2.0, delta=0.1)
        self.stop_stream(stream="live")

    def test_audio_received_during_a_pause_is_not_replayed(self):
        self.start_live_stream()
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} pause stream=live")
        self.play(tone_seconds=1)
        self.start_recording("live-resume")
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} resume stream=live")
        sent = self.play(tone_seconds=0.6)
        wait_for_realtime_playback(0.6)
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")

    def test_unsupported_audio_is_rejected(self):
        config = encode_json(LIVE_CONFIG)
        for stream_api, audio in (
            ("uuid_raw_audio_stream", "mono"),
            ("uuid_openai_audio_stream", "stereo"),
            ("uuid_openai_audio_stream", "mono 16k"),
            ("uuid_openai_audio_stream", "mono 8k 8k"),
        ):
            with self.subTest(stream_api=stream_api, audio=audio):
                self.expect_module_errors("Error initializing mod_openai_audio_stream session")
                assert_error(
                    self,
                    f"{stream_api} {self.uuid} start {MOCK_URL}/live {audio} stream=live config={config}",
                    "The live protocol requires single-channel JSON audio, all at 16k or all at 24k [stream=live]",
                )
