import unittest

from test_module import is_module_log_line, module_log_entries


class ModuleLogTest(unittest.TestCase):
    def test_exact_module_source_with_and_without_channel_uuid(self):
        prefix = "2026-12-23 09:00:00.000000 100.00%"
        self.assertTrue(is_module_log_line(f"{prefix} [ERR] mod_openai_audio_stream.c:90 error", level="ERR"))
        channel = "126f1203-139b-40cd-be45-8938e3d92bb6"
        self.assertTrue(is_module_log_line(f"{channel} {prefix} [WARNING] stream_json.cpp:20 warning"))
        self.assertTrue(is_module_log_line(f"{prefix} [DEBUG] /work/base64.cpp:323 message"))

    def test_other_sources_cannot_match_by_suffix_or_message(self):
        for line in (
            "[ERR] my_base64.cpp:18 unrelated module error",
            "[ERR] other_module.c:70 unable to locate stream_json.cpp:20",
            "[ERR] other_module.c:70 reported [ERR] base64.cpp:42 error",
        ):
            with self.subTest(line=line):
                self.assertFalse(is_module_log_line(line))

    def test_level_in_payload_does_not_count_as_an_error(self):
        line = "[DEBUG] base64.cpp:323 Received message: [ERR] stream_json.cpp:20"
        self.assertTrue(is_module_log_line(line))
        self.assertFalse(is_module_log_line(line, level="ERR"))

    def test_error_after_truncated_debug_message_without_newline(self):
        prefix = "2026-12-23 09:00:00.000000 93.40%"
        debug = f"126f1203-139b-40cd-be45-8938e3d92bb6 {prefix} [DEBUG] base64.cpp:323 Received message: AADf85"
        error = f"{prefix} [ERR] stream_json.cpp:193 Dropping invalid message"
        self.assertEqual(module_log_entries(debug + error), [debug, error])
        self.assertEqual(module_log_entries(debug + error, level="ERR"), [error])
