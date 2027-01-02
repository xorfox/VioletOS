#!/usr/bin/env python3
"""Build the pinned seL4 17.0.0 kernel for the Pixel 9 (tokay).

    python3 targets/pixel-9/kernel.py [--cores 1] [--console ramoops|uart] [--out DIR]

This is a host kernel build only; it does not package or boot a handset image.
The source is cached by the pinned archive and ordered patch contents.
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))
import violet_toolchain as tc  # noqa: E402


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


def cmake_cache_matches(cache, expected):
    """Return True if CMakeCache.txt exists and every watched option matches."""
    if not cache.is_file():
        return False
    text = cache.read_text()
    for key, value in expected.items():
        match = re.search(rf"^{re.escape(key)}:[^=]*=(.*)$", text, re.M)
        if not match or match.group(1).strip() != value:
            return False
    return True


def kernel_source(parent, out):
    """Fetch and patch seL4, publishing only a completely patched source tree."""
    patch_paths = (
        REPO / "kernel/sel4/aarch64/linux-svc.patch",
        REPO / "kernel/sel4/aarch64/ellis-timer.patch",
        HERE / "tokay.patch",
    )
    patches = [path.read_bytes() for path in patch_paths]
    key = hashlib.sha256(parent.KERNEL[2].encode("ascii"))
    for patch in patches:
        key.update(hashlib.sha256(patch).digest())
    cache = out / f"sel4-{key.hexdigest()}"
    cache.mkdir(parents=True, exist_ok=True)
    src = cache / "upstream"
    with (cache / "source.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not src.is_dir():
            with tempfile.TemporaryDirectory(dir=cache) as staging:
                fresh = Path(staging) / "upstream"
                parent.source(parent.KERNEL, fresh)
                git_env = {**os.environ, "GIT_CEILING_DIRECTORIES": staging}
                for patch in patches:
                    subprocess.run(["git", "apply"], input=patch, cwd=fresh, env=git_env, check=True)
                fresh.rename(src)
    return src


def select_console(board: str, console: str) -> str:
    """Select the console everywhere it is referenced, including kernel mappings.

    Replacing only stdout-path leaves the ramoops node in seL4,kernel-devices:
    the UART driver then builds without a UART_PPTR mapping for its registers.
    """
    if console == "uart":
        return board.replace("&console", "&uart")
    if console == "ramoops":
        return board
    raise ValueError("console must be ramoops or uart")


def build_kernel(out: Path, cores: int = 1, console: str = "ramoops", timeout_sec: int = 0) -> Path:
    """Build tokay's kernel. Return the CMake build directory containing kernel.elf."""
    if cores != 1:
        raise ValueError("tokay currently supports only --cores 1; secondary CPU startup is not implemented")
    if console not in ("ramoops", "uart"):
        raise ValueError("console must be ramoops or uart")
    if timeout_sec < 0:
        raise ValueError("timeout_sec must not be negative")
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    parent = module("violet_kernel_build", REPO / "kernel/sel4/build.py")
    clang_bin = tc.find_llvm_bin("clang", repo=REPO)
    if clang_bin is None:
        sys.exit("Install the hermetic toolchain or set ANDROID_NDK_HOME to the Android NDK directory.")
    py = parent._kernel_python()
    env = os.environ.copy()
    cmake_bin = tc.find_cmake(repo=REPO, env=env)
    ninja_bin = tc.find_ninja(repo=REPO, env=env)
    tool_dirs = [str(p.parent) for p in (py, clang_bin, cmake_bin, ninja_bin) if p is not None]
    env.update(
        PATH=os.pathsep.join([*dict.fromkeys(tool_dirs), env.get("PATH", "")]),
        CMAKE_POLICY_VERSION_MINIMUM="3.5",
    )
    src = kernel_source(parent, out)

    plat = src / "src/plat/tokay"
    plat.mkdir(parents=True, exist_ok=True)
    qemu = os.environ.get("VIOLET_TOKAY_QEMU") == "1"
    board = select_console((HERE / ("board-qemu.dts" if qemu else "board.dts")).read_text(), console)
    parent.update(plat / "board.dts", board.encode())
    parent.update(plat / "config.cmake", (HERE / "config.cmake").read_bytes())
    hardware_yml = (HERE / "hardware.yml").read_text()
    if qemu:
        # Keep staged QEMU on its proven virtual timer (interrupt index 2).
        hardware_yml = hardware_yml.replace("undef_index: 1", "undef_index: 2")
    parent.update(src / "tools/hardware.yml", hardware_yml.encode())
    parent.update(src / "include/arch/arm/arch/64/mode/hardware.h", (HERE / "hardware64.h").read_bytes())
    parent.update(src / "include/drivers/timer/arm_generic.h", (HERE / "arm_generic.h").read_bytes())
    parent.update(src / "src/arch/arm/machine/gic_v3.c", (HERE / "gic_v3.c").read_bytes())
    parent.update(src / "src/arch/arm/kernel/boot.c", (HERE / "boot.c").read_bytes())
    parent.update(src / "src/arch/arm/64/kernel/vspace.c", (HERE / "vspace.c").read_bytes())
    parent.update(src / "src/arch/arm/64/head.S", (HERE / "head.S").read_bytes())
    # halt() writes the bootloader's reboot mode and resets through the
    # watchdog, so a trial that hangs comes back to Fastboot with its DRAM
    # intact instead of booting Android over it.
    parent.update(src / "src/arch/arm/64/idle.c", (HERE / "idle.c").read_bytes())
    # Record the fault a thread takes, so a halt that follows a root-task fault
    # can say what the fault was and where it happened.
    fault = (src / "src/kernel/faulthandler.c").read_text()
    needle = (
        "    exception_t status;\n"
        "    seL4_Fault_t fault = current_fault;\n"
    )
    replacement = (
        "    exception_t status;\n"
        "    seL4_Fault_t fault = current_fault;\n"
        "    {\n"
        "        extern volatile unsigned long tokay_fault_info;\n"
        "        unsigned long type = (unsigned long)seL4_Fault_get_seL4_FaultType(current_fault);\n"
        "        unsigned long pc = (unsigned long)getRegister(tptr, FaultIP);\n"
        "        extern volatile unsigned long tokay_fault_lr;\n"
        "        tokay_fault_lr = (unsigned long)getRegister(tptr, LR);\n"
        "        extern volatile unsigned long tokay_fault_sp;\n"
        "        tokay_fault_sp = (unsigned long)getRegister(tptr, SP_EL0);\n"
        "        extern volatile unsigned long tokay_fault_tcb;\n"
        "        tokay_fault_tcb = (unsigned long)tptr;\n"
        "        {\n"
        "            /* How many of the 37 saved registers are non-zero: a context\n"
        "             * that was written over looks like data, one that was merely\n"
        "             * restored from the wrong place keeps its shape. */\n"
        "            extern volatile unsigned long tokay_fault_nonzero;\n"
        "            unsigned long n = 0, r;\n"
        "            for (r = 0; r < n_contextRegisters; r++)\n"
        "                if (getRegister(tptr, (register_t)r)) n++;\n"
        "            tokay_fault_nonzero = n;\n"
        "        }\n"
        "        {\n"
        "            /* The kernel's own stack pointer at the fault, and a sum of the\n"
        "             * thread's saved registers, to tell stack exhaustion from a TCB\n"
        "             * that was written. */\n"
        "            extern volatile unsigned long tokay_fault_ksp;\n"
        "            extern volatile unsigned long tokay_fault_sum;\n"
        "            unsigned long ksp, sum = 0, r;\n"
        "            __asm__ volatile(\"mov %0, sp\" : \"=r\"(ksp));\n"
        "            tokay_fault_ksp = ksp;\n"
        "            for (r = 0; r < n_contextRegisters; r++)\n"
        "                sum += getRegister(tptr, (register_t)r);\n"
        "            tokay_fault_sum = sum;\n"
        "        }\n"
        "        extern volatile unsigned long tokay_fault_addr;\n"
        "        if (type == seL4_Fault_CapFault) {\n"
        "            tokay_fault_addr = (unsigned long)seL4_Fault_CapFault_get_address(current_fault);\n"
        "        } else if (type == seL4_Fault_VMFault) {\n"
        "            tokay_fault_addr = (unsigned long)seL4_Fault_VMFault_get_address(current_fault);\n"
        "        }\n"
        "        tokay_fault_info = (type << 32) | (pc & 0xfffffffful);\n"
        "    }\n"
    )
    if needle not in fault:
        raise SystemExit("kernel.py: the faulthandler.c hook did not match")
    parent.update(src / "src/kernel/faulthandler.c", fault.replace(needle, replacement, 1).encode())
    # The ESR of a user exception, which names the exception class.
    syscall = (src / "src/api/syscall.c").read_text()
    needle = (
        "exception_t handleUserLevelFault(word_t w_a, word_t w_b)\n"
        "{\n"
    )
    replacement = (
        "exception_t handleUserLevelFault(word_t w_a, word_t w_b)\n"
        "{\n"
        "    extern volatile unsigned long tokay_fault_esr;\n"
        "    tokay_fault_esr = (unsigned long)w_a;\n"
    )
    if needle not in syscall:
        raise SystemExit("kernel.py: the syscall.c hook did not match")
    parent.update(src / "src/api/syscall.c", syscall.replace(needle, replacement, 1).encode())
    parent.update(src / "src/drivers/serial/tokay-ramoops.c", (HERE / "tokay-ramoops.c").read_bytes())
    parent.update(src / "include/tokay-plog.h", (HERE / "loader/plog.h").read_bytes())
    parent.update(src / "include/tokay-text.h", (HERE / "loader/text.h").read_bytes())
    parent.update(src / "include/tokay-display.h", (HERE / "loader/display.h").read_bytes())
    diagnostic = "#pragma once\n"
    if qemu:
        diagnostic += "#define TOKAY_QEMU 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_MAINTENANCE", "1") == "1":
        diagnostic += "#define TOKAY_WDT_MAINTENANCE 1\n"
    if os.environ.get("VIOLET_TOKAY_FB_CONSOLE") == "1":
        diagnostic += "#define TOKAY_FB_CONSOLE 1\n"
    if os.environ.get("VIOLET_TOKAY_FB_CONSOLE_SLOW") == "1":
        diagnostic += "#define TOKAY_FB_CONSOLE_SLOW 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_RESET_AT_ENTRY") == "1":
        diagnostic += "#define TOKAY_WDT_RESET_AT_ENTRY 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_RELOAD_AT_ENTRY") == "1":
        diagnostic += "#define TOKAY_WDT_RELOAD_AT_ENTRY 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_RESET_AFTER_INIT") == "1":
        diagnostic += "#define TOKAY_WDT_RESET_AFTER_INIT 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_KEEPALIVE_AFTER_INIT") == "1":
        diagnostic += "#define TOKAY_WDT_KEEPALIVE_AFTER_INIT 1\n"
    if os.environ.get("VIOLET_TOKAY_WDT_KEEPALIVE_EARLY") == "1":
        diagnostic += "#define TOKAY_WDT_KEEPALIVE_EARLY 1\n"
    if os.environ.get("VIOLET_TOKAY_HOLD_KERNEL_ENTRY") == "1":
        diagnostic += "#define TOKAY_HOLD_AT_ENTRY 1\n"
    if os.environ.get("VIOLET_TOKAY_HOLD_AFTER_INIT") == "1":
        diagnostic += "#define TOKAY_HOLD_AFTER_INIT 1\n"
    if os.environ.get("VIOLET_TOKAY_RESET_AFTER_WIRE") == "1":
        diagnostic += '#define TOKAY_HOLD_MARKER "TOKAY-WIRE\\n"\n'
    elif os.environ.get("VIOLET_TOKAY_HOLD_BEFORE_RESTORE") == "1":
        diagnostic += '#define TOKAY_HOLD_MARKER "TOKAY-RESTORE\\n"\n#define TOKAY_EMIT_RESTORE_MARKER 1\n'
    if os.environ.get("VIOLET_TOKAY_GIC_ROUTER_64") == "1":
        # A diagnostic build: GICD_IROUTER<n> is written with one 64-bit store,
        # the upstream form, instead of gic_v3.c's two 32-bit halves.
        diagnostic += "#define TOKAY_GIC_ROUTER_64 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_TICKDEPTH") == "1":
        # An unrequested halt reports the kernel's stack depth at the first tick.
        diagnostic += "#define TOKAY_FAULT_TICKDEPTH 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_DEPTH") == "1":
        # An unrequested halt reports the kernel's stack depth at the fault.
        diagnostic += "#define TOKAY_FAULT_DEPTH 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_SUM") == "1":
        # An unrequested halt reports the sum of the saved registers.
        diagnostic += "#define TOKAY_FAULT_SUM 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_KSP") == "1":
        # An unrequested halt reports the kernel's own stack pointer's page.
        diagnostic += "#define TOKAY_FAULT_KSP 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_NONZERO") == "1":
        # An unrequested halt reports how many saved registers are non-zero.
        diagnostic += "#define TOKAY_FAULT_NONZERO 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_THREAD") == "1":
        # An unrequested halt reports whether the faulting thread is the root
        # task or one the root task started.
        diagnostic += "#define TOKAY_FAULT_THREAD 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_CONST") == "1":
        # An unrequested halt reports a known value, which calibrates the
        # overhead around the hold for this build.
        diagnostic += "#define TOKAY_FAULT_CONST 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_ADDR") == "1":
        # An unrequested halt reports a cap fault's capability address, or a VM
        # fault's address, instead of the fault's type and page.
        diagnostic += "#define TOKAY_FAULT_ADDR 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_ESR") == "1":
        # An unrequested halt reports the user exception's class (the ESR's EC).
        diagnostic += "#define TOKAY_FAULT_ESR 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_PCLOW") == "1":
        # An unrequested halt reports the faulting program counter's bits 2-7.
        diagnostic += "#define TOKAY_FAULT_PCLOW 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_SP") == "1":
        # An unrequested halt reports the faulting thread's stack pointer's page.
        diagnostic += "#define TOKAY_FAULT_SP 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_LR") == "1":
        # An unrequested halt reports the faulting thread's link register's page
        # instead of the fault's type and page.
        diagnostic += "#define TOKAY_FAULT_LR 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_MARKER") == "1":
        # An unrequested halt reports the last marker the console saw instead of
        # the fault's type and page.
        diagnostic += "#define TOKAY_FAULT_MARKER 1\n"
    if os.environ.get("VIOLET_TOKAY_FAULT_HIGH") == "1":
        # An unrequested halt reports the faulting page number's high five bits
        # instead of its type and low five bits.
        diagnostic += "#define TOKAY_FAULT_HIGH 1\n"
    if os.environ.get("VIOLET_TOKAY_STARTUP_REPORT") == "1":
        # The Supervisor's startup value travels in the trial's length: the
        # kernel halts at BASE + STEP seconds for the value the console saw.
        diagnostic += "#define TOKAY_STARTUP_REPORT 1\n"
        # head.S includes this header, so the prototype is for C only.
        diagnostic += "#ifndef __ASSEMBLER__\nunsigned tokay_startup_report_value(void);\n#endif\n"
        # Ticks: the kernel's timer runs at 500 a second, so 2000 is four
        # seconds and 250 half a second. A half-second step keeps every report
        # value's halt well inside the bootloader's watchdog, which fires at
        # about 98 seconds and would otherwise hide a late one.
        diagnostic += f"#define TOKAY_STARTUP_BASE {os.environ.get('VIOLET_TOKAY_STARTUP_BASE', '1000')}\n"
        diagnostic += f"#define TOKAY_STARTUP_STEP {os.environ.get('VIOLET_TOKAY_STARTUP_STEP', '200')}\n"
        fake = os.environ.get("VIOLET_TOKAY_STARTUP_FAKE")
        if fake:
            diagnostic += f"#define TOKAY_STARTUP_FAKE {fake}u\n"
    parent.update(src / "include/tokay-diagnostic.h", diagnostic.encode())
    parent.update(
        src / "include/arch/arm/arch/object/ellis_timer.h",
        (REPO / "kernel/sel4/aarch64/ellis_timer.h").read_bytes(),
    )
    constants = Path("sel4/plat/api/constants.h")
    headers = src / "libsel4/sel4_plat_include"
    (headers / "tokay" / constants).parent.mkdir(parents=True, exist_ok=True)
    parent.update(headers / "tokay" / constants, (headers / "imx8mm-evk" / constants).read_bytes())
    parent.update(
        src / "include/tokay_timeout.h",
        f"#pragma once\n#undef TOKAY_EL1_TIMEOUT_TICKS\n#define TOKAY_EL1_TIMEOUT_TICKS {timeout_sec * 500}\n".encode(),
    )

    kernel = src.parent / "kernel"
    kernel_options = {
        "KernelPlatform": "tokay",
        "KernelSel4Arch": "aarch64",
        "KernelIsMCS": "OFF",
        "KernelPrinting": "ON",
        "KernelDebugBuild": "OFF",
        "KernelVerificationBuild": "OFF",
        "KernelIRQReporting": "ON",
        "KernelColourPrinting": "OFF",
        "KernelArmExportVCNTUser": "ON",
        # The Supervisor's timekeeper programs the EL0 physical timer
        # (vm_ptimer_program: msr cntp_tval_el0 / cntp_ctl_el0). With this off,
        # that write traps at EL0 as a system-instruction exception (EC 0x18),
        # which seL4 delivers as a user exception and - with no fault handler -
        # a double fault that halts the kernel.
        "KernelArmExportPTMRUser": "ON",
        # The kernel's own stack. A fault taken while another fault is being
        # handled - a double fault, which is what a root-task fault with no
        # handler becomes - runs the fault path twice on the same stack, and the
        # root task's saved context lives on it. The default is 12 bits (4 KiB).
        "KernelStackBits": os.environ.get("VIOLET_TOKAY_KERNEL_STACK_BITS", "14"),
        "KernelAllowSMCCalls": "ON",
        "KernelMaxNumNodes": str(cores),
        # The root CNode's free slots. At 16 bits (65,536) the Supervisor runs
        # out part-way through wiring: a syscall that names a slot past
        # boot->empty.end takes a cap fault, and the checks added this session
        # turn the same exhaustion into a bare stop().
        "KernelRootCNodeSizeBits": os.environ.get("VIOLET_TOKAY_ROOT_CNODE_BITS", "18"),
        "KernelArmHypervisorSupport": "OFF",
        "VioletTokayConsole": console,
        "VioletTokayTimeoutSec": str(timeout_sec),
    }
    watched = {key: kernel_options[key] for key in (
        "KernelPlatform", "KernelSel4Arch", "KernelMaxNumNodes", "KernelDebugBuild",
        "KernelPrinting", "KernelIRQReporting", "KernelColourPrinting", "VioletTokayConsole",
        "VioletTokayTimeoutSec",
    )}
    if kernel.joinpath("CMakeCache.txt").is_file() and not cmake_cache_matches(kernel / "CMakeCache.txt", watched):
        shutil.rmtree(kernel)
    subprocess.run(
        [
            str(cmake_bin or "cmake"), "-GNinja", "-S", src, "-B", kernel,
            "-DCMAKE_TOOLCHAIN_FILE=" + str(src / "llvm.cmake"),
            "-DTRIPLE=aarch64-none-elf",
            "-DPYTHON3=" + str(py),
            *[f"-D{key}={value}" for key, value in kernel_options.items()],
        ],
        env=env,
        check=True,
    )
    generated = [
        "include/sel4/" + name for name in ("shared_types_gen.h", "syscall.h", "invocation.h")
    ] + [
        "include/interfaces/sel4_client.h",
        "arch_include/arm/sel4/arch/invocation.h",
        "sel4_arch_include/aarch64/sel4/sel4_arch/invocation.h",
        "sel4_arch_include/aarch64/sel4/sel4_arch/types_gen.h",
    ]
    subprocess.run(
        [str(ninja_bin or "ninja"), "-C", kernel, "kernel.elf", *["libsel4/" + name for name in generated]],
        env=env,
        check=True,
    )

    generated_config = (kernel / "gen_config/kernel/gen_config.h").read_text()
    for name, value in (("CONFIG_HAVE_FPU", 1), ("CONFIG_TIMER_FREQUENCY", 24_576_000), ("CONFIG_MAX_NUM_NODES", 1)):
        if not re.search(rf"^#define\s+{name}\s+{value}\s*$", generated_config, re.M):
            sys.exit(f"Tokay kernel must have {name}={value}")
    if "/* disabled: CONFIG_ARM_HYPERVISOR_SUPPORT */" not in generated_config:
        sys.exit("Tokay's non-hypervisor kernel timer must remain INTID 27")

    devices = (kernel / "gen_headers/plat/machine/devices_gen.h").read_text()
    timer_irq = 27 if qemu else 30
    if f"#define KERNEL_TIMER_IRQ {timer_irq}" not in devices:
        sys.exit(f"Tokay kernel must use its selected timer at INTID {timer_irq}")
    frames = {int(pa, 16) for pa in re.findall(r"\.paddr = (0x[0-9a-fA-F]+),", devices)}
    console_address = 0x10870000 if console == "uart" else 0x48040000 if qemu else 0xfd3ff000
    mappings = (0x08000000, 0x080a0000, 0x09000000, 0x48000000, 0x48010000, 0x48020000, 0x48030000) if qemu else (
        0x10060000, 0x10070000, 0x10400000, 0x10440000, 0x19470000, 0x19900000
    )
    for address in (*mappings, console_address):
        if address not in frames:
            sys.exit(f"Tokay kernel is missing its {address:#x} device mapping")
    if not qemu:
        # The standalone MPIDR/TYPER probe matched bank 0 for this boot CPU.
        # Mapping only it keeps bootinfo within its one-page untyped limit.
        for address in range(0x10440000, 0x10460000, 4096):
            if address not in frames:
                sys.exit(f"Tokay kernel is missing its boot redistributor page at {address:#x}")
    ramoops_start = 0x48040000 if qemu else 0xfd3ff000
    if console == "ramoops" and not all(pa in frames for pa in range(ramoops_start, ramoops_start + 0x10000, 4096)):
        sys.exit("Tokay kernel must map the 64 KiB ramoops console")
    avail = re.search(r"avail_p_regs\[\]\s*=\s*\{(.*?)\n\};", devices, re.S)
    regions = set() if avail is None else {
        (int(start, 16), int(end, 16)) for start, end in re.findall(
            r"\.start\s*=\s*(0x[0-9a-fA-F]+),\s*\.end\s*=\s*(0x[0-9a-fA-F]+)", avail.group(1)
        )
    }
    expected_ram = (0x40000000, 0x48000000) if qemu else (0xa0000000, 0xa8000000)
    if expected_ram not in regions:
        sys.exit("Tokay free RAM must be exactly the 128 MiB kernel/root window")
    elf = kernel / "kernel.elf"
    print(f"tokay: built {elf} ({elf.stat().st_size:,} bytes, cores {cores}, console {console})")
    print(f"tokay: sha256 {hashlib.sha256(elf.read_bytes()).hexdigest()}")
    return kernel


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cores", type=int, default=1)
    parser.add_argument("--console", choices=("ramoops", "uart"), default="ramoops")
    parser.add_argument("--timeout-sec", type=int, default=0, help="reset after this many seconds (0 = no timeout)")
    parser.add_argument("--out", type=Path, default=REPO / "build/sel4/tokay")
    args = parser.parse_args()
    build_kernel(args.out, args.cores, args.console, args.timeout_sec)


if __name__ == "__main__":
    main()
