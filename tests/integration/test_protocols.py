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
    def send(self, payload):
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} send_json {encode_json(payload)} stream=live")

    def start_session(self):
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.send({"type": "session.start", "session": {"model": "gpt-live-1.2"}})
            started = socket.wait_for(JSON_EVENT, predicate=lambda event: "session.started" in event.get("_body", ""))
            self.assertIsNotNone(started, "session.started was not forwarded")

    def start_live_stream(self, **options):
        self.start_stream(f"{MOCK_URL}/live", stream="live", config=LIVE_CONFIG, **options)
        self.start_session()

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
        sent = self.play(silence_seconds=1.3, tone_seconds=0.6)
        wait_for_realtime_playback(0.4 + 0.6)
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], 0.6)
        self.stop_stream(stream="live")

    def test_backlog_drops_only_the_oldest_audio(self):
        self.start_live_stream()
        self.start_recording("live-limit")
        self.play(silence_seconds=0, tone_seconds=5)
        time.sleep(3)
        rate, samples = self.stop_recording()
        self.assertAlmostEqual(audible_duration(samples, rate), 2.2, delta=0.4)
        self.stop_stream(stream="live")

    def test_audio_received_during_a_pause_is_not_replayed(self):
        self.start_live_stream()
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} pause stream=live")
        self.play(silence_seconds=0, tone_seconds=1)
        self.start_recording("live-resume")
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} resume stream=live")
        sent = self.play(silence_seconds=0, tone_seconds=0.6)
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
