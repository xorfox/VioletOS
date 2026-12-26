#!/usr/bin/env python3
"""Host checks for the Tokay kernel's board configuration."""
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parent
import kernel  # noqa: E402


class ConsoleSelectionTests(unittest.TestCase):
    def test_handset_uart_replaces_stdout_and_kernel_device_references(self) -> None:
        board = kernel.select_console((HERE / "board.dts").read_text(), "uart")
        self.assertIn("seL4,kernel-devices = &gic, &timer, &uart,", board)
        self.assertIn("stdout-path = &uart;", board)
        self.assertNotIn("&console", board)
        # The label and node stay available, but are not mapped as the console.
        self.assertIn("console: ramoops@fd3ff000", board)
        self.assertIn("uart: serial@10870000", board)

    def test_ramoops_keeps_both_default_boards_unchanged(self) -> None:
        for name in ("board.dts", "board-qemu.dts"):
            with self.subTest(board=name):
                original = (HERE / name).read_text()
                self.assertEqual(kernel.select_console(original, "ramoops"), original)

    def test_an_unknown_console_is_refused(self) -> None:
        with self.assertRaises(ValueError):
            kernel.select_console("stdout-path = &console;", "usb")


if __name__ == "__main__":
    unittest.main()
