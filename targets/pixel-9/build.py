"""Build the VioletOS probe loader for the Pixel 9 (tokay) as an Android boot v4 image.

    python3 targets/pixel-9/build.py [--out DIR] [--hold-sec N] [--qemu]

Default output: build/sel4/tokay/boot.img, for a `fastboot boot` RAM trial on
an unlocked handset. Nothing in it is meant to be flashed. `--qemu` builds the
same loader for QEMU's `virt` machine (PL011 console, no ramoops) as
build/sel4/tokay/Image-qemu, for the smoke run in the README.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
# The handset's boot partition is 64 MiB (fastboot getvar partition-size:boot_a).
TOKAY_BOOT_MAX_BYTES = 0x4000000

sys.path.insert(0, str(REPO / "tools"))
import violet_toolchain as tc  # noqa: E402


def find_tool(name):
    """An LLVM tool: the repository's usual search, then Homebrew's keg-only LLVM and lld."""
    found = tc.find_llvm_bin(name, repo=REPO)
    if found:
        return str(found)
    for prefix in ("/opt/homebrew/opt", "/usr/local/opt"):
        for keg in sorted(Path(prefix).glob("llvm*")) + sorted(Path(prefix).glob("lld*")):
            if (keg / "bin" / name).is_file():
                return str(keg / "bin" / name)
    sys.exit(f"pixel-9: {name} not found. Install the Android NDK (README, Prerequisites) "
             "or `brew install llvm lld`.")


def pack_boot_v4(image_bytes, out_path):
    """Pack an uncompressed AArch64 Image, with no ramdisk, into Android boot v4."""
    page = 4096
    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<I", hdr, 8, len(image_bytes))  # kernel_size
    struct.pack_into("<I", hdr, 12, 0)                # ramdisk_size
    struct.pack_into("<I", hdr, 20, 1584)             # header_size
    struct.pack_into("<I", hdr, 40, 4)                # header_version
    payload = bytes(hdr) + image_bytes + bytes((-len(image_bytes)) % page)
    if len(payload) > TOKAY_BOOT_MAX_BYTES:
        raise ValueError(f"boot.img {len(payload):#x} exceeds the 64 MiB boot partition")
    out_path.write_bytes(payload)
    return out_path


def build(out, hold_sec=5, qemu=False):
    out.mkdir(parents=True, exist_ok=True)
    cc, ld, objcopy = find_tool("clang"), find_tool("ld.lld"), find_tool("llvm-objcopy")
    flags = [
        cc, "--target=aarch64-none-elf", "-march=armv8-a", "-mgeneral-regs-only", "-mstrict-align",
        "-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables", "-fno-pic", "-Wall", "-Wextra", "-Werror",
        f"-DTOKAY_HOLD_SEC={hold_sec}",
    ]
    if qemu:
        flags.append("-DTOKAY_QEMU")
    tag = "-qemu" if qemu else ""
    objects = []
    for source in ("loader/head.S", "loader/loader.c"):
        obj = out / (Path(source).stem + tag + ".o")
        subprocess.run([*flags, "-c", str(HERE / source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    elf, image = out / f"loader{tag}.elf", out / f"Image{tag}"
    subprocess.run([ld, "-z", "max-page-size=4096", "-T", str(HERE / "loader/link.ld"), *objects, "-o", str(elf)], check=True)
    subprocess.run([objcopy, "-O", "binary", str(elf), str(image)], check=True)
    data = image.read_bytes()
    if data[0x38:0x3c] != b"ARM\x64":
        sys.exit("pixel-9: loader Image is missing the ARM64 magic")
    extent, = struct.unpack_from("<Q", data, 16)
    # The loader is linked at 0 and must run wherever it is placed: the image
    # may not carry any address that would need relocating.
    relocs = subprocess.run([find_tool("llvm-readelf"), "-r", str(elf)], capture_output=True, text=True, check=True).stdout
    if "R_AARCH64_" in relocs:
        sys.exit("pixel-9: the loader has dynamic relocations and is not position independent")
    if qemu:
        print(f"tokay: built {image} ({len(data):,} bytes, extent {extent:#x}) for QEMU")
        return image
    boot = pack_boot_v4(data, out / "boot.img")
    digest = hashlib.sha256(boot.read_bytes()).hexdigest()
    print(f"tokay: built {boot} ({boot.stat().st_size:,} bytes, loader {len(data):,} bytes, "
          f"extent {extent:#x}, hold {hold_sec} s)\ntokay: sha256 {digest}")
    return boot


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--out", type=Path, default=REPO / "build/sel4/tokay")
    p.add_argument("--hold-sec", type=int, default=5, help="seconds to wait after the report before the reset")
    p.add_argument("--qemu", action="store_true", help="build for QEMU virt instead of the handset")
    args = p.parse_args()
    build(args.out.resolve(), args.hold_sec, args.qemu)


if __name__ == "__main__":
    main()
