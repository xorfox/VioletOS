# Pixel 9 bring-up plan: first milestone

Draft, December 23, 2026, updated after the first RAM trials. The Pixel 9 has executed the probe loader's raw arm64 entry code, proven by the entry-hold/control timing in [findings](pixel9/findings.md); the full probe's report has not been retrieved. The "Measured on a handset" section is read-only data from one stock phone. Hardware facts marked **(DT)** were read from Google's published kernel device trees; everything marked **(verify)** is an assumption that Phase 0 must confirm on a handset.

## Milestone

A `fastboot boot` RAM trial on an unlocked Pixel 9 (`tokay`, Tensor G4 / `zumapro`) that:

1. starts the VioletOS loader, seL4 and the Supervisor,
2. shows Home on the panel,
3. responds to a finger on the glass (swipe Home, open Settings),
4. reports status to the Mac over a diagnostics channel, and
5. resets itself back to the bootloader after a timed trial.

Nothing is flashed. Stock Android stays intact on both slots. Storage, power management, Wi-Fi, cellular, audio, GPU, camera and fingerprint are out of scope.

This is the same shape as the Moto G Play 2024's first commit (`25af2166`, "Bring up VioletOS Home and Chipone touch"): 15 files, about 2,500 lines, a 30-second `fastboot boot`. That commit is the template for the file list below.

## What is known about the hardware

Source: `kernel/devices/google/zumapro` and `kernel/devices/google/caimito` on android.googlesource.com, branch `android-gs-caimito-6.1-android16`.

| Item | Value | Confidence |
| --- | --- | --- |
| CPUs | 8 cores, `arm,armv9.2`, MPIDR 0x000 to 0x700, PSCI 1.0 | DT |
| RAM base | 0x80000000 (the bootloader fills in the real size) | DT |
| Interrupt controller | GICv3, distributor 0x10400000, redistributors 0x10440000 (0x200000, 8 frames) | DT |
| Generic timer | 24,576,000 Hz; PPIs 13, 14, 11, 10 (INTIDs 29, 30, 27, 26) | DT |
| Debug UART | 0x10870000, Exynos type, 115200 8N1 | DT |
| ramoops | 0xfd3ff000, 4 MiB (2 MiB console); bootloader log at 0xfd800000 | DT |
| Watchdogs | 0x10060000 and 0x10070000, 30 s timeout | DT |
| Panel | 1080 × 2424, up to 120 Hz, DSI through `drmdsim0` / `drmdecon0` | DT |
| Touch | Synaptics TCM on `spi_20` (0x111d0000), 10 MHz, mode 0; IRQ `gpn0-0`, reset `gpp1-1`; rails LDO25M 1.8 V and LDO4M 3.3 V | DT |
| Boot image | Android boot header v4 | DT |
| Reserved RAM to avoid | 0x90000000 to 0x97000000 (ECT, GSA, GXP, TPU, AoC), 0xe8000000 to 0xeb000000 and 0xf6200000 (modem), 0xfd3f0000 to 0xfd900000 (debug) | DT |
| Entry state | EL2 (the stock kernel runs protected KVM, confirmed on the handset), x0 = FDT | EL2 measured indirectly; x0 verify |
| Bootloader framebuffer | Not described in the published device trees | verify |
| Serial access | USB-C SBU debug cable; off by default on the retail unit measured | verify |

Update, December 23, 2026: the [extracted stock tree](pixel9/stock-device-tree.md) gives the exact fixed reservations, including a 32 MiB ABL region and additional logging and DMA ranges not in this summary table. Its memory node is only a 2 GiB placeholder, and it has no framebuffer node; the live FDT is still required.

## Measured on a handset (December 23, 2026)

Read over `adb` from one retail Pixel 9 running stock Android, as the unprivileged `shell` user. Nothing was written to the phone and it was not rebooted.

| Item | Observed |
| --- | --- |
| Build | `google/tokay/tokay:17/CP4A.261205.008.B2/16937301:user/release-keys`, security patch 2026-12-05 |
| Bootloader | `ripcurrentpro-17.0-16433847`, active slot `_b` |
| Kernel | `6.1.172-android14-11-g685790ab5382-ab16614533` |
| Hardware | revision MP1.0, SKU G2YBB, 12 GiB Samsung LPDDR5, 256 GB Samsung UFS |
| Lock state | `flash.locked` 1, verified boot green, secure boot PRODUCTION. **Locked, not rooted.** |
| Hypervisor | `kvm-arm.mode=protected` with protected modules `exynos-pd,pkvm_s2mpu-v9` |
| Serial console | `ro.boot.serialconsole` 0, `console=null`, `tcpci_max77759.conf_sbu=0` |
| CPUs | 4 × part 0xd80 (Cortex-A520), 3 × 0xd81 (Cortex-A720), 1 × 0xd82 (Cortex-X4), all r0p1 |
| Timer interrupt | `arch_timer` on GICv3 INTID 30 |
| Panel | `google-tk4c` (`exynos_drm.panel_name=google-tk4c.248da00a`), 1080 × 2424, 60 and 120 Hz modes |
| Touch | `synaptics_tcm` on `spi20.0` under `111d0000.spi`, interrupt `gpn0` line 0; reports X 0 to 10799, Y 0 to 24239, 10 slots |

