# Pixel 9 port: findings from the handset

What has been observed on the test handset, in the order it was learned. Read this before any package that touches the loader, the boot image, the display or the trial procedure. Each entry says how it was observed, so it can be repeated.

Handset: retail Pixel 9 (`tokay`), build `CP4A.261205.008.B2`, bootloader `ripcurrentpro-17.0-16433847`, hardware MP1.0. All of this is from December 23, 2026.

## State of the handset after the December 24 trials

- **Bootloader unlocked** (`fastboot getvar unlocked` says yes). The phone was factory-reset by the earlier unlock.
- Android setup and USB debugging are now complete. A normal installed boot on slot `b` reports `ro.product.device = tokay` and `sys.boot_completed = 1`; ADB shell and reboot work.
- All trials remain RAM-only. No partition, slot or userdata write was requested. Do not select Recovery's **Factory data reset** item after a failed RAM boot.

## What is established

### 1. `fastboot boot` needs a verified-boot footer, even unlocked

- An Android boot v4 image with a valid header and kernel but **no AVB footer** is accepted by the host (`Booting OKAY`) and then the phone is back in Fastboot about 2.5 s later, as a new bootloader session. It never runs the kernel. Tried nine times with different kernels, including one that does nothing but wait; all identical.
- The same image with an **unsigned hash footer** (`avbtool add_hash_footer --partition_name boot --partition_size 67108864 --algorithm NONE`) leaves Fastboot and does not come back.
- [build.py](../../targets/pixel-9/build.py) now writes that footer itself (`avb_hash_footer`); its output was compared byte for byte with `avbtool` 1.3.0 for the same salt.
- The image is padded to the 64 MiB partition size, as the stock image is. Whether a smaller padded size also works was not tried.
- How it was told apart: watching USB enumeration passively with `ioreg -p IOUSB` after the boot command. Do **not** time a trial by sending another Fastboot command straight after `boot`; the reply comes from the new bootloader session and looks like an instant reset.

### 2. The raw arm64 image executes on the handset

