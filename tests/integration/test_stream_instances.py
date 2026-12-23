"""Named streams share a channel, but must not share audio, controls or teardown."""

import base64
import json
import time
import wave
from pathlib import Path

from audio import AUDIBLE_SAMPLE_THRESHOLD, PCM16_BYTES_PER_SAMPLE, audible_duration, tone_durations
from esl import (
    CONNECT_EVENT,
    CONNECTION_ERROR_EVENT,
    DISCONNECT_EVENT,
    JSON_EVENT,
    PLAY_EVENT,
    SPEECH_START_EVENT,
    SPEECH_STOP_EVENT,
    FreeSwitchEventSocket,
)
from mock_openai_server import (
    TLS_CA_CERT,
    TLS_CLIENT_AUTH_PORT,
    TLS_CLIENT_CERT,
    TLS_CLIENT_KEY,
    TLS_CLIENT_NAME,
    TLS_TRUSTED_PORT,
    TLS_WRONG_NAME_PORT,
    pcm16_tone,
)
from test_module import (
    MOCK_TLS_DIR,
    MOCK_URL,
    NAMED_STREAM_CONFIG,
    PLAYBACK_DURATION_TOLERANCE_SECONDS,
    ModuleIntegrationBase,
    api,
    assert_error,
    assert_ok,
    encode_json,
    mock_events,
    wait_for_event,
    wait_for_realtime_playback,
    wait_until,
)


