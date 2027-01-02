#!/usr/bin/env python3
"""Build a complete, RAM-only Pixel 9 VioletOS trial image.

    python3 targets/pixel-9/system.py [--cores 1] [--timeout-sec 60] [--console ramoops|uart] [--out DIR]

Builds seL4, all components, the Supervisor and /apps, then stages them with
build.py. No partition is flashed. Display uses the DPP0 live framebuffer;
the handset includes the experimental polled Touch backend and QEMU uses its
no-hardware fixture. USB remains disabled.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))
import violet_toolchain as tc  # noqa: E402
from kernel import build_kernel  # noqa: E402
from build import build as stage_boot  # noqa: E402

ARCH = "aarch64"
ROOT_BYTES = 0x00400000


def module(name, path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


def find_rustc(target):
    found = tc.find_rustc(target, repo=REPO)
    if found is None:
        raise SystemExit(f"no rustc with target {target}: prepare Rust 1.91.1 and its cross-targets")
    return str(found)


def build(out: Path, timeout_sec: int = 60, cores: int = 1, console: str = "ramoops") -> Path:
    if timeout_sec < 0:
        raise ValueError("timeout_sec must not be negative")
    if cores != 1:
        raise ValueError("tokay currently supports only --cores 1; secondary CPU startup is not implemented")
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    kernel = build_kernel(out / "kernel", cores=cores, timeout_sec=timeout_sec, console=console)
    qemu64 = module("qemu64_image_build", REPO / "targets/qemu64/build.py")
    packages = module("violet_package_build", REPO / "image/packages/build.py")
    stack = module("qemu64_stack_build", REPO / "targets/qemu64/stack.py")
    cc, incs = qemu64.kernel_tools(kernel)
    ld, objcopy, nm = (qemu64._llvm_sibling(cc, name) for name in ("ld.lld", "llvm-objcopy", "llvm-nm"))
    sys.path.insert(0, str(REPO / "image/packages"))
    import violet_arch
    violet_arch.require_components()
    common = [
        cc, *violet_arch.clang_flags(), "-mstrict-align", "-Oz", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-fno-unwind-tables", "-fno-asynchronous-unwind-tables", "-fno-pic",
        "-ffunction-sections", "-fdata-sections",
    ]
    platform_include = REPO / "platform/sel4/include"
    loader_dir = REPO / "platform/sel4/loader"
    defines = ["-DNDEBUG", f"-DROOT_BYTES={ROOT_BYTES:#x}", f"-DVIOLET_CORES={cores}",
               "-DVIOLET_QEMU", "-DVIOLET_TOKAY", "-Dboard_on_stop=tokay_on_stop"]
    qemu = os.environ.get("VIOLET_TOKAY_QEMU") == "1"
    if qemu:
        defines.append("-DTOKAY_QEMU=1")
    for checkpoint in ("ROOT_ENTRY", "WIRE_DEVICES", "AFTER_WIRE", "SERVICES_STARTED", "HEALTH_TICK", "OPEN_READY", "HOME_SHOWN", "ON_STOP"):
        if os.environ.get(f"VIOLET_TOKAY_RESET_{checkpoint}") == "1":
            defines.append(f"-DVIOLET_TOKAY_RESET_{checkpoint}=1")
    if os.environ.get("VIOLET_TOKAY_OPEN_CONSOLE") == "1":
        defines.append("-DVIOLET_TOKAY_OPEN_CONSOLE=1")
    if os.environ.get("VIOLET_TOKAY_WDT_MAINTENANCE", "1") == "1":
        defines.append("-DVIOLET_TOKAY_WDT_MAINTENANCE=1")
    if os.environ.get("VIOLET_TOKAY_WDT_DEBUG") == "1":
        defines.append("-DVIOLET_TOKAY_WDT_DEBUG=1")
    if os.environ.get("VIOLET_TOKAY_NO_TOUCH") == "1":
        defines.append("-DVIOLET_TOKAY_NO_TOUCH=1")
    if os.environ.get("VIOLET_TOKAY_STARTUP_CAL") == "1":
        # Write a known value at the Supervisor's startup checkpoint address
        # before the hand-off, so a probe read-back proves the channel.
        pa = os.environ.get("VIOLET_TOKAY_STARTUP_CAL_PA", "0xa0641770")
        defines.append("-DTOKAY_STARTUP_CAL=1")
        defines.append(f"-DTOKAY_STARTUP_CAL_PA={pa}ul")
    if os.environ.get("VIOLET_TOKAY_USB_NO_ARM") == "1":
        # A diagnostic build: the USB endpoint is programmed but never armed.
        defines.append("-DTOKAY_USB_NO_ARM=1")
    if os.environ.get("VIOLET_TOKAY_USB_KEEP_S2MPU") == "1":
        # A diagnostic build: the S2MPU is not opened for the USB endpoint's DMA.
        defines.append("-DTOKAY_USB_KEEP_S2MPU=1")
    if os.environ.get("VIOLET_TOKAY_STOP_CALLER") == "1":
        # The stop report carries the caller's address page.
        defines.append("-DTOKAY_STOP_CALLER=1")
    if os.environ.get("VIOLET_TOKAY_STOP_LINE") == "1":
        # The stop report carries the failing check's exact line.
        defines.append("-DTOKAY_STOP_LINE=1")
    if os.environ.get("VIOLET_TOKAY_STOP_ERR") == "1":
        # The stop report carries the failed check's seL4 error code.
        defines.append("-DTOKAY_STOP_ERR=1")
    if os.environ.get("VIOLET_TOKAY_SKIP_DISPLAY_MAP") == "1":
        # A diagnostic build: the display engine is never programmed.
        defines.append("-DVIOLET_TOKAY_SKIP_DISPLAY_MAP=1")
    if os.environ.get("VIOLET_TOKAY_SKIP_TIMEKEEPER") == "1":
        # A diagnostic build: the timekeeper thread never starts.
        defines.append("-DVIOLET_TOKAY_SKIP_TIMEKEEPER=1")
    if os.environ.get("VIOLET_TOKAY_SKIP_USB_INIT") == "1":
        # A diagnostic build: the USB hook returns without touching the
        # controller, to see whether the bring-up is what halts the kernel.
        defines.append("-DVIOLET_TOKAY_SKIP_USB_INIT=1")
    if os.environ.get("VIOLET_TOKAY_WIRE_REPORT") == "1":
        defines.append("-DVIOLET_TOKAY_WIRE_REPORT=1")
    if os.environ.get("VIOLET_TOKAY_STOP_REPORT") == "1":
        defines.append("-DVIOLET_TOKAY_STOP_REPORT=1")
    if os.environ.get("VIOLET_TOKAY_USB_REPORT_CAL") == "1":
        defines.append("-DVIOLET_TOKAY_USB_REPORT_CAL=1")
    if os.environ.get("VIOLET_TOKAY_USB_REPORT") == "1":
        # A diagnostic build: the Supervisor reports the USB controller's state
        # through the length of the trial and resets, instead of running.
        defines.append("-DVIOLET_TOKAY_USB_REPORT=1")

    def run(cmd, **kwargs):
        subprocess.run([str(c) for c in cmd], cwd=out, check=True, **kwargs)

    rustc = find_rustc("aarch64-unknown-none")
    os.environ["RUSTC"] = rustc
    os.environ["VIOLET_HOST_RUSTC"] = find_rustc("aarch64-unknown-linux-musl")
    sys.path.insert(0, str(REPO / "services/touch"))
    from firmware import prepare
    prepare(out, "qemu", None)
    os.environ["VIOLET_FIRMWARE_RS"] = str(out / "firmware.rs")
    os.environ["VIOLET_CATALOG_VOLUME_RS"] = str(REPO / "system/package-manager/catalog_volume.rs")

    shims = []
    for source in (
        REPO / "services/touch/events.c",
        REPO / "services/storage/storage_ipc.c",
        REPO / "platform/sel4/board/watchdog.c",
        REPO / "targets/qemu/tls_platform.c",
        loader_dir / "strings.c",
    ):
        obj = out / ("component-" + source.name + ".o")
        run(common + incs + defines + [
            "-DVIOLET_COMPONENT", "-I", out, "-I", platform_include, "-I", HERE,
            "-I", REPO / "build/sel4/bearssl-0.6/inc", "-I", REPO / "services/radio/freestanding",
            "-std=gnu11", "-c", source, "-o", obj,
        ])
        shims.append(obj)
    sys.path.insert(0, str(REPO / "services/radio"))
    from build_tls import build as build_crypto
    shims.extend(build_crypto(REPO, out, common))
    saved_catalog_skip = os.environ.get("VIOLET_CATALOG_SKIP")
    if saved_catalog_skip is None:
        # No Pixel drivers for these emulator-only services yet. The required
        # network/Bluetooth/Sentinel paths use ordinary RAM fixtures instead.
        os.environ["VIOLET_CATALOG_SKIP"] = "power,radio,audio,camera"
    packages.components(REPO, out, cc, common, incs, rustc, shims,
                        target="tokay", touch_backend=HERE / "touch.rs")
    if saved_catalog_skip is None:
        os.environ.pop("VIOLET_CATALOG_SKIP", None)

    (out / "catalog.S").write_text(
        '.section .rodata.catalog,"a"\n.balign 4\n'
        '.global builtin_catalog,builtin_catalog_end\n'
        'builtin_catalog: .incbin "catalog.bin"\nbuiltin_catalog_end:\n.balign 4\n'
        '.global recovery_manager\nrecovery_manager: .incbin "packages/package_manager.vpk"\n'
    )
    run(common + ["-c", out / "catalog.S", "-o", "catalog.o"])
    from sign import config as signing_config, write_keys, summary as sign_summary
    signer = signing_config(REPO, "tokay")
    os.environ["VIOLET_PACKAGE_KEYS_RS"] = str(write_keys(signer, out))
    sys.path.insert(0, str(REPO / "services/radio"))
    from build_tls import build as build_crypto
    run(common + [
        "-I", REPO / "build/sel4/bearssl-0.6/inc", "-I", REPO / "services/radio/freestanding",
        "-c", REPO / "system/package-manager/verify_crypto.c", "-o", "verify-crypto.o",
    ])
    rust = stack.rust_flags(rustc, {"arch": ARCH, "cpu": "cortex-a53"})
    run(rust + ["--crate-type=lib", "--emit=obj", REPO / "system/package-manager/verify.rs", "-o", "package-verify.o"])
    run(rust + ["--crate-type=staticlib", "--cfg", "package_volume", REPO / "system/package-manager/volume.rs", "-o", "volume.a"])
    run(common + [f"-DROOT_BYTES={ROOT_BYTES:#x}", "-c", loader_dir / "root64.S", "-o", "supervisor-entry.o"])
    for source in (loader_dir / "strings.c", REPO / "system/supervisor/supervisor.c"):
        run(common + incs + defines + [
            "-I", out, "-I", platform_include, "-I", HERE,
            "-std=gnu11", "-c", source, "-o", source.stem + ".o",
        ])
    (out / "root.ld").write_text(
        "ENTRY(_start)\nSECTIONS { . = 0x100000; .image : { KEEP(*(.entry)) *(.text*) *(.rodata*) "
        ". = ALIGN(4096); writable_start = .; *(.data*) *(.got*) *(.bss*) *(COMMON) image_end = .; } "
        "/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) } }\n"
    )
    run([
        ld, "--gc-sections", "-z", "max-page-size=4096", "-T", "root.ld",
        "supervisor-entry.o", "supervisor.o", "strings.o", "volume.a",
        "catalog.o", "package-verify.o", "verify-crypto.o", build_crypto(REPO, out, common)[1],
        "-o", "root.elf",
    ])
    run([objcopy, "-O", "binary", "root.elf", "root.bin"])
    root = (out / "root.bin").read_bytes()
    root_entry = qemu64.symbols(nm, out / "root.elf")["_start"]
    if root_entry != 0x100000:
        raise SystemExit(f"unexpected Supervisor entry {root_entry:#x}")
    if len(root) > ROOT_BYTES - 8192:
        raise SystemExit(f"root.bin ({len(root)}) exceeds its window ({ROOT_BYTES:#x})")
    print(f"tokay root.bin: {len(root)} bytes (entry {root_entry:#x}, {ROOT_BYTES - len(root)} headroom)")
    print(sign_summary(signer))

    initfs_path = out / "initfs.cpio"
    saved_skip = os.environ.get("VIOLET_OPEN_SKIP")
    if saved_skip is None:
        os.environ["VIOLET_OPEN_SKIP"] = "ladybird,python"
    try:
        from build_initfs import main as build_initfs
        build_initfs(initfs_path, arch=ARCH, bundle_python=False, compress=True, board="play")
    finally:
        if saved_skip is None:
            os.environ.pop("VIOLET_OPEN_SKIP", None)
    if initfs_path.stat().st_size > 0x01000000:
        raise SystemExit(f"tokay initfs exceeds its 16 MiB device window: {initfs_path.stat().st_size} bytes")
    # VIOLET_TOKAY_FASTBOOT_RESET=1 writes the bootloader reboot mode before the
    # hand-off, so the running system's reset returns to Fastboot and a trial's
    # length says what it found instead of costing a whole Android boot.
    return stage_boot(out, timeout_sec, qemu, None, None, True,
                      kernel / "kernel.elf", out / "root.bin", initfs_path, console,
                      fastboot_reset=os.environ.get("VIOLET_TOKAY_FASTBOOT_RESET") == "1")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cores", type=int, default=1)
    parser.add_argument("--timeout-sec", type=int, default=60)
    parser.add_argument("--console", choices=("ramoops", "uart"), default="ramoops")
    parser.add_argument("--out", type=Path, default=REPO / "build/sel4/tokay-system")
    args = parser.parse_args()
    build(args.out, args.timeout_sec, args.cores, args.console)


if __name__ == "__main__":
    main()
