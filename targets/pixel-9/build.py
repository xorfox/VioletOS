"""Build the VioletOS probe loader for the Pixel 9 (tokay) as an Android boot v4 image.

    python3 targets/pixel-9/build.py [--out DIR] [--hold-sec N] [--qemu]

Default output: build/sel4/tokay/boot.img, for a `fastboot boot` RAM trial on
an unlocked handset. Nothing in it is meant to be flashed. `--qemu` builds the
same loader for QEMU's `virt` machine (PL011 console, no ramoops) as
build/sel4/tokay/Image-qemu, for the smoke run in the README.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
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


def avb_hash_footer(image, partition_size, partition_name=b"boot", salt=None):
    """Append an unsigned Android Verified Boot hash footer, as
    `avbtool add_hash_footer --algorithm NONE` does, and pad to the partition's size.

    The Pixel 9 bootloader returns to Fastboot at once, without running the
    kernel, when a `fastboot boot` image has no footer, even when unlocked
    (handset, December 23, 2026). An unsigned footer is enough.
    """
    block = 4096
    image = image + bytes((-len(image)) % block)
    salt = hashlib.sha256(image).digest() if salt is None else salt
    digest = hashlib.sha256(salt + image).digest()
    # AvbHashDescriptor: tag 2, then the bytes that follow padded to 8.
    body = struct.pack(">Q32sIIII60x", len(image), b"sha256", len(partition_name), len(salt), len(digest), 0)
    body += partition_name + salt + digest
    body += bytes((-len(body)) % 8)
    descriptors = struct.pack(">QQ", 2, len(body)) + body
    aux = descriptors + bytes((-len(descriptors)) % 64)
    # AvbVBMetaImageHeader, 256 bytes: no signature, so every authentication
    # field is zero and the key fields sit, empty, after the descriptors.
    header = struct.pack(
        ">4sIIQQI10QQII48s80x", b"AVB0", 1, 0, 0, len(aux), 0,
        0, 0, 0, 0,                                       # hash and signature: offset, size
        len(descriptors), 0, len(descriptors), 0,         # public key and its metadata
        0, len(descriptors),                              # descriptors
        0, 0, 0, b"avbtool 1.3.0")
    vbmeta = header + aux
    footer = struct.pack(">4sIIQQQ28x", b"AVBf", 1, 0, len(image), len(image), len(vbmeta))
    if len(image) + len(vbmeta) + (-len(vbmeta)) % block + block > partition_size:
        raise ValueError(f"image {len(image):#x} does not fit a {partition_size:#x} partition with its footer")
    out = image + vbmeta + bytes(partition_size - len(image) - len(vbmeta) - len(footer)) + footer
    assert len(out) == partition_size
    return out


def pack_boot_v4(image_bytes, out_path):
    """Pack an uncompressed AArch64 Image, with no ramdisk, into Android boot v4
    with a verified-boot footer, sized as the handset's boot partition."""
    page = 4096
    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<I", hdr, 8, len(image_bytes))  # kernel_size
    struct.pack_into("<I", hdr, 12, 0)                # ramdisk_size
    struct.pack_into("<I", hdr, 20, 1584)             # header_size
    struct.pack_into("<I", hdr, 40, 4)                # header_version
    payload = bytes(hdr) + image_bytes + bytes((-len(image_bytes)) % page)
    out_path.write_bytes(avb_hash_footer(payload, TOKAY_BOOT_MAX_BYTES))
    return out_path