Device addresses seen under `/sys/devices/platform` and `/proc/interrupts` (GIC INTID in brackets):

| Device | Address |
| --- | --- |
| Debug UART; second serial | 0x10870000; 0x155d0000 |
| Watchdogs | 0x10060000 [799], 0x10070000 [800] |
| Touch SPI | 0x111d0000 |
| USB controller (DWC3) [434]; USB PHY; its S2MPU | 0x11210000; 0x11100000; 0x11070000 |
| DSI host [284]; DSI PHY | 0x19440000; 0x19460000 |
| Display controllers (DECON) | 0x19470000, 0x19471000; their S2MPU 0x19870000 |
| UFS [498] | 0x13200000 |
| Firmware mailbox (ACPM) | 0x15110000, 0x15440000; PMIC buses 0x15500000, 0x15510000 |
| ramoops | 0xfd3ff000 |

What the measurements change:

- **The device tree values hold on a retail unit.** UART, watchdogs, touch SPI, touch interrupt line, ramoops and the timer interrupt all match the published sources.
- **Entry at EL2 is now near certain.** Protected KVM cannot start unless the bootloader enters the kernel at EL2.
- **S2MPU is a real concern, not a hypothetical.** The phone has 28 S2MPU instances, including one in front of USB and one in front of the display, and on stock they are owned by a hypervisor module VioletOS will not have. Their state at handoff decides whether any DMA works.
- **The serial console is off on a production unit.** The SBU pins are not routed to the UART by default. Phase 0 must find out whether Fastboot can turn it on for an unlocked retail phone; if not, ramoops is the only early log.
- **Touch power goes through the PMIC.** The touch node's suppliers are two regulators on the `s2mpg14` PMIC, which sits behind the firmware mailbox. If the bootloader leaves those rails off, Phase 4 needs a mailbox client first.
- **The panel is `tk4c`.** The touch device tree I read maps `tk4a`; panel variants differ between units, so any panel-specific init must key off the bootloader's panel name. The panel exposes `te_option`, `te_rate_hz` and `te2_*` controls, which points to a tearing-effect-driven command-mode panel. That is an inference from node names: the driver source was not found in the published repositories and the nodes themselves are unreadable without root.
- **Touch coordinates are tenths of a pixel** (10800 × 24240 for 1080 × 2424), so the 1.5 scale becomes a divide by 15.

Still unreadable without root or an unlocked bootloader: the live device tree, `/proc/iomem`, the bootloader framebuffer, DECON and DSIM register state, and touch firmware version.

### From the bootloader

Read with `fastboot getvar all` and `fastboot flashing get_unlock_ability`; the phone was then rebooted to Android. Nothing was changed.

| Item | Observed |
| --- | --- |
| Unlock ability | `get_unlock_ability: 1`. **This unit can be unlocked.** It is currently `unlocked:no`. |
| Slots | current `b`; **slot `a` is marked unbootable** (`slot-unbootable:a:yes`, `slot-fastboot-ok:a:no`) |
| Partition sizes | `boot` 64 MiB, `vendor_boot` 64 MiB, `vendor_kernel_boot` 64 MiB, `init_boot` 8 MiB, `dtbo` 16 MiB |
| Largest download | `max-download-size` 0xf900000 (249 MiB) |
| Anti-rollback | `ap-ar-ns` 2, `ap-ar-s` 2 |
| Modem | `g5400c-260818-261007-B-16536938` (Exynos 5400) |
| Storage | UFS 3.1, Samsung KLUEG8UHGC-B0E1, 4096-byte logical blocks |

What this adds:

- **The phone is usable for the port**, at the cost of one factory reset when it is unlocked.
- **There is no fallback slot.** Slot `a` is already unbootable on stock, so slot `b` is the only working Android. That makes the plan's rule firmer: RAM trials with `fastboot boot` only, and nothing written to `boot_b`. Repairing slot `a` by sideloading a full OTA before unlocking is worth doing.
- **The `boot` partition is 64 MiB**, against 96 MiB on the Moto G Play. The milestone image is about 12 MiB, so it fits; the Moto's 71 MiB Wi-Fi image would not, which matters only after this milestone.
- **Anti-rollback counters are at 2.** Never flash older bootloader or firmware images than build CP4A.261205.008.B2 to this unit.

