#!/usr/bin/env python3
"""Extract, overlay, decompile, and report a Pixel 9 stock device tree.

    python3 targets/pixel-9/stock_dt.py VENDOR_KERNEL_BOOT.img dtbo.img \
        --index 59 --out build/tokay/dt

The vendor-kernel-boot image supplies the base DTB. The selected dtbo.img entry
is applied with fdtoverlay, all three trees are decompiled with dtc, and the
merged tree is reported by the probe loader's shipped loader/fdt.h reader.
Only the files named on the command line are read; outputs stay under --out.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import shutil
import struct
import subprocess
import sys

VENDOR_MAGIC = b"VNDRBOOT"
VENDOR_HEADER_SIZE = 2128
DTBO_MAGIC = 0xD7B7AB1E
FDT_MAGIC = 0xD00DFEED


class StockDtError(Exception):
    """A stock image is malformed or inconsistent."""


def _align(value: int, page: int) -> int:
    if page <= 0 or page & (page - 1):
        raise StockDtError(f"invalid page size {page}")
    return (value + page - 1) & -page


def _region(data: bytes, offset: int, size: int, what: str) -> bytes:
    if offset > len(data) or size > len(data) - offset:
        raise StockDtError(f"{what} lies outside the image")
    return data[offset:offset + size]


def _fdt(data: bytes, what: str) -> bytes:
    if len(data) < 40 or struct.unpack_from(">I", data)[0] != FDT_MAGIC:
        raise StockDtError(f"{what} is not a flattened device tree")
    total = struct.unpack_from(">I", data, 4)[0]
    if total < 40 or total > len(data):
        raise StockDtError(f"{what} has invalid total size {total:#x}")
    return data[:total]


def _fdt_sequence(data: bytes, what: str) -> tuple[bytes, ...]:
    """Split a vendor DTB section: stock Pixel images concatenate board trees."""
    trees = []
    offset = 0
    while offset < len(data):
        if not any(data[offset:]):
            break
        tree = _fdt(data[offset:], f"{what} {len(trees)}")
        trees.append(tree)
        offset += len(tree)
    if not trees:
        raise StockDtError(f"{what} contains no device trees")
    return tuple(trees)


@dataclass(frozen=True)
class VendorBoot:
    name: str
    page_size: int
    dtb_offset: int
    dtb_addr: int
    dtbs: tuple[bytes, ...]

    @property
    def dtb(self) -> bytes:
        """The first tree, for callers that already know their board uses it."""
        return self.dtbs[0]


@dataclass(frozen=True)
class DtboEntry:
    index: int
    ident: int
    revision: int
    custom: tuple[int, int, int, int]
    dtb: bytes


@dataclass(frozen=True)
class Dtbo:
    entries: tuple[DtboEntry, ...]


def parse_vendor_boot(data: bytes) -> VendorBoot:
    """Return the base DTB from an Android vendor-kernel-boot v4 image."""
    if len(data) < VENDOR_HEADER_SIZE or data[:8] != VENDOR_MAGIC:
        raise StockDtError("not a vendor-kernel-boot image")
    version, page_size = struct.unpack_from("<II", data, 8)
    if version != 4:
        raise StockDtError(f"vendor boot version {version}, expected 4")
    header_size = struct.unpack_from("<I", data, 2096)[0]
    if header_size != VENDOR_HEADER_SIZE:
        raise StockDtError(f"vendor boot header size {header_size}, expected {VENDOR_HEADER_SIZE}")
    ramdisk_size, dtb_size = struct.unpack_from("<II", data, 24)[0], struct.unpack_from("<I", data, 2100)[0]
    dtb_addr = struct.unpack_from("<Q", data, 2104)[0]
    dtb_offset = _align(header_size, page_size) + _align(ramdisk_size, page_size)
    raw_name = data[2080:2096].split(b"\0", 1)[0]
    try:
        name = raw_name.decode("ascii")
    except UnicodeDecodeError as error:
        raise StockDtError("vendor boot product name is not ASCII") from error
    section = _region(data, dtb_offset, dtb_size, "vendor boot DTB section")
    dtbs = _fdt_sequence(section, "vendor boot DTB")
    return VendorBoot(name, page_size, dtb_offset, dtb_addr, dtbs)


def parse_dtbo(data: bytes) -> Dtbo:
    """Validate a dtbo.img table and return each entry's metadata and DTB."""
    if len(data) < 32:
        raise StockDtError("truncated dtbo header")
    magic, total, header_size, entry_size, count, entries_offset, _page, _reserved = struct.unpack_from(">8I", data)
    if magic != DTBO_MAGIC:
        raise StockDtError("not a dtbo image")
    if total > len(data) or total < 32 or header_size != 32 or entry_size != 32:
        raise StockDtError("invalid dtbo header sizes")
    data = data[:total]
    _region(data, entries_offset, count * entry_size, "dtbo entries")
    entries = []
    for index in range(count):
        fields = struct.unpack_from(">8I", data, entries_offset + index * entry_size)
        size, offset, ident, revision, *custom = fields
        dtb = _fdt(_region(data, offset, size, f"dtbo entry {index}"), f"dtbo entry {index}")
        entries.append(DtboEntry(index, ident, revision, tuple(custom), dtb))
    return Dtbo(tuple(entries))


