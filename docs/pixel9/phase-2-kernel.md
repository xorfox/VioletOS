# Phase 2: seL4 platform

Goal of the phase: seL4 17.0.0 built for the Pixel 9 and showing its boot output on the handset, on one core.

Files: `targets/pixel-9/config.cmake`, `targets/pixel-9/board.dts`, `targets/pixel-9/kernel.py` (new), console driver sources under `targets/pixel-9/`.

## 2.1 Platform and kernel build (host)

**Model:** the Moto G Play builds its own kernel inside its target directory and does not go through `kernel/sel4/aarch64/build.py` or its `delta.json`. Read `kernel_source` and `build_kernel` in `targets/moto-g-play-2024/build.py`, and its `board.dts` and `config.cmake`.

**What `build_kernel` does, to reproduce:** fetches the pinned seL4 archive through `kernel/sel4/build.py`'s helpers, applies `kernel/sel4/aarch64/linux-svc.patch` and `ellis-timer.patch` plus one board patch, copies `board.dts` and `config.cmake` into `src/plat/<name>/` and a console driver into `src/drivers/serial/`, runs CMake with the LLVM toolchain file and `-DTRIPLE=aarch64-none-elf`, builds `kernel.elf` and the libsel4 headers with Ninja, and caches the source tree by archive and patch hashes.

**Build:** `targets/pixel-9/kernel.py` with `build_kernel(out, cores=1)` doing the same for platform `tokay`. Share code with the fogona builder by importing its module if that is clean; do not edit the fogona builder in this package.

**`config.cmake`,** after fogona's:

- `declare_platform(tokay KernelPlatformTokay PLAT_TOKAY KernelArchARM)`, `declare_seL4_arch(aarch64)`, `KernelArmGicV3 ON`, `KernelArchArmV8a ON`.
- A CPU setting: fogona sets `KernelArmCortexA53 ON`. seL4 17 has no Cortex-A520/A720/X4 entry; check in the archive what that flag changes and say in the hand-off whether it is safe on ARMv9.2 cores.
- `declare_default_headers(TIMER_FREQUENCY 24576000 MAX_IRQ 1019 NUM_PPI 32 TIMER drivers/timer/arm_generic.h INTERRUPT_CONTROLLER arch/machine/gic_v3.h ...)`. Compute `CLK_MAGIC` and `CLK_SHIFT` for 24.576 MHz only if the option set needs them (MCS is off in the existing kernels).
- `KernelEllisTimerGrant ON`, as both existing AArch64 platforms set.

**`board.dts`,** after fogona's:

- `compatible = "google,tokay", "google,zumapro"`.
- Eight `cpu@` nodes, `reg` 0x000, 0x100, ... 0x700, `enable-method = "psci"`; `psci { compatible = "arm,psci-1.0"; method = "smc"; }`.
- `interrupt-controller@10400000`: `arm,gic-v3`, `reg = <0x0 0x10400000 0x0 0x10000>, <0x0 0x10440000 0x0 0x200000>`.
- Timer: `arm,armv8-timer`, PPIs 13, 14, 11, 10 in that order (secure physical, non-secure physical, virtual, hypervisor). INTID 30 for the non-secure physical timer was seen on the handset.
- `memory`: the provisional 256 MiB at 0xa0000000, in a comment marked unconfirmed until 1.3. fogona's comment in its `board.dts` shows how it split kernel RAM around other users; expect the same once the Supervisor's pools are placed (3.4).
- `chosen { seL4,kernel-devices = &gic, &timer, &console; }`.

**Check without a phone:** `dtc` accepts `board.dts`; `kernel.py` produces `kernel.elf`; `gen_headers/plat/machine/devices_gen.h` shows the GIC and console at the addresses above; the build is reproducible from a clean output directory. Add a host test only if there is logic to test (for example a check that `board.dts` and a future `tokay.json` agree, which belongs to 3.2).

**Done when:** `python3 targets/pixel-9/kernel.py` builds on a clean checkout and the hand-off lists the kernel options that differ from fogona's and why.

### Result, December 23, 2026

Done. `dtc` accepts [board.dts](../../targets/pixel-9/board.dts), and `python3 targets/pixel-9/kernel.py` builds a 199,992-byte `kernel.elf` with SHA-256 `582cfa9d939000385f446aad45bfd16ff8ace3f4c395bcb5e68eb6c51237c7be`. A second build with `--out build/sel4/tokay-repro` is byte-for-byte identical. The generated `devices_gen.h` names `PHYS_BASE_RAW 0xa0000000`, the GIC distributor at `0x10400000`, its redistributor at `0x10440000`, and the UART at `0x10870000`. The kernel has not run on the handset.