Two things fall out of the device tree table directly:

- The non-secure physical timer is INTID 30, the value `OPEN_TIMER_IRQ` already has for QEMU. The fogona override to 18 is not needed.
- Every core is 64-bit only at EL0. The port is AArch64 only; `moto32`-style builds and 32-bit open apps cannot run on this phone.

## Decision: keep the 720 × 1600 logical screen

Both supported handsets are 720 × 1600 and shared code states it literally (`supervisor.c` surface sizes and scanout loop, compositor budget, test fixtures; 31 shared files mention 1600). Parameterising that is a separate project.

For this milestone the system keeps its 720 × 1600 surfaces and the board's display backend scales by exactly 1.5 to 1080 × 2400, leaving 24 unused rows of the 2424. Touch divides coordinates by 1.5. First light can use an unscaled, centred copy if the scaler is not ready.

## Phase 0: reconnaissance on stock Android (no VioletOS code)

Needs an unlocked, non-carrier Pixel 9 and, ideally, a debug serial cable. Each item decides a later design choice.

**Prerequisite on the test handset:** the bootloader is now unlocked; unlocking factory-reset it. Slot `a` remains unbootable, so trials remain RAM-only. Android is at its setup wizard and ADB shell/bugreport access is unavailable until setup and USB debugging are completed. See [findings](pixel9/findings.md) for the current state and manual Fastboot sequence.

| Question | How to answer | Why it matters |
| --- | --- | --- |
| Does the bootloader leave a framebuffer, where, and what format? | Dump the live device tree (`/sys/firmware/fdt` on a rooted stock build) and read the DECON window registers | Both Moto ports draw into the bootloader's scanout. Without one, Phase 3 needs a DECON and DSIM driver. |
| Is the panel in video or command mode at handoff? | DSIM configuration registers; panel driver source in the Google tree | In command mode, writing pixels is not enough: something must trigger each frame transfer. **This is the largest risk in the milestone.** |
| What exception level and registers does the kernel get? | A 20-line loader that logs `CurrentEL` and x0 to the UART and ramoops | fogona's `head.S` already handles EL2 or EL1; confirm it applies. |
| Does `fastboot boot` accept a bare arm64 Image in a v4 boot image, and which DTB does it pass? | Try it with the 20-line loader | Decides whether `pack_boot_v4` from the fogona builder is reusable as is. |
| Live memory map and reservations | The same FDT dump | Fixes where the kernel, root task and app pool go. |
| Is a watchdog armed at handoff? | Read 0x10060000 and 0x10070000 from the loader | If so the loader or Supervisor must service or stop it. |
| USB controller state at handoff | Read DWC3 registers from the loader | fogona's diagnostics reuse the controller the bootloader initialised. The Pixel adds an eUSB2 PHY. |
| Are the touch rails on at handoff? | Probe the controller over SPI from the loader, as `fogona_probe_touch_spi` does | If off, the milestone needs a minimal PMIC write path. |
| Are the stage-2 memory protection units (S2MPU) in bypass when no hypervisor runs? | Attempt one DMA transfer; read S2MPU control registers | If they block DMA, USB and later storage fail in ways that look like driver bugs. |

**Gate:** a written record of each answer, with the factory build fingerprint, in `targets/pixel-9/README.md`.

Phases 1 to 6 are split into packages an agent can pick up, with their status, in [docs/pixel9](pixel9/README.md).

## Phase 1: loader

New `targets/pixel-9/loader/` modelled on `targets/moto-g-play-2024/loader/`.

