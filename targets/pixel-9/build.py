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


def process_nvram_vars(data):
    """The driver's process_nvram_vars (bcmutils.c): a buffer of "<var>=<value>\n"
    lines becomes NUL-separated entries, with carriage returns, empty lines and
    comment lines removed, padded to a multiple of four with NULs."""
    out = bytearray()
    find_newline = False
    column = 0
    for byte in data:
        if byte == 0x0D:
            continue
        if find_newline and byte != 0x0A:
            continue
        find_newline = False
        if byte == 0x23:          # '#': the rest of the line is a comment
            find_newline = True
            continue
        if byte == 0x0A:
            if column == 0:
                continue
            out.append(0)
            column = 0
            continue
        out.append(byte)
        column += 1
    length = len(out)
    if length % 4:
        pad = 4 - length % 4
        if pad and length + pad <= len(data):
            length += pad
    while len(out) < length:
        out.append(0)
    return bytes(out)


def build(out, hold_sec=5, qemu=False, stop_after=None, entry_hold=False,
          stage=False, kernel=None, root=None, initfs=None, console="ramoops",
          fastboot_reset=False, fastboot_log=False, usb=False, display_probe=False, touch_probe=False, handoff_only=False,
          touch_probe_marker=False, handoff_check="all", touch_probe_stage=5, touch_probe_enable_clock=False, ufs_probe=False,
          touch_probe_expect_timeout=False, touch_probe_enable_qch=False, touch_probe_enable_gates=False,
          touch_probe_mux_osc=False, touch_probe_config_spi=False, touch_probe_reset_gpio=False,
          touch_probe_read_rails=False, touch_probe_enable_rails=False,
          radio_probe=False, radio_probe_pcie=False, radio_report=None, report_base=20, report_const=None,
          radio_watchdog=False, radio_usb_attach=False, radio_no_watchdog_service=False,
          radio_disarm_watchdog=False, report_time=False, report_delay=0, no_display=False,
          report_scale=1, report_chunk=None,
          bt_bringup=False, bt_baud_rate=24576000, bt_rts=False, bt_field=None, bt_nibble=0, bt_sweep=False,
          bt_power_cycle=False, bt_sweep_const=None, bt_diag=False, bt_sweep_pair=None, bt_raw=False,
          bt_clocks=False, bt_patch=None, bt_patch_baud=4000000, bt_init_baud=115200,
          bt_baud_sweep=False, bt_divider=None, bt_no_power_cycle=False, bt_power_sweep=False,
          bt_sweep_minidriver=False, bt_line=False, bt_pulse_sweep=False, bt_dbo_old=False, bt_afc=False,
          bt_old_pins=False,
          bt_resets=4, bt_attempts=3, bt_attempt_gap_us=0, bt_deep_off=False, bt_strap_sweep=False, bt_aoc_off=False,
          wifi_bringup=False, wifi_stage=1, wifi_field=None,
          wifi_clocks=False, wifi_force_clocks=False, wifi_rc=False, wifi_stop_after=0,
          wifi_link_once=False, wifi_link_delay_us=50000, wifi_perst_delay_us=15000,
          wifi_regon_delay_us=10000, wifi_endpoint_byte=None, wifi_bar=None, wifi_mem=False, wifi_atu_scan=False, wifi_bar_check=False, wifi_bp_reg=None, wifi_bp_word=None, wifi_bp_byte=0, wifi_bp_scan=False, wifi_win_scan=False, wifi_bp_map=False, wifi_erom=False, bt_patch_first=False, bt_patch_probe=None, bt_pins=False,
          radio_unmasked=False, bt_after_wifi=False, aoc_scan=False, aoc_efw=False, aoc_efw_stage=4, aoc_efw_scan=262144,
          aoc_efw_no_translate=False, aoc_efw_s2mpu=False, aoc_nanoapp=None,
          aoc_efw_union=6, aoc_efw_cal=None, aoc_efw_ctrl=None, aoc_efw_chunk=0,
          aoc_fw=None, usb_report=False, usb_report_mode=False, usb_report_value=False,
          radio_usb_log=0, wifi_asr=False, wifi_download=False, wifi_erom_walk=False, wifi_release_steps=None, wifi_stop_at=None, wifi_dmp_no_verify=False, wifi_no_wrapper_reset=False,
          wifi_no_dance=False, wifi_soft_reset=False, wifi_reset_all_interfaces=False,
          wifi_quiet_seconds=None, wifi_after_quiet=None, wifi_quiet_poll=False,
          wifi_quiet_poll_memory=False, wifi_preset_window=False, wifi_no_srpwr_all=False,
          wifi_arm_dmpctrl=None,
          wifi_firmware=None, wifi_nvram=None, wifi_ram_base=0x2a0000, wifi_ram_size=0x320000):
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
    if bt_bringup and not radio_probe:
        sys.exit("pixel-9: --bt-bringup requires --radio-probe")
    if bt_bringup and (radio_report or (wifi_bringup and not bt_after_wifi)):
        sys.exit("pixel-9: --bt-bringup reports its own outcome; drop the other report options")
    # --report-const stays allowed with a bring-up: the loader runs the whole
    # path and then reports the constant, which is how a trial's own running
    # time and the Mac's timing are calibrated.
    if bt_patch_first and not bt_patch:
        sys.exit("pixel-9: --bt-patch-first needs --bt-patch: there is nothing to download")
    if bt_patch_probe is not None and not bt_patch:
        sys.exit("pixel-9: --bt-patch-probe needs --bt-patch: there is nothing to download")
    if bt_field and not bt_bringup:
        sys.exit("pixel-9: --bt-field requires --bt-bringup")
    if wifi_bringup and not radio_probe:
        sys.exit("pixel-9: --wifi-bringup requires --radio-probe")
    if wifi_bringup and radio_report:
        sys.exit("pixel-9: --wifi-bringup reports its own outcome; drop the other report options")
    if wifi_field and not wifi_bringup:
        sys.exit("pixel-9: --wifi-field requires --wifi-bringup")
    if report_chunk is not None and not (radio_report or report_const is not None or bt_bringup or wifi_bringup):
        sys.exit("pixel-9: --report-chunk needs something to report")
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
    if os.environ.get("VIOLET_TOKAY_STARTUP_CAL") == "1":
        # The loader writes a known value where the Supervisor's startup
        # checkpoint lives, before the hand-off, so a probe read-back proves the
        # channel and the address. stage.c is the loader's, so this is a loader
        # define and not one of system.py's supervisor defines.
        pa = os.environ.get("VIOLET_TOKAY_STARTUP_CAL_PA", "0xa0641770")
        flags.append("-DTOKAY_STARTUP_CAL=1")
        flags.append(f"-DTOKAY_STARTUP_CAL_PA={pa}ul")
    if fastboot_log:
        flags.append("-DTOKAY_FASTBOOT_LOG")
    if os.environ.get("VIOLET_TOKAY_REBOOT_CAL") == "1":
        flags.append("-DTOKAY_REBOOT_CAL=1")
    if usb:
        flags.append("-DTOKAY_USB")
    if ufs_probe:
        flags.append("-DTOKAY_UFS_PROBE")
    if radio_probe:
        flags.append("-DTOKAY_RADIO_PROBE")
        # These belong to the radio probe as a whole, not to the Bluetooth
        # bring-up: inside that block they did nothing without --bt-bringup.
        if radio_unmasked:
            flags.append("-DTOKAY_RADIO_UNMASKED")
        if aoc_scan:
            flags.append("-DTOKAY_AOC_SCAN")
        if aoc_efw:
            flags.append("-DTOKAY_AOC_EFW")
            flags.append(f"-DTOKAY_AOC_EFW_STAGE={aoc_efw_stage}")
            flags.append(f"-DTOKAY_AOC_EFW_SCAN={aoc_efw_scan}ul")
            if aoc_efw_no_translate:
                flags.append("-DTOKAY_AOC_EFW_NO_TRANSLATE")
            if aoc_efw_s2mpu:
                flags.append("-DTOKAY_AOC_EFW_S2MPU")
            if aoc_nanoapp:
                flags.append("-DTOKAY_AOC_NANOAPP")
            flags.append(f"-DTOKAY_AOC_EFW_UNION={aoc_efw_union}u")
            if aoc_efw_cal is not None:
                flags.append(f"-DTOKAY_AOC_EFW_CAL={aoc_efw_cal}")
            if aoc_efw_ctrl is not None:
                flags.append(f"-DTOKAY_AOC_EFW_CTRL={aoc_efw_ctrl}ul")
            flags.append(f"-DTOKAY_AOC_EFW_CHUNK={aoc_efw_chunk}")
            if aoc_fw:
                flags.append("-DTOKAY_AOC_FW")
            # The loader runs with an identity mapping, so a wide scan can read
            # the words directly; the host test has nothing mapped there.
            flags.append("-DTOKAY_AOC_EFW_FAST_SCAN")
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
        # With a bring-up this keeps the bring-up's own defines and only adds the
        # constant, so the trial runs the whole path and reports a known value.
        flags += [
            "-DTOKAY_RADIO_REPORT",
            f"-DTOKAY_REPORT_CONST={report_const}",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if usb_report_value:
        flags += ["-DTOKAY_USB_REPORT_VALUE", f"-DTOKAY_USB_REPORT_BASE={report_base}"]
    if radio_watchdog:
        flags.append("-DTOKAY_RADIO_WATCHDOG")
    if radio_usb_attach:
        flags.append("-DTOKAY_RADIO_USB_ATTACH")
    if usb_report_mode:
        flags += [
            "-DTOKAY_USB_REPORT_MODE",
            "-DTOKAY_RADIO_REPORT",
            "-DTOKAY_REPORT_ADDR=0ul",
            "-DTOKAY_REPORT_SHIFT=0",
            "-DTOKAY_REPORT_BITS=1",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if radio_usb_log:
        # The text channel: after the value's hold the loader brings the
        # read-only gadget up and serves its log for this many seconds.
        flags += ["-DTOKAY_USB", "-DTOKAY_RADIO_USB_LOG",
                  f"-DTOKAY_RADIO_USB_LOG_SEC={radio_usb_log}"]
    if usb_report:
        # The USB report goes out through the same length-of-hold channel as the
        # bring-ups: without these the loader falls back to the plain probe.
        flags += [
            "-DTOKAY_USB_REPORT",
            "-DTOKAY_RADIO_REPORT",
            "-DTOKAY_REPORT_ADDR=0ul",
            "-DTOKAY_REPORT_SHIFT=0",
            "-DTOKAY_REPORT_BITS=1",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if radio_no_watchdog_service:
        flags.append("-DTOKAY_RADIO_NO_WATCHDOG_SERVICE")
    if no_display:
        flags.append("-DTOKAY_NO_DISPLAY")
    if radio_disarm_watchdog:
        flags.append("-DTOKAY_RADIO_DISARM_WATCHDOG")
    if report_time:
        flags.append("-DTOKAY_REPORT_TIME")
    if report_delay:
        flags.append(f"-DTOKAY_REPORT_DELAY={report_delay}")
    if radio_report or report_const is not None or bt_bringup or wifi_bringup or aoc_efw or aoc_scan:
        # The hold is base plus scale times the value, so a coarse scale
        # absorbs the occasional early return. A chunk is only defined when one
        # was asked for, because defining it as zero would mask every report
        # to two bits.
        flags.append(f"-DTOKAY_REPORT_SCALE={report_scale}")
        if report_chunk is not None:
            flags.append(f"-DTOKAY_REPORT_CHUNK={report_chunk}")
    if aoc_efw or aoc_scan:
        # The coprocessor modes report through the same path as the bring-ups:
        # without these the loader falls back to the plain radio probe and the
        # client never runs.
        flags += [
            "-DTOKAY_RADIO_REPORT",
            "-DTOKAY_REPORT_ADDR=0ul",
            "-DTOKAY_REPORT_SHIFT=0",
            "-DTOKAY_REPORT_BITS=1",
            f"-DTOKAY_REPORT_BASE={report_base}",
        ]
    if bt_bringup:
        flags += [
            "-DTOKAY_RADIO_REPORT",
            "-DTOKAY_REPORT_ADDR=0ul",
            "-DTOKAY_REPORT_SHIFT=0",
            "-DTOKAY_REPORT_BITS=1",
            f"-DTOKAY_REPORT_BASE={report_base}",
            "-DTOKAY_BT_BRINGUP",
            f"-DTOKAY_BT_BAUD_RATE={bt_baud_rate}ull",
            f"-DTOKAY_BT_RTS={1 if bt_rts else 0}",
            f"-DTOKAY_BT_BAUD={bt_init_baud}u",
        ]
        if bt_sweep:
            flags.append("-DTOKAY_BT_SWEEP")
        if bt_power_cycle:
            flags.append("-DTOKAY_BT_POWER_CYCLE")
        if bt_sweep_const is not None:
            flags.append(f"-DTOKAY_BT_SWEEP_CONST={bt_sweep_const}")
        if bt_diag:
            flags.append("-DTOKAY_BT_DIAG")
        if bt_raw:
            flags.append("-DTOKAY_BT_RAW")
        if bt_clocks:
            flags.append("-DTOKAY_BT_CLOCKS")
        if bt_baud_sweep:
            flags.append("-DTOKAY_BT_BAUD_SWEEP")
        if bt_power_sweep:
            flags.append("-DTOKAY_BT_POWER_SWEEP")
        if bt_sweep_minidriver:
            flags.append("-DTOKAY_BT_SWEEP_MINIDRIVER")
        if bt_line:
            flags.append("-DTOKAY_BT_LINE")
        if bt_pulse_sweep:
            flags.append("-DTOKAY_BT_PULSE_SWEEP")
        if bt_after_wifi:
            flags.append("-DTOKAY_BT_AFTER_WIFI")
        if bt_dbo_old:
            flags.append("-DTOKAY_BT_DBO_OLD")
        if bt_patch_first:
            flags.append("-DTOKAY_BT_PATCH_FIRST")
        if bt_patch_probe is not None:
            flags.append(f"-DTOKAY_BT_PATCH_PROBE={bt_patch_probe}")
        if bt_pins:
            flags.append("-DTOKAY_BT_PINS")
        if bt_old_pins:
            flags.append("-DTOKAY_BT_OLD_PINS")
        if bt_afc:
            flags.append("-DTOKAY_BT_AFC")
        if bt_resets != 4:
            flags.append(f"-DTOKAY_BT_RESETS={bt_resets}")
        if bt_attempts != 3:
            flags.append(f"-DTOKAY_BT_ATTEMPTS={bt_attempts}")
        if bt_attempt_gap_us:
            flags.append(f"-DTOKAY_BT_ATTEMPT_GAP_US={bt_attempt_gap_us}ull")
        if bt_deep_off:
            flags.append("-DTOKAY_BT_DEEP_OFF")
        if bt_strap_sweep:
            flags.append("-DTOKAY_BT_STRAP_SWEEP")
        if bt_aoc_off:
            flags.append("-DTOKAY_BT_AOC_OFF")
        if bt_no_power_cycle:
            flags.append("-DTOKAY_BT_NO_POWER_CYCLE")
        if bt_divider is not None:
            flags.append(f"-DTOKAY_BT_DIVIDER={bt_divider}u")
        if bt_patch:
            flags += ["-DTOKAY_BT_PATCH", f"-DTOKAY_BT_PATCH_BAUD={bt_patch_baud}ull"]
        if bt_sweep_pair is not None:
            flags.append(f"-DTOKAY_BT_SWEEP_PAIR={bt_sweep_pair}")
        if bt_field:
            number = {"chip": 1, "version": 2, "address": 3}[bt_field]
            flags += [f"-DTOKAY_BT_FIELD={number}", f"-DTOKAY_BT_NIBBLE={bt_nibble}"]
    if wifi_bringup:
        flags += [
            "-DTOKAY_RADIO_REPORT",
            "-DTOKAY_REPORT_ADDR=0ul",
            "-DTOKAY_REPORT_SHIFT=0",
            "-DTOKAY_REPORT_BITS=1",
            f"-DTOKAY_REPORT_BASE={report_base}",
            "-DTOKAY_WIFI_BRINGUP",
            f"-DTOKAY_WIFI_STAGE={wifi_stage}",
        ]
        if wifi_field:
            address, shift, bits = wifi_field
            flags += ["-DTOKAY_WIFI_FIELD",
                      f"-DTOKAY_WIFI_FIELD_ADDR={address:#x}ul",
                      f"-DTOKAY_WIFI_FIELD_SHIFT={shift}",
                      f"-DTOKAY_WIFI_FIELD_BITS={bits}"]
        if wifi_clocks:
            flags.append("-DTOKAY_WIFI_CLOCKS")
        if wifi_rc:
            flags.append("-DTOKAY_WIFI_RC")
        if wifi_stop_after:
            flags.append(f"-DTOKAY_WIFI_STOP_AFTER={wifi_stop_after}")
        if wifi_link_once:
            flags += ["-DTOKAY_WIFI_LINK_ONCE", f"-DTOKAY_WIFI_LINK_DELAY_US={wifi_link_delay_us}ull"]
        if wifi_perst_delay_us != 15000:
            flags.append(f"-DTOKAY_WIFI_PERST_DELAY_US={wifi_perst_delay_us}ull")
        if wifi_regon_delay_us != 10000:
            flags.append(f"-DTOKAY_WIFI_REGON_DELAY_US={wifi_regon_delay_us}ull")
        if wifi_endpoint_byte is not None:
            flags += ["-DTOKAY_WIFI_ENDPOINT", f"-DTOKAY_WIFI_ENDPOINT_BYTE={wifi_endpoint_byte}"]
        if wifi_bar is not None:
            flags.append(f"-DTOKAY_WIFI_BAR={wifi_bar}")
        if wifi_mem:
            flags.append("-DTOKAY_WIFI_MEM")
        if wifi_atu_scan:
            flags.append("-DTOKAY_WIFI_ATU_SCAN")
        if wifi_bp_word is not None:
            flags += [f"-DTOKAY_WIFI_BP_WORD={wifi_bp_word}", f"-DTOKAY_WIFI_BP_BYTE={wifi_bp_byte}"]
        if wifi_bp_reg is not None:
            flags += [f"-DTOKAY_WIFI_BP_REG={wifi_bp_reg}", f"-DTOKAY_WIFI_BP_BYTE={wifi_bp_byte}"]
        if wifi_bar_check:
            flags.append("-DTOKAY_WIFI_BAR_CHECK")
        if wifi_bp_scan:
            flags.append("-DTOKAY_WIFI_BP_SCAN")
        if wifi_win_scan:
            flags.append("-DTOKAY_WIFI_WIN_SCAN")
        if wifi_bp_map:
            flags.append("-DTOKAY_WIFI_BP_MAP")
        if wifi_erom:
            flags.append("-DTOKAY_WIFI_EROM")
        if wifi_asr:
            flags.append("-DTOKAY_WIFI_ASR")
        if wifi_download:
            # Without --wifi-arm-dmpctrl the probe walks the chip's EROM itself.
            flags.append("-DTOKAY_WIFI_DOWNLOAD")
            if wifi_arm_dmpctrl is not None:
                flags.append(f"-DTOKAY_WIFI_ARM_DMPCTRL={wifi_arm_dmpctrl:#x}ull")
        if wifi_erom_walk:
            flags.append("-DTOKAY_WIFI_EROM_WALK")
        if wifi_release_steps is not None:
            flags.append(f"-DTOKAY_WIFI_RELEASE_STEPS={wifi_release_steps}")
        if wifi_stop_at is not None:
            flags.append(f"-DTOKAY_WIFI_STOP_AT={wifi_stop_at}")
        if wifi_dmp_no_verify:
            flags.append("-DTOKAY_WIFI_DMP_NO_VERIFY")
        if wifi_no_wrapper_reset:
            flags.append("-DTOKAY_WIFI_NO_WRAPPER_RESET")
        if wifi_no_dance:
            flags.append("-DTOKAY_WIFI_NO_DANCE")
        if wifi_soft_reset:
            flags.append("-DTOKAY_WIFI_SOFT_RESET")
        if wifi_reset_all_interfaces:
            flags.append("-DTOKAY_WIFI_RESET_ALL_INTERFACES")
        if wifi_quiet_seconds is not None:
            flags.append(f"-DTOKAY_WIFI_QUIET_SECONDS={wifi_quiet_seconds}")
        if wifi_after_quiet is not None:
            flags.append(f"-DTOKAY_WIFI_AFTER_QUIET={wifi_after_quiet}")
        if wifi_no_srpwr_all:
            flags.append("-DTOKAY_WIFI_NO_SRPWR_ALL")
        if wifi_quiet_poll:
            if wifi_quiet_poll_memory:
                flags.append("-DTOKAY_WIFI_QUIET_POLL_MEMORY")
            flags.append("-DTOKAY_WIFI_QUIET_POLL")
        if wifi_preset_window:
            flags.append("-DTOKAY_WIFI_PRESET_WINDOW")
        if wifi_asr or wifi_download or wifi_erom_walk:
            flags += [f"-DWIFI_RAM_BASE={wifi_ram_base:#x}u", f"-DWIFI_RAM_SIZE={wifi_ram_size:#x}u"]
        if wifi_force_clocks:
            flags.append("-DTOKAY_WIFI_FORCE_CLOCKS")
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
    if aoc_fw:
        firmware = Path(aoc_fw).resolve()
        if not firmware.is_file():
            sys.exit(f"pixel-9: --aoc-fw file not found: {firmware}")
        (out / "aocfw.S").write_text(
            '.section .rodata\n.balign 8\n'
            '.global aoc_fw_start,aoc_fw_size\n'
            f'aoc_fw_size:\n.word {firmware.stat().st_size}\n'
            'aoc_fw_start:\n'
            f'.incbin "{firmware}"\n')
        aocfw_obj = out / "aocfw.o"
        subprocess.run([*flags, "-c", str(out / "aocfw.S"), "-o", str(aocfw_obj)], check=True)
        objects.append(str(aocfw_obj))
    if wifi_firmware:
        firmware = Path(wifi_firmware).resolve()
        if not firmware.is_file():
            sys.exit(f"pixel-9: --wifi-firmware file not found: {firmware}")
        (out / "wififw.S").write_text(
            '.section .rodata\n.balign 8\n'
            '.global tokay_wifi_fw_start,tokay_wifi_fw_size\n'
            f'tokay_wifi_fw_size:\n.word {firmware.stat().st_size}\n'
            'tokay_wifi_fw_start:\n'
            f'.incbin "{firmware}"\n')
        wififw_obj = out / "wififw.o"
        subprocess.run([*flags, "-c", str(out / "wififw.S"), "-o", str(wififw_obj)], check=True)
        objects.append(str(wififw_obj))
    if wifi_nvram:
        nvram = Path(wifi_nvram).resolve()
        if not nvram.is_file():
            sys.exit(f"pixel-9: --wifi-nvram file not found: {nvram}")
        # The firmware is given the file the way the driver gives it: the last
        # byte is zeroed and process_nvram_vars turns the lines into
        # NUL-separated entries. A raw cal file, newlines and comments and all,
        # leaves the firmware unable to find a single variable.
        raw = bytearray(nvram.read_bytes())
        if raw:
            raw[-1] = 0
        processed = process_nvram_vars(bytes(raw))
        nvram = out / "wifinv.bin"
        nvram.write_bytes(processed)
        print(f"tokay: nvram {len(raw):,} bytes processed into {len(processed):,} bytes")
        (out / "wifinv.S").write_text(
            '.section .rodata\n.balign 8\n'
            '.global tokay_wifi_nv_start,tokay_wifi_nv_size\n'
            f'tokay_wifi_nv_size:\n.word {nvram.stat().st_size}\n'
            'tokay_wifi_nv_start:\n'
            f'.incbin "{nvram}"\n')
        wifinv_obj = out / "wifinv.o"
        subprocess.run([*flags, "-c", str(out / "wifinv.S"), "-o", str(wifinv_obj)], check=True)
        objects.append(str(wifinv_obj))
    if aoc_nanoapp:
        nanoapp = Path(aoc_nanoapp).resolve()
        if not nanoapp.is_file():
            sys.exit(f"pixel-9: --aoc-nanoapp file not found: {nanoapp}")
        (out / "nanoapp.S").write_text(
            '.section .rodata\n.balign 8\n'
            '.global aoc_nanoapp_start,aoc_nanoapp_size\n'
            f'aoc_nanoapp_size:\n.word {nanoapp.stat().st_size}\n'
            'aoc_nanoapp_start:\n'
            f'.incbin "{nanoapp}"\n')
        nanoapp_obj = out / "nanoapp.o"
        subprocess.run([*flags, "-c", str(out / "nanoapp.S"), "-o", str(nanoapp_obj)], check=True)
        objects.append(str(nanoapp_obj))
    if bt_patch:
        patch = Path(bt_patch).resolve()
        if not patch.is_file():
            sys.exit(f"pixel-9: --bt-patch file not found: {patch}")
        # The length word goes first: a patch file's length is not a multiple of
        # four, and a word after it would sit at an unaligned address.
        (out / "patch.S").write_text(
            '.section .rodata\n.balign 8\n'
            '.global bt_patch_start,bt_patch_size\n'
            f'bt_patch_size:\n.word {patch.stat().st_size}\n'
            'bt_patch_start:\n'
            f'.incbin "{patch}"\n')
        patch_obj = out / "patch.o"
        subprocess.run([*flags, "-c", str(out / "patch.S"), "-o", str(patch_obj)], check=True)
        objects.append(str(patch_obj))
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
    p.add_argument("--radio-usb-log", type=int, nargs="?", const=20, default=0,
                   help="with --radio-probe, serve the loader's log over the read-only USB gadget (1209:0002, "
                        "request 0x52) for this many seconds after the value's hold; read it with "
                        "targets/pixel-9/log_trial.py (default 20 s)")
    p.add_argument("--usb-report-value", action="store_true",
                   help="with --usb, report the bring-up's stopping step, or 32 plus the controller's mode")
    p.add_argument("--usb-report-mode", action="store_true",
                   help="with --radio-probe, report the USB controller's mode, halt, speed and endpoints")
    p.add_argument("--usb-report", action="store_true",
                   help="with --radio-probe, report what the USB controller the bootloader left can do, after re-attaching it")
    p.add_argument("--radio-usb-attach", action="store_true", help="with --radio-probe, re-attach the USB gadget the bootloader left configured at the end of the hold, so the Mac sees the phone return immediately")
    p.add_argument("--no-display", action="store_true",
                   help="do not draw the log on the bootloader framebuffer: drawing a line costs more than the "
                        "exchange it reports on, and a trial's length is the only channel back")
    p.add_argument("--report-delay", type=int, default=0,
                   help="with --radio-probe, spend this many seconds inside the report before it runs: a "
                        "calibration aid for the trial's make-up of the report's own time")
    p.add_argument("--report-time", action="store_true",
                   help="with --radio-probe, report how long the report function ran, in seconds (capped at 15), "
                        "instead of what it found: with a base of 1 the trial's length is that plus one")
    p.add_argument("--radio-disarm-watchdog", action="store_true",
                   help="with --radio-probe, stop the watchdogs the bootloader left armed before the report runs, "
                        "so a long report is not cut short; the trial still ends through the watchdog")
    p.add_argument("--radio-no-watchdog-service", action="store_true", help="with --radio-probe, hold without reloading the watchdogs: reloading them ended the trial at once on the handset")
    p.add_argument("--report-scale", type=int, default=1,
                   help="seconds added per unit of the reported value (default 1); eight absorbs the occasional "
                        "four-second early return")
    p.add_argument("--report-chunk", type=int,
                   help="report bits 2*N and 2*N+1 of the value instead of all of it, so a scale of eight fits "
                        "under the thirty seconds the watchdog the bootloader leaves armed allows")
    p.add_argument("--bt-bringup", action="store_true", help="with --radio-probe, power the Bluetooth controller, select UART in its USI block, configure UART18 and speak HCI to it; the outcome is reported through the hold")
    p.add_argument("--bt-baud-rate", type=int, default=24576000, help="the clock rate behind UART18, from which the divisors are computed (default 24576000)")
    p.add_argument("--bt-rts", action="store_true", help="assert RTS during the bring-up")
    p.add_argument("--bt-sweep", action="store_true", help="with --bt-bringup, try twelve candidate clock rates in one trial and report the one that answered HCI Reset")
    p.add_argument("--bt-sweep-pair", type=int,
                   help="with --bt-bringup, try the two rates at 2*N and 2*N+1 with both fraction encodings and "
                        "report which one answered: 0 neither, 1 the first, 2 the second")
    p.add_argument("--bt-init-baud", type=int, default=115200,
                   help="the speed to speak first (default 115200); a controller left powered by an earlier "
                        "trial keeps the speed it was switched to")
    p.add_argument("--bt-patch", type=Path,
                   help="with --bt-bringup, a Broadcom .hcd patch to download after the chip id, at --bt-patch-baud")
    p.add_argument("--bt-patch-baud", type=int, default=4000000,
                   help="the speed to switch to before the patch (default 4000000, which is the speed "
                        "/vendor/etc/bluetooth/firmware_config.json asks the controller for)")
    p.add_argument("--bt-aoc-off", action="store_true",
                   help="with --bt-bringup, clear the always-on coprocessor's power domain (pd-aoc at 0x15462280) "
                        "before the bring-up, so the controller's own UART is not behind the offload")
    p.add_argument("--bt-strap-sweep", action="store_true",
                   help="with --bt-bringup, park a transport strap (host wake low or high, the flip-flop low, "
                        "device wake low) across the power-on and report the variant that answered HCI Reset")
    p.add_argument("--bt-deep-off", action="store_true",
                   help="with --bt-bringup, hold REG_ON and DEV_WAKE low and the flip-flop pulsed for milliseconds "
                        "before each power-on, so a chip an earlier trial left running really loses its rail")
    p.add_argument("--bt-attempts", type=int, default=3,
                   help="with --bt-bringup, how many power cycles to try before giving up (default 3; the stock "
                        "stack retries about ten)")
    p.add_argument("--bt-attempt-gap-us", type=int, default=0,
                   help="with --bt-bringup, how long to wait between power cycles (default 0; the stock stack "
                        "retries seconds apart)")
    p.add_argument("--bt-resets", type=int, default=4,
                   help="with --bt-bringup, how many HCI Resets to send inside one power cycle (default 4): a "
                        "controller can lose the first command after it powers on")
    p.add_argument("--bt-afc", action="store_true",
                   help="with --bt-bringup, set the UART's auto-flow-control bit: the stock host driver refuses to "
                        "open this port without flow control, and without it the host never raises RTS in hardware")
    p.add_argument("--bt-patch-first", action="store_true",
                   help="with --bt-patch, run the download before asking the controller anything: a chip left in "
                        "its boot ROM answers the download commands and nothing else")
    p.add_argument("--bt-patch-probe", type=int, metavar="N",
                   help="with --bt-patch, send the download's first commands at the speed the controller woke at, "
                        "without the 0xfc18 switch, and report which of them answered: 0 neither, 1 only 0xfe72, "
                        "2 only 0xfc2e, 3 both and no record, 4..20 both and that many fewer three records")
    p.add_argument("--bt-pins", action="store_true",
                   help="with --bt-bringup, power the controller and report what the Bluetooth pins read before "
                        "and after: REG_ON, DEV_WAKE, the DBO flip-flop, host wake, the receive FIFO and whether "
                        "HCI Reset answered")
    p.add_argument("--radio-unmasked", action="store_true",
                   help="with --radio-probe, leave interrupts as the bootloader left them instead of masking them "
                        "before the report: the trials that answered ran unmasked")
    p.add_argument("--bt-after-wifi", action="store_true",
                   help="with --bt-bringup and --wifi-bringup, power the Wi-Fi endpoint first and then speak to "
                        "the Bluetooth controller: the two share a die and the Wi-Fi path owns its main enable")
    p.add_argument("--aoc-efw", action="store_true",
                   help="with --radio-probe, speak the coprocessor's EFW transport: find its control block in the "
                        "reserved DRAM, bind the three Bluetooth offload services, run the handshake and send HCI "
                        "Reset through it; the outcome code says how far it got")
    p.add_argument("--aoc-efw-stage", type=int, default=4,
                   help="with --aoc-efw, how far to go: 0 asks whether the reserved DRAM is mapped, 1 reads one "
                        "word, 2 finds the control block and the three services, 3 adds the handshake, 4 sends "
                        "HCI Reset (default)")
    p.add_argument("--aoc-efw-scan", type=int, default=262144,
                   help="with --aoc-efw, how many bytes of the reserved DRAM to search for the control block "
                        "(default 262144)")
    p.add_argument("--aoc-efw-no-translate", action="store_true",
                   help="with --aoc-efw, skip the translation check: the control for whether asking the "
                        "translation unit is what ends the trial")
    p.add_argument("--aoc-fw", type=Path,
                   help="with --aoc-efw, the coprocessor's signed firmware image to load through the GSA")
    p.add_argument("--aoc-efw-chunk", type=int, default=0,
                   help="with --aoc-efw, which eight-megabyte chunk of the reserved DRAM a stage scans")
    p.add_argument("--aoc-efw-ctrl", type=lambda v: int(v, 0),
                   help="with --aoc-efw, the control block's offset in the reserved DRAM: a stage then goes "
                        "straight to it instead of walking the whole region")
    p.add_argument("--aoc-efw-cal", type=int,
                   help="with --aoc-efw, do the same work and report this constant instead: the difference "
                        "between what the trial decodes and the constant is the channel's offset for the build")
    p.add_argument("--aoc-efw-union", type=int, default=6,
                   help="with --aoc-efw, the union value to put in the container (the AOSP schema gives "
                        "LoadNanoappRequest 6; the coprocessor's own large messages sit on 3)")
    p.add_argument("--aoc-nanoapp", type=Path,
                   help="with --aoc-efw, the CHRE nanoapp to load over the host channel "
                        "(/vendor/etc/chre/blue.so is the Bluetooth one)")
    p.add_argument("--aoc-efw-s2mpu", action="store_true",
                   help="with --aoc-efw, also clear the coprocessor's own memory protection unit before reading "
                        "its DRAM")
    p.add_argument("--aoc-scan", action="store_true",
                   help="with --radio-probe, look for the coprocessor's chre_bt_offload_ctl service in the reserved "
                        "DRAM at 0x94000000: 0 the region does not read, 1 no such service, 2..20 found that many "
                        "megabytes in")
    p.add_argument("--bt-dbo-old", action="store_true",
                   help="with --bt-bringup, use the flip-flop pulse that ends high, which is the shape the probe "
                        "used when the controller first answered")
    p.add_argument("--bt-old-pins", action="store_true",
                   help="with --bt-bringup, leave host wake as a plain GPIO input and the timesync line alone, "
                        "which is the pin state the probe had in the trials that answered")
    p.add_argument("--bt-pulse-sweep", action="store_true",
                   help="with --bt-bringup, try eight counts of the DBO flip-flop's pulses, with and without a "
                        "power-off, and report the position of the one that answered HCI Reset (0 for none)")
    p.add_argument("--bt-line", action="store_true",
                   help="with --bt-bringup, power the controller and read UART18's four pins as GPIO inputs: a "
                        "powered controller holds its transmit line high")
    p.add_argument("--bt-sweep-minidriver", action="store_true",
                   help="with --bt-baud-sweep, send the vendor minidriver command (0xfc2e) instead of HCI Reset: a "
                        "controller a half-finished download left in download mode ignores Reset")
    p.add_argument("--bt-power-sweep", action="store_true",
                   help="with --bt-bringup, try six ways to power the controller and report the position of the "
                        "one that answered HCI Reset (0 for none)")
    p.add_argument("--bt-no-power-cycle", action="store_true",
                   help="with --bt-bringup, do not power-cycle the controller: try each speed against the chip as "
                        "the bootloader left it, which is how a chip the stock driver left powered is reached")
    p.add_argument("--bt-divider", type=int,
                   help="with --bt-bringup, set the divider on UART18's clock path: the rate is then 400 MHz over "
                        "this plus one, which is what --bt-baud-rate must say")
    p.add_argument("--bt-baud-sweep", action="store_true",
                   help="with --bt-bringup, try eight speeds from 115200 to 2.5 Mbit/s, power-cycling between "
                        "attempts, and report the position of the one that answered HCI Reset (0 for none)")
    p.add_argument("--bt-clocks", action="store_true",
                   help="with --bt-bringup, force UART18's clock gates on and report the gates and muxes")
    p.add_argument("--bt-raw", action="store_true",
                   help="with --bt-bringup, send HCI Reset and report the first byte that comes back: 0 for "
                        "nothing, 16 plus the byte's low nibble otherwise")
    p.add_argument("--bt-diag", action="store_true",
                   help="with --bt-bringup, write the USI and UART18 setup and report which registers read back")
    p.add_argument("--bt-sweep-const", type=int,
                   help="with --bt-sweep, run the sweep but report this constant: a calibration trial for the "
                        "time the sweep itself adds")
    p.add_argument("--bt-power-cycle", action="store_true", help="with --bt-bringup, power the controller off and on before the exchange, as the sweep does for each attempt")
    p.add_argument("--bt-field", choices=("chip", "version", "address"), help="with --bt-bringup, report a nibble of this field instead of the outcome code")
    p.add_argument("--bt-nibble", type=int, default=0, help="which nibble of --bt-field to report (0 is the low nibble of its first byte)")
    p.add_argument("--wifi-bringup", action="store_true", help="with --radio-probe, power the Wi-Fi endpoint and, from stage 2, try to bring its PCIe link up; the outcome is reported through the hold")
    p.add_argument("--wifi-endpoint-byte", type=int,
                   help="with --wifi-bringup --wifi-stage 2 --wifi-link-once, program the outbound configuration "
                        "window once the link is up and report this byte (0-3) of the endpoint's first "
                        "configuration word: byte 0 is the vendor's low byte, byte 2 the device's")
    p.add_argument("--wifi-bp-word", type=int,
                   help="with --wifi-mem, read this offset of the backplane window inside BAR0 and report a byte")
    p.add_argument("--wifi-bp-reg", type=int, choices=(0, 1, 2),
                   help="with --wifi-bringup --wifi-stage 2 --wifi-link-once --wifi-endpoint-byte, read the "
                        "endpoint's backplane window register (0 = 0x80, 1 = 0x84, 2 = 0x8c) and report a byte")
    p.add_argument("--wifi-bp-byte", type=int, default=0, help="which byte of --wifi-bp-reg to report (0-3)")
    p.add_argument("--wifi-release-steps", type=int,
                   help="with --wifi-download, perform only this many of the driver's release steps and report "
                        "20 + the count: a bisection aid for a step that ends the trial")
    p.add_argument("--wifi-no-srpwr-all", action="store_true",
                   help="with --wifi-download, do not request every power domain once the ARM is released: a "
                        "diagnostic for a host access that the endpoint's PCIe error log objects to")
    p.add_argument("--wifi-quiet-poll-memory", action="store_true",
                   help="with --wifi-quiet-poll, keep the chip's memory path warm with reads instead of its "
                        "configuration space")
    p.add_argument("--wifi-preset-window", action="store_true",
                   help="with --wifi-download, set the memory BAR's window before the quiet period, so nothing "
                        "after it has to move the window while the firmware runs")
    p.add_argument("--wifi-quiet-poll", action="store_true",
                   help="with --wifi-quiet-seconds, keep the PCIe link busy with configuration-space reads during "
                        "the quiet period, so it cannot idle into a low-power state")
    p.add_argument("--wifi-after-quiet", type=int,
                   help="with --wifi-download, what to do once the quiet period ends: 0 nothing but the final "
                        "observation, 1 also dump the shared structure, 2 also write host_cap and ring the "
                        "doorbell, 3 everything (the default)")
    p.add_argument("--wifi-quiet-seconds", type=int,
                   help="with --wifi-download, leave the chip alone for this long after the ARM is released "
                        "before reading anything of its memory")
    p.add_argument("--wifi-reset-all-interfaces", action="store_true",
                   help="with --wifi-download, pulse every one of the ARM's interface resets, including the ones "
                        "whose node pointer another core also uses")
    p.add_argument("--wifi-soft-reset", action="store_true",
                   help="with --wifi-download, pulse the ARM's interface resets without ever clearing its clock "
                        "enable, instead of the driver's whole dance")
    p.add_argument("--wifi-no-dance", action="store_true",
                   help="with --wifi-download, leave the ARM's registers alone instead of running the driver's "
                        "reset dance: a diagnostic for a register write that ends the trial")
    p.add_argument("--wifi-no-wrapper-reset", action="store_true",
                   help="with --wifi-download, leave the ARM's interface wrappers alone instead of cycling their "
                        "resets: a diagnostic for a wrapper access that ends the trial")
    p.add_argument("--wifi-dmp-no-verify", action="store_true",
                   help="with --wifi-download, do not read the ARM's DMP control register back after writing it: "
                        "a diagnostic for a read-back that ends the trial")
    p.add_argument("--wifi-stop-at", type=int,
                   help="with --wifi-download, stop after this phase (0-11) and report 20 + the phase: a "
                        "bisection aid for a step that ends the trial")
    p.add_argument("--wifi-erom-walk", action="store_true",
                   help="with --wifi-mem, walk the chip's EROM the way the driver's nci_scan does - read-only - "
                        "and report whether it holds an ARM core, naming its DMP control register")
    p.add_argument("--wifi-asr", action="store_true",
                   help="with --wifi-mem, apply the driver's cold-start workaround for 4390 chip revision 2 and 5 "
                        "(the PMU regulator kickstart through the indirect backplane access path)")
    p.add_argument("--wifi-download", action="store_true",
                   help="with --wifi-mem --wifi-firmware --wifi-nvram --wifi-arm-dmpctrl, run the driver's whole "
                        "download: the workaround, the ARM halted, the firmware, the nvram, the reset vector, the "
                        "ARM released, then poll the chip's shared-structure word")
    p.add_argument("--wifi-arm-dmpctrl", type=lambda text: int(text, 0),
                   help="the ARM core's DMP control register, a backplane address erom_parse.py prints")
    p.add_argument("--wifi-firmware", help="the firmware image to download into the chip's RAM")
    p.add_argument("--wifi-nvram", help="the nvram (bcmdhd.cal) file to write below the top of the chip's RAM")
    p.add_argument("--wifi-ram-base", type=lambda text: int(text, 0), default=0x2a0000,
                   help="the chip's RAM base inside its memory BAR (default 0x2a0000)")
    p.add_argument("--wifi-ram-size", type=lambda text: int(text, 0), default=0x320000,
                   help="the chip's RAM size (default 0x320000)")
    p.add_argument("--wifi-erom", action="store_true",
                   help="with --wifi-mem, dump the chip's core table: EROM1 (two words per core), EROM2 (the "
                        "interface and address descriptors) and the OOBR, from chipcommon's EromPtrOffset")
    p.add_argument("--wifi-bp-map", action="store_true",
                   help="with --wifi-mem, read the FLOPS reset vector at backplane address 0 and map six 64 KiB "
                        "ranges of the backplane through the BAR1 window (configuration offset 0x84)")
    p.add_argument("--wifi-win-scan", action="store_true",
                   help="with --wifi-mem, dump the endpoint's configuration space and every 4 KiB page of BAR0, "
                        "check the chip's RAM in BAR2, then write a known backplane address into the window "
                        "registers one at a time and dump the pages again")
    p.add_argument("--wifi-bp-scan", action="store_true",
                   help="with --wifi-mem, read every 4 KiB of BAR0 and the endpoint's four window registers, and "
                        "report the page whose first word holds the chip id 0x4390 (0 = none)")
    p.add_argument("--wifi-bar-check", action="store_true",
                   help="with --wifi-mem, report which of the programmed registers read back: bit 0 the command "
                        "register's Memory Space Enable, bits 1-3 the three BARs")
    p.add_argument("--wifi-atu-scan", action="store_true",
                   help="with --wifi-bringup --wifi-stage 2 --wifi-link-once --wifi-endpoint-byte, report which "
                        "outbound viewport offset holds the ATU enable bit: the memory window needs viewport 1")
    p.add_argument("--wifi-mem", action="store_true",
                   help="with --wifi-bringup --wifi-stage 2 --wifi-link-once --wifi-endpoint-byte, program the "
                        "endpoint's three memory BARs and the root complex's outbound memory window, then write "
                        "the host-ready value to BAR0 + 0x144 and read it back: 1 = the round trip matched")
    p.add_argument("--wifi-bar", type=int,
                   help="with --wifi-bringup --wifi-stage 2 --wifi-link-once --wifi-endpoint-byte, size this "
                        "base address register (0-5) the way PCI does and report log2 of its length: 0 means "
                        "the BAR is unused or an I/O BAR")
    p.add_argument("--wifi-regon-delay-us", type=int, default=10000,
                   help="how long to wait after WLAN_EN goes high before PERST (default 10000, which is what "
                        "bcmdhd asks for; a chip whose own core has to start first may want longer)")
    p.add_argument("--wifi-perst-delay-us", type=int, default=15000,
                   help="how long to wait after PERST goes high before the link sequence continues (default 15000, "
                        "which is what the stock tree's perst-delay-us asks for)")
    p.add_argument("--wifi-link-delay-us", type=int, default=50000,
                   help="with --wifi-link-once, how long to wait after enabling the state machine before the "
                        "single link read (default 50000; the driver's loop waits about two seconds)")
    p.add_argument("--wifi-link-once", action="store_true",
                   help="with --wifi-bringup --wifi-stage 2, read the link state once fifty milliseconds after "
                        "enabling the state machine instead of polling it: a read while the link trains took the "
                        "loader down")
    p.add_argument("--wifi-stop-after", type=int, default=0,
                   help="with --wifi-bringup --wifi-stage 2, stop after this many writes of the link sequence and "
                        "report how many went through: that is how the first faulting write is found")
    p.add_argument("--wifi-rc", action="store_true",
                   help="with --wifi-bringup, power the endpoint, force its clocks and read the root complex's "
                        "first word: 0 = the read faulted, 1 = zero, 2 = something else")
    p.add_argument("--wifi-clocks", action="store_true",
                   help="with --wifi-bringup, report which of the endpoint's eight clock gates take a forced-on write")
    p.add_argument("--wifi-force-clocks", action="store_true",
                   help="with --wifi-bringup, force the endpoint's clock gates on before anything reads the root complex")
    p.add_argument("--wifi-stage", type=int, default=1, choices=(1, 2), help="1 powers the endpoint and reads the state back; 2 also enables the link state machine and watches it")
    p.add_argument("--wifi-field", metavar="ADDR:SHIFT:BITS", help="with --wifi-bringup, report a field of one register read after the power-up instead of the outcome code")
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
    wifi_field = None
    if args.wifi_field:
        try:
            address, shift, bits = args.wifi_field.split(":")
            wifi_field = (int(address, 16), int(shift), int(bits))
        except ValueError:
            sys.exit("pixel-9: --wifi-field takes ADDR:SHIFT:BITS, for example 0x15463ec8:0:4")
    build(args.out.resolve(), args.hold_sec, args.qemu, args.stop_after, args.entry_hold,
          args.stage, args.kernel, args.root, args.initfs, args.console,
          args.fastboot_reset, args.fastboot_log, args.usb, args.display_probe, args.touch_probe, args.handoff_only,
          args.touch_probe_marker, args.handoff_check, args.touch_probe_stage, args.touch_probe_enable_clock, args.ufs_probe,
          args.touch_probe_expect_timeout, args.touch_probe_enable_qch, args.touch_probe_enable_gates, args.touch_probe_mux_osc,
          args.touch_probe_config_spi, args.touch_probe_reset_gpio,
          args.touch_probe_read_rails, args.touch_probe_enable_rails,
          args.radio_probe, args.radio_probe_pcie, report, args.report_base, args.report_const,
          args.radio_watchdog, args.radio_usb_attach, args.radio_no_watchdog_service,
          args.radio_disarm_watchdog, args.report_time, args.report_delay, args.no_display,
          args.report_scale, args.report_chunk,
          args.bt_bringup, args.bt_baud_rate, args.bt_rts, args.bt_field, args.bt_nibble, args.bt_sweep,
          args.bt_power_cycle, args.bt_sweep_const, args.bt_diag, args.bt_sweep_pair, args.bt_raw,
          args.bt_clocks, args.bt_patch, args.bt_patch_baud, args.bt_init_baud, args.bt_baud_sweep,
          args.bt_divider, args.bt_no_power_cycle, args.bt_power_sweep, args.bt_sweep_minidriver,
          args.bt_line, args.bt_pulse_sweep, args.bt_dbo_old, args.bt_afc, args.bt_old_pins, args.bt_resets,
          args.bt_attempts, args.bt_attempt_gap_us, args.bt_deep_off, args.bt_strap_sweep, args.bt_aoc_off,
          args.wifi_bringup, args.wifi_stage, wifi_field, args.wifi_clocks, args.wifi_force_clocks,
          args.wifi_rc, args.wifi_stop_after, args.wifi_link_once, args.wifi_link_delay_us,
          args.wifi_perst_delay_us, args.wifi_regon_delay_us, args.wifi_endpoint_byte, args.wifi_bar, args.wifi_mem, args.wifi_atu_scan, args.wifi_bar_check, args.wifi_bp_reg, args.wifi_bp_word, args.wifi_bp_byte, args.wifi_bp_scan, args.wifi_win_scan, args.wifi_bp_map, args.wifi_erom,
          args.bt_patch_first, args.bt_patch_probe, args.bt_pins, args.radio_unmasked,
          args.bt_after_wifi, args.aoc_scan, args.aoc_efw, args.aoc_efw_stage,
          args.aoc_efw_scan, args.aoc_efw_no_translate, args.aoc_efw_s2mpu,
          args.aoc_nanoapp, args.aoc_efw_union, args.aoc_efw_cal, args.aoc_efw_ctrl,
          args.aoc_efw_chunk, args.aoc_fw, usb_report=args.usb_report, radio_usb_log=args.radio_usb_log,
          wifi_asr=args.wifi_asr, wifi_download=args.wifi_download, wifi_erom_walk=args.wifi_erom_walk,
          wifi_release_steps=args.wifi_release_steps, wifi_stop_at=args.wifi_stop_at,
          wifi_dmp_no_verify=args.wifi_dmp_no_verify, wifi_no_wrapper_reset=args.wifi_no_wrapper_reset,
          wifi_no_dance=args.wifi_no_dance, wifi_soft_reset=args.wifi_soft_reset,
          wifi_reset_all_interfaces=args.wifi_reset_all_interfaces,
          wifi_quiet_seconds=args.wifi_quiet_seconds, wifi_after_quiet=args.wifi_after_quiet,
          wifi_quiet_poll=args.wifi_quiet_poll, wifi_quiet_poll_memory=args.wifi_quiet_poll_memory,
          wifi_preset_window=args.wifi_preset_window, wifi_no_srpwr_all=args.wifi_no_srpwr_all,
          wifi_arm_dmpctrl=args.wifi_arm_dmpctrl,
          wifi_firmware=args.wifi_firmware, wifi_nvram=args.wifi_nvram,
          wifi_ram_base=args.wifi_ram_base, wifi_ram_size=args.wifi_ram_size)


if __name__ == "__main__":
    main()
