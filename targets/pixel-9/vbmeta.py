#!/usr/bin/env python3
"""Make slot-A-only AVB metadata for an unlocked Pixel 9 installation.

    python3 targets/pixel-9/vbmeta.py STOCK_VBMETA.img OUT.img

The factory signature is verified before anything is written. The output keeps
all descriptors, rollback indices and release data, but uses algorithm NONE and
flags 3 (disable hashtree verification and image verification). This is for an
unlocked handset only; it does not make a custom image bootable on a locked one.
"""
from __future__ import annotations

import hashlib
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tools"))
import phone_image  # noqa: E402

HEADER = 256
FIELDS = ">2I2QI10QQ2I"
FLAGS_DISABLE_VERITY_AND_VERIFICATION = 3


def unlocked_vbmeta(stock: bytes) -> bytes:
    """Convert signed AVB metadata to unsigned, verification-disabled metadata.

    The auxiliary block moves down over the removed authentication block. Its
    contents and descriptor-relative offsets stay byte-for-byte unchanged.
    """
    if len(stock) < HEADER or stock[:4] != b"AVB0":
        raise ValueError("not a vbmeta image")
    fields = list(struct.unpack_from(FIELDS, stock, 4))
    major, minor, auth_size, aux_size, algorithm = fields[:5]
    if (major, minor) != (1, 0) or algorithm == 0:
        raise ValueError("expected signed AVB 1.0 metadata")
    auth_start = HEADER
    aux_start = auth_start + auth_size
    aux_end = aux_start + aux_size
    if aux_end > len(stock):
        raise ValueError("truncated vbmeta authentication or auxiliary block")
    auxiliary = stock[aux_start:aux_end]

    fields[2] = 0  # authentication block size
    fields[4] = 0  # AVB_ALGORITHM_TYPE_NONE
    fields[5:13] = [0] * 8  # hash, signature, public key and key metadata
    fields[16] = FLAGS_DISABLE_VERITY_AND_VERIFICATION
    header = b"AVB0" + struct.pack(FIELDS, *fields) + stock[128:HEADER]
    if len(header) != HEADER:
        raise AssertionError("bad AVB header size")
    output = header + auxiliary
    output += bytes(-len(output) % 4096)
    if len(output) > len(stock):
        raise ValueError("unlocked metadata does not fit the original image")
    return output + bytes(len(stock) - len(output))


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(f"usage: {argv[0]} STOCK_VBMETA.img OUT.img", file=sys.stderr)
        return 2
    source, destination = Path(argv[1]), Path(argv[2])
    stock = source.read_bytes()
    # Never turn an arbitrary or corrupt image into trusted installation input.
    phone_image.avb_verify(stock)
    output = unlocked_vbmeta(stock)
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(output)
    print(f"source sha256 {hashlib.sha256(stock).hexdigest()}")
    print(f"output sha256 {hashlib.sha256(output).hexdigest()}")
    print(f"wrote {destination} ({len(output)} bytes), algorithm NONE, flags 3")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
