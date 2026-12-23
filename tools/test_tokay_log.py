#!/usr/bin/env python3
"""Host tests for tools/tokay_log.py; no phone or network is required."""
from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
import io
from pathlib import Path
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import tokay_log  # noqa: E402

SERIAL = "PIXEL9-SECRET-SERIAL"
COMPLETE = (
    f"{tokay_log.START}\n"
    f"fdt: chosen bootargs \"console=null androidboot.serialno={SERIAL} androidboot.slot_suffix=_b\"\n"
    "cpu: CurrentEL 0x2\n"
    f"{tokay_log.END}\n"
)


def run_cli(*arguments: str, stdin: str | None = None) -> tuple[int, str, str]:
    stdout, stderr = io.StringIO(), io.StringIO()
    previous_stdin = sys.stdin
    if stdin is not None:
        sys.stdin = io.StringIO(stdin)
    try:
        with redirect_stdout(stdout), redirect_stderr(stderr):
            result = tokay_log.main(list(arguments))
    finally:
        sys.stdin = previous_stdin
    return result, stdout.getvalue(), stderr.getvalue()


class TokayLogTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.directory = Path(self.temporary.name)

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def write(self, name: str, text: str) -> Path:
        path = self.directory / name
        path.write_text(text, encoding="utf-8")
        return path

    def test_raw_pstore_console_is_extracted_and_redacted(self) -> None:
        path = self.write("console-ramoops-0", "old pstore bytes\n" + COMPLETE + "padding\n")
        result, output, error = run_cli("extract", str(path))
        self.assertEqual(result, 0)
        self.assertEqual(error, "")
        self.assertIn(tokay_log.START, output)
        self.assertIn(tokay_log.END, output)
        self.assertNotIn("old pstore bytes", output)
        self.assertNotIn("padding", output)
        self.assertNotIn(SERIAL, output)
        self.assertIn("androidboot.serialno=REDACTED", output)

    def test_bugreport_zip_uses_the_last_complete_log(self) -> None:
        first = COMPLETE.replace("CurrentEL 0x2", "CurrentEL 0x1")
        second = COMPLETE.replace("CurrentEL 0x2", "CurrentEL 0x8")
        path = self.directory / "bugreport.zip"
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("bugreport-tokay-test.txt", "LAST KMSG\n" + first + "between\n" + second + "next section\n")
            archive.writestr("FS/data/misc/ignored.bin", bytes(range(256)))
        result, output, error = run_cli("extract", str(path))
        self.assertEqual((result, error), (0, ""))
        self.assertIn("CurrentEL 0x8", output)
        self.assertNotIn("CurrentEL 0x1", output)
        self.assertNotIn("between", output)
        self.assertNotIn("next section", output)
        self.assertNotIn(SERIAL, output)

    def test_truncated_log_is_accepted_and_reported(self) -> None:
        path = self.write("truncated.txt", COMPLETE.rsplit(tokay_log.END, 1)[0] + "probe: final read ...\n")
        result, output, error = run_cli("extract", str(path))
        self.assertEqual(result, 0)
        self.assertIn("probe: final read", output)
        self.assertNotIn(tokay_log.END, output)
        self.assertIn("truncated", error)

    def test_a_complete_log_is_preferred_to_an_older_truncated_one(self) -> None:
        text = COMPLETE.replace(tokay_log.END, "probe: stopped early\n") + COMPLETE
        log, truncated = tokay_log.extract_probe_log(text)
        self.assertFalse(truncated)
        self.assertIn(tokay_log.END, log)
        self.assertNotIn("stopped early", log)

    def test_missing_start_marker_exits_one(self) -> None:
        path = self.write("bugreport.txt", "LAST KMSG\nordinary Linux console output\n")
        result, output, error = run_cli("extract", str(path))
        self.assertEqual(result, 1)
        self.assertEqual(output, "")
        self.assertIn("no probe start marker", error)

    def test_raw_option_preserves_the_serial_number(self) -> None:
        path = self.write("console-ramoops-0", COMPLETE)
        result, output, error = run_cli("extract", str(path), "--raw")
        self.assertEqual((result, error), (0, ""))
        self.assertIn(SERIAL, output)

    def test_redact_command_handles_serialno_named_values(self) -> None:
        text = (
            f"androidboot.serialno={SERIAL} serialno:OTHER123 storage-serialno = \"QUOTED456\"\n"
            "ro.product.device=tokay\n"
        )
        result, output, error = run_cli("redact", stdin=text)
        self.assertEqual((result, error), (0, ""))
        self.assertNotIn(SERIAL, output)
        self.assertNotIn("OTHER123", output)
        self.assertNotIn("QUOTED456", output)
        self.assertIn("androidboot.serialno=REDACTED", output)
        self.assertIn("serialno:REDACTED", output)
        self.assertIn('storage-serialno = "REDACTED"', output)
        self.assertIn("ro.product.device=tokay", output)

    def test_nul_padding_after_a_truncated_raw_log_is_removed(self) -> None:
        path = self.directory / "raw-pstore.bin"
        path.write_bytes((COMPLETE.rsplit(tokay_log.END, 1)[0]).encode() + bytes(64))
        result, output, error = run_cli("extract", str(path))
        self.assertEqual(result, 0)
        self.assertNotIn("\x00", output)
        self.assertIn("truncated", error)


if __name__ == "__main__":
    unittest.main()
