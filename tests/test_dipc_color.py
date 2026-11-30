import importlib.util
from pathlib import Path
import re
import unittest


spec = importlib.util.spec_from_file_location(
    "dipc_color", Path(__file__).resolve().parents[1] / "plugins" / "dipc_color.py"
)
decoder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(decoder)


def plain_text(text):
    return re.sub(r"\x1b\[[0-9;]*m", "", text)


class DipcColorTest(unittest.TestCase):
    frame = bytes.fromhex(
        "12 11 00 6C 01 C0 01 B3 0F 02 10 24 81 02 10 0D 25 3E 6D 96 F7 12"
    )
    expected = (
        "[OK LEN:22/22 DST:0x01 SRC:0xB3 BATCH:0x0F] "
        "12|1100|6C|01|C0|01|B3|0F|0210248102100D25|3E6D96F7|12"
    )

    def setUp(self):
        self.original_color = decoder._USE_COLOR
        decoder._USE_COLOR = True
        decoder.reset_stream()

    def tearDown(self):
        decoder._USE_COLOR = self.original_color
        decoder.reset_stream()

    def test_frame_is_one_compact_line_with_single_payload_field(self):
        output = decoder.decode_serial(self.frame)
        self.assertEqual(plain_text(output), self.expected)
        self.assertIn(decoder.C.WHITE + "0210248102100D25" + decoder.C.RESET, output)
        self.assertEqual(
            plain_text(decoder.decode_serial(self.frame * 2)),
            self.expected + "\n" + self.expected,
        )
        decoder._USE_COLOR = False
        self.assertEqual(decoder.decode_serial(self.frame), self.expected)
        self.assertEqual(
            decoder.decode_serial(b"\xab\xcd"), "[NO COMPLETE DIPC FRAME, LEN:2] ABCD"
        )

    def test_escaped_text_and_short_frames_stay_in_sync_when_chunked(self):
        stream = bytes.fromhex(
            "125374617274204170706C69636174696F6E0D0A12"
            "1211006C01C001B3110210248102100D25DC53BFDBDE12"
            "120600BB01C10E44950912"
            "1211006C01C001B3DBDE0210248102100D252C81216512"
        )
        output = "".join(
            decoder.decode_stream(stream[i:i + 5]) for i in range(0, len(stream), 5)
        )
        self.assertEqual(
            plain_text(output).splitlines(),
            [
                "Start Application",
                "[OK LEN:22/22 DST:0x01 SRC:0xB3 BATCH:0x11] "
                "12|1100|6C|01|C0|01|B3|11|0210248102100D25|DC53BF12|12",
                "[OK LEN:11/11 DST:0x0E SRC:0x44 BATCH:0x95] "
                "12|0600|BB|01|C1|0E|44|95|09|12",
                "[OK LEN:22/22 DST:0x01 SRC:0xB3 BATCH:0x12] "
                "12|1100|6C|01|C0|01|B3|12|0210248102100D25|2C812165|12",
            ],
        )


if __name__ == "__main__":
    unittest.main()