class StreamInstancesTest(ModuleIntegrationBase):
    def command(self, name, action, expected_error=None):
        command = f"uuid_openai_audio_stream {self.uuid} {action} stream={name}"
        if expected_error is not None:
            return assert_error(self, command, f"{expected_error} [stream={name}]")
        return assert_ok(self, command)

    def assert_capture(self, path, start_index):
        event = wait_for_event(
            lambda item: item.get("event") == "audio-received"
            and item.get("path") == path
            and item["peak_amplitude"] > AUDIBLE_SAMPLE_THRESHOLD,
            start_index,
        )
        self.assertIsNotNone(event, f"no audible caller audio reached {path}")
        return event

    def assert_no_capture(self, path, start_index):
        captured = [
            event
            for event in mock_events()[start_index:]
            if event.get("path") == path and event.get("event") in {"audio-received", "binary"}
        ]
        self.assertEqual(captured, [], f"disabled capture reached {path}")

    def wait_for_stream_event(self, socket, event_type, name):
        event = socket.wait_for(event_type, predicate=lambda item: item.get("Stream-Name") == name)
        self.assertIsNotNone(event, f"no {event_type} event for stream {name}: {socket.seen_events}")
        return event

    def test_three_backends_receive_audio_and_controls_are_isolated(self):
        self.start_read_tone()
        self.start_stream(f"{MOCK_URL}/bot", start_muted=False)  # Legacy default still supports playback.
        self.start_stream(
            f"{MOCK_URL}/transcription",
            stream="transcription",
            direction="send",
            start_muted=False,
        )
        self.start_stream(
            f"{MOCK_URL}/analysis",
            stream="analysis",
            direction="send",
            start_muted=False,
            send_rate="16k",
        )
        for path in ("/bot", "/transcription", "/analysis"):
            self.assert_capture(path, self.event_start)

        for action, inverse in (("pause", "resume"), ("mute all", "unmute all")):
            with self.subTest(action=action):
                self.command("transcription", action)
                time.sleep(0.1)  # Allow audio already accepted by the socket to reach the mock.
                before = len(mock_events())
                time.sleep(0.25)
                self.assert_no_capture("/transcription", before)
                self.assert_capture("/bot", before)
                self.assert_capture("/analysis", before)
                self.command("transcription", inverse)
                self.assert_capture("/transcription", len(mock_events()))

        self.stop_stream(
            stream="transcription",
            final_payload={"type": "integration.final", "stream": "transcription"},
        )
        before = len(mock_events())
        self.assert_capture("/bot", before)
        self.assert_capture("/analysis", before)
        self.assert_no_capture("/transcription", before)
        self.stop_stream()  # No selector targets only default.
        self.assert_capture("/analysis", len(mock_events()))
        self.stop_stream(stream="analysis")

    def test_mixed_capture_includes_other_stream_playback_after_restart(self):
        self.assert_capture_includes_other_stream_playback("mixed")

    def test_stereo_capture_includes_other_stream_playback_after_restart(self):
        self.assert_capture_includes_other_stream_playback("stereo")

    def assert_capture_includes_other_stream_playback(self, mix_type):
        sample_rate = 24000
        channels = 2 if mix_type == "stereo" else 1
        observer_path = "/stereo-capture" if channels == 2 else "/mixed-capture"
        for speaker_first in (True, False):
            with self.subTest(speaker_first=speaker_first):
                if speaker_first:
                    self.start_stream(f"{MOCK_URL}/speaker", stream="speaker", start_muted=False)
                self.start_stream(
                    f"{MOCK_URL}{observer_path}",
                    stream="observer",
                    direction="send",
                    mix_type=mix_type,
                    start_muted=False,
                )
                for restarted in (False, True):
                    with self.subTest(restarted=restarted):
                        # Keep an existing recorder and observer alive when playback is attached.
                        self.start_recording(f"{mix_type}-playback-order")
                        if not speaker_first or restarted:
                            self.start_stream(f"{MOCK_URL}/speaker", stream="speaker", start_muted=False)
                        before = len(mock_events())
                        sent = self.trigger_response("audio-response-sent", stream="speaker")
                        wait_for_realtime_playback(sent["duration_seconds"])
                        self.stop_recording()
                        captured = [event for event in mock_events()[before:] if event.get("event") == "audio-received"]
                        self.stop_stream(stream="speaker")

                        observer_audio = [event for event in captured if event["path"] == observer_path]
                        audible_bytes = sum(
                            event["size"]
                            for event in observer_audio
                            if event["peak_amplitude"] >= AUDIBLE_SAMPLE_THRESHOLD
                        )
                        self.assertGreater(
                            audible_bytes / (sample_rate * channels * PCM16_BYTES_PER_SAMPLE),
                            sent["duration_seconds"] - PLAYBACK_DURATION_TOLERANCE_SECONDS,
                            "observer lost backend playback",
                        )
                        self.assert_recording_contains_tone(sent["frequency"], sent["duration_seconds"])
                        if channels == 2:
                            self.assertTrue(
                                all(
                                    event["channel_peak_amplitudes"][0] < AUDIBLE_SAMPLE_THRESHOLD
                                    for event in observer_audio
                                ),
                                "backend playback leaked into the caller channel",
                            )
                        speaker_audio = [event for event in captured if event["path"] == "/speaker"]
                        self.assertTrue(speaker_audio, "speaker did not capture caller audio")
                        self.assertTrue(
                            all(event["peak_amplitude"] < AUDIBLE_SAMPLE_THRESHOLD for event in speaker_audio),
                            "speaker captured its own playback",
                        )
                self.stop_stream(stream="observer")

    def test_recv_rejects_capture_mix_types(self):
        for stream_api in ("uuid_openai_audio_stream", "uuid_raw_audio_stream"):
            for mix_type in ("mono", "mixed", "stereo"):
                with self.subTest(stream_api=stream_api, mix_type=mix_type):
                    assert_error(
                        self,
                        f"{stream_api} {self.uuid} start {MOCK_URL} {mix_type} recv stream=speaker",
                        "recv does not accept a mix type; use recv [playback_rate] [stream=speaker]",
                    )

    def test_recv_plays_audio_and_never_captures_even_after_unmute(self):
        self.start_stream(f"{MOCK_URL}/receiver", stream="speaker", direction="recv")
        self.start_recording("recv-only")
        sent = self.trigger_response("audio-response-sent", stream="speaker")
        wait_for_realtime_playback(sent["duration_seconds"])
        self.stop_recording()
        self.assert_recording_contains_tone(sent["frequency"], sent["duration_seconds"])
        self.start_read_tone()
        for action in ("mute all", "unmute all", "pause", "resume"):
            self.command("speaker", action)
        self.expect_module_errors("stream speaker has no send audio capability")
        self.command("speaker", "unmute user", expected_error="Send audio is disabled for this stream")
        time.sleep(0.3)
        self.stop_stream(stream="speaker", final_payload={"type": "integration.final"})
        self.assert_no_capture("/receiver", self.event_start)

    def test_mute_aliases_target_the_same_direction_in_both_apis(self):
        self.start_read_tone()
        self.start_stream(f"{MOCK_URL}/observer", stream="observer", direction="send", start_muted=False)
        self.start_stream(stream="speaker", direction="recv")
        for stream_api in ("uuid_openai_audio_stream", "uuid_raw_audio_stream"):
            for target, inverse in (("send", "user"), ("user", "send")):
                assert_ok(self, f"{stream_api} {self.uuid} mute {target} stream=observer")
                time.sleep(0.1)  # Drain capture and the one-time mute silence already sent to the socket.
                before = len(mock_events())
                time.sleep(0.2)
                self.assert_no_capture("/observer", before)
                assert_ok(self, f"{stream_api} {self.uuid} unmute {inverse} stream=observer")
                self.assert_capture("/observer", len(mock_events()))
            for target, inverse in (("recv", "openai"), ("openai", "recv")):
                assert_ok(self, f"{stream_api} {self.uuid} mute {target} stream=speaker")
                assert_ok(self, f"{stream_api} {self.uuid} unmute {inverse} stream=speaker")
            self.expect_module_errors(
                "stream observer has no receive audio capability", "stream speaker has no send audio capability"
            )
            assert_error(
                self,
                f"{stream_api} {self.uuid} mute recv stream=observer",
                "Receive audio is disabled for this stream [stream=observer]",
            )
            assert_error(
                self,
                f"{stream_api} {self.uuid} unmute send stream=speaker",
                "Send audio is disabled for this stream [stream=speaker]",
            )
        self.stop_stream(stream="observer")
        self.stop_stream(stream="speaker")

    def test_raw_recv_uses_playback_rate_without_capture_parameters(self):
        stream_api = "uuid_raw_audio_stream"
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.start_stream(
                f"{MOCK_URL}/raw-audio",
                stream="speaker",
                direction="recv",
                playback_rate="8k",
                stream_api=stream_api,
            )
            self.start_recording("raw-recv")
            sent = self.trigger_response("raw-audio-response-sent", stream="speaker", stream_api=stream_api)
            self.wait_for_stream_event(socket, SPEECH_STOP_EVENT, "speaker")
            rate, samples = self.stop_recording()
        durations = tone_durations(samples, rate, (sent["split_frequency"], sent["regular_frequency"]))
        self.assertGreater(durations[sent["split_frequency"]], sent["split_duration"] / 2)
        self.assertGreater(durations[sent["regular_frequency"]], sent["regular_duration"] * 0.8)
        self.stop_stream(stream="speaker", stream_api=stream_api)
        self.assert_no_capture("/raw-audio", self.event_start)

    def test_send_discards_backend_audio_in_json_mode(self):
        self.assert_send_discards_backend_audio("uuid_openai_audio_stream", "/send-only", "audio-response-sent")

    def test_send_discards_backend_audio_in_raw_mode(self):
        self.assert_send_discards_backend_audio("uuid_raw_audio_stream", "/raw-audio", "raw-audio-response-sent")

    def assert_send_discards_backend_audio(self, stream_api, path, response_event):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES false")
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.start_stream(
                f"{MOCK_URL}{path}",
                stream="observer",
                direction="send",
                stream_api=stream_api,
            )
            self.start_recording("send-only")
            self.expect_module_errors("stream observer has no receive audio capability")
            self.command("observer", "unmute openai", expected_error="Receive audio is disabled for this stream")
            sent = self.trigger_response(response_event, stream="observer", stream_api=stream_api)
            duration = (
                sent["duration_seconds"] if path == "/send-only" else sent["split_duration"] + sent["regular_duration"]
            )
            wait_for_realtime_playback(duration)
            rate, samples = self.stop_recording()
            self.assertEqual(
                audible_duration(samples, rate),
                0,
                "send-only stream played backend audio",
            )
            self.assertEqual(list(Path(api("global_getvar temp_dir")).glob(f"{self.uuid}_*.tmp.wav")), [])
            audio_event = socket.wait_for(
                JSON_EVENT,
                timeout=0.1,
                predicate=lambda event: "delta" in json.loads(event.get("_body", "{}")),
            )
            self.assertIsNone(audio_event, "send stream forwarded an audio payload to ESL")
            self.assertNotIn((self.uuid, PLAY_EVENT), socket.seen_events)
            self.assertNotIn('"delta":', "\n".join(self.module_log_lines()))
            # JSON control is still available over either transport.
            payload = {
                "type": "session.update",
                "session": {"instructions": stream_api},
            }
            self.command("observer", f"send_json {encode_json(payload)}")
            echoed = self.wait_for_stream_event(socket, JSON_EVENT, "observer")
            self.assertEqual(json.loads(echoed["_body"])["session"], payload["session"])
            self.stop_stream(stream="observer", stream_api=stream_api)

    def test_playback_reservation_survives_pause_and_mute_and_is_released_on_stop(self):
        self.start_stream(stream="observer", direction="send")
        for owner in ("default", "bot"):
            with self.subTest(owner=owner):
                self.start_stream(stream=owner)  # Omitted direction reserves playback for either name.
                self.expect_module_errors("bug already attached")
                assert_error(
                    self,
                    f"uuid_raw_audio_stream {self.uuid} start {MOCK_URL} mono send stream={owner}",
                    f"Stream already exists [stream={owner}]",
                )
                for action in ("pause", "mute openai"):
                    self.command(owner, action)
                    for stream_api, arguments in (
                        ("uuid_raw_audio_stream", "recv"),
                        ("uuid_openai_audio_stream", "mono both"),
                    ):
                        self.expect_module_errors("channel already has a stream with playback enabled")
                        assert_error(
                            self,
                            f"{stream_api} {self.uuid} start {MOCK_URL} {arguments} stream=second",
                            f"Playback is already enabled by stream '{owner}' [stream=second]",
                        )
                self.stop_stream(stream=owner)
                self.start_stream(stream="second", direction="recv")
                self.command("observer", "resume")
                self.stop_stream(stream="second")
        self.start_stream(direction="both")
        self.stop_stream()
        self.stop_stream(stream="observer")

    def test_selectors_validate_names_and_default_is_an_alias(self):
        self.start_stream()
        self.expect_module_errors("bug already attached!")
        self.command("default", f"start {MOCK_URL} mono send", expected_error="Stream already exists")
        for selector in (
            "stream=",
            "stream=Uppercase",
            "stream=../bad",
            "stream=" + "x" * 65,
        ):
            assert_error(self, f"uuid_openai_audio_stream {self.uuid} pause {selector}", "Invalid stream name")
        for selector in ("stream=x stream=y", "stream=x stream=x"):
            assert_error(
                self, f"uuid_openai_audio_stream {self.uuid} pause {selector}", "Specify only one stream selector"
            )
        for direction in ("send recv", "both send", "recv recv"):
            self.command(
                "invalid",
                f"start {MOCK_URL} mono {direction}",
                expected_error="Specify only one audio direction: send, recv or both",
            )
        for action, fragment in (
            ("pause", "stream_session_pauseresume failed: no media bug found for stream missing"),
            ("stop", "stream_session_cleanup failed: no media bug found"),
            ("send_json e30=", "[missing]: no bug, failed sending json"),
        ):
            self.expect_module_errors(fragment)
            self.command("missing", action, expected_error="Stream not found")
        long_name = "a" * 62 + "_-"
        self.start_stream(stream=long_name, direction="send")
        self.stop_stream(stream=long_name)
        self.command("default", "resume")
        self.stop_stream(stream="default")

    def test_named_events_and_debug_files_follow_their_instance(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES false")
        self.start_stream(stream="observer", direction="send")
        for name in ("speaker", "next-speaker", "speaker"):
            with self.subTest(stream=name), FreeSwitchEventSocket(self.uuid) as socket:
                self.start_stream(f"{MOCK_URL}/debug-audio", stream=name, direction="recv")
                self.wait_for_stream_event(socket, CONNECT_EVENT, name)
                self.wait_for_stream_event(socket, JSON_EVENT, name)
                self.trigger_response("debug-audio-response-sent", stream=name)
                played = self.wait_for_stream_event(socket, PLAY_EVENT, name)
                path = Path(json.loads(played["_body"])["file"])
                self.assertTrue(path.name.startswith(f"{self.uuid}_{name}_"), path)
                self.assertTrue(path.exists())
                self.wait_for_stream_event(socket, SPEECH_START_EVENT, name)
                self.wait_for_stream_event(socket, SPEECH_STOP_EVENT, name)
                self.stop_stream(stream=name)
                self.wait_for_stream_event(socket, DISCONNECT_EVENT, name)
                self.assertFalse(path.exists(), "stopped instance left its audio file behind")
                self.command("observer", "resume")
        self.stop_stream(stream="observer")

    def assert_debug_play_events(self, stream_api, endpoint, sample_rate, expected_pcm, event_fields):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES false")
        temp_dir = Path(api("global_getvar temp_dir"))
        name = "speaker_1"
        paths = [temp_dir / f"{self.uuid}_{name}_{index}.tmp.wav" for index in range(2)]

        # Both endpoints split a PCM16 sample across frames. Each complete WAV gets one event,
        # and reusing the stream name must restart file numbering after cleanup.
        for _ in range(2):
            with FreeSwitchEventSocket(self.uuid) as socket:
                self.start_stream(
                    f"{MOCK_URL}/{endpoint}",
                    stream_api=stream_api,
                    playback_rate=f"{sample_rate // 1000}k",
                    direction="recv",
                    stream=name,
                )
                for path in paths:
                    self.trigger_response(f"{endpoint}-response-sent", stream_api=stream_api, stream=name)
                    played = self.wait_for_stream_event(socket, PLAY_EVENT, name)
                    self.assertEqual(json.loads(played["_body"]), {"file": str(path), **event_fields})
                    self.assertEqual(path.stat().st_mode & 0o777, 0o600)
                    with wave.open(str(path), "rb") as wav:
                        self.assertEqual(wav.getnchannels(), 1)
                        self.assertEqual(wav.getsampwidth(), PCM16_BYTES_PER_SAMPLE)
                        self.assertEqual(wav.getframerate(), sample_rate)
                        self.assertEqual(wav.readframes(wav.getnframes()), expected_pcm)

                self.stop_stream(stream_api=stream_api, stream=name)
                self.wait_for_stream_event(socket, DISCONNECT_EVENT, name)
                self.assertEqual(socket.seen_events.count((self.uuid, PLAY_EVENT)), len(paths))
                self.assertEqual(list(temp_dir.glob(f"{self.uuid}_{name}_*.tmp.wav")), [])

    def test_raw_play_event_and_complete_pcm(self):
        self.assert_debug_play_events(
            stream_api="uuid_raw_audio_stream",
            endpoint="raw-audio-debug",
            sample_rate=8000,
            expected_pcm=pcm16_tone(8000, 600, 0.04),
            event_fields={},
        )

    def test_json_play_event_and_complete_pcm(self):
        self.assert_debug_play_events(
            stream_api="uuid_openai_audio_stream",
            endpoint="debug-audio",
            sample_rate=24000,
            expected_pcm=pcm16_tone(24000, 1000, 0.1),
            event_fields={"type": "response.output_audio.delta", "response_id": "integration-debug-audio-response"},
        )

    def test_start_config_isolates_stream_connections(self):
        # Channel settings that a per-key merge would leak into configured streams.
        assert_ok(self, f'uuid_setvar {self.uuid} STREAM_EXTRA_HEADERS {{"X-Integration-Test":"channel"}}')
        first_config = {"api_key": "first-key"}
        second_config = {"headers": {"authorization": "Bearer second-token", "X-Integration-Test": "second"}}
        connections = {
            "default": self.start_stream(f"{MOCK_URL}/default-settings"),
            "first": self.start_stream(
                f"{MOCK_URL}/close-on-command", stream="first", direction="send", config=first_config
            ),
            "second": self.start_stream(f"{MOCK_URL}/second", stream="second", direction="send", config=second_config),
            "explicit": self.start_stream(f"{MOCK_URL}/explicit", stream="explicit", direction="send", config={}),
            "unconfigured": self.start_stream(
                f"{MOCK_URL}/unconfigured", stream="unconfigured", direction="send", config=None
            ),
        }
        self.assertEqual(
            {name: (item["authorization_headers"], item["integration_headers"]) for name, item in connections.items()},
            {
                "default": (["Bearer integration-test-key"], ["channel"]),
                "first": (["Bearer first-key"], []),
                "second": (["Bearer second-token"], ["second"]),
                "explicit": ([], []),
                "unconfigured": ([], []),
            },
        )
        warnings = [line for line in self.module_log_lines() if "has no config=" in line]
        self.assertEqual(len(warnings), 1, warnings)
        for fragment in (
            "Stream unconfigured has no config=",
            "STREAM_OPENAI_API_KEY",
            "STREAM_EXTRA_HEADERS",
            "STREAM_NO_RECONNECT",
        ):
            self.assertIn(fragment, warnings[0])
        # Privacy variables still apply to named streams, so the warning must not call them ignored.
        self.assertNotIn("STREAM_DISABLE_AUDIOFILES", warnings[0])
        self.assertNotIn("integration-test-key", warnings[0])

        before = len(mock_events())
        for name in ("first", "second"):
            payload = {"type": "session.update", "session": {"instructions": name}}
            with FreeSwitchEventSocket(self.uuid) as socket:
                self.command(name, f"send_json {encode_json(payload)}")
                echoed = self.wait_for_stream_event(socket, JSON_EVENT, name)
                self.assertEqual(json.loads(echoed["_body"])["session"], payload["session"])
        messages = [event for event in mock_events()[before:] if event.get("event") == "message"]
        self.assertEqual(
            [(event["path"], event["payload"]["session"]["instructions"]) for event in messages],
            [("/close-on-command", "first"), ("/second", "second")],
        )

        # first omits no_reconnect: the channel's STREAM_NO_RECONNECT=true must not stop it reconnecting.
        before = len(mock_events())
        self.command("first", f"send_json {encode_json({'type': 'integration.close'})}")
        reconnected = wait_for_event(
            lambda event: event.get("event") == "connected" and event.get("path") == "/close-on-command",
            before,
        )
        self.assertIsNotNone(reconnected, "a channel variable overrode the stream's start config")
        self.assertEqual(
            (reconnected["authorization_headers"], reconnected["integration_headers"]), (["Bearer first-key"], [])
        )

        # A config replaces the channel variables for the default stream too.
        self.stop_stream()
        restarted = self.start_stream(f"{MOCK_URL}/default-config", config={"no_reconnect": True})
        self.assertEqual((restarted["authorization_headers"], restarted["integration_headers"]), ([], []))

        logs = "\n".join(self.module_log_lines())
        for secret in ("first-key", "second-token", encode_json(first_config), encode_json(second_config)):
            self.assertNotIn(secret, logs)
        self.stop_stream()
        for name in ("first", "second", "explicit", "unconfigured"):
            self.stop_stream(stream=name)

    def test_start_config_sets_capture_buffer_without_channel_fallback(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_BUFFER_SIZE 1000")
        before = len(mock_events())
        self.start_stream(
            f"{MOCK_URL}/buffered",
            stream="buffered",
            direction="send",
            start_muted=False,
            config={**NAMED_STREAM_CONFIG, "buffer_ms": 100},
        )
        audio = wait_for_event(
            lambda event: event.get("event") == "audio-received" and event.get("path") == "/buffered", before
        )
        self.assertIsNotNone(audio, "configured stream sent no caller audio")
        self.assertEqual(audio["size"], 24000 * 100 // 1000 * PCM16_BYTES_PER_SAMPLE)
        self.stop_stream(stream="buffered")

    def test_start_config_ignores_deprecated_raw_audio_variable(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_RAW_AUDIO true")
        before = len(mock_events())
        self.start_stream(f"{MOCK_URL}/json-framing", start_muted=False, config={"no_reconnect": True})
        self.assertIsNotNone(
            wait_for_event(
                lambda event: event.get("event") == "audio-received" and event.get("path") == "/json-framing", before
            ),
            "a config= stream did not use JSON audio framing",
        )
        self.assertFalse(
            [event for event in mock_events()[before:] if event.get("event") == "binary"],
            "the deprecated channel variable selected raw audio framing",
        )
        self.assertTrue(
            any(
                "STREAM_RAW_AUDIO is ignored for a stream started with config=" in line
                for line in self.module_log_lines()
            )
        )
        self.stop_stream()

    def test_start_config_tls_settings_replace_channel_variables(self):
        ca_file, cert_file, key_file = (
            str(MOCK_TLS_DIR / name) for name in (TLS_CA_CERT, TLS_CLIENT_CERT, TLS_CLIENT_KEY)
        )
        # Together these pass every listener below, so a named stream that inherited them would never fail.
        for variable, value in (
            ("STREAM_TLS_CA_FILE", ca_file),
            ("STREAM_TLS_CERT_FILE", cert_file),
            ("STREAM_TLS_KEY_FILE", key_file),
            ("STREAM_TLS_DISABLE_HOSTNAME_VALIDATION", "true"),
        ):
            assert_ok(self, f"uuid_setvar {self.uuid} {variable} {value}")
        trusted, wrong_name, client_auth = (
            f"wss://localhost:{port}" for port in (TLS_TRUSTED_PORT, TLS_WRONG_NAME_PORT, TLS_CLIENT_AUTH_PORT)
        )
        # Without config=, the default stream needs all four variables to pass the client-auth listener.
        connected = {"default": self.start_stream(f"{client_auth}/tls-default")}

        trusted_ca = {"ca_file": ca_file}
        skip_hostname = {**trusted_ca, "disable_hostname_validation": True}
        for name, url, tls in (
            ("trusted", trusted, trusted_ca),
            ("skip-hostname", wrong_name, skip_hostname),
            ("client-certificate", client_auth, {**skip_hostname, "cert_file": cert_file, "key_file": key_file}),
        ):
            connected[name] = self.start_stream(
                f"{url}/tls-{name}", stream=name, direction="send", config={**NAMED_STREAM_CONFIG, "tls": tls}
            )
        self.assertEqual(
            {name: event.get("client_certificate") for name, event in connected.items()},
            {"default": TLS_CLIENT_NAME, "trusted": None, "skip-hostname": None, "client-certificate": TLS_CLIENT_NAME},
        )

        # Each rejected config lacks exactly one setting that its accepted counterpart above has.
        before = len(mock_events())
        rejected = (
            ("untrusted", trusted, None),
            ("hostname-checked", wrong_name, trusted_ca),
            ("no-client-certificate", client_auth, skip_hostname),
        )
        with FreeSwitchEventSocket(self.uuid) as socket:
            for name, url, tls in rejected:
                self.expect_module_errors("WebSocket connection error")
                config = NAMED_STREAM_CONFIG if tls is None else {**NAMED_STREAM_CONFIG, "tls": tls}
                self.command(name, f"start {url}/tls-{name} mono 24k mute_user send config={encode_json(config)}")
                self.wait_for_stream_event(socket, CONNECTION_ERROR_EVENT, name)
        rejected_paths = {f"/tls-{name}" for name, _, _ in rejected}
        self.assertEqual(
            [
                event["path"]
                for event in mock_events()[before:]
                if event.get("event") == "connected" and event["path"] in rejected_paths
            ],
            [],
            "a TLS handshake succeeded without the setting it needs",
        )
        self.assertTrue(
            wait_until(lambda: sorted(item["name"] for item in self.list_streams()) == sorted(connected)),
            "a rejected TLS stream was not cleaned up",
        )
        self.stop_stream()
        for name in ("trusted", "skip-hostname", "client-certificate"):
            self.stop_stream(stream=name)

    def test_start_config_heart_beat_replaces_channel_variable(self):
        assert_ok(self, f"uuid_setvar {self.uuid} STREAM_HEART_BEAT 1")
        before = len(mock_events())

        def events(kind, path):
            return [event for event in mock_events()[before:] if event.get("event") == kind and event["path"] == path]

        # IXWebSocket pings as soon as it connects, then every interval: had this stream inherited the
        # channel interval, its pings would precede those observed below.
        self.start_stream(f"{MOCK_URL}/heartbeat-none", stream="quiet", direction="send")
        self.start_stream(f"{MOCK_URL}/heartbeat-channel")
        self.start_stream(
            f"{MOCK_URL}/heartbeat-config",
            stream="pinging",
            direction="send",
            config={**NAMED_STREAM_CONFIG, "heart_beat": 1},
        )
        for path in ("/heartbeat-channel", "/heartbeat-config"):
            self.assertTrue(
                wait_until(lambda path=path: len(events("ping", path)) >= 2),
                f"{path} did not send two pings; disconnects: {events('disconnected', path)}",
            )
        self.assertEqual(events("ping", "/heartbeat-none"), [], "a named stream inherited STREAM_HEART_BEAT")
        disconnects = [event for event in mock_events()[before:] if event.get("event") == "disconnected"]
        self.assertEqual(disconnects, [], "a heartbeat closed its connection")
        self.stop_stream()
        self.stop_stream(stream="pinging")
        self.stop_stream(stream="quiet")

    def test_start_config_disable_audiofiles_combines_with_channel(self):
        temp_dir = Path(api("global_getvar temp_dir"))

        def debug_files():
            return list(temp_dir.glob(f"{self.uuid}_*.tmp.wav"))

        for channel_disables, config_disables, files_expected in (
            ("false", True, False),
            ("false", None, True),
            ("true", False, False),
        ):
            with (
                self.subTest(channel=channel_disables, config=config_disables),
                FreeSwitchEventSocket(self.uuid) as socket,
            ):
                assert_ok(self, f"uuid_setvar {self.uuid} STREAM_DISABLE_AUDIOFILES {channel_disables}")
                config = dict(NAMED_STREAM_CONFIG)
                if config_disables is not None:
                    config["disable_audiofiles"] = config_disables
                self.start_stream(f"{MOCK_URL}/debug-audio", stream="speaker", direction="recv", config=config)
                self.trigger_response("debug-audio-response-sent", stream="speaker")
                # Playback starts only after the delta handler has written any debug file.
                self.wait_for_stream_event(socket, SPEECH_START_EVENT, "speaker")
                files = debug_files()
                # Stop before asserting, so a failed case cannot leave the stream attached for the next one.
                self.stop_stream(stream="speaker")
                self.assertTrue(wait_until(lambda: not debug_files()), "debug WAV survived stream teardown")
                self.assertEqual(bool(files), files_expected, files)

    def test_start_config_errors_name_keys_without_values(self):
        marker = "config-secret-marker"

        def raw(text):
            return base64.b64encode(text.encode()).decode()

        heart_beat_error = "heart_beat must be an integer from 1 to 3600"
        buffer_error = "buffer_ms must be a multiple of 20 from 20 to 1000"
        header_error = "headers must map non-empty names to string values"
        escape_error = "\\u0000 and malformed \\u escapes are not allowed"
        encoded_cases = (
            ("not-base64!", "not valid Base64-encoded JSON", "start config failed: base64 decode error"),
            (raw(f'{{"api_key":"{marker}"'), "not valid Base64-encoded JSON", "invalid JSON (details suppressed)"),
        )
        json_cases = (
            ('{"suppress_log":true,"suppress_log":false}', "suppress_log is duplicated"),
            ('{"tls":{"ca_file":"SYSTEM","ca_file":"NONE"}}', "ca_file is duplicated"),
            (f'{{"api_key\\u0000junk":"{marker}"}}', escape_error),
            ('{"tls":{"ca_file":"NONE\\u0000.pem"}}', escape_error),
            ('{"tls":{"ca_file":"NONE\\uZZZZ.pem"}}', escape_error),
            (f'{{"api_key":"{marker}\\u00g1"}}', escape_error),
        )
        config_cases = (
            ([marker], "expected a JSON object"),
            ({marker: True}, "unknown key; expected protocol, api_key, headers, tls"),
            ({"protocol": marker}, "protocol must be realtime, realtime-beta or live"),
            ({"api_key": ""}, "api_key must be a non-empty string"),
            ({"api_key": f"{marker}\r\nX-Injected: yes"}, "api_key must not contain CR or LF"),
            (
                {"api_key": marker, "headers": {"authorization": f"Bearer {marker}"}},
                "use either api_key or an Authorization header",
            ),
            ({"headers": {"X-Test": marker, "x-test": marker}}, "duplicate header name"),
            ({"headers": {"": marker}}, header_error),
            ({"headers": {"X-Test": 1}}, header_error),
            (
                {"headers": {"X-Test": f"{marker}\nX-Injected: yes"}},
                "header names and values must not contain CR or LF",
            ),
            ({"tls": {"ca_file": ""}}, "ca_file must be a non-empty string"),
            ({"tls": {marker: True}}, "unknown tls key"),
            ({"tls": {"disable_hostname_validation": "true"}}, "disable_hostname_validation must be a boolean"),
            ({"tls": {"cert_file": "/tmp/cert.pem"}}, "tls cert_file and key_file must be given together"),
            ({"heart_beat": 0}, heart_beat_error),
            ({"heart_beat": 1.5}, heart_beat_error),
            ({"heart_beat": 3601}, heart_beat_error),
            ({"buffer_ms": 0}, buffer_error),
            ({"buffer_ms": 30}, buffer_error),
            ({"buffer_ms": 1020}, buffer_error),
            ({"no_reconnect": "true"}, "no_reconnect must be a boolean"),
            ({"suppress_log": "true"}, "suppress_log must be a boolean"),
            ({"disable_audiofiles": 1}, "disable_audiofiles must be a boolean"),
        )
        cases = encoded_cases
        cases += tuple((raw(text), message, message) for text, message in json_cases)
        cases += tuple((encode_json(config), message, message) for config, message in config_cases)
        for config, message, log_fragment in cases:
            with self.subTest(message=message, config=config):
                self.expect_module_errors(log_fragment)
                response = assert_error(
                    self,
                    f"uuid_openai_audio_stream {self.uuid} start {MOCK_URL} mono send stream=bad config={config}",
                    f"Invalid start config: {message}",
                )
                self.assertTrue(response.endswith(" [stream=bad]"), response)
                self.assertNotIn(marker, response)
        valid = encode_json(NAMED_STREAM_CONFIG)
        assert_error(
            self,
            f"uuid_openai_audio_stream {self.uuid} start {MOCK_URL} mono send stream=bad config={valid} config={valid}",
            "Specify only one start config",
        )
        self.command("bad", f"pause config={valid}", expected_error="Only start accepts config=")
        self.assertNotIn(marker, "\n".join(self.module_log_lines()))
        self.assertEqual(self.list_streams(), [])
        self.start_stream(stream="bad", direction="send")
        self.stop_stream(stream="bad")

    def test_mistyped_start_config_never_reaches_the_log(self):
        config = encode_json({"api_key": "mistyped-config-marker"})
        start = f"uuid_openai_audio_stream {self.uuid} start"
        for command, log_fragment in (
            (f"{start} {MOCK_URL} mono confg={config}", None),
            (f"{start} {MOCK_URL} mono Config={config}", None),
            (f"uuid_openai_audio_stream {self.uuid} config={config} start {MOCK_URL} mono", "unsupported"),
            (f"uuid_raw_audio_stream config={config} {self.uuid} start {MOCK_URL} mono", "Error locating session"),
            (f"{start} {MOCK_URL} mono {config}", "invalid send sample rate"),
            (f"{start} {MOCK_URL} recv {config}", "invalid playback sample rate"),
            (f'{start} {MOCK_URL} mono "config={config}"', "invalid send sample rate"),
            (f"{start} {MOCK_URL} 'mono config={config}'", "invalid mix type"),
            (f"{start} {MOCK_URL} mono\tconfig={config}", "invalid mix type"),
            (f"{start} '{MOCK_URL} config={config}' mono", "invalid websocket uri"),
            (f"{start} {MOCK_URL} mono send 24k config = {config}", "unexpected argument"),
            (f"{start} {MOCK_URL} mono send config=e30= {config}", "invalid send sample rate"),
            (f"uuid_openai_audio_stream {self.uuid} 'start {MOCK_URL} config={config}' x", "unsupported"),
            (f"uuid_openai_audio_stream '{self.uuid} start config={config}' x", "Error locating session"),
            (f"uuid_openai_audio_stream {self.uuid} mute 'send config={config}'", "invalid mute target"),
        ):
            with self.subTest(command=command.replace(config, "<config>")):
                if log_fragment:
                    self.expect_module_errors(log_fragment)
                assert_error(self, command, None if log_fragment else "Unknown option; expected stream= or config=")
        self.assertNotIn(config, "\n".join(self.module_log_lines()))

    def test_mistyped_stop_selector_does_not_stop_the_default_stream(self):
        self.start_stream()
        self.start_stream(stream="observer", direction="send")
        for argument, message in (
            ("Stream=observer", "Unknown option; expected stream= or config="),
            ("stream-name=observer", "Unknown option; expected stream= or config="),
            ("stream2=observer", "Unknown option; expected stream= or config="),
            ("steam=observer", "Unknown option; expected stream= or config="),
            ("observer", "Stop selects a stream with stream=<name> [stream=default]"),
        ):
            with self.subTest(argument=argument):
                assert_error(self, f"uuid_openai_audio_stream {self.uuid} stop {argument}", message)
        self.assertEqual({item["name"] for item in self.list_streams()}, {"default", "observer"})
        self.stop_stream()
        self.stop_stream(stream="observer")

    def test_late_stop_payload_of_suppressed_stream_is_not_logged(self):
        config = {**NAMED_STREAM_CONFIG, "suppress_log": True}
        self.start_stream(f"{MOCK_URL}/close-on-command", stream="private", direction="send", config=config)
        self.command("private", f"send_json {encode_json({'type': 'integration.close'})}")
        self.assertTrue(wait_until(lambda: self.list_streams() == []))
        payload = encode_json({"type": "integration.final", "marker": "late-stop-marker"})
        self.expect_module_errors("no media bug found for stream private")
        self.command("private", f"stop {payload}", expected_error="Stream not found")
        self.assertNotIn(payload, "\n".join(self.module_log_lines()))

    def test_stopping_a_stream_does_not_stall_the_others(self):
        self.start_read_tone()
        self.start_stream(f"{MOCK_URL}/survivor", stream="survivor", direction="send", start_muted=False)
        self.start_stream(f"{MOCK_URL}/slow-close", stream="leaving", direction="send")
        before = len(mock_events())
        self.assert_capture("/survivor", before)
        started = time.monotonic()
        self.command("leaving", "stop")
        stop_seconds = time.monotonic() - started
        self.assertGreater(stop_seconds, 0.2, "the peer did not delay the closing handshake")
        self.assert_capture("/survivor", len(mock_events()))
        times = [
            event["received_at"]
            for event in mock_events()[before:]
            if event.get("event") == "audio-received" and event["path"] == "/survivor"
        ]
        self.assertLess(max(b - a for a, b in zip(times, times[1:])), stop_seconds / 2, "stop stalled another stream")
        self.stop_stream(stream="survivor")

    def test_stopping_a_send_stream_keeps_the_playback_reservation(self):
        self.start_stream(stream="bot")
        self.start_stream(stream="observer", direction="send")
        self.stop_stream(stream="observer")
        self.expect_module_errors("channel already has a stream with playback enabled")
        self.command("second", f"start {MOCK_URL} recv", expected_error="Playback is already enabled by stream 'bot'")
        self.stop_stream(stream="bot")

    def test_log_suppression_combines_channel_and_stream_config(self):
        secret = "named-suppression-marker"
        for source in ("channel", "config"):
            with self.subTest(source=source):
                config = NAMED_STREAM_CONFIG
                if source == "channel":
                    assert_ok(self, f"uuid_setvar {self.uuid} STREAM_SUPPRESS_LOG true")
                else:
                    config = {**NAMED_STREAM_CONFIG, "suppress_log": True}
                self.start_stream(f"{MOCK_URL}/suppress-log-named", stream="private", direction="send", config=config)
                assert_ok(self, f"uuid_setvar {self.uuid} STREAM_SUPPRESS_LOG false")
                self.start_stream(stream="public", direction="send")
                self.expect_module_errors("WebSocket error response received (payload suppressed)")
                with FreeSwitchEventSocket(self.uuid) as socket:
                    self.trigger_response(
                        "error-response-sent",
                        {"type": "response.create", "metadata": {"marker": secret}},
                        stream="private",
                    )
                    event = socket.wait_for(JSON_EVENT, predicate=lambda item: secret in item.get("_body", ""))
                    self.assertIsNotNone(event)
                    self.assertEqual(event["Stream-Name"], "private")
                self.stop_stream(
                    stream="private",
                    final_payload={"type": "integration.final", "marker": secret},
                )
                self.stop_stream(stream="public")
        logs = "\n".join(self.module_log_lines())
        self.assertNotIn(secret, logs)
        self.assertNotIn(encode_json({"type": "integration.final", "marker": secret}), logs)

    def test_terminal_close_of_paused_stream_cleans_up_only_that_instance(self):
        self.start_stream(
            f"{MOCK_URL}/survivor",
            stream="survivor",
            direction="send",
            start_muted=False,
        )
        self.start_read_tone()
        for direction in ("send", "recv", "both"):
            with self.subTest(direction=direction):
                self.start_stream(
                    f"{MOCK_URL}/close-on-command",
                    stream="temporary",
                    direction=direction,
                )
                self.command("temporary", "pause")
                self.command(
                    "temporary",
                    f"send_json {encode_json({'type': 'integration.close'})}",
                )
                self.assertTrue(wait_until(lambda: "audio_stream:temporary" not in api(f"uuid_buglist {self.uuid}")))
                self.assertEqual([item["name"] for item in self.list_streams()], ["survivor"])
                self.assert_capture("/survivor", len(mock_events()))
                self.start_stream(stream="temporary", direction=direction)
                self.stop_stream(stream="temporary")
        self.stop_stream(stream="survivor")

    def test_simultaneous_terminal_closes_on_a_bridged_call_close_each_stream_once(self):
        # A bridged leg is read and written by different threads: only one of them may end streams.
        assert_ok(self, f"uuid_kill {self.uuid}")
        self.uuid = assert_ok(self, "originate null/+15555550100 &bridge(null/+15555550101)").split()[1]
        self.cleanup_events.close()
        self.cleanup_events = FreeSwitchEventSocket(self.uuid, events="CHANNEL_DESTROY")
        delay = Path("/tmp/mod-openai-lifecycle-delay-close")
        closes = Path("/tmp/mod-openai-lifecycle-closes")
        for name, direction in (("observer", "send"), ("bot", "both")):
            self.start_stream(f"{MOCK_URL}/close-on-command", stream=name, direction=direction)
        for marker in (delay, closes):
            marker.touch()
            self.addCleanup(marker.unlink, missing_ok=True)
        for name in ("observer", "bot"):
            self.command(name, f"send_json {encode_json({'type': 'integration.close'})}")
        self.assertTrue(wait_until(lambda: self.list_streams() == []))
        time.sleep(0.5)  # Outlast the probe's delays, after which a second CLOSE of the same bug would show up.
        closed = closes.read_text(encoding="utf-8").split()
        self.assertEqual((len(closed), len(set(closed))), (2, 2), "FreeSWITCH closed a stream more than once")

    def test_connection_failure_releases_named_receiver_without_closing_observer(self):
        self.start_stream(stream="observer", direction="send")
        self.expect_module_errors("WebSocket connection error")
        with FreeSwitchEventSocket(self.uuid) as socket:
            self.command("speaker", f"start ws://127.0.0.1:1 recv config={encode_json(NAMED_STREAM_CONFIG)}")
            self.wait_for_stream_event(socket, CONNECTION_ERROR_EVENT, "speaker")
            self.assertTrue(wait_until(lambda: "audio_stream:speaker" not in api(f"uuid_buglist {self.uuid}")))
            self.assertEqual([item["name"] for item in self.list_streams()], ["observer"])
        self.start_stream(stream="speaker", direction="recv")
        self.command("observer", "resume")
        self.stop_stream(stream="speaker")
        self.stop_stream(stream="observer")

    def test_hangup_closes_every_instance(self):
        for name, direction in (
            ("bot", "both"),
            ("transcription", "send"),
            ("analysis", "send"),
        ):
            self.start_stream(f"{MOCK_URL}/{name}", stream=name, direction=direction)
        before = len(mock_events())
        assert_ok(self, f"uuid_kill {self.uuid}")
        self.uuid = None
        for path in ("/bot", "/transcription", "/analysis"):
            disconnected = wait_for_event(
                lambda event: event.get("event") == "disconnected" and event["path"] == path,
                before,
            )
            self.assertIsNotNone(disconnected, f"{path} survived channel hangup")


class ParkedStreamTest(ModuleIntegrationBase):
    def originate_call(self):
        # No silence_stream here: the parked channel has no write frames to drive cleanup.
        self.uuid = assert_ok(self, "originate null/+15555550100 &park()").split()[1]

    def test_terminal_close_releases_paused_receiver_without_write_frames(self):
        self.start_stream(f"{MOCK_URL}/close-on-command", stream="speaker", direction="recv")
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} pause stream=speaker")
        close = encode_json({"type": "integration.close"})
        assert_ok(self, f"uuid_openai_audio_stream {self.uuid} send_json {close} stream=speaker")
        self.assertTrue(wait_until(lambda: self.list_streams() == []), "paused receiver stayed attached")
        self.start_stream(stream="replacement", direction="recv")
        self.stop_stream(stream="replacement")