- `head.S`: arm64 Image header, BSS clear, vectors for EL2 or EL1, `drop_to_el1`, PSCI reset. Start from fogona's.
- `loader.c`: log to the UART and to ramoops (the equivalent of fogona's pstore console), check the kernel ELF, place the kernel, `root.bin` and the initfs, paint a boot banner, enter seL4. Provisional placement, pending Phase 0: 256 MiB of kernel RAM at 0xa0000000, clear of every reservation listed above.
- `build.py`: reuse `pack_boot_v4` and the initfs layout; add `--timeout-sec` from day one so every trial ends in a reset.

**Gate:** banner on the panel and loader log on the UART from `fastboot boot`, then an automatic return to Fastboot.

## Phase 2: seL4 platform

- `targets/pixel-9/config.cmake` and `board.dts`: platform `tokay`, eight CPUs with the MPIDRs above, GICv3 at 0x10400000, timer at 24,576,000 Hz with PPIs 13/14/11/10, the chosen memory ranges, console.
- Kernel console: upstream seL4 ships an Exynos UART driver; confirm it is in the pinned 17.0.0 archive. Fall back to a ramoops console written like `violet-pstore.c`.
- Build the kernel in the target directory as the Moto G Play does (`build_kernel` in its `build.py`). That route does not use `kernel/sel4/aarch64/delta.json`.
- Start with `VIOLET_CORES=1`. Bring the other seven up after Home works.

**Gate:** seL4's boot output on the UART and the Supervisor's first line.

## Phase 3: Supervisor backend and display

- `targets/pixel-9/tokay_supervisor.h` providing the hooks fogona's first commit introduced: `wire_devices`, `map_devices`, `open_memory`, `camera_frame`, `display_map`, `usb_start`, `usb_stop`, `on_stop`.
- `supervisor.c` has seven `#ifdef VIOLET_FOGONA` hook sites. Rename them to board-neutral hooks in a small first pull request rather than adding a parallel `VIOLET_TOKAY` at each. `docs/fogona-rebase.md` recommends landing board contracts early for exactly this reason.
- `targets/board/tokay.json`: memory map, image regions and device windows, so `board.py check` covers the new board from the start.
- Display backend: map the bootloader framebuffer for Display and apply the 1.5 scale. If Phase 0 finds command mode or no framebuffer, this phase grows a minimal DECON frame trigger and the estimate below no longer holds.

**Gate:** Home visible and correctly proportioned, stable for the length of the trial.

## Phase 4: touch

- `targets/pixel-9/touch.rs`, selected through the `touch_backend` parameter `image/packages/build.py` already has.
- A polled Exynos USI SPI master plus the Synaptics TCM report protocol. The Google kernel tree has the full driver to read from. Poll first, as fogona did; wire the `gpn0-0` interrupt afterwards.
- The device tree shows the touch bus is shared with the always-on coprocessor through a "touch bus negotiator". With that coprocessor never started the application processor should own the bus; confirm in Phase 0's SPI probe.
- Host test for the report parser in `tests/integration`, per `AGENTS.md`.

**Gate:** a person swipes Home and opens Settings on the glass. Injected taps do not count, as the fogona guide says.

## Phase 5: diagnostics and trial control

- Preferred: the fogona pattern, a vendor USB control endpoint served from the Supervisor (status report, reset to bootloader), with a small libusb host tool. Depends on the USB findings in Phase 0.
- Fallback: UART only, with reset requested by timeout.

**Gate:** status read on the Mac from a running system; timed reset returns to Fastboot on ten consecutive trials.

## Phase 6: land it

- `make test-unit` and `make test-local` pass with the new board present.
- `targets/pixel-9/README.md` records the factory build, each Phase 0 answer, the image SHA-256 and what was and was not checked on the handset.
- Enable all eight cores and repeat the gates.
- List the Pixel 9 as experimental, not supported.

## Files this milestone adds or changes

| Path | Change |
| --- | --- |
| `targets/pixel-9/{board.dts,config.cmake,build.py,README.md}` | new |
| `targets/pixel-9/loader/{head.S,link.ld,loader.c}` | new |
| `targets/pixel-9/{tokay_supervisor.h,touch.rs,tokay_host.c}` | new |
| `targets/board/tokay.json` | new |
| `system/supervisor/supervisor.c`, `platform/sel4/board/memory.h` | board-neutral hooks |
| `kernel/sel4/aarch64/delta.json` | list the platform files |
| `image/packages/build.py` | select the Pixel touch and display backends |
| `Makefile` | a `pixel9` target |

## Risks, in order

Update, December 23, 2026: the bootloader's log confirms the panel is command-mode with display stream compression in the path, so risk 1 below is the expected case. See [findings](pixel9/findings.md).

1. **Display handoff.** No framebuffer, or a command-mode panel, turns Phase 3 from mapping memory into writing a display controller driver.
2. **Touch power.** If the rails are off, the PMIC is reached through Samsung's firmware mailbox protocol, not plain registers.
3. **S2MPU and USB.** DMA blocked by the memory protection units, or an eUSB2 PHY the bootloader powered down, removes the USB diagnostics channel.
4. **No serial cable.** Without the UART, the only early output is ramoops read back after a reset, which makes Phases 1 and 2 much slower.
5. **Churn on main.** About 1,500 commits landed in the month before this draft. Keep each phase a small pull request and rebase often.

## Effort

If Phase 0 comes back favourable (framebuffer present, video mode or self-refreshing, touch powered), the milestone is comparable to fogona's first commit plus the display scaler and the hook rename. If the display risk lands, the display controller work dominates everything else here.