def _tool(name: str) -> str:
    found = shutil.which(name)
    if not found:
        raise StockDtError(f"{name} not found; install dtc (README prerequisites)")
    return found


def _run(arguments: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(arguments, check=True, **kwargs)


def extract_and_report(vendor_path: Path, dtbo_path: Path, index: int, out: Path, vendor_index: int = 0) -> str:
    vendor = parse_vendor_boot(vendor_path.read_bytes())
    dtbo = parse_dtbo(dtbo_path.read_bytes())
    if vendor_index < 0 or vendor_index >= len(vendor.dtbs):
        raise StockDtError(f"vendor DTB index {vendor_index} outside 0..{len(vendor.dtbs) - 1}")
    if index < 0 or index >= len(dtbo.entries):
        raise StockDtError(f"dtbo index {index} outside 0..{len(dtbo.entries) - 1}")
    base = vendor.dtbs[vendor_index]
    overlay = dtbo.entries[index]
    out.mkdir(parents=True, exist_ok=True)

    base_path = out / "vendor_kernel_boot.dtb"
    overlay_path = out / f"dtbo-{index}.dtb"
    merged_path = out / "tokay.dtb"
    base_path.write_bytes(base)
    overlay_path.write_bytes(overlay.dtb)

    dtc, fdtoverlay = _tool("dtc"), _tool("fdtoverlay")
    _run([fdtoverlay, "-i", str(base_path), "-o", str(merged_path), str(overlay_path)])
    for path in (base_path, overlay_path, merged_path):
        _run([dtc, "-q", "-I", "dtb", "-O", "dts", "-o", str(path.with_suffix(".dts")), str(path)])

    report_source = Path(__file__).resolve().parent / "report_dt.c"
    report_binary = out / "report-dt"
    _run([_tool("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
          str(report_source), "-o", str(report_binary)])
    result = _run([str(report_binary), str(merged_path)], capture_output=True, text=True)
    (out / "fdt-report.txt").write_text(result.stdout, encoding="utf-8")

    summary = (
        f"vendor boot: {vendor.name!r}, page {vendor.page_size}, {len(vendor.dtbs)} DTBs at "
        f"{vendor.dtb_offset:#x}; selected {vendor_index}: load {vendor.dtb_addr:#x}, {len(base)} bytes\n"
        f"dtbo: {len(dtbo.entries)} entries; selected {index}: id {overlay.ident:#x}, "
        f"rev {overlay.revision:#x}, custom {tuple(hex(v) for v in overlay.custom)}, "
        f"{len(overlay.dtb)} bytes\n"
        f"merged: {merged_path} ({merged_path.stat().st_size} bytes)\n"
    )
    (out / "summary.txt").write_text(summary, encoding="utf-8")
    return summary + result.stdout


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("vendor_kernel_boot", type=Path)
    parser.add_argument("dtbo", type=Path)
    parser.add_argument("--index", type=int, required=True, help="zero-based ro.boot.dtbo_idx value")
    parser.add_argument("--vendor-index", type=int, default=0, help="board DTB within the vendor section (default: 0)")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        sys.stdout.write(extract_and_report(args.vendor_kernel_boot, args.dtbo, args.index, args.out, args.vendor_index))
        return 0
    except (StockDtError, OSError, subprocess.CalledProcessError) as error:
        print(f"stock_dt: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