def build(out, hold_sec=5, qemu=False, stop_after=None, entry_hold=False,
          stage=False, kernel=None, root=None, initfs=None, console="ramoops",
          fastboot_reset=False, fastboot_log=False, usb=False, display_probe=False, touch_probe=False, handoff_only=False,
          touch_probe_marker=False, handoff_check="all", touch_probe_stage=5, touch_probe_enable_clock=False, ufs_probe=False,
          touch_probe_expect_timeout=False, touch_probe_enable_qch=False, touch_probe_enable_gates=False,
          touch_probe_mux_osc=False, touch_probe_config_spi=False, touch_probe_reset_gpio=False,
          touch_probe_read_rails=False, touch_probe_enable_rails=False,
          radio_probe=False, radio_probe_pcie=False, radio_report=None, report_base=20, report_const=None,
          radio_watchdog=False, radio_usb_attach=False, radio_no_watchdog_service=False):
    out.mkdir(parents=True, exist_ok=True)
    if usb and (qemu or stage):
        sys.exit("pixel-9: --usb currently supports only the on-handset probe")
    if ufs_probe and (qemu or stage or usb or display_probe or touch_probe):
        sys.exit("pixel-9: --ufs-probe is a standalone on-handset read-only probe")
    if radio_probe and (qemu or stage or usb or display_probe or touch_probe or ufs_probe):
        sys.exit("pixel-9: --radio-probe is a standalone on-handset read-only probe")
    if radio_probe_pcie and not radio_probe:
        sys.exit("pixel-9: --radio-probe-pcie requires --radio-probe")
    if radio_report and not radio_probe:
        sys.exit("pixel-9: --radio-report requires --radio-probe")
    if radio_report and radio_probe_pcie:
        sys.exit("pixel-9: --radio-report is a single register read; drop --radio-probe-pcie")
    if report_const is not None and radio_report:
        sys.exit("pixel-9: --report-const and --radio-report are alternatives")
    if display_probe and (qemu or stage or usb):
        sys.exit("pixel-9: --display-probe is a standalone on-handset probe")
    if touch_probe and (qemu or stage or usb):
        sys.exit("pixel-9: --touch-probe is a standalone on-handset probe")
    if handoff_only and not touch_probe:
        sys.exit("pixel-9: --handoff-only requires --touch-probe")
    if touch_probe_marker and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-marker requires the SPI --touch-probe")
    if handoff_check not in ("all", "cpu", "gic", "affinity", "modifier", "timer-redist", "timer-cpu", "timer-expiry", "timer-counter", "timer-program", "timer-tval", "timer-cval", "timer-ctl", "power-hsi0", "timer-setup", "timer-physical", "physical-program", "physical-expiry", "physical-pending", "qch-usi2", "timer-secure", "secure-pending", "gate-usi2", "mux-usi2", "config-usi2", "reset-usi2", "config-value"):
        sys.exit("pixel-9: unsupported --handoff-check")
    if handoff_check in ("timer-redist", "timer-cpu", "timer-expiry", "timer-counter", "timer-program", "timer-tval", "timer-cval", "timer-ctl", "timer-setup", "timer-physical", "physical-program", "physical-expiry", "physical-pending", "timer-secure", "secure-pending") and not handoff_only:
        sys.exit("pixel-9: timer handoff checks require --handoff-only")
    if touch_probe_stage not in range(0, 6) or (touch_probe_stage != 5 and handoff_only):
        sys.exit("pixel-9: --touch-probe-stage must be 0..5 and applies only to the SPI probe")
    if touch_probe_enable_clock and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-enable-clock requires the SPI --touch-probe")
    if touch_probe_expect_timeout and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-expect-timeout requires the SPI --touch-probe")
    if touch_probe_enable_qch and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-enable-qch requires the SPI --touch-probe")
    if touch_probe_enable_gates and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-enable-gates requires the SPI --touch-probe")
    if touch_probe_mux_osc and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-mux-osc requires the SPI --touch-probe")
    if touch_probe_config_spi and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-config-spi requires the SPI --touch-probe")
    if touch_probe_reset_gpio and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-reset-gpio requires the SPI --touch-probe")
    if touch_probe_read_rails and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-read-rails requires the SPI --touch-probe")
    if touch_probe_enable_rails and (not touch_probe or handoff_only):
        sys.exit("pixel-9: --touch-probe-enable-rails requires the SPI --touch-probe")
    if stage and (root is None or initfs is None):
        sys.exit("pixel-9: --stage needs --root ROOT.bin and --initfs INITFS.cpio")
    if stage and kernel is None:
        if qemu:
            sys.exit("pixel-9: --stage --qemu needs the qemu64 --kernel KERNEL.elf")
        from kernel import build_kernel as build_sel4_kernel
        kernel = build_sel4_kernel(out / "kernel-build", console=console, timeout_sec=hold_sec) / "kernel.elf"
    if stage:
        for name, path in (("kernel", kernel), ("root", root), ("initfs", initfs)):
            if path is None or not Path(path).is_file():
                sys.exit(f"pixel-9: staged {name} not found: {path}")
        (out / "payload.S").write_text(
            '.section .payload,"a"\n.balign 16\n'
            '.global kernel_elf,kernel_elf_end\n'
            f'kernel_elf: .incbin "{Path(kernel).resolve()}"\nkernel_elf_end:\n'
            '.balign 16\n.global root_bin,root_bin_end\n'
            f'root_bin: .incbin "{Path(root).resolve()}"\nroot_bin_end:\n'
            '.balign 16\n.global initfs_cpio,initfs_cpio_end\n'
            f'initfs_cpio: .incbin "{Path(initfs).resolve()}"\ninitfs_cpio_end:\n'
        )
    cc, ld, objcopy = find_tool("clang"), find_tool("ld.lld"), find_tool("llvm-objcopy")
    flags = [
        cc, "--target=aarch64-none-elf", "-march=armv8-a", "-mgeneral-regs-only", "-mstrict-align",
        "-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables", "-fno-pic", "-Wall", "-Wextra", "-Werror",
        f"-DTOKAY_HOLD_SEC={hold_sec}",
    ]
    if qemu:
        flags.append("-DTOKAY_QEMU")
    if entry_hold:
        flags.append("-DTOKAY_ENTRY_HOLD")
    if stop_after is not None:
        flags.append(f"-DTOKAY_STOP_AFTER={stop_after}")
    if stage:
        flags.append("-DTOKAY_STAGE")
    if os.environ.get("VIOLET_TOKAY_QUIET_FDT") == "1":
        flags.append("-DTOKAY_QUIET_FDT")
    if fastboot_reset or fastboot_log:
        flags.append("-DTOKAY_FASTBOOT_RESET")
    if fastboot_log:
        flags.append("-DTOKAY_FASTBOOT_LOG")
    if usb:
        flags.append("-DTOKAY_USB")
    if ufs_probe:
        flags.append("-DTOKAY_UFS_PROBE")
    if radio_probe:
        flags.append("-DTOKAY_RADIO_PROBE")
    if radio_probe_pcie:
        flags.append("-DTOKAY_RADIO_PCIE")
    if radio_report:
        address, shift, bits = radio_report
        flags += [
            "-DTOKAY_RADIO_REPORT",
            f"-DTOKAY_REPORT_ADDR={address:#x}ul",
            f"-DTOKAY_REPORT_SHIFT={shift}",
            f"-DTOKAY_REPORT_BITS={bits}",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if report_const is not None:
        flags += [
            "-DTOKAY_RADIO_REPORT",
            f"-DTOKAY_REPORT_CONST={report_const}",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if radio_watchdog:
        flags.append("-DTOKAY_RADIO_WATCHDOG")
    if radio_usb_attach:
        flags.append("-DTOKAY_RADIO_USB_ATTACH")
    if radio_no_watchdog_service:
        flags.append("-DTOKAY_RADIO_NO_WATCHDOG_SERVICE")
    if display_probe:
        flags.append("-DTOKAY_DISPLAY_PROBE")
    if touch_probe:
        flags.append("-DTOKAY_TOUCH_PROBE")
    if handoff_only:
        flags.append("-DTOKAY_HANDOFF_ONLY")
    if touch_probe_marker:
        flags.append("-DTOKAY_TOUCH_PROBE_MARKER")
    flags.append(f"-DTOKAY_HANDOFF_CHECK={ {'all': 0, 'cpu': 1, 'gic': 2, 'affinity': 3, 'modifier': 4, 'timer-redist': 5, 'timer-cpu': 6, 'timer-expiry': 7, 'timer-counter': 8, 'timer-program': 9, 'timer-tval': 10, 'timer-cval': 11, 'timer-ctl': 12, 'power-hsi0': 13, 'timer-setup': 14, 'timer-physical': 15, 'physical-program': 16, 'physical-expiry': 17, 'physical-pending': 18, 'qch-usi2': 19, 'timer-secure': 20, 'secure-pending': 21, 'gate-usi2': 22, 'mux-usi2': 23, 'config-usi2': 24, 'reset-usi2': 25, 'config-value': 26}[handoff_check] }")
    if handoff_check in ("timer-redist", "timer-cpu", "timer-expiry", "timer-counter", "timer-program", "timer-tval", "timer-cval", "timer-ctl", "timer-setup", "timer-physical", "physical-program", "physical-expiry", "physical-pending", "timer-secure", "secure-pending"):
        flags.append("-DTOKAY_TIMER_ONLY")
    flags.append(f"-DTOKAY_TOUCH_PROBE_STAGE={touch_probe_stage}")
    if touch_probe_enable_clock:
        flags.append("-DTOKAY_TOUCH_ENABLE_CLOCK")
    if touch_probe_expect_timeout:
        flags.append("-DTOKAY_TOUCH_EXPECT_TIMEOUT")
    if touch_probe_enable_qch:
        flags.append("-DTOKAY_TOUCH_ENABLE_QCH")
    if touch_probe_enable_gates:
        flags.append("-DTOKAY_TOUCH_ENABLE_GATES")
    if touch_probe_mux_osc:
        flags.append("-DTOKAY_TOUCH_MUX_OSC")
    if touch_probe_config_spi:
        flags.append("-DTOKAY_TOUCH_CONFIG_SPI")
    if touch_probe_reset_gpio:
        flags.append("-DTOKAY_TOUCH_RESET_GPIO")
    if touch_probe_read_rails:
        flags.append("-DTOKAY_TOUCH_READ_RAILS")
    if touch_probe_enable_rails:
        flags.append("-DTOKAY_TOUCH_ENABLE_RAILS")
    tag = "-qemu" if qemu else ""
    objects = []
    for source in ("loader/head.S", "loader/loader.c"):
        obj = out / (Path(source).stem + tag + ".o")
        subprocess.run([*flags, "-c", str(HERE / source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    if stage:
        payload_obj = out / "payload.o"
        subprocess.run([*flags, "-c", str(out / "payload.S"), "-o", str(payload_obj)], check=True)
        objects.append(str(payload_obj))
    elf, image = out / f"loader{tag}.elf", out / f"Image{tag}"
    subprocess.run([ld, "-z", "max-page-size=4096", "-T", str(HERE / "loader/link.ld"), *objects, "-o", str(elf)], check=True)
    if stage:
        symbols = subprocess.run([find_tool("llvm-nm"), str(elf)], capture_output=True, text=True, check=True).stdout
        if "stage_el1_main" not in symbols.split():
            sys.exit("pixel-9: optimized staged loader lost stage_el1_main; refusing a stub boot image")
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
        if stage:
            apps_out = out / "initfs.cpio"
            if Path(initfs).resolve() != apps_out.resolve():
                shutil.copyfile(initfs, apps_out)
            staging = 0x44000000
            plan = {
                "board": "qemu64", "image": image.name, "load": staging, "entry": staging,
                "cores": int(os.environ.get("VIOLET_CORES", "4")),
            }
            if os.environ.get("VIOLET_TOKAY_QEMU") == "1":
                plan["native_scaling"] = True
            (out / "qemu64.json").write_text(json.dumps(plan, indent=2) + "\n")
        print(f"tokay: built {image} ({len(data):,} bytes, extent {extent:#x}) for QEMU"
              f"{' staged' if stage else ''}")
        return image
    boot = pack_boot_v4(data, out / "boot.img")
    digest = hashlib.sha256(boot.read_bytes()).hexdigest()
    print(f"tokay: built {boot} ({boot.stat().st_size:,} bytes, loader {len(data):,} bytes, "
          f"extent {extent:#x}, hold {hold_sec} s, mode {'stage' if stage else 'probe'})\ntokay: sha256 {digest}")
    return boot


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--out", type=Path, default=REPO / "build/sel4/tokay")
    p.add_argument("--hold-sec", type=int, default=5, help="seconds to wait after the report before the reset")
    p.add_argument("--qemu", action="store_true", help="build for QEMU virt instead of the handset")
    p.add_argument("--entry-hold", action="store_true", help="wait ten seconds in the first instructions, then reset: shows whether the image runs at all")
    p.add_argument("--stop-after", type=int, help="hold ten seconds and reset at this checkpoint (loader.c), to bisect an early reset by timing")
    p.add_argument("--stage", action="store_true", help="stage seL4, root.bin and initfs instead of only probing")
    p.add_argument("--kernel", type=Path, help="kernel.elf to stage (default: build it with kernel.py)")
    p.add_argument("--root", type=Path, help="root-task binary (required with --stage)")
    p.add_argument("--initfs", type=Path, help="initfs CPIO (required with --stage)")
    p.add_argument("--console", choices=("ramoops", "uart"), default="ramoops")
    p.add_argument("--fastboot-reset", action="store_true", help="write reboot mode 0xfc before resetting")
    p.add_argument("--fastboot-log", action="store_true", help="also write a marker in the bootloader log at 0xfd800000")
    p.add_argument("--usb", action="store_true", help="expose the probe log over read-only DWC3 USB request 0x52")
    p.add_argument("--ufs-probe", action="store_true", help="read UFS host state, GPT and Android A/B metadata without writing storage")
    p.add_argument("--radio-probe", action="store_true", help="read the Wi-Fi and Bluetooth handoff state: pins, PMU, sysreg, S2MPU and the Bluetooth UART")
    p.add_argument("--radio-probe-pcie", action="store_true", help="with --radio-probe, also read the PCIe channel 1 root complex's own registers, which may be unclocked")
    p.add_argument("--radio-report", metavar="ADDR:SHIFT:BITS", help="with --radio-probe, read one register and report BITS of it from SHIFT through the length of the hold: the bootloader rewrites the ramoops console, so this is how a value reaches the Mac")
    p.add_argument("--report-base", type=int, default=20, help="seconds held before the reported value is added (default 20)")
    p.add_argument("--report-const", type=int, help="with --radio-probe, report this constant instead of reading a register: a calibration trial for the Mac's timing")
    p.add_argument("--radio-watchdog", action="store_true", help="with --radio-probe and --fastboot-reset, write the reboot mode and then reset with the watchdog instead of PSCI")
    p.add_argument("--radio-usb-attach", action="store_true", help="with --radio-probe, re-attach the USB gadget the bootloader left configured at the end of the hold, so the Mac sees the phone return immediately")
    p.add_argument("--radio-no-watchdog-service", action="store_true", help="with --radio-probe, hold without reloading the watchdogs: reloading them ended the trial at once on the handset")
    p.add_argument("--display-probe", action="store_true", help="paint into the bootloader's existing DPP framebuffer")
    p.add_argument("--touch-probe", action="store_true", help="send Synaptics IDENTIFY over SPI20 without reset or clock changes")
    p.add_argument("--handoff-only", action="store_true", help="with --touch-probe, check GIC/timer handoff state instead of SPI")
    p.add_argument("--touch-probe-marker", action="store_true", help="with --touch-probe, test the read-marker-prefixed command form")
    p.add_argument("--handoff-check", choices=("all", "cpu", "gic", "affinity", "modifier", "timer-redist", "timer-cpu", "timer-expiry", "timer-counter", "timer-program", "timer-tval", "timer-cval", "timer-ctl", "power-hsi0", "timer-setup", "timer-physical", "physical-program", "physical-expiry", "physical-pending", "qch-usi2", "timer-secure", "secure-pending", "gate-usi2", "mux-usi2", "config-usi2", "reset-usi2", "config-value"), default="all")
    p.add_argument("--touch-probe-stage", type=int, default=5, choices=range(0, 6))
    p.add_argument("--touch-probe-enable-clock", action="store_true", help="with --touch-probe, set only ENCLK_ENABLE and preserve the divider")
    p.add_argument("--touch-probe-expect-timeout", action="store_true", help="with --touch-probe, succeed only when the write reaches the RX timeout")
    p.add_argument("--touch-probe-enable-qch", action="store_true", help="with --touch-probe, enable the USI2 HSI0 QCH")
    p.add_argument("--touch-probe-enable-gates", action="store_true", help="with --touch-probe, force USI2 clock gates on")
    p.add_argument("--touch-probe-mux-osc", action="store_true", help="with --touch-probe, select OSCCLK_HSI0 for USI2")
    p.add_argument("--touch-probe-config-spi", action="store_true", help="with --touch-probe, select the USI SPI protocol and release its block reset")
    p.add_argument("--touch-probe-reset-gpio", action="store_true", help="with --touch-probe, pulse the touch controller's active-low gpp1-1 reset")
    p.add_argument("--touch-probe-read-rails", action="store_true", help="with --touch-probe, read LDO4/LDO25 through ACPM without changing them")
    p.add_argument("--touch-probe-enable-rails", action="store_true", help="with --touch-probe, enable LDO4/LDO25 through ACPM after reading them")
    args = p.parse_args()
    report = None
    if args.radio_report:
        try:
            address, shift, bits = args.radio_report.split(":")
            report = (int(address, 16), int(shift), int(bits))
        except ValueError:
            sys.exit("pixel-9: --radio-report takes ADDR:SHIFT:BITS, for example 0x155d0004:2:2")
        if not 1 <= report[2] <= 32 or not 0 <= report[1] < 32:
            sys.exit("pixel-9: --radio-report needs 1..32 bits and a shift below 32")
    build(args.out.resolve(), args.hold_sec, args.qemu, args.stop_after, args.entry_hold,
          args.stage, args.kernel, args.root, args.initfs, args.console,
          args.fastboot_reset, args.fastboot_log, args.usb, args.display_probe, args.touch_probe, args.handoff_only,
          args.touch_probe_marker, args.handoff_check, args.touch_probe_stage, args.touch_probe_enable_clock, args.ufs_probe,
          args.touch_probe_expect_timeout, args.touch_probe_enable_qch, args.touch_probe_enable_gates, args.touch_probe_mux_osc,
          args.touch_probe_config_spi, args.touch_probe_reset_gpio,
          args.touch_probe_read_rails, args.touch_probe_enable_rails,
          args.radio_probe, args.radio_probe_pcie, report, args.report_base, args.report_const,
          args.radio_watchdog, args.radio_usb_attach, args.radio_no_watchdog_service)


if __name__ == "__main__":
    main()