- Three later RAM-only trials were timed with macOS `ioreg`, from Fastboot USB product `0x4ee0` disconnecting to Android USB product `0x4ee7` appearing. The full no-hold probe took 33.383 s; `--entry-hold` took 40.212 s; an entry-only immediate-reset control took 30.108 s.
- The control was identical to `--entry-hold` except that its first `movz x9, #0xea6, lsl #16` (the ten-second counter constant) became `movz x9, #0`. The hold and control differ by **10.104 s**, the programmed delay within USB measurement error. This proves entry into our raw image; LZ4 compression is not required.
- Image hashes and the full timing table are in [the target's handset record](../../targets/pixel-9/README.md#handset-record). No partition was written.
- Both entry-only variants reset into Android, not Fastboot. The full probe returned to Android too, but Android's setup wizard prevented retrieval of its ramoops log. Thus entry is proven, but the probe's reports and whether ramoops survives are still unverified.

### 3. The bootloader's own log is readable

- `fastboot oem dmesg` prints the current bootloader session's log on an unlocked phone. A redacted copy is in [targets/pixel-9/logs](../../targets/pixel-9/logs/bootloader-dmesg-2026-12-23.txt).
- It covers **only the session since the bootloader last started**. It says nothing about why the previous boot attempt ended.
- `fastboot fetch boot_b` is refused (`Fetching restricted partition`). `fastboot oem help` is not a command.

### 4. What the bootloader log says about the hardware

| Subject | Log line (abridged) | Consequence |
| --- | --- | --- |
| Bootloader | `welcome to lk/MP`, `BL type: official build` | It is LK-based, like the Moto G Pure's. |
| Panel mode | `dsim_probe -: dsim0 driver(cmd mode) has been probed` | **Command mode is confirmed.** The plan's largest display risk is real. |
| Display controller | `decon-int: max win6, command mode, hw trigger` | Frames are sent on a hardware trigger (the panel's tearing-effect signal), not continuously. |
| Display path | `d_path(0xB1) DSCC DSC_ENC1 DSC_ENC0 OFIFO.0`, `sel(0x0) OFIFO.0 - dsim0 - google-tk4c` | **Display stream compression is in the path**, two encoders. The panel takes compressed data; the controller compresses in hardware. |
| Boot window | `Display 1st window(5) xres(1080) yres(2424)` | The bootloader draws through window 5 at full panel size. Its buffer address is not in the log. |
| Panel | `Succeeded to read panel product id : 0x248da00a`, `use panel google-tk4c for dsim0` | Matches the kernel command line seen earlier. `dsim1` has no panel. |
| USB | `USB Pipe3 Initialization`, `failed to get eUSB revision -62`, `Set EUSB Ref clock auto`, `[UDC] new high-speed device found` | The bootloader runs the controller in device mode at high speed through the eUSB path. |
| PMIC | `acpm locks regulators`, `S2MPG_M CHIPID read: 0x10`, `S2MPG_S CHIPID read: 0x10` | Regulators are held by the firmware mailbox from the bootloader on. |
| SoC | `Soc Product ID: 0x09875`, `Soc rev: A1` | |
| Reset record | `Reboot reason: 0xcafe - User Reboot`, `Reboot mode: 0xfc - Bootloader` | The values behind the `pixel-reboot` node: mode 0xfc means "bootloader". Useful to package 5.2. |
| Kernel debug record | `[LNXDBG] magic_number must be 0xcceeddff but 0x00000000` | The bootloader looks for a record a Linux kernel leaves (the `debug_kinfo` reservation at 0xfd3fe000). Harmless for us. |

### 5. The stock boot image, for comparison

- Fetched from Google's factory zip for this exact build with [fetch_stock.py](../../targets/pixel-9/fetch_stock.py) (15 MB of a 4.3 GB file). Its AVB digest equals the `ro.boot.vbmeta.boot.digest` the phone reported, so it is the image the phone runs.
- Boot header v4, `ramdisk_size` 0, `os_version` 0, `header_size` 1584, four zero reserved words, empty command line. [build.py](../../targets/pixel-9/build.py) writes the same required fields for the VioletOS image, whose ramdisk is also empty.
- Kernel: **LZ4 legacy frame** (magic `02 21 4c 18`), 16.7 MB.
- AVB footer signed SHA256_RSA4096, with properties for OS version, fingerprint and patch level.
- The same zip holds `init_boot.img`, `vendor_kernel_boot.img` and `dtbo.img`. The generic Android first-stage ramdisk belongs to `init_boot`, not the empty ramdisk area in `boot.img`; the vendor tree carries the device tree. The latter two are extracted and overlay 59 is applied; see [the stock device-tree report](stock-device-tree.md) for the memory map, reservations and absence of a framebuffer node.

### 6. December 24 log-retrieval attempts did not prove seL4 execution

- Production Android still refuses `/sys/fs/pstore`, `dmesg` and `adb root`. Two bugreports had no VioletOS marker and reported `PSTORE unable to get a real pram`.
- A stock-kernel diagnostic image was intended to run a static `/dev/mem` reader from a modified first-stage ramdisk. The attempts reached Android Recovery's generic **Cannot load Android system** screen. Recovery ran as the unprivileged `shell` user, had no `/dev/mem`, and denied `/tmp/recovery.log`; it could not retrieve the memory regions. A normal `adb reboot` then restored the installed Android system with `sys.boot_completed = 1`. No factory reset was done.
- Host inspection found faults in that diagnostic package: its added CPIO records used filename-only rather than absolute record alignment, and its v4 header had `header_size = 0` with nonzero reserved words. The local builder was corrected. `cpio` then parsed all 39 records, including `bin/dumpmem` and `system/etc/init/dumpmem.rc`, and the header matched the stock v4 layout. The corrected image, SHA-256 `b28e0f34d7eb00cfb2fbffa9f42297e858c6b9bbb5dbaf70b8d61d60da873343`, was **not booted**. This host validation is not evidence that the diagnostic route works.
- A new opt-in probe (`--usb --hold-sec 60`, image SHA-256 `07df104d4481a729b0d3cb95d4664546c36a8140b786484fd46ad4bd5e6c6f61`) attempted to expose the existing probe log through a read-only DWC3 vendor request. Its fake-register host tests passed and the normal QEMU probe still completed. On the handset no `1209:0002` device appeared during the 60-second host listen, and the phone was not enumerating as Fastboot, ADB or the VioletOS device afterward. This suggests a hang in or before USB initialization, not a successful diagnostics channel. A roughly 30-second Power hold restarted the handset through the normal unlocked-bootloader warning into installed Android; ADB then confirmed slot `b`, `sys.boot_completed = 1` and verified-boot state `orange`. Do not repeat that image; the controller/PHY/S2MPU initialization needs further host analysis first.

### 7. QEMU-first validation of the complete staged system

- With the native Rust 1.91.1 toolchain, the ordinary AArch64 system test reached four-core seL4 startup, the Supervisor and Open Runtime, **Home ready/shown** and a drawn 720 × 1600 screen. The run later failed in the separate `abi64` phase, so the full system suite is not recorded as green.
- The Pixel staging loader was then run around the known-good one-core qemu64 kernel, Supervisor and apps. Its first boot stopped after `stage: MMU on, entering seL4` only because the observer waited on the wrong console: QEMU's exception log showed seL4 traps and Supervisor SVCs, while the full system log lives in shared RAM. The existing `targets/qemu/test_system.py` harness now has an opt-in `--tokay-stage IMAGE` mode with the correct shared-log and framebuffer checks.
- `python3 targets/qemu/test_system.py --tokay-stage build/sel4/tokay-qemu-stage-1core` passes: process manager, Open Runtime ready, Home started/ready/shown and 11,406 nonblack sampled pixels. This proves the Pixel loader's live-FDT checks, ELF placement, EL1 page tables and entry convention with the real seL4/Supervisor/Open Runtime/Home software **in QEMU**. It does not model Pixel MMIO or prove execution on the handset.
- The two experimental USB images did not enumerate as `1209:0002`. The first had an implementation bug (DWC3 registers based at `0xc100` instead of `0xc000`) and needed a manual Power hold. The second corrected those offsets, used Google's documented S2MPU-v9 bypass and bounded waits; it returned to Android by itself but still produced no USB device. No further USB-register variant has been tried.
- After that QEMU pass, the complete one-core handset image was rebuilt and run once from RAM: SHA-256 `fff5489e33243729033e84ffd51245b79527262459e36d4c32269d36a9dc8336`. The phone returned to installed Android on slot `b` with `sys.boot_completed = 1` and boot reason `watchdog,apc,early`. The reset reason alone proves nothing about which code ran. Its bugreport contains no VioletOS or seL4 lines and no probe start marker. Android registered ramoops, but the previous-console section contains only `PSTORE unable to get a real pram`; pstore also reports an invalid deflate size. Thus seL4 and Supervisor execution on the handset remain unproven.

### 8. Slot-A diagnostic flash and recovery

- The owner subsequently authorized partition writes and asked not to be depended on for button presses. Slot B was kept as the known-good fallback. Slot A received the exact stock `boot.img`, `vendor_kernel_boot.img` and `dtbo.img`, plus a modified `init_boot` intended to enable root ADB and readable pstore. Its archive and v4 header were host-validated, but slot A did not expose ADB or Fastboot after three minutes. A manual Fastboot entry was required; `fastboot set_active b` then restored stock Android with `sys.boot_completed = 1`, `ro.build.type = user`, `ro.debuggable = 0` and `ro.secure = 1`. Do not repeat that diagnostic flash; its failure has not been isolated to the image versus the rest of slot A.
- `fastboot oem uart list` showed `apc enabled = 0` at 115200 baud. `fastboot oem uart enable` succeeded and a second listing showed `apc enabled = 1`. A USB-Cereal or equivalent SBU adapter is still required to read that output.
- Current state: slot B is active and healthy; slot A remains experimental. Further writes are paused until there is a console and a proven automatic recovery path. The complete image builder accepts `--console uart`; QEMU validation remains the gate before hardware trials.

### 9. Display and diagnostic-console attempts after the QEMU pass

- Early DPP probes went from the unlocked warning straight to the Google G with no Violet banner. The incorrect attempt replaced DPP5 and requested only a window shadow update. The working sequence came from the freestanding caiman-xnu handoff: read the live framebuffer from **DPP0 at `0x19900040`,** paint it, then write **`0x3061` to `DECON0_TRIG_CON` at `0x19470030`** to unmask TE-driven refresh. The owner then confirmed the first purple Violet banner on the handset. This proves a usable scanout path without pstore or USB. The Supervisor backend now uses that same DPP0 live address and trigger; the full Home trial is verified separately below.
- `SMC_CMD_PRIV_REG` was added for the protected reboot-mode register, matching Google's reset driver. It did not return the small probe to Fastboot; Android again reported `watchdog,apc,early`. This suggests the probe did not reach its reset routine, not that another reset variant is needed.
- Several `init_boot_b` diagnostic images were tested because the stock shell cannot read pstore or `/dev/mem`. Property-only debug changes were overridden by the final system. Late init services were not loaded. A wrapper `/init` did execute the untouched stock `/init.stock`, proving the wrapper path, and `/dev/kmsg` did carry its `VIOLET_DUMP` messages into a bugreport. `/dev/mem` returned `ENXIO`, `/proc/kcore` was absent, and direct metadata mounting failed. The pstore wrapper initially exceeded a five-minute wait but did finish and print `console-ramoops-0` through `/dev/kmsg`, so pstore is a working retrieval channel even though it is slow. Stock `init_boot.img` was restored after the failed alternatives.
- These attempts yielded no DPP descriptor and no VioletOS/seL4 log. The pstore wrapper was also run after the complete staged VioletOS trial: it read `console-ramoops-0` successfully, but the capture contained only stock firmware/Android messages and no VioletOS, staging, seL4 or Supervisor lines. Debugfs was not a fallback: mounting it returned `ENOENT`, and polling for `dri/0/crtc-*/reg_dump` produced no file. Do not repeat the failed memory-device, metadata or debugfs wrappers. The APC UART remains enabled as the clean console path.

## December 26 staged-system trials

- The on-panel console proved `Bootstrapping kernel` and `Booting all finished, dropped to user space`. The first failures were untyped retypes, not a failure to enter seL4.
- The Supervisor's 32 MiB shared-RAM cap was removed, and `spare_ram_in` now accounts for `seL4_SlotBits` when comparing a CSpace's object size with an untyped block's size. The allocator regression test and all 370 host unit tests pass.
- UART selection now changes both `stdout-path` and `seL4,kernel-devices`; the generated UART mapping contains `/serial@10870000` at `UART_PPTR`.
- `VIOLET_TOKAY_QUIET_FDT=1` keeps FDT parsing but suppresses its verbose report. This avoids spending the trial window on the framebuffer console's per-glyph output. `VIOLET_TOKAY_FB_CONSOLE=1` draws the kernel log, and `VIOLET_TOKAY_FB_CONSOLE_SLOW=1` presents every glyph immediately when a photograph is needed.
- The GIC system-register handoff is preserved when ABL already enabled it, and the physical-timer PPI is non-secure Group 1. The experimental timekeeper polling path was not kept: it prevented the Open Runtime from starting, and the first milestone continues to use the existing polling mode.
- The latest candidate, `build/sel4/tokay-handset-candidate/boot.img` (SHA-256 `26dab59d4eb15870fd0ce7754700609b382b45089ca56aeff6739efb6f44e49e`), returned to Android on slot B after **179 seconds**, matching its 180-second trial. This is evidence that the current boot and timeout path complete, but it is not visual evidence of Home or a finger on the glass. Android's pstore again contained only stock firmware messages.
- Later measurements showed that a normal slot-B reboot takes **65–79 seconds** to expose ADB, so the earlier 75-second cutoffs were inconclusive. All subsequent trials used at least 210 seconds and recorded `ro.boot.bootreason`; the staged failures returned in about 180 seconds with `watchdog,apc,early`.
- The kernel tick is again the architectural **virtual timer (INTID 27)**. The standalone MPIDR/TYPER probe measured **redistributor bank 2** for the boot CPU, so the kernel now maps only that bank instead of overflowing the 230-entry bootinfo limit with all nine. The loader also sets `CNTKCTL_EL1.EVNTEN`, which was previously cleared. The Open Runtime and Supervisor use bounded yield-and-poll startup rather than depending on WFI. These changes pass the complete staged QEMU Home test with 25,664 nonblack sampled native pixels, exact 1.5× source pixels and 24 black bottom rows.
- A polling Home-check image returned in **181 seconds** with `watchdog,apc,early`, without an early Home milestone. A no-hardware-Touch control with the measured bank and `EVNTEN` also returned in **186 seconds**, so Touch initialization is not the remaining blocker. Raw PSCI and direct watchdog/PMU reset variants, an EL2 hypervisor build and a separate debug-info marker were tried and **not retained**: none produced a verified handset log or Home. USB-only ramdump was enabled once but did not engage and was disabled again. Physical Home, touch and a usable execution log remain unproven.
- After cleanup, all **370 host unit tests pass**, the CapDL artifact is regenerated, the concurrent host route test passes with its larger listen queue, and the staged QEMU Home test passes again. No partition was flashed during any of these trials.

## What is not established

- **Whether the full probe reaches its report and reset on the Pixel, and whether the ramoops log survives.** The full footed probe returned to Android, but direct pstore access is denied and bugreports contain no probe marker.
- Everything the probe was written to report on the handset: entry level, x0, live memory map, framebuffer, watchdog, UART and USB state. The QEMU staged pass is not handset evidence.
- Correctly proportioned Home on the physical panel and a physical swipe/tap that opens Settings. The 179-second trial had no observer. USB diagnostics and ten automatic returns to Fastboot also remain open.

## Corrections to earlier documents

- The plan and the target README said a probe trial "resets by itself" back to where a person can continue. After a successful hand-off the phone boots **Android**, so each trial costs a full Android boot and an `adb reboot bootloader` (or manual Fastboot entry while ADB is unavailable), unless the loader writes reboot mode 0xfc first (package 5.2).
- The probe's `--stop-after N` and `--entry-hold` options exist to bisect an early reset by timing. They were built while chasing finding 1 and are still useful, but the timings must be taken from USB enumeration, not from a Fastboot command.

## Next, in order

1. **Get a VioletOS-owned handset execution log.** The QEMU-validated complete image has now had its one RAM trial and left no readable log. Use a debug serial cable rather than more memory-write or USB-register guesses. The other possible channel is a format-correct writer for the published bootloader-log reservation, not another marker at its first byte. Do not repeat the stock diagnostic images, either experimental USB image, raw-entry timing or LZ4 experiments.
2. **Only after the handset log is retrieved,** validate the live FDT layout and proceed to display/touch backend work. The one-core staged system has already passed in QEMU; further software changes should follow that same QEMU-first sequence.
3. **Display:** with command mode, DSC and no stock framebuffer node confirmed, package 3.4's "stop and report" branch is the expected one. The open question for a new display package is whether the bootloader leaves window 5, the DSC encoders and the hardware trigger running at hand-off, so that writing pixels into the window's buffer still reaches the glass on the next tearing-effect pulse. The probe's live FDT, `DECON` and `DSIM` dumps are the evidence to collect. The stock tree and its reservations are in [stock-device-tree.md](stock-device-tree.md).
