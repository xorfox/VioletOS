#!/usr/bin/env python3
"""Host checks for the Tokay kernel's board configuration."""
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parent
import kernel  # noqa: E402


class TouchMappingTests(unittest.TestCase):
    def test_spi_and_usi_pages_are_present_ordered_and_ring_safe(self) -> None:
        backend = (HERE / "tokay_supervisor.h").read_text()
        mappings = []
        for line in backend.splitlines():
            line = line.strip()
            if line.startswith("device(TOUCH, ") and "+ off" not in line:
                fields = line.removeprefix("device(TOUCH, ").removesuffix(");").split(", ")
                mappings.append((int(fields[0].removesuffix("u"), 16), int(fields[1].removesuffix("u"), 16), int(fields[2])))
        self.assertEqual(mappings, [
            (0x10840000, 0x0900d000, 12),
            (0x11001000, 0x0900b000, 12),
            (0x11002000, 0x0900c000, 12),
            (0x11003000, 0x0900a000, 12),
            (0x11021000, 0x09009000, 12),
            (0x111d0000, 0x09006000, 12),
            (0x15060000, 0x0900f000, 12),
            (0x15110000, 0x0900e000, 12),
        ])
        self.assertEqual([pa for pa, _, _ in mappings], sorted(pa for pa, _, _ in mappings))
        self.assertNotIn(0x09007000, [va for _, va, _ in mappings])
        self.assertIn("device(TOUCH, 0x15700000u + off, 0x08c00000u + off, 16);", backend)
        self.assertIn("device(TOUCH, 0x15700000u + off, 0x08c00000u + off, 12);", backend)
        self.assertIn("for (unsigned off = 0x50000u; off < 0x58000u; off += 0x1000u)", backend)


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
