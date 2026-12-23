#!/usr/bin/env python3
"""Host tests for Pixel 9 stock DTB extraction; fixtures need no downloads."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import stock_dt  # noqa: E402


def fdt(extra_nops: int = 0) -> bytes:
    """A minimal valid tree: one empty root node, with optional NOP records."""
    structure = (
        struct.pack(">I", 1) + bytes(4) + bytes(4 * extra_nops)
        + struct.pack(">II", 2, 9)
    )
    off_struct = 56
    off_strings = off_struct + len(structure)
    total = off_strings
    header = struct.pack(
        ">10I", stock_dt.FDT_MAGIC, total, off_struct, off_strings, 40,
        17, 16, 0, 0, len(structure),
    )
    return header + bytes(16) + structure


def vendor_image(trees: list[bytes], page_size: int = 4096) -> bytes:
    ramdisk = b"R" * 5000
    dtb_offset = stock_dt._align(stock_dt.VENDOR_HEADER_SIZE, page_size) + stock_dt._align(len(ramdisk), page_size)
    section = b"".join(trees)
    image = bytearray(dtb_offset + len(section))
    image[:8] = stock_dt.VENDOR_MAGIC
    struct.pack_into("<II", image, 8, 4, page_size)
    struct.pack_into("<I", image, 24, len(ramdisk))
    image[2080:2085] = b"tokay"
    struct.pack_into("<I", image, 2096, stock_dt.VENDOR_HEADER_SIZE)
    struct.pack_into("<I", image, 2100, len(section))
    struct.pack_into("<Q", image, 2104, 0x11F00000)
    struct.pack_into("<4I", image, 2112, 108, 1, 108, 0)
    start = stock_dt._align(stock_dt.VENDOR_HEADER_SIZE, page_size)
    image[start:start + len(ramdisk)] = ramdisk
    image[dtb_offset:] = section
    return bytes(image)


def dtbo_image(entries: list[tuple[int, int, tuple[int, int, int, int], bytes]]) -> bytes:
    count = len(entries)
    entries_offset = 32
    next_blob = entries_offset + 32 * count
    table = bytearray(32 * count)
    blobs = bytearray()
    for index, (ident, revision, custom, tree) in enumerate(entries):
        struct.pack_into(">8I", table, index * 32, len(tree), next_blob, ident, revision, *custom)
        blobs += tree
        next_blob += len(tree)
    total = entries_offset + len(table) + len(blobs)
    header = struct.pack(">8I", stock_dt.DTBO_MAGIC, total, 32, 32, count, entries_offset, 4096, 0)
    return header + table + blobs


class VendorBootTests(unittest.TestCase):
    def test_all_concatenated_trees_are_validated_and_returned(self) -> None:
        trees = [fdt(), fdt(1), fdt(2)]
        vendor = stock_dt.parse_vendor_boot(vendor_image(trees))
        self.assertEqual(vendor.name, "tokay")
        self.assertEqual(vendor.page_size, 4096)
        self.assertEqual(vendor.dtb_addr, 0x11F00000)
        self.assertEqual(vendor.dtbs, tuple(trees))
        self.assertEqual(vendor.dtb, trees[0])

    def test_zero_padding_after_the_last_tree_is_allowed(self) -> None:
        data = bytearray(vendor_image([fdt()]))
        data += bytes(4096)
        struct.pack_into("<I", data, 2100, len(fdt()) + 4096)
        self.assertEqual(stock_dt.parse_vendor_boot(bytes(data)).dtbs, (fdt(),))

    def test_bad_headers_and_sections_are_refused(self) -> None:
        good = vendor_image([fdt()])
        cases = []
        cases.append(b"not vendor boot")
        cases.append(good[:8].replace(b"V", b"X", 1) + good[8:])
        for offset, value in ((8, 3), (2096, 2112), (12, 3000), (2100, len(good))):
            changed = bytearray(good)
            struct.pack_into("<I", changed, offset, value)
            cases.append(bytes(changed))
        for data in cases:
            with self.subTest(length=len(data)), self.assertRaises(stock_dt.StockDtError):
                stock_dt.parse_vendor_boot(data)

    def test_damage_after_a_valid_tree_is_not_ignored(self) -> None:
        data = bytearray(vendor_image([fdt()]))
        data += b"garbage"
        struct.pack_into("<I", data, 2100, len(fdt()) + 7)
        with self.assertRaisesRegex(stock_dt.StockDtError, "not a flattened device tree"):
            stock_dt.parse_vendor_boot(bytes(data))


class DtboTests(unittest.TestCase):
    def test_entries_retain_their_ids_custom_words_and_trees(self) -> None:
        entries = [
            (0x1234, 1, (1, 2, 3, 4), fdt()),
            (0x60A06, 0x10000, (0, 0, 0, 0), fdt(1)),
        ]
        table = stock_dt.parse_dtbo(dtbo_image(entries))
        self.assertEqual(len(table.entries), 2)
        selected = table.entries[1]
        self.assertEqual(selected.index, 1)
        self.assertEqual(selected.ident, 0x60A06)
        self.assertEqual(selected.revision, 0x10000)
        self.assertEqual(selected.custom, (0, 0, 0, 0))
        self.assertEqual(selected.dtb, fdt(1))

    def test_bad_table_and_entry_bounds_are_refused(self) -> None:
        good = dtbo_image([(1, 2, (0, 0, 0, 0), fdt())])
        cases = [good[:16], b"not a dtbo image" + bytes(16)]
        for offset, value in ((12, 24), (8, len(good) + 1), (20, len(good))):
            changed = bytearray(good)
            struct.pack_into(">I", changed, offset, value)
            cases.append(bytes(changed))
        changed = bytearray(good)
        struct.pack_into(">I", changed, 32 + 4, len(good))
        cases.append(bytes(changed))
        for data in cases:
            with self.subTest(length=len(data)), self.assertRaises(stock_dt.StockDtError):
                stock_dt.parse_dtbo(data)


class ReportTests(unittest.TestCase):
    def test_report_dt_uses_the_shipped_loader_reader(self) -> None:
        cc = shutil.which("cc")
        if not cc:
            self.skipTest("host C compiler not available")
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "report-dt"
            tree = Path(temporary) / "empty.dtb"
            tree.write_bytes(fdt())
            subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                            str(HERE / "report_dt.c"), "-o", str(binary)], check=True)
            result = subprocess.run([binary, tree], check=True, capture_output=True, text=True)
        self.assertIn("fdt: walked 1 nodes", result.stdout)
        self.assertIn("fdt: no framebuffer node", result.stdout)
        self.assertIn("fdt: no ramoops node", result.stdout)

    @unittest.skipUnless(shutil.which("dtc") and shutil.which("fdtoverlay") and shutil.which("cc"),
                         "dtc, fdtoverlay, or cc not available")
    def test_fetched_pixel_9_tree_when_present(self) -> None:
        stock = Path(os.environ.get("TOKAY_STOCK_DIR", ROOT / "build/tokay/stock"))
        vendor, dtbo = stock / "vendor_kernel_boot.img", stock / "dtbo.img"
        if not vendor.is_file() or not dtbo.is_file():
            self.skipTest("fetched Pixel 9 stock images not present")
        with tempfile.TemporaryDirectory() as temporary:
            report = stock_dt.extract_and_report(vendor, dtbo, 59, Path(temporary))
        self.assertIn("8 DTBs", report)
        self.assertIn("selected 59", report)
        self.assertIn('fdt: /model "ZUMA PRO TOKAY MP board based on ZUMA PRO"', report)
        self.assertIn("fdt: ramoops ramoops_mem@fd3ff000", report)
        self.assertIn("fdt: walked 2324 nodes", report)
        self.assertIn("fdt: no framebuffer node", report)


if __name__ == "__main__":
    unittest.main()
