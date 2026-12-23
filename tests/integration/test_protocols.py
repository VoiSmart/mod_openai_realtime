"""The selected protocol decides which backend events carry playback audio."""

from esl import SPEECH_STOP_EVENT, FreeSwitchEventSocket
from test_module import MOCK_URL, NAMED_STREAM_CONFIG, ModuleIntegrationBase, assert_error, assert_ok, mock_events

BETA_URL = f"{MOCK_URL}/realtime-beta"
BETA_CONFIG = {**NAMED_STREAM_CONFIG, "protocol": "realtime-beta"}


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
                    "STREAM_PROTOCOL must be realtime or realtime-beta [stream=default]",
                )
        self.assertEqual(self.list_streams(), [])
        self.assertEqual(mock_events()[before:], [])
