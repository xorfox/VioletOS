#!/usr/bin/env python3
"""Extract and redact the VioletOS Pixel 9 probe loader's ramoops log.

    python3 tools/tokay_log.py extract BUGREPORT_OR_PSTORE [--raw]
    python3 tools/tokay_log.py redact [TEXT_FILE]

`extract` accepts an adb bugreport ZIP, a bugreport text file, or a raw pstore
console file. Serial numbers are redacted unless --raw is given. `redact`
reads a text file, or standard input when no file (or `-`) is named.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys
import zipfile

START = "=== VioletOS probe loader (tokay) ==="
END = "=== end ==="


class LogError(Exception):
    """An input does not contain a usable probe log."""


# Boot arguments use androidboot.serialno=..., while bootloader and pstore
# logs also use names such as serialno:... and storage-serialno:....
SERIAL_VALUE = re.compile(
    r"(?P<prefix>(?<![\w.-])[\"']?[\w.-]*serialno[\w.-]*[\"']?\s*[:=]\s*)"
    r"(?P<value>\"[^\"\r\n]*\"|'[^'\r\n]*'|\S+)",
    re.IGNORECASE,
)


def redact_serials(text: str) -> str:
    """Replace values of serialno-named keys, preserving quotes and layout."""
    def replace(match: re.Match[str]) -> str:
        value = match.group("value")
        quoted = len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'"
        replacement = f"{value[0]}REDACTED{value[0]}" if quoted else "REDACTED"
        return match.group("prefix") + replacement

    return SERIAL_VALUE.sub(replace, text)


def extract_probe_log(text: str) -> tuple[str, bool]:
    """Return (log, truncated), choosing the last complete probe occurrence.

    If no complete occurrence exists, the last start marker begins a truncated
    log. A missing start marker is an error.
    """
    complete: list[tuple[int, int]] = []
    start = text.find(START)
    while start >= 0:
        end = text.find(END, start + len(START))
        if end >= 0:
            complete.append((start, end + len(END)))
        start = text.find(START, start + len(START))

    if complete:
        start, end = complete[-1]
        return text[start:end] + "\n", False

    start = text.rfind(START)
    if start < 0:
        raise LogError(f"no probe start marker ({START!r}) found")
    # A raw pstore file can be NUL-padded after its final partial line.
    return text[start:].rstrip("\x00").rstrip() + "\n", True


def _decode(data: bytes) -> str:
    return data.decode("utf-8", errors="replace")


def _zip_rank(name: str) -> int:
    base = Path(name).name.lower()
    if base.startswith("bugreport") and base.endswith(".txt"):
        return 0
    if "console-ramoops" in base or "last_kmsg" in base or "pstore" in name.lower():
        return 1
    if base.endswith((".txt", ".log")):
        return 2
    return 3


def read_document(path: Path) -> str:
    """Read a plain log or the likely text members of an adb bugreport ZIP."""
    if not zipfile.is_zipfile(path):
        return _decode(path.read_bytes())

    with zipfile.ZipFile(path) as archive:
        members = sorted(
            (info for info in archive.infolist() if not info.is_dir()),
            key=lambda info: (_zip_rank(info.filename), info.filename),
        )
        for info in members:
            if _zip_rank(info.filename) == 3:
                continue
            text = _decode(archive.read(info))
            if START in text:
                return text
    raise LogError(f"no probe start marker ({START!r}) found in {path}")


def _read_plain(path: str) -> str:
    if path == "-":
        return sys.stdin.read()
    return _decode(Path(path).read_bytes())


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    extract = commands.add_parser("extract", help="print the newest probe log")
    extract.add_argument("file", type=Path, help="bugreport ZIP/text or raw pstore console")
    extract.add_argument("--raw", action="store_true", help="do not redact serial numbers")

    redact = commands.add_parser("redact", help="redact serial numbers in text")
    redact.add_argument("file", nargs="?", default="-", help="text file, or stdin by default")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.command == "redact":
            sys.stdout.write(redact_serials(_read_plain(args.file)))
            return 0

        log, truncated = extract_probe_log(read_document(args.file))
        sys.stdout.write(log if args.raw else redact_serials(log))
        if truncated:
            print(f"tokay_log: probe log is truncated (no {END!r} marker)", file=sys.stderr)
        return 0
    except (LogError, OSError, zipfile.BadZipFile) as error:
        print(f"tokay_log: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
