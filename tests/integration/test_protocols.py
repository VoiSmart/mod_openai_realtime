"""The selected protocol decides which backend events carry playback audio."""

import time
from pathlib import Path

from audio import AUDIBLE_SAMPLE_THRESHOLD, PCM16_BYTES_PER_SAMPLE, audible_duration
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
        for protocol in ("beta", "Realtime"):
            with self.subTest(protocol=protocol):
                assert_ok(self, f"uuid_setvar {self.uuid} STREAM_PROTOCOL {protocol}")
                self.expect_module_errors("Error initializing mod_openai_audio_stream session")
                assert_error(
                    self,
                    f"uuid_openai_audio_stream {self.uuid} start {MOCK_URL} mono",
                    "STREAM_PROTOCOL must be realtime, realtime-beta or live [stream=default]",
                )
        self.assertEqual(self.list_streams(), [])
        self.assertEqual(mock_events()[before:], [])


class LiveProtocolTest(ModuleIntegrationBase):
    def send(self, payload):
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} send_json {encode_json(payload)} stream=live")

    def start_session(self):
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.send({"type": "session.start", "session": {"model": "gpt-live"}})
            started = socket.wait_for(JSON_EVENT, predicate=lambda event: "session.started" in event.get("_body", ""))
            self.assertIsNotNone(started, "session.started was not forwarded")

    def start_live_stream(self, path="/live", config=LIVE_CONFIG, **options):
        connected = self.start_stream(f"{MOCK_URL}{path}", stream="live", config=config, **options)
        self.start_session()
        return connected

    def play(self, silence_seconds, tone_seconds):
        payload = {
            "type": "integration.live_audio",
            "silence_seconds": silence_seconds,
            "tone_seconds": tone_seconds,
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

    def test_playback_has_no_speaking_events_or_debug_files(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES false")
        self.start_live_stream()
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.start_recording("live-playback")
            sent = self.play(silence_seconds=0, tone_seconds=0.6)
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
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} mute stream=live")
        time.sleep(0.1)  # Let the mock record the audio sent before the command.
        before = len(mock_events())
        time.sleep(0.5)
        silence = self.received_audio(before)
        self.assertTrue(all(event["all_zero"] for event in silence), "muted caller audio reached the backend")
        seconds = sum(event["size"] for event in silence) / (24000 * PCM16_BYTES_PER_SAMPLE)
        self.assertAlmostEqual(seconds, 0.5, delta=0.2)
        before = len(mock_events())
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} unmute stream=live")
        self.assert_caller_is_heard(before)
        self.stop_stream(stream="live")

    def test_backlog_is_recovered_by_skipping_silence(self):
        self.start_live_stream()
        self.start_recording("live-backlog")
        # Some silence stays queued ahead of the tone; without skipping, all 5 seconds would outlast the recording.
        sent = self.play(silence_seconds=5, tone_seconds=0.6)
        wait_for_realtime_playback(1 + 0.6)
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")

    def test_resume_does_not_replay_a_long_pause(self):
        self.start_live_stream()
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} pause stream=live")
        self.play(silence_seconds=0, tone_seconds=5)
        self.start_recording("live-resume")
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} resume stream=live")
        time.sleep(3)
        rate, samples = self.stop_recording()
        played = audible_duration(samples, rate)
        self.assertGreater(played, 0)
        self.assertLess(played, 2.5)
        self.stop_stream(stream="live")

    def test_unsupported_audio_layouts_are_rejected(self):
        config = encode_json(LIVE_CONFIG)
        for stream_api, mix_type in (("uuid_raw_audio_stream", "mono"), ("uuid_openai_audio_stream", "stereo")):
            with self.subTest(stream_api=stream_api, mix_type=mix_type):
                self.expect_module_errors("Error initializing mod_openai_audio_stream session")
                assert_error(
                    self,
                    f"{stream_api} {self.uuid} start {MOCK_URL}/live {mix_type} stream=live config={config}",
                    "The live protocol requires JSON audio and a single channel [stream=live]",
                )