The CMake options match fogona's except for the board identity and one-core default. The important board differences are the 24.576 MHz timer (fogona 19.2 MHz), GIC addresses and ranges, eight MPIDR values `0x000` through `0x700`, build-time selectable ramoops or Exynos UART console, and provisional 256 MiB at `0xa0000000`. MCS is off, so no `CLK_MAGIC` or `CLK_SHIFT` is needed. [tokay.patch](../../targets/pixel-9/tokay.patch) only adds Pixel's `samsung,exynos-uart` compatible string to the existing Exynos driver and hardware map; it does not take fogona's reset, timeout or GIC changes.

seL4 17 offers no ARMv9.2 CPU. `KernelArmCortexA53` restricts generated code to the older ARMv8 subset, which is backward-compatible with these cores; the build shows no A53-specific runtime workaround. It also selects PA40 and VIPT instruction-cache behavior. Those hardware assumptions, not the instruction-set compatibility, remain unconfirmed until the probe reports `ID_AA64MMFR0` and cache state. `KernelArchArmV8a`, `KernelArmGicV3`, `KernelEllisTimerGrant`, `KernelAllowSMCCalls` and printing are on; hypervisor support and userspace physical-timer access are off, matching fogona.

## 2.2 Kernel console (host)

Two outputs, because the UART may be unusable on a retail unit:

- **UART at 0x10870000.** Upstream seL4 has an Exynos serial driver; find it in the pinned archive (`src/drivers/serial/`) and check its compatible string and register use against the probe's notes in `loader.c` (`UFSTAT` bit 24 is transmit-FIFO-full, `UTXH` at 0x20). The Pixel's node is `samsung,exynos-uart` with `reg-io-width = <4>`.
- **ramoops.** `targets/moto-g-play-2024/violet-pstore.c` is a seL4 console that appends to a persistent-RAM zone; it uses the same signature and header as `plog.h`. Adapt it to the zone at 0xfd3ff000 and to continue after the loader's log rather than restarting it (read the header's size and append).

Select with a build option; default to ramoops until 1.3 says the UART works.

**Check without a phone:** the driver compiles into the kernel; a host test for the append logic if it is factored out (preferred: share `plog.h`).

### Result, December 23, 2026

Done. `--console ramoops` is the default; `--console uart` selects the upstream Exynos driver. The ramoops build maps every page of the 2 MiB zone at `0xfd3ff000` and produces a 200,056-byte kernel with SHA-256 `11b5e384ae18d180172f0aad193b22b8ce23011c2d0832de7fbf0173baac1666`. The UART build maps `0x10870000` and remains byte-identical to package 2.1 (`582cfa9d939000385f446aad45bfd16ff8ace3f4c395bcb5e68eb6c51237c7be`).

[tokay-ramoops.c](../../targets/pixel-9/tokay-ramoops.c) shares [loader/plog.h](../../targets/pixel-9/loader/plog.h) with the probe and host test. Its `plog_continue` accepts a valid nonempty Linux pstore header, resumes at the correct write offset, replays old bytes chronologically, and starts a new log on an empty or malformed header. The sanitizer-backed `test_loader.c` passes normal append, wrapped append, bad signature, oversized data, start-after-size, and inconsistent unwrapped-start cases. Neither console has been observed on the handset yet.

### UART mapping update, December 26, 2026

A complete `--console uart` system build exposed a selection bug: `kernel.py` had replaced only `stdout-path`, leaving `seL4,kernel-devices` mapped to ramoops. `select_console` now replaces both references, and [test_kernel.py](../../targets/pixel-9/test_kernel.py) checks that behavior plus the unchanged ramoops default. The generated `devices_gen.h` now maps `/serial@10870000` at `UART_PPTR`. The one-core UART kernel builds at 200,040 bytes with SHA-256 `89c8a6cd03d21c85a6253172e913146351e9e302d9a9e8fb03ad9e378a609455`; the complete 60-second handset image builds at `build/sel4/tokay-handset-uart/boot.img` with SHA-256 `304fa11466ecbd0be4d5c1256a83c25705082c6aeb13db79379cede548f81bec`. The ramoops kernel also builds successfully, and the actual Tokay QEMU system still reaches Home with every sampled native pixel matching its logical source. Neither handset image nor either handset console has been observed on the phone.

## 2.3 First boot on the handset (person)

Build with one core and a timed reset. Pass: seL4's boot lines and the Supervisor's first line in the retrieved log. Record the image SHA-256 and the log.

Known things to look at if it does not start: the watchdogs (if 1.3 showed one armed, the loader must stop it or the Supervisor must service it before this trial), the EL2-to-EL1 drop, and the GIC redistributor range (the published tree gives one 2 MiB range for eight frames; `platform/sel4/board/gic-single-core.py` exists because the first Moto needed its redistributor described per booted core).

## 6.2 Eight cores (host, then person)

After Home works: build with `cores=8`, secondary cores started with PSCI `CPU_ON` as fogona's `secondary_entry` does. The cores are three different types; nothing in the milestone depends on telling them apart.
