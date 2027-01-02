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
- The quiet-FDT option was later found to define `out_char(c)` as a macro that discarded its argument, including the `*s++` side effect in `out_str`. Optimized handset loaders therefore became a 28-byte stub; timer and Touch conclusions drawn from those images are invalid. Suppression is now scoped to `fdt_report`, later stage logs remain live, and `build.py` refuses a staged image without `stage_el1_main`. Normal and quiet host tests pass, and the quiet staged QEMU Home test passes with the usual 25,664 sampled nonblack pixels and exact 1.5× scaling.
- With staging repaired, immediate PSCI milestones proved Supervisor entry, completion of `wire()`, and all service/Launcher start calls. Tokay's root health receive is now nonblocking with a yield: the Open Runtime reaches `ready` only with that change. Its initial priority stays at 100 until the timer self-test succeeds. A read-only bootstrap mapping of the Open Runtime log plus this polling loop provides an Open Console through Android pstore.
- Bugreports now contain the loader, seL4, Supervisor and Open Runtime logs. Open Runtime starts `/apps/home` and the architectural timer self-test passes, but Home then exits with status 139. The detailed fault record has `valid=true`, `held=true`, `resolved=false`: the process manager repeats a valid mapping until its 1,024-fault spin guard fires. This is a mapping/TLB visibility failure, not a missing VMA or an app-region error. The physical DPP0 base is `0xfac00000` (64 KiB-aligned), so the suspected base-alignment stop does not fire on this unit.
- The real-Touch backend had two missing USI pages (`0x11003000` and `0x11021000`) and a CMU mapping that overlapped the Touch event ring at `0x09007000`. Those mappings are corrected and covered by a host regression test. All **372 host unit tests pass** after these changes. Physical Home and physical touch remain unproven.

## December 27–28 physical-system results

- The safe five-piece app pool is 272 MiB: 64 MiB at `0xb0000000`, 32 MiB at `0xb4000000`, 32 MiB at `0xc0000000`, 16 MiB at `0xc2000000`, and 128 MiB at `0xc8000000`. These avoid secure DRAM and `seclog`; the last piece is correctly 128 MiB-aligned. Home reaches `ready` and `shown` on the handset with this pool.
- The boot CPU's measured MPIDR/TYPER match selects redistributor bank 0 at `0x10440000`. The handset kernel uses the nonsecure physical timer, INTID 30, through `KERNEL_TIMER_IRQ`; staged QEMU retains its proven virtual timer, INTID 27. The timer-node generator needs the complete four-interrupt list and selects index 1 on the handset and index 2 on QEMU. Ten- and sixty-second trials returned through the physical-timer/PSCI path rather than waiting for the old early watchdog.
- Physical Touch is working on Synaptics `S3908GA1B0-15.0` (build `0x43a356`). ACPM channel 2 enables the existing rails without changing voltage selectors (LDO4 `0x3c -> 0xfc`, LDO25 `0x2c -> 0xec`). Reset, USI/SPI clocks and TouchComm IDENTIFY, application information, report layout and report enable all complete. The owner opened Settings with a physical tap and later supplied a photograph of correctly proportioned Settings on the panel.
- The first app-stability report ended in `APC Watchdog Early`, not an application fault. Touch polling also busy-waited 2 ms on every empty report. Removing that delay reduced the measured slowest Touch poll from about 2.77 ms to 0.89 ms. Tokay's one-core Runtime now takes the same lower-priority relief turn after a busy 4 ms interval as multicore Runtime; other one-core systems keep their established scheduling.
- The decisive watchdog defect was build plumbing: `VIOLET_TOKAY_WDT_MAINTENANCE=1` reached the kernel but not the Supervisor, so the Supervisor keepalive was compiled out. [system.py](../../targets/pixel-9/system.py) now passes it to both and enables it by default (`=0` remains available for diagnostics). A corrected 180-second trial returned after 290 seconds including Android startup, beyond the former roughly 120-second VioletOS watchdog limit. The owner then used the exact final no-timeout RAM image for more than three minutes, opened several apps and reported stable, responsive scrolling. A default build with no watchdog environment override reproduced that final image byte for byte.
- The first attempted installed boot on slot A did not execute the Violet loader and fell back to healthy stock slot B. The bootloader's preserved DSS record says `Last AVB: avb_ret=ERROR_VERIFICATION` and names `boot,init_boot,dtbo,vendor_kernel_boot`. A custom `boot_a` therefore cannot boot with the old signed slot-A metadata even though the same image works through `fastboot boot`.
- With the owner's explicit authorization for this additional slot-A-only partition, [vbmeta.py](../../targets/pixel-9/vbmeta.py) verifies the factory RSA-4096 signature and emits algorithm-NONE, flags-3 metadata with all descriptors and rollback data preserved. AOSP's pinned `avbtool` accepts the result. Factory `vbmeta.img` SHA-256 is `d8d7872d6a1e1a5c284cc8985aeda1ec22e2fda6414d2781034d68485f859234`; the unlocked image is `b812dc6de301a9fd246118a5f22e60386840ab8ad8cadb9582d5be33b0d194a9`. Slot B remains untouched.
- The final RAM-validation image is `build/sel4/tokay-pixel9-final84/boot.img`, SHA-256 `52ecb93c9b8c695e4ec2c527becce8b8ec9245f85bf69cd0b9a7cf41c88d6ea1`. All **377 host tests pass**, the complete capability verification passes, and staged QEMU passes with Home ready/shown, **25,664** sampled nonblack pixels, exact 1.5x source pixels and 24 black bottom rows.
- That exact image was then written to `boot_a`, the verified flags-3 image was written to `vbmeta_a`, and slot A was selected. The installed system reached VioletOS Home from storage; the owner confirmed physical Touch and apps work. No slot-B partition was written. This supersedes the earlier RAM-only and failed-installation entries above.

## December 28, 2026: what a RAM trial can report, and what wedges the bootloader

- The radio probe ran on the handset: `fastboot boot` of the image with SHA-256
  `c65852ea82aefa9a4ff5ad64ad31bfa8edce44d0bcfb7316ae8ab3590d9bd6c1` (a
  60-second hold), and the phone was off the bus for about 135 seconds before
  coming back as stock Android on slot `b` with boot reason
  `watchdog,apc,early`. **Its log was not retrievable.** The bootloader's own
  log fills the ramoops console zone on every boot, so Android's pstore sees
  only stock firmware messages: the bugreport's `LAST KMSG
  (/sys/fs/pstore/console-ramoops-0)` section holds the bootloader's log, and
  `pstore` itself reports `unable to get a real pram`. That settles the
  question the earlier entries left open: **a probe's log cannot come back
  through pstore on this phone.** The panel and the APC UART remain the only
  ways to read a probe's output, and this handset has no serial adapter.
- `fastboot oem screencap` exists and answers `OKAY` with no data, with or
  without arguments. `fastboot oem ramdump` exists with the modes
  `enable|storage|usb`; `enable` answers `OKAY`, and the earlier USB-mode
  attempt still did not engage. `fastboot oem dmesg` prints only the current
  bootloader session. There is no `oem` command that reads memory:
  `read_mem`, `memdump`, `dump`, `read`, `devmem` and their variants all answer
  `Invalid oem command`.
- **`fastboot fetch` on a name the bootloader does not list wedges it.**
  `fastboot fetch screencap out.bin` was accepted, transferred nothing and hung;
  after the host gave up, the bootloader kept enumerating (`fastboot devices`
  still listed it, and USB control transfers still worked) but stopped reading
  commands: `getvar`, `oem dmesg` and `reboot` produce no reply, and a raw
  libusb client
  ([fastboot_raw.c](../../targets/pixel-9/fastboot_raw.c)) shows the bulk OUT
  endpoint timing out on every write. Clearing endpoint halts and a USB device
  reset do not help; a power hold of about 30 seconds does. Do not run
  `fastboot fetch` on anything the bootloader does not list.
- The consequence for the radio work: the probe gained a channel that does not
  need the log. `--radio-report ADDR:SHIFT:BITS` reads one register and holds
  for `--report-base` plus the value, and
  [radio_trial.py](../../targets/pixel-9/radio_trial.py) measures how long the
  phone stays off the bus, which is how a value reaches the Mac.

## December 29, 2026: the length of a trial as a channel

With the log unreadable, the radio probe reports a value through how long the
phone stays off the bus. What the handset showed:

- **The step is one second and the overhead is fixed.** With a 1-second base, a
  reported 0 and a reported 15 measured 89.76 s and 104.49 s off the bus, and a
  reported 7 measured 96.69 s. The Fastboot return path repeats to about
  0.05 s.
- **Reloading the watchdogs during the hold ends the trial at once.** An
  earlier build kicked both watchdogs four times a second, and holds of 1, 6
  and 16 seconds all came back after 88 seconds. The hold must not write the
  watchdog reload register.
- **The return path decides the overhead.** Writing reboot mode `0xfc` and then
  resetting with the watchdog brings the phone back to Fastboot; the same write
  with a PSCI reset, and a plain watchdog reset, bring it back to Android,
  about 30 seconds later and with about ±6 s of noise. Only a Fastboot return is
  a usable sample, so `radio_trial.py` retries a trial that came back as
  Android.
- **Holds beyond about 30 seconds are cut short**: a 40-second hold came back
  as Android, which is what the watchdog the bootloader leaves armed would do.
  The usable window is a 1-second base plus a value up to about 20, so a
  four-bit field takes one trial and a byte takes two.
- **Re-attaching USB at the end of the hold does not enumerate.** Clearing the
  DWC3 soft-disconnect and starting the core, with the S2MPU opened for its
  DMA, left the phone off the bus until after the reset, like the earlier
  `--usb` attempts.

## December 29, 2026: what the radios do on the handset

Measured through the length of the trial (see above), one register field at a
time. The channel was checked first against a register whose value is known:
the GIC distributor's implementer nibble read back `0xb`, so a non-zero value
does reach the Mac and a zero is a real zero.

- **Every radio register reads 0 at handoff.** UART18's `UCON` bits 3:0, the
  USI18 protocol word, the Bluetooth `REG_ON` and `DEV_WAKE` pin functions, the
  Wi-Fi `WLAN_EN` and `PERST` pin functions, the PCIe channel 1 PMU control, the
  sysreg's link and PCS lane bits and the first nibble of the S2MPU in front of
  the Wi-Fi port. The bootloader leaves both radios off, as its log suggested.
- **UART18's path is alive.** A diagnostic that writes the USI protocol word
  (UART), clears the USI block's reset, asks for its clock, configures the UART
  and muxes `gpa3-0..3` to function 2 reported every one of its eight bits set:
  all of it reads back as written.
- **UART18's clocks were gated, and forcing them on is what made the
  controller answer.** The stock tree gives `serial_18` clock ids 11 and 16,
  which are `MUX_APM_FUNC` and `DOUT_CLK_APM_USI1_UART`: UART18 is the APM USI1
  block, and its path runs through the APM CMU at `0x15400000` —
  `GATE_CLKCMU_APM_FUNC` at `+0x20d4`, the divider at `+0x1818`, and the
  block's ipclk and pclk gates at `+0x20f4` and `+0x20f8`. All four gates take a
  forced-on write (manual, clock running), and the muxes select
  `PLL_ALV_DIV2`. With them on, **the controller answers HCI Reset, Read Local
  Version and the vendor chip-id command `0xfc79`** — outcome 4, the same in
  three consecutive trials at 40 MHz — and the chip id's first byte reads
  `0x55`. Read BD_ADDR still does not answer, which is what an unpatched
  Broadcom part does: the stock driver downloads the minidriver and the `.hcd`
  patch before it asks for the address.
- **The earlier silence was the clock gates, not the power sequence.**
  nitrous's power sequence (REG_ON low, a DBO pulse, 30 ms, REG_ON high, a
  second pulse, DEV_WAKE high) followed by HCI Reset produced no bytes at all
  while the gates were closed: a raw read of the first byte came back empty,
  and twelve clock rates with both fraction encodings produced nothing.
- **The Wi-Fi endpoint powers up, and the root complex now reads.** WLAN_EN,
  PERST, the PMU's PHY isolation bit (through the secure monitor, with an MMIO
  fallback), the sysreg's link 1 and PCS lane 0, the shareable window and the
  S2MPU's per-VID protection all took their writes and read back. The endpoint
  sits on HSI2's single-lane controller (`PCIE_GEN3A_1`), whose clock gates are
  in CMU_HSI2 at `0x13000000`: all eight of the ones the driver touches take a
  forced-on write (manual, clock running, no automatic gating), and with them on
  **every root-complex window reads without faulting** — ELBI's first word, the
  LTSSM enable and link-status registers, and the DBI, SOC, PCS, PHY and IA
  blocks. Before that the same reads faulted, which is what an unclocked block
  does.
- **The Wi-Fi link state machine now runs, and stops in detection.** The
  establish-link sequence is ported in the driver's order: the channel's PMU
  bit, the PHY configuration `exynos_pcie_rc_pcie_phy_config` does for channel
  1 with a Broadcom endpoint (the input clock, the external PLL, the PMA and
  per-lane settings and the PCS, with the PMA reset asserted and released
  around them), PERST released after the PHY is configured, the ELBI words, the
  root complex's own configuration, the state history buffer, and then the link
  state machine. Every write goes through, and the trial reports how many did.
  Polling the link status while the link trains is what took the loader down:
  one read two seconds after enabling the state machine works, and it reports
  **DETECT ACT** (and POLL ACTIVE before the clock-request pin was muxed to its
  hardware function), so the root complex is looking for a receiver and the
  endpoint is not answering.
- **A probe trial now has a text channel.** `--radio-usb-log` brings the
  loader's read-only gadget (1209:0002) up after the value's hold and serves
  the loader's log over vendor request 0x52; `targets/pixel-9/log_trial.py`
  boots the image, waits for the gadget, reads the log until it stops growing
  and prints it with the value the report held for. One trial now reports every
  register a probe read instead of one byte. (The channel also exposed a real
  defect: `usb.c` defined `USB_DMA_OF` after its first use, so every `--usb`
  build had been failing to compile; the definition now precedes the use.)
- **The BAR1 window is 4 MiB-granular and already maps backplane 0.**
  Configuration offset 0x84 is `PCI_BAR1_WIN`: writing 0x18000000, 0x18100000,
  0x18200000 and 0x18300000 all read the same content and 0x18400000 reads all
  ones, so the window base is masked to 4 MiB. With the window at 0 - what the
  bootloader left - BAR2 offset 0 is the FLOPS reset vector (0xb83ef001, not
  0xffffffff, so the driver's "vector is secured" test does not fire) and BAR2
  offset 0x2a0000 is the chip's RAM: a write at +8 read back 0xa5a5a5a5.
- **The chip is 0x4390 revision 5.** Chipcommon's chip id register (backplane
  0x18000000) reads 0x60054390: chip 0x4390, revision (bits 23:16) 5, one of the
  two revisions `dhd_pcie.c` special-cases, and the driver's "temp fix for
  SOCI_NCI" RAM base for this chip is 0x2A0000 - the offset that just proved
  writable.
- **Two more facts from the driver that the probe now implements.** The
  chip's revision is bits 19:16 of chipcommon's chip id register
  (`CID_REV_MASK 0x000f0000`), so this handset is revision 5 - and revision 2
  and 5 need a cold-start workaround before anything else: with the BAR0
  window on the PMU (`0x18018000`), set bit 6 of the subsystem control register
  (configuration 0x88), select `RegulatorControlAddr` (0x658) through the
  indirect access registers (configuration 0x98 and 0x9c), write `PMU_VREG11`
  (0xb), select `RegulatorControlData` (0x65c) and write
  `PMU_PFM_KICKSTART_ENABLE` (0x12000), then restore the window and clear the
  bit. The nvram goes below the top of RAM with a length token in the last
  word: the size in 32-bit words, with its complement in the upper half. The
  ARM's DMP control register is written the way `nci_core_cflags` writes it:
  the clock bits (`SICF_FGC`, `SICF_CLOCK_EN`) stay and every other bit becomes
  the requested value, then the write is polled back.
- **Built and waiting for the handset.** `--wifi-asr` runs the workaround on its
  own; `--wifi-download` runs the whole sequence with the firmware and nvram
  embedded in the loader (2,612,136 bytes with the b1 firmware and its cal
  file) and takes the ARM core's DMP control address as a parameter, which
  `erom_parse.py` prints from a `--wifi-erom` trial's log. Neither has run yet.
- **The firmware's own console is readable, and it says where it stops.** The
  debug area the early-wakeup information names (`ewp_info` + 0x08) holds the
  firmware's `hnd_debug_t` - magic `0x47424544`, the version string
  `27.10.1121.57.31 (g4159d38 b1 release24) on BCM4390 r5` - and its console at
  +0x30. Read through that, the console shows the whole boot: the GIC, the RTE
  banner, the message-buffer driver, the coex CPU reset and firmware download,
  the memory reclaim, and then `Slice0: phy_radio_attach: RF Band Cap: 2G:0
  5G:1`. `ewp_info.init_state` is 1 - started, not ended - which the driver
  reports as a firmware init hang.
- **The firmware boots completely, and it is the host's memory access that
  ends it.** With the host touching nothing after the release, the console
  shows the whole boot: three slices come up (`wl0`, `wl1` and `wl2`, each
  "Broadcom BCM4390 802.11 Wireless Controller 27.10.1121.57.31"), the
  firmware reclaims its memory, prints `Firmware boot took 889147 us`,
  initialises ThreadX and prints `Notify host through MSI - FW boot complete`.
  Then, at the moment the host's first memory read arrives, it logs
  `AXI Slave Err on wrapper 0x1851b000(asni_s_pcie_if): Secure master (ASNI)`
  with `errorstatus 0xe4000012` and address `0x2c0000`, and traps. The trap's
  timestamp is the length of the host's quiet period in every build - 2.96 s,
  5.96 s and 9.96 s for three, six and ten seconds - and it does not change
  when the host dumps the shared structure, writes host_cap, rings the
  doorbell, watches for the console, keeps the PCIe link busy with
  configuration reads, keeps the memory path warm, presets the memory window
  or requests no power domain at all. The bisection is in the tree
  (`--wifi-after-quiet`, `--wifi-quiet-poll`, `--wifi-quiet-poll-memory`,
  `--wifi-preset-window`, `--wifi-no-srpwr-all`).
- **Leaving the chip alone lets it get much further.** With the host reading
  nothing for three or ten seconds after the ARM is released, the firmware
  publishes what it would not before: `flags 0x70250509`, a console address and
  a ring-information pointer. It then traps: `TRAP 7` in the idle thread, with
  an interconnect error logged just before it (`errorstatus 0xe4000012`, address
  `0x2c0000`, `interrupt_status 0x4`). The trap's timestamp follows the length
  of the quiet period - 2.96 s for three seconds, 9.96 s for ten - so the host's
  own accesses are what the chip objects to, and the next thing to find is which
  of them.
- **The chip answers, and what it will not yet say.** The shared structure's
  `flags` read 0x109 - IPC version 9 with assert support built in, no trap and
  no assert - and `fwid` is set, so the firmware booted properly. `console_addr`
  and `rings_info_ptr` stay zero for ten seconds after the host writes
  `host_cap` (0x409: the negotiated version and the host-ready capability) and
  rings the host-ready doorbell with 0x12345678 at BAR0 + 0x144. The nvram is
  now processed the way the driver's `process_nvram_vars` processes it -
  22,335 bytes of cal file into 17,708 bytes of NUL-separated entries - and
  that did not change the answer. The firmware's early-wakeup information is
  published at `ewp_info_addr`, so the firmware is past its own start-up; what
  it is waiting for is not yet known.
- **The chip's firmware now runs.** Four things had to be right, and each
  one was found by measurement: the WL backplane has to be powered (chipcommon
  `PowerControl` at 0x1e8, request bit 9, status bit 17) or every RAM write is
  dropped and every read is 0xffffffff; the chip's RAM is 0x320000 bytes from
  0x2a0000, which runs past what one 4 MiB BAR1 window covers, so an address
  beyond the window has to move the window (configuration 0x84) the way the
  driver's `dhdpcie_bus_chkandshift_bpoffset` does - without it the tail of the
  firmware, the nvram and the length token were all written into nothing; the
  ARM's DMP control register cannot be read once its clock enable has been
  cleared, so the driver's reset dance has to be replaced by one that keeps the
  clock on and only pulses the force-gated clock and the interface resets; and
  chip revision 5 needs the PMU regulator kickstart first. With all four, the
  last word of RAM goes from the nvram length token to `0x48c14c`, a pointer to
  the chip's shared structure, and the structure's first words are
  `0x109, 0, 0, 0, 0, 0, 0, 0xac628b60`.
- **The driver's download sequence, read from the published `dhd_pcie.c`.**
  Enter download state: point BAR1's window at backplane 0, find the ARM core
  (CR4 or CA7) and `si_core_reset(SICF_CPUHALT, SICF_CPUHALT)`. Download: write
  the firmware into BAR1 at `dongle_ram_base` in MEMBLOCK chunks, keeping the
  first word as `resetinstr`; then the nvram; then write `resetinstr` to BAR1
  offset 0 (the FLOPS vector) unless secure boot locks it. Exit: release the
  ARM. `dhdpcie_init_shared_addr` zeroes the last word of RAM
  (`dongle_ram_base + ramsize - 4`) for the shared structure. On NCI chips the
  ARM core's control registers (dmpctrl, dmpstatus) are not at the core's base
  address: they live in the OOBR section, reached through the BAR0 window with
  the window at `cc_erom2base & ~0x1fff`, at `GET_COREOFFSET(iface_desc_1) + 8`,
  and the wrapper's `idm_reset_control` is toggled per interface.
- **A blind backplane scan hangs a trial.** Reading unmapped backplane pages
  costs a PCIe completion timeout each, and with the watchdogs disarmed nothing
  ends the trial: the 4 MiB scan left the phone off the bus for the whole
  400-second window. The chip's EROM (chipcommon offset 0xfc) is the safe way to
  enumerate cores, and `--wifi-erom` dumps EROM1, EROM2 and the OOBR through the
  4 KiB BAR0 window.
- **The endpoint's memory windows are sized, programmed and reached.** The
  **The rule this leaves: a backplane read may only go to an address the
  chip's own tables say is mapped.** The EROM gives every core's base and
  size; the BAR windows give the rest. A scan over address space that merely
  *might* be mapped costs a completion timeout per read and, when the read
  never completes at all, hangs the loader with the watchdogs disarmed - the
  handset then needs a power hold to come back. `--wifi-bp-full` did that and
  has been removed.
  probe sizes each BAR the way PCI does (write all ones, read the mask back):
  BAR0 is 2^16 (64 KiB), BAR2 is 2^22 (4 MiB) and BAR4 is 2^20 (1 MiB); BAR1
  and BAR3 read zero, so the three are 64-bit BARs and those are their high
  halves. That matches what the driver expects: resource 0 is the chip's
  registers plus its backplane window, resource 2 is the device memory it calls
  BAR1, resource 4 is optional. Programming them exposed the alignment rule: a
  BAR whose base is not aligned to its own length does not read back (the check
  read 11 with BAR2 at 0x60100000, and 15 once it moved to 0x60400000). With the
  bases aligned, the command register's Memory Space Enable and all three BARs
  read back, the root complex's outbound memory window (viewport 1, confirmed at
  0x300100 by a stride scan) is programmed, and the value `bcmdhd` writes to say
  the host is ready - 0x12345678 at BAR0 + 0x144 - **round-trips: the report was
  1**. The host can now read and write the chip's own memory.
- **The Wi-Fi link is up.** Two steps the driver's power-on does before
  `establish_link` were missing: a word in the SOC block (`0x13130000 + 0x4000
  = 0x15`) and `exynos_pcie_rc_phy_all_pwrdn_clear`, which gates the external
  PLL and clears the PHY's power-down bits (`PHY + 0x000c`, `+0x0928`,
  `+0x0580`, `+0x0208`, `+0x1044`, `+0x1048`, `+0x104c`, `+0x1050`, `+0x185c`).
  The endpoint's pinctrl state matters too: the stock tree asks for a strong
  drive on PERST and the clock request and a pull on the clock request, and with
  only the functions set the link stopped in DETECT ACT. **With all of it, the
  link state machine reaches L0 (state `0x11`) — the PCIe link to the Broadcom
  endpoint is up, in two consecutive trials.**
- **The probe reads the endpoint's identity over that link.** With the link in
  L0 it programs the outbound configuration window the driver programs after
  `establish_link` (viewport 0, CFG0, bus 1 device 0 function 0, mapped at the
  device tree's config window `0x60ffe000`, limit `0x2000`, and the
  transfer-pending bit dropped) and reads the endpoint's first configuration
  word, one byte per trial:

  | byte | value | |
  |---|---|---|
  | 0 | 228 = `0xe4` | vendor, low |
  | 1 | 20 = `0x14` | vendor, high |
  | 2 | 56 = `0x38` | device, low |
  | 3 | 68 = `0x44` | device, high |

  **Vendor `0x14e4`, device `0x4438`** — a Broadcom endpoint, which is the
  `bcm4390` the stock tree's `android,bcmdhd_wlan` node names. What is left is
  the endpoint's memory windows and its own driver.
- **Two traps in reading a trial.** A report whose own running time exceeds its
  hold budget clamps to a one-second hold, so every value reads the same; and a
  trial that comes back as Android is about thirty seconds longer than one that
  comes back to Fastboot. Both produced confident wrong readings before they
  were understood — the pair sweep's "first rate answered" was a clamped hold,
  not a reply — so a value is only trustworthy from a Fastboot return whose hold
  was not clamped, and a base has to cover the report's own running time.

## December 29, 2026, later: the channel corrected, and where the controller went quiet

- **The report's own time is made up exactly now.** The hold waits for an
  absolute counter value instead of a whole number of seconds, so a trial lasts
  `base + value` seconds from the report's start whatever the report did. A
  calibration build (`--report-const`, which now works with a bring-up too)
  reported 7 at base 26 and measured 33.19 s, so the make-up is exact.
- **The bootloader leaves a watchdog of about twenty-five seconds armed.** A
  twenty-six second hold came back at 24.18 s. `--radio-disarm-watchdog` stops
  both watchdogs before the report runs, and a thirty second hold then measured
  30.38 s; the trial still ends through the watchdog.
- **Drawing the log on the banner costs about thirty-three seconds a trial.**
  With the banner the fixed part of a trial is 87.3 s; with `--no-display` it is
  54.4 s. Every long report paid for it twice: once at boot and once for each
  line it printed, which is why sweeps that should have taken eight seconds
  took seventeen.
- **A drain that never ends is a clamp.** A controller left at another speed
  keeps the receive FIFO fed, and the unbounded drain ran for twenty seconds, so
  the hold clamped and every value read the same. The drains are bounded now,
  and the event scanner reads sixteen bytes at two milliseconds each.
- **The DBO flip-flop pulse is nitrous's, not a rising pulse.**
  `toggle_dbo_ff` drives false, true, false with a microsecond between and
  leaves the pin low; the probe drove it low and then high.
- **UART18's rate is not the bootloader's to choose.** `PLL_ALV_DIV2` is 400 MHz
  in Google's cmucal tables, so the rate is 400 MHz over the divider ratio plus
  one. The ratio read 9 (40 MHz) on one boot and 14 (26.7 MHz) on another, and
  the bring-up's divisors assumed whichever it was told. `--bt-divider` sets it,
  which is what makes a speed sweep mean anything.
- **The controller answered until the baud switch, and not since.** The one
  patch trial that reached the download reported 4 in the patch path: the chip
  id answered and `0xfc18` did not. Since then nothing gets a reply, and each
  attempt rules out one more thing:
  - twelve clock rates at 115200, and ten speeds from 115200 to 4 Mbit/s with
    the divider forced to a known 100 MHz (the clock path takes its writes, and
    a path that would not now reports 9 rather than a silent controller);
  - the vendor minidriver command at all ten speeds, in case a half-finished
    download left the chip in download mode;
  - six power sequences, including a five-hundred millisecond and a one-second
    settle, no flip-flop pulses at all, device wake first, and no power-off;
  - the chip exactly as the bootloader left it, with no power sequence.

  The bus diagnostic still reads all eight bits set, and reading UART18's four
  pins as inputs gives the same two high lines before and after a power cycle.
  Android's own stack brings the adapter up in 1.5 s with an address, so the
  controller is alive; what is missing is whatever the stock driver does that
  these do not.
- **A full power-off did not change it, and the probe now says which side
  failed.** After a long power hold, with the stock driver powering the
  controller down (Bluetooth off in Android) and a clean bootloader handoff,
  the bring-up still reports 0. The codes for the probe's own failures are
  distinct now — 9 the clock path, 10 the bus setup, 11 a power pin — so 0
  really is a controller that answers nothing. Since the power-off, the stock
  pinctrl state (the host-wake and timesync lines as external interrupts with a
  pull, which the probe had left as GPIO inputs), the known-good divider, eight
  counts of the flip-flop's pulses and the twelve-rate sweep have all been tried
  as well.
- **What the bootloader actually leaves, measured.** The APM divider ratio reads
  1, so the clock behind UART18 is 400 MHz over two, 200 MHz; UBRDIV and UFRACVAL
  both read 0, so the host UART is at 200 MHz over sixteen, **12.5 Mbit/s**; and
  the receive FIFO is empty, so the controller is not sending. Fourteen speeds
  from 115200 to 12.5 Mbit/s at that clock, with and without a power cycle, all
  answer nothing — including the handoff speed itself.
- **The handoff state is not the same on every boot.** After a cold power-off
  the divider read 1 (200 MHz, so 12.5 Mbit/s); after a warm reboot with Android
  running it read 0 (400 MHz, so 25 Mbit/s). `REG_ON`'s data bit reads 0 both
  times, so the controller is powered down at handoff and the probe's power
  sequence is what brings it up. A trial that assumes a rate is therefore
  guessing; forcing the divider is the only way to make one mean anything.
- **Reading the live state through `/dev/mem` hangs the handset.** Rooting by
  flashing works mechanically (`fastboot flash init_boot_b` succeeds and Android
  boots from the patched ramdisk), and a first-stage `init` wrapper runs and can
  write to `/dev/kmsg`, which `logcat -b kernel` reads. But every build that
  read the MMIO registers from a running kernel took the phone off the USB bus
  and it needed a power hold to come back. The probe reads the same registers
  safely from its own EL1 mapping; the kernel's `/dev/mem` path does not. The
  stock `init_boot` was restored afterwards.
- **The controller is not on UART18 in the stock design at all: it is behind the
  AoC.** Read with a root shell while the stock stack had the controller up, the
  Bluetooth HAL (pid 986) has these descriptors open and **not** `/dev/ttySAC18`:

  ```
  12 -> /dev/acd-chre_bt_offload_ctl
  13 -> /dev/acd-chre_bt_offload_data_tx
  14 -> /dev/acd-chre_bt_offload_data_rx
  17 -> /sys/devices/platform/155d0000.serial/uart_dbg
  ```

  The vendor overlay config agrees: `UartPort = /dev/ttySAC18` with
  `UserialTypePriority = 2-1` (the AoC serial port first) and
  `BtOffloadCap = AOC`. The device tree's coprocessor is `aoc@17000000`
  (`google,aoc`, `blk_aoc` / `aoc_req` / `aoc_s2mpu` / `ssmt_aoc`), and the
  stack's own log shows live HCI traffic - `sendHciCommand: len 244, 1st 5
  bytes '520cf10108'` and `hciEventReceived: len 6, 1st 5 bytes '0e0401520c'`,
  a Command Complete with status 0 for the Broadcom patch opcode `0xfc52`.

  So UART18 is the Bluetooth subsystem's **debug** port (`uart_dbg`), and the
  controller's HCI runs through the AoC's CHRE offload. That is why the probe's
  UART18 bring-up cannot reach it while the AoC owns the chip, and why
  `stty -F /dev/ttySAC18` reports the default 9600 baud with flow control off
  while Bluetooth is on. The probe answered on this port earlier in the session,
  so the direct path does exist when the AoC is not driving the chip.
- **Neither stopping the AoC nor the transport straps brings it back.** The
  coprocessor's power domain is `pd-aoc@15462280` (`need_smc = <0x19010204>`,
  `status = "disabled"` because the coprocessor is always on); its control and
  status registers both read 1, and clearing the control register - through the
  secure monitor first, then plain MMIO - leaves the bring-up reading 0, with
  the phone coming back to Fastboot rather than hanging. The transport straps
  were swept too: host wake held low and high across the power-on, the flip-flop
  held low, and device wake held low, each with four HCI Resets; none answered.
  What is left is the offload protocol itself: the HAL's
  `/dev/acd-chre_bt_offload_ctl`, `_data_tx` and `_data_rx` are the only path to
  the controller from the application processor.
- **What that path is, mapped.** The coprocessor's driver exchanges messages
  through per-service rings in shared memory: `aoc_service_write_message(...,
  AOC_DOWN)` and `aoc_service_read_message(..., AOC_UP)` against an `ipc_base`,
  with a doorbell to wake the other side. The device tree gives the doorbells -
  `pcu-base = <0x1400000>`, `pcu-db-set-offset = <0x1f004>`,
  `pcu-db-clr-offset = <0x1f008>`, so `0x141f004` and `0x141f008` - and 48
  mailbox channels (`mbox-names = "aoc2ap"`). The autogenerated AoC interface
  header carries the command protocol (`CMD_RING_BIND_ID = 5`,
  `CMD_SYS_VERSION_GET_ID = 6`, and the rest), and the node asks for
  `chre-supported = "true"` with `memory-region` for the shared memory.
  Confirming Bluetooth from the probe therefore means implementing the ring
  binding, the message framing and the CHRE Bluetooth offload on top of them -
  a subsystem of its own, not a UART bring-up.
- **How deep that goes.** The driver takes the IPC base from the coprocessor's
  own firmware image (`ipc_offset = _aoc_fw_ipc_offset(fw)`), translates it into
  the shared DRAM (`prvdata->ipc_base = aoc_dram_translate(prvdata,
  ipc_offset)`) and finds each service's ring inside it
  (`aoc_service_ring_base(service, prvdata->ipc_base, dir)`), with the ring
  header read as `struct aoc_ipc_service_header`. So a probe that speaks the
  offload has to parse the AoC firmware for the IPC offset, map the DRAM region
  the device tree's `memory-region` names, bind a ring, frame messages and then
  speak CHRE Bluetooth on top. That is a project, not a bring-up step, and it
  is where this investigation stops.
- **The first concrete step of that project.** The IPC offset is the firmware's
  own `image_size`: `_aoc_fw_ipc_offset()` returns
  `le32_to_cpu(header->image_size)` from `struct aoc_superbin_header` (magic,
  release_type, reserved, **image_size** at offset 12, then the bootloader,
  uuid-table and section-table fields), and the header sits at
  `fw->data + aoc_img_header_size(fw)` in the `aoc.bin` the driver requests. The
  IPC base is that offset translated into the DRAM region the device tree's
  `memory-region` names (`aoc_dram_translate`), and each service's ring is found
  inside it with the ring header read as `struct aoc_ipc_service_header`, whose
  `regions[]` carry `slots`, `size`, `tx` and `rx`. So a probe needs the AoC
  firmware image, the reserved DRAM base, the ring structures and the Bluetooth
  service's index before it can send anything.
- **What is pinned and what is still missing for that probe.** The reserved DRAM
  is `aoc@94000000`, `reg = <0x00 0x94000000 0x3000000>` (48 MB, `no-map`), so
  the IPC base is that base plus the firmware's `image_size`. The ring structures
  live in `aoc_ipc_core.h` and `aoc_ipc_core_internal.h`, which the driver
  includes but which are not in the module's published file list, and the
  `aoc.bin` image is not in the extracted vendor firmware either. Those two are
  what the next session needs first. Neither is reachable from a public mirror:
  the module's published tree has no `aoc_ipc_core.h`, and the extracted vendor
  firmware holds only the `bcmdhd` files. Both are on the handset - `aoc.bin`
  under `/vendor/firmware`, and the ring structures in the loaded driver, which
  prints each service's ring sizes through its own debug view - so they need a
  root shell on the phone to read.
- **The host driver's flow control is not the answer either.** `bcm_open`
  refuses to open the port without flow control, and the serial driver then sets
  UMCON's auto-flow-control bit (`0x10`) and clears the FIFO trigger field, so
  the probe has `--bt-afc` for it. With it on, at 40 MHz with the divider forced
  to 9, the bring-up still reports 0 — and not the new code 12, so the command
  did leave the transmit FIFO and the controller is not holding CTS low.
  `nitrous_wake_controller` asserts DEV_WAKE high before every transmission
  (`wake-polarity` defaults to 1 in the device tree, which does not set it), and
  the probe already leaves it high, so that step is covered as well.
- **The published notes for this controller family do not close it either.**
  The Pixel 6 Pro and Pixel 7 Pro bring-up notes (omamobile's BLUETOOTH-PLAN)
  and a Switch bare-metal probe record the same controller family and three
  concrete behaviours, all of which the probe now does: the first command after
  a power-on can be lost, so several HCI Resets go out inside one power cycle;
  the stock stack retries the whole power cycle about ten times, seconds apart,
  because one boot in five stays silent; and the host port needs flow control.
  The clock they measure on a cold boot is 196.608 MHz, which is what the
  divider ratio 1 over PLL_ALV_DIV2 gives here. Ten power cycles two seconds
  apart with four Resets each still read 0.
- **Discharging the controller's rail does not do it either.** The flip-flop
  sits in front of the rail and a one-microsecond pulse does not discharge it,
  so a chip an earlier trial left running keeps its state through the power
  cycles the probe does. `--bt-deep-off` holds REG_ON and DEV_WAKE low, holds
  the flip-flop pulsed for fifty milliseconds, and waits two seconds before
  each power-on; it still reads 0.
- **Neither flip-flop pulse shape is the answer.** The eight pulse counts were
  swept with nitrous's shape (ending low) and again with the shape the probe
  used when the controller first answered (ending high), at 40 MHz with the
  divider forced to 9. Nothing answers.

- **Reverse-engineered from the running handset.** The coprocessor's platform
  device exposes every service as a directory, and a `services` attribute lists
  all 94 with their mailbox index and ring geometry:

  ```
  22 : "chre_bt_offload_ctl" mbox 0
   Up Size:16x64B Tx:11 Rx:11
   Down Size:16x64B Tx:2 Rx:2
  ```

  so the Bluetooth offload is service 22, sixteen slots of 64 bytes each way,
  and its three channels are `chre_bt_offload_ctl`, `chre_bt_offload_data_tx`
  and `chre_bt_offload_data_rx` - the same three the HAL holds as
  `/dev/acd-chre_bt_offload_*`. Those nodes are **single-open**: writing to
  `data_tx` while the HAL holds it returns `EBUSY`, so anything that speaks the
  offload has to take the channels after the stack has let them go, and the
  control channel is what starts the offload. The firmware is encrypted at rest
  (`aoc.bin` begins with ciphertext and the driver authenticates it through the
  GSA), so the IPC offset has to come from the live DRAM: the service table sits
  at the IPC base and its first entry is `"control"` with 2x1024B up and
  1x1024B down, which is enough to find it by scanning the 48 MB region at
  `0x94000000`.

- **What the channel device does with a write.** The per-service char device
  hands the buffer straight to the ring - `aoc_service_write(service, buffer,
  ...)` - so the driver adds no framing of its own, and whatever the HAL writes
  is the CHRE offload message itself. With the HAL stopped, a raw HCI Reset
  (`01 03 0c 00`) written to `/dev/acd-chre_bt_offload_data_tx` is accepted
  (write returns 0) but nothing comes back on `_data_rx` within five seconds,
  so the offload has to be started first. The control service's counters say
  how small that handshake is: `chre_bt_offload_ctl` is 16 slots of 64 bytes
  with `Tx:2 Rx:2`, two messages each way. Learning those two messages is the
  next step, and the phone has no `strace`, so they have to come from the HAL
  itself or from the unpublished `acd` driver.

- **The live DRAM is not readable either.** Creating `/dev/mem` and reading the
  AoC region returns `No such device or address`, so this kernel refuses that
  address and the ring cannot be read back that way. Capturing the two control
  messages therefore means running the HAL by hand with an `LD_PRELOAD` shim on
  `write()`, or finding the `acd` driver source; the channel device's own read
  only returns what the coprocessor sent, not what the host wrote.

- **The stock HAL's own bring-up order is in `/vendor/etc/bluetooth/firmware_config.json`.**
  Two configurations, both `BCM_200.hcd` for chip id 123, differing only in how
  the firmware data is framed (transport 100 accumulates it, 101 sends it packet
  by packet) and in the low-power-mode parameters. The setup commands, verbatim:

  ```
  hci_reset                 01 03 0c 00
  hci_read_chip_id          01 79 fc 00
  hci_update_chip_baud_rate 01 18 fc 06 00 00 00 09 3d 00   (4,000,000)
  hci_set_fast_download     01 72 fe 02 00 01
  hci_download_minidrv      01 2e fc 00
  hci_vsc_launch_ram        01 4e fc 04 ff ff ff ff
  hci_read_fw_version       01 14 0c 00
  hci_setup_low_power_mode  01 27 fc 0c 01 01 01 01 01 01 01 00 00 00 00 00
  hci_write_bd_address      01 01 fc 06 1e 4d 13 2b d5 e8
  ```

  with `load_mini_drv_delay_ms = 50` and `launch_ram_delay_ms = 250`.
- **`BCM_200.hcd` is 818,034 bytes of 3,174 HCI records**: 3,173 of opcode
  `0xfc4c` (the largest carrying 255 bytes of parameters) and a final `0xfc4e`
  launch, which is exactly the file the probe's parser walks. The file itself is
  a vendor blob and stays out of the tree; it is at
  `/vendor/firmware/brcm/BCM_200.hcd` on the handset.
- **Three gaps in the probe's download path, now closed.** It never sent
  `0xfe72` (fast download) before the minidriver; it waited for a Command
  Complete to `0xfc18` at the *old* speed, which is what stopped the one patch
  trial that reached the download (the controller changes speed as soon as it has
  the command, so its completion goes out at the new speed); and its default
  patch speed was 2 Mbit/s where the stock configuration asks for 4 Mbit/s. The
  download now reports how far it got: 8 for a stop before the first record,
  9..20 for the block of 256 records that failed.
- **The handoff clock path, measured today.** The divider ratio reads 1 (400 MHz
  over two, 200 MHz), `MUX_CLKCMU_APM_FUNC` reads select 1 and
  `MUX_CLKCMU_APM_FUNCSRC` reads select 0 - so the muxes the probe forces are the
  ones the bootloader already leaves, and the only difference from the trials
  that answered is the divider (9, 40 MHz).
- **The known-good configuration still reads 0.** It was tried from a warm
  Android handoff with Bluetooth off and the HAL stopped, from a Fastboot
  handoff, with the coprocessor's power domain cleared, and with the bootloader's
  own 200 MHz divider instead of a forced 40 MHz - all four report outcome 0,
  which is no byte at all on the wire rather than a parse failure.
- **On the running handset the controller answers only through the coprocessor.**
  With the HAL stopped, `/dev/ttySAC18` answers nothing at 9600, 115200 and 1, 2,
  3 and 4 Mbit/s, with and without flow control, and a passive read for two
  seconds returns nothing. Android's own stack brings the adapter up after a
  reboot (`State: ON`, address ending `D9:83`), so the controller and the offload
  are healthy.
- **A third kernel-side MMIO read took the phone off the bus.** Dumping
  `clk_summary`, every controller's `pinmux-pins` and `gpio` through debugfs hung
  the handset, as reading MMIO through `/dev/mem` did twice before, and it needs
  a power hold to come back. `stty`, a single `pinmux-pins` and the coprocessor's
  sysfs attributes stay safe to read.

- **The download path was tried end to end, and the chip is silent before it
  starts.** A patch-first trial - power on, `0xfc18` to 4 Mbit/s, `0xfe72`, the
  minidriver, the 3,174 records - reports 8, which is the fast-download command
  answering nothing, so the chip does not hear the host even at the speed the
  stock configuration asks for. The download needs a clock that can carry 4
  Mbit/s: at the 40 MHz of the trials that answered, `UBRDIV` would be -1, so the
  trial runs at the handoff's own 200 MHz with the divider forced to 1.
- **The four UART18 pins read the same before and after the power sequence.**
  `--bt-line` reads them as GPIO inputs at handoff and again after a power-off
  and power-on: both nibbles are `0x3` (pins 0 and 1 high), so nothing the probe
  powers changes what drives those lines. That is the same reading with the
  coprocessor's power domain cleared, and it is what a pair of pull-ups looks
  like as much as an idle UART.

- **Nothing on the application processor claims the UART18 pins, in either
  Bluetooth state.** The live pin mux for the block that owns them
  (`/sys/kernel/debug/pinctrl/154d0000.pinctrl-samsung-pinctrl/pinmux-pins`)
  reads the same with Bluetooth on and with it off and the HAL stopped, and the
  whole 55-line file is identical between the two:

  ```
  pin 142 (gpa3-0): (MUX UNCLAIMED) (GPIO UNCLAIMED)
  pin 143 (gpa3-1): (MUX UNCLAIMED) (GPIO UNCLAIMED)
  pin 144 (gpa3-2): (MUX UNCLAIMED) (GPIO UNCLAIMED)
  pin 145 (gpa3-3): (MUX UNCLAIMED) (GPIO UNCLAIMED)
  ```

  So the stock serial driver never muxes them and the coprocessor does not take
  them through the AP's pinctrl either: whatever routes the controller's UART is
  decided below the kernel, which is why the probe's own muxing is what connects
  it - and why the trials that answered could work at all.
- **The download's first commands are no better at the speed the controller woke
  at.** `--bt-patch-probe` sends `0xfe72` and `0xfc2e` and the first records
  without the `0xfc18` switch, and reports which answered: the trial reports 0,
  so neither command is heard at 115200 either.
- **The probe's power sequence does land, and the controller drives nothing
  back.** `--bt-pins` reads the Bluetooth pins before and after a power-on and
  reports one bit each: the trial reports 3, which is REG_ON and DEV_WAKE high
  after the sequence. REG_ON was low at handoff, the DBO flip-flop ends low as
  nitrous leaves it, the receive FIFO is empty, HCI Reset is unanswered, and
  **host wake stays low** - the line the controller drives when it is awake and
  has something to say.

- **No kernel-visible rail gates the controller.** All 97 regulators were read by
  name and state with Bluetooth on, and again with it off and the HAL stopped:
  the two listings are identical, and no rail is named for Bluetooth, RF or
  WLAN. The stock tree agrees - `btbcm` has no supply, and its `shutdown-gpios`
  is the same pin as its `bt-reg-on` state (gpn8-0), so the chip's power is that
  one line and nothing else.
- **The application processor does own the power and wake pins.** `odm:btbcm` is
  bound to `nitrous_bluetooth`, which registers `rfkill0`; its log buffer shows
  the sequence it runs (`rfkill: blocked=off`, `Power down BT chip`) and that it
  takes the host-wake interrupt active high (`init: IRQ: 501 active: High`) and
  the timesync interrupt. The probe runs the same sequence, and `--bt-pins` shows
  REG_ON and DEV_WAKE high afterwards.
- **The other Bluetooth-looking node is not the HCI path.** `qcom,qbt-handler` is
  bound to `qbt_handler`, which exposes `/dev/qbt_fd` and `/dev/qbt_ipc` and is
  shared with the touch driver; its only Bluetooth-looking properties are an IPC
  GPIO on gpa7-6 and a 40 MHz SPI limit.
- **Resetting the coprocessor does not bring the direct path back.** Writing 1 to
  the coprocessor's `reset` attribute moved `restart_count` from 0 to 1, the
  driver re-established all 94 services, and the known-good 40 MHz trial from
  that handoff still reports 0.
- **Unbinding the coprocessor's driver takes the handset off the bus**, so the
  state where the coprocessor has no firmware cannot be produced that way; it is
  the fourth time a kernel-side action has done that.

- **A cold handoff does not bring the controller back either.** With the handset
  fully powered off and then started into the bootloader, the known-good 40 MHz
  image reports 0 - and so does the same image from a fresh Android boot in which
  Bluetooth was never touched by hand (Android turns it on itself, and the
  coprocessor's offload ring reads `Tx:11 Rx:11` / `Tx:2 Rx:2`).
- **The AP's own driver never powers the controller while Bluetooth works.**
  `rfkill0` is `nitrous_bluetooth` and its state reads 0 both with Bluetooth on
  and with it off, and nitrous's log buffer shows it powering the chip *down* at
  boot (`rfkill: blocked=off`, `Power down BT chip`) after it had already seen the
  chip alive (`init: IRQ: 501 active: High`, `Timesync: 33631895`). So the chip is
  powered at boot by something that is not the AP driver, and the AP's driver
  leaves it off even while the adapter is up.
- **The power pads stay the probe's.** `--bt-pins` now reads REG_ON and DEV_WAKE
  again after the exchange: the trial reports 51, which is REG_ON and DEV_WAKE
  high after the power-on *and* still high afterwards, with host wake low, the
  receive FIFO empty and HCI Reset unanswered. Nothing reclaims those pads, so the
  silence is not a pad the coprocessor takes back.

- **The controller is the Wi-Fi endpoint's other half, and the Wi-Fi path owns
  its power.** The chip is a BCM4390 combo: the stock Wi-Fi driver requests
  `WL_REG_ON` (gph3-4, "GPIO 107", reported pulled up), the shared rail is
  `VSYS_PWR_WLAN_BT`, and the Bluetooth HAL cannot start until it has turned
  WLAN on (`wbrc_bt_dev_open: turn WLAN ON` … `WLAN is ON`). The AP-side nitrous
  driver is inert on this handset: its rfkill stays blocked, `hal_config.json`
  says `bt_power_controlled_by_lpp: true`, and the HAL's own check
  (`AocPowerPinCtrlCheckEnable`) concludes the coprocessor owns the power pin.
- **The coprocessor owns the power pin and proxies the HCI link.** Power is a
  FlatBuffers `SetPower` sent through the offload transport (message 39, 800 ms),
  wrapped in WBRC before/after commands to `/dev/wbrc`; the coprocessor firmware
  carries `platform_bt_power_control.cc`, `platform_bt_uart_driver.cc`,
  `power_control_manager.cc` and a Pigweed `btproxy` with `UART_MAP_BT`. The AP's
  kernel never muxes the UART18 pads - `serial@155D0000` has no `pinctrl-0`, so
  the `uart18-bus` group is never referenced - and the HAL's only touch of that
  block is writing `'8'` to `uart_dbg` (`skip_suspend`) because the coprocessor
  is using those pads.
- **The offload protocol is mapped.** `chre_bt_offload_data_tx` carries a 17-byte
  `ApTxHdr` (u64 timestamp, u32 payload size, u32 sequence, u8 ring type) after
  the kernel's 4-byte channel index, and an HCI payload is selector 8 with a
  flag byte and the H4 type; `_data_rx` carries a 30-byte `AocTxHdr` with
  sequence, response sequence and type; `chre_bt_offload_ctl` carries 48-byte
  messages - 0 sync, 1 paused, 3 synced with the ring sizes and header versions,
  4 flow-control acknowledgement, 5 fatal error, 6 rewind, 7 resume - and the
  link is only armed by the selector-39 start transaction. That is why a raw HCI
  Reset written to `_data_tx` was accepted and answered nothing.
- **The coprocessor's console is reachable from the application processor.**
  Writing to `/dev/acd-debug` runs its CLI: `help` lists the commands, and
  `dbg gpio -a 1` dumps all 128 of its pads. Exactly two pads follow Bluetooth -
  86 and 96, both inputs, high only while the adapter is up - and pad 68 changes
  when the AP asserts REG_ON through nitrous's rfkill.
- **Forcing the AP UART path on stock reaches the chip but does not finish.**
  With `bt_power_controlled_by_lpp: false`, or with `bluetooth.transport.fallback`
  set, the HAL opens `/dev/ttySAC18` (raw, CRTSCTS, 115200, 50 ms) and walks to
  FirmwareReady with "Low power mode setup succeeded" - and then fails, because
  the plain UART transport has no firmware configuration ("No active firmware
  configuration selected") and because even the UART transports call the
  coprocessor first to hand the controller over.
- **Powering the endpoint first does not by itself wake the controller.** An
  image that runs the Wi-Fi bring-up and then the Bluetooth bring-up reports 0
  twice when the endpoint is only powered, and its trial outlives the hold when
  the PCIe link is brought up as well.

- **The offload transport is implemented in the loader.** `aoc_efw.c` finds the
  coprocessor's control block in the reserved DRAM (magic `0xA0C00A0C`, then
  `services`, `service_size` and `services_offset`), binds `chre_bt_offload_ctl`,
  `_data_tx` and `_data_rx` by name, writes the queue messages and the ring
  bytes the way `google-modules/aoc_ipc` does, rings the mailbox the driver
  rings, and speaks the EFW framing: the 48-byte control messages (sync, paused,
  synced with the ring sizes and header versions), the 17-byte ApTxHdr, the
  30-byte AocTxHdr in both of its layouts, and selector-8 HCI payloads. A host
  test drives it against a model of the coprocessor built from that protocol and
  gets the whole ladder - no control block, no answer, handshake without HCI,
  and Reset, Read Local Version and the chip-id command all answered.
- **The framing is checked against the live coprocessor.** From userspace, with
  the HAL stopped, a 48-byte MsgSync written to `/dev/acd-chre_bt_offload_ctl`
  is answered by a 48-byte MsgPaused whose type byte is at offset 0 - the char
  driver adds no channel index - and a 32-byte padded ApTxHdr message is
  accepted on `_data_tx`.
- **The loader reads the coprocessor's DRAM, and finds its control block.** The
  guarded read of `0x94000000` succeeds once the SSMT bypass the driver writes
  is in place (stage 1 reports 4), and a scan of the whole region finds a
  control block whose table holds `control` and `com.google.chre` (stage 7
  reports the name bits 3). What it does not hold is the Bluetooth offload:
  `chre_bt_offload_ctl` and `chre_bt_offload_data_tx` are not in the table at
  handoff, even when Bluetooth was on in Android and the HAL was killed before
  the reboot. The offload services exist while Android runs and are gone by the
  time the bootloader hands off.
- **What the coprocessor has at handoff, measured.** The control block the
  loader finds lists thirty-odd services, not the ninety-four a running
  coprocessor has: `control`, `com.google.chre`, `chre_ctl` and `chre_data_tx`
  are in it, and `chre_data_rx`, `com.google.chre.non_wake_up` and the three
  Bluetooth offload services are not. So the coprocessor is up and its CHRE core
  is reachable, and what is missing is the Bluetooth side of CHRE.
- **The Bluetooth side is a nanoapp the application processor loads.**
  `/vendor/etc/chre/` holds thirty nanoapps, and one of them is `blue.so`
  (340,864 bytes) with a forty-byte `blue.napp_header` that carries the magic
  `NANO` and two Google application ids. The coprocessor's own console shows
  CHRE running. Loading and starting that nanoapp over the CHRE host channels
  that are present at handoff is what would create `chre_bt_offload_ctl`,
  `_data_tx` and `_data_rx`.
- **com.google.chre is a channel service, not a byte pipe.** Writing 904 bytes to
  `/dev/acd-com.google.chre` returns 908: `aoc_channel_dev` gives every open file
  a channel index, tells the coprocessor about it with a twelve-byte open
  command (`{channel_index 0, AOCC_CMD_OPEN_CHANNEL, channel}`) and puts the
  index in the first four bytes of every message. The loader now does both
  itself. The three Bluetooth offload services are not in the driver's channel
  list, so they stay plain byte pipes.
- **Real host messages are still in the coprocessor's memory, and can be read
  back.** A `MessageContainer` is easy to find: its vtable is ten bytes - the
  vtable size, the table size and three slots - immediately before the table.
  The loader scans for it and reports what it finds: a container with union type
  3 (HubInfoResponse), and a `LoadNanoappRequest` whose application id's low
  nibble is 3, the same as the loader's. The request's vtable hash (the ten slot
  offsets weighted by position) is 3 for the real message and 3 for the
  loader's, so the layout agrees. The hash over the four scalar fields is not
  (3 against 2), and the real message's version, target API and flags all read
  13 through the offsets the loader assumes - which suggests those offsets are
  not where the real message keeps them.
- **The CHRE host ring can be read directly, and it holds real messages.** The
  ring's geometry comes from the service table, so its message boundaries are
  exact: the first container in `com.google.chre`'s ring carries union value 8,
  and so does the first message whose table has eight or more fields - so on
  this coprocessor 8 is the large request, not the AOSP schema's 6. The slots
  the loader derives from that message still read uniformly, so the table it
  derives is not the message's own vtable.
- **Starting the coprocessor needs the GSA, not just a copy.** `aoc.bin` is a
  signed image: at offset 1024 it carries the auth-header magic `0x00434F41`
  and generation 2, and its length field is the whole 29,076,224 bytes. The
  kernel does not copy it - `gsa_load_aoc_fw_image()` hands the auth header and
  the destination in the reserved DRAM to the GSA, which authenticates and loads
  the image. Only after that does the driver write the reset trampoline (the
  firmware's own bootloader, copied to the start of the coprocessor's SRAM),
  configure its IOMMU from the firmware's table and release it from reset by
  setting bit 0 of the PCU register. The GSA is a separate crypto subsystem
  reached over a mailbox, and its driver is not part of the coprocessor module.
- **The GSA answers, and it says the coprocessor has no firmware at handoff.**
  The GSA's non-secure mailbox at `0x16490000` is reachable from the loader, and
  it accepts the coprocessor-management command (`GSA_MB_CMD_AOC_CMD`, 91) with
  `GSA_AOC_GET_STATE`: sixteen shared registers carry the command, its argument
  count and its arguments, the host raises the request interrupt in the second
  interrupt set (`+0x40`) and the GSA answers by raising the response interrupt
  in the first (`+0x30` masked status). The exchange returned an answer with one
  argument, and that argument was `0` - `GSA_AOC_STATE_INACTIVE`: no firmware is
  loaded and the coprocessor is held in reset. The same build reporting a known
  constant decoded to exactly that constant, so the reading is exact.
- **The loader now loads the coprocessor's firmware through the GSA, and the
  coprocessor still does not start.** The whole sequence the stock driver uses
  runs from the loader: the power request at `0x154b0000` is acknowledged, the
  29,072,128-byte image body is copied to `0x94000000` and reads back, the
  four-kilobyte authentication header is handed to the GSA with the body's
  address (`GSA_MB_CMD_LOAD_AOC_FW_IMG`, 90), the GSA accepts it, and the
  firmware parameters - twenty-two key/value pairs, with the chip
  identification read from `0x10000000` - are written at the control block's
  offset (`image_size`, `0x1c00000`, from the superbin header) and are still
  there afterwards. The load path takes about seven seconds.
- **After the start command the coprocessor is silent.** `GSA_AOC_START` over
  the non-secure mailbox is answered, but two seconds later the GSA reports a
  state of 4 - not the 0, 1 or 2 the driver knows - and within ten seconds the
  coprocessor has written no control block and raised no interrupt in any of
  the three mailbox controllers at `0x15200000`. The image body and the
  parameters both still read, so nothing was lost. The stock driver does not
  start the coprocessor this way: it sends the state command over the GSA's
  **Trusty IPC channel** (`com.android.trusty.gsa.hwmgr.aoc`,
  `HWMGR_CMD_STATE_CMD`), which is a different transport from the mailbox.
- **Memory sharing with Trusty works, and the reason it did not was this
  image's own call.** The framework refuses a share whose fourth argument
  register is not zero, and the loader's call helper kept its result pointer
  there; with the registers above the arguments cleared, the share succeeds and
  `SMC_SC_VIRTIO_GET_DESCR` writes a device descriptor into the shared page.
  The attributes matter: the kernel's cacheable ones work, uncached ones make
  Trusty answer `SM_ERR_INTERNAL_FAILURE`.
- **The kick's second argument is the queue's index.** `SMC_SC_VDEV_KICK_VQ`
  with the device's notify id and the ring's own notify id is refused with
  `SM_ERR_INTERNAL_FAILURE`, as is the "nop" form with the same arguments; with
  the queue's index - 0 for the receive ring, 1 for the transmit ring - it is
  accepted.
- **The identity mapping works, and Trusty now answers the handshake.** The
  table is a level-1 table, so the address space has to start at level 1: T0SZ
  25, not 16. With 16 the walk starts at level 0 and reads the table as
  something else, which is what wedged the handset; with 25 a write and a read
  through the mapping round-trip and the handset comes back. With the mapping on,
  Trusty writes back into the descriptor page - at a word past the sixtieth byte,
  with a low nibble of 3 - and writes nothing into either ring. A status of
  acknowledge-and-driver is what a device writes when it refuses the negotiated
  features, but accepting every feature Trusty offers, or clearing the
  event-index one, changes nothing.
- **The coprocessor now starts, over Trusty's channel, the way the stock driver
  starts it.** The sequence that works is the one a bare-metal client that has
  brought this link up on a phone uses (Scion-Project/scion-kernel,
  `drivers/soc/trusty`, MIT): the framework is asked for version 1.1 and the
  memory transaction is laid out for the version that answers; the negotiated
  features are **none**; the status is written **once** as acknowledge, driver
  and driver-ok, **after** a device reset and **after** the queues and the
  buffers are bound; the receive buffers are offered with the device's own
  longest message; the transmit buffers are shared read-only; and the kick is a
  **nop call whose first argument is the kick function**, with the ring's notify
  id from the descriptor as the third. With that, Trusty's message device comes
  online, the channel to `com.android.trusty.gsa.hwmgr.aoc` connects, the signed
  image loads through the GSA's mailbox, and `GSA_AOC_START` over the channel is
  answered with state 2 - the coprocessor is running.
- **The coprocessor's memory path, measured once it is running.** The IOMMU at
  `0x19090000` answers in part: its first VM's control register at `+0x8000` is
  not zero, while its global control at `+0x0` and its version at `+0x34` read
  zero - which is what a unit whose non-secure alias is gated looks like, and
  the device tree gives it a secure base at `0x190a0000`. The stage-2 protection
  unit at `0x190c0000` reads zero in its control register, as it did before the
  start. The kernel's IOMMU driver is what writes the domain's page-table base
  into `+0x8404` and sets the enable bit; nothing here has done that.
- **How other projects got a Pixel 9-family controller to answer: on the direct
  serial path, not through the offload.** `luisyr1/komodo-postmarketos` (Pixel 9
  Pro XL) reports Bluetooth working - the BCM4390 on the APM's UART through
  `hci_bcm`, a `brcm,ble-dbo` latch in the device tree, the stock HAL's 100 ms
  power-on delay and `BCM_200.hcd`; a 12 s scan saw 16 devices and pairing
  works. The Omamobile device matrix lists Bluetooth as working on the Pixel 7
  Pro and the Pixel 9a, and does not list the Pixel 9. `appmeloncreator/iTensor`
  (Pixel 9 Pro) reports the controller coming up. Scion's Pixel 10 page drives
  the port directly: a DesignWare 16550 at `0x3a352000`, `BT_REG_ON` on a PMIC
  pad through the CPM, 115200 then 4 Mbaud.
- **The stock overlay on this handset, read from
  `/vendor/etc/bluetooth/bt_vendor_overlay.conf`**: `BtOffloadCap = AOC`,
  `BtOffloadTrunkGroup = Enabled`, `UserialTypePriority = 2-1`,
  `HwStageWithOldChipFwNoLongerSupport = EVT1.0-PROTO1.0-PROTO1.1`,
  `BqrEventMaskValueUpdate = 295262`, `LdacDefaultQualityMode = 3`,
  `ApmUartSkipSuspend = true`; and the base `bt_vendor.conf` has
  `AocPowerPinCtrlCheckEnable = false`, `BigHammerBtRegOnDelay = 100` and
  `BtOffloadCap = NONE`.
- **The configuration notification moves the offload's state, once.** Sending
  union type 8 with a subtable of six string fields - this handset's
  `uart_device_port` and five empty ones - took the offload's state off 0 for the
  first time (stage 249). A rerun that reads the state the same way saw 0
  (stage 250), so the reader has to take the *last* state reply in its window
  and not the first: the bring-up's own state query answers first.
- **The trunk flag group is not a message at all.** `0xca520` builds
  `<prefix>/<name>.bin` and opens it as a coredump file - the failure path logs
  `GenerateCoredump` and `: Failed to open coredump file!` - and no `Enabled.bin`
  exists anywhere on the handset. The name only says where a coredump goes.
- **The trunk flag group is a `.bin` file the AP loads, and the loader never
  does.** The HAL reads `BtOffloadTrunkGroup` into a global string at
  `0x246f20`; at `0xccb50` it hands that string to `0xca520`, which builds a path
  from a prefix held in an object at run time and appends `.bin`. So the AP loads
  a binary flag-group blob - `Enabled.bin` on this handset - and gives it to the
  coprocessor. No `Enabled.bin` exists under `/vendor` or `/data/vendor`, and
  `/vendor/etc/aoc` (root only) holds only audio `.dat` and `.pb` files, so the
  directory the prefix names still has to be found.
- **The Supervisor runs, and the trial's length is a calibrated channel again.**
  Four things were wrong with the earlier readings, and all four are now
  measured: (1) the checkpoint that reset unconditionally made the rest dead
  code and the linker stripped the Supervisor to a 4,096-byte stub; (2) DRAM
  does not survive a boot image download, so a value written to memory and read
  back by a later probe is always zero; (3) the kernel's own timeout reset is a
  cold PSCI reset that loses the reboot mode; (4) the loader's reboot-mode write
  does not survive a reset a minute later. The channel now is the length of the
  trial: the Supervisor prints `TOKAY-STARTUP-<hex>;` on the kernel console, the
  kernel's timer tick halts at `BASE + STEP * value` ticks, and `halt()` writes
  the reboot mode through EL3 and resets with the cluster-0 watchdog. Measured:
  the tick rate is about 500 a second, the overhead around the hold is 54.5 s,
  the watchdog reset takes a further 38 s, and the bootloader's own watchdog
  fires at about 98 s into the hold - so a report value must halt before that.
  A calibration build with a known value (fake 1, halt at 9 s) measured
  101.80 s off the bus, against 101.5 predicted.
- **The Supervisor reaches the end of its device wiring and then stops; the
  stops are now readable.** With the channel working, the Supervisor reports
  checkpoint 15 (every device window mapped) and the stop path reports the
  failing check's line bucket, a bare `stop()`, or the device window it was
  requesting. Two real defects came out of it:
  - **The allocator ran out of its shared RAM untyped.** `create(ram, ...)`
    failed with `seL4_RangeError` in `allocate()`, which called `stop()` and
    ended the boot in the GPU window. The tokay allocator may only use an
    untyped of at most 27 bits, and it was spent. `allocate()` now falls back to
    another RAM untyped - for the shared untyped only: a fallback for the device
    untypeds `skip_to()` fills corrupted their cursors and made the next request
    inside the gap stop the boot.
  - **The device windows were mapped out of physical address order.** A device
    untyped's cursor only moves forward, and the USB path's S2MPU at 0x11070000
    was mapped before Touch's 0x11001000 window, so the request for it found the
    cursor past it and stopped the boot. Touch's windows are now carved in
    physical address order in `tokay_wire_devices()` and mapped into Touch's
    VSpace in `tokay_map_devices()`.
- **The Supervisor now runs the USB endpoint's hook.** With Touch's windows
  carved in physical address order and mapped one 4 KiB frame each, the trial
  reports **23** - `board_usb_start()` returned - and then ends with a halt the
  report did not ask for, before checkpoint 24 (the services and the launcher
  started). The channel now tells those apart: an unrequested halt waits until
  the length that carries the last marker the console saw, plus 100, so
  `--step 0.1` decodes it (`123` = 23 + 100) while the report's own halt keeps
  `--step 0.4`. It also reports 9 for a kernel that ticked 5.6 seconds with
  nothing reported, 72 for a console that came up with no root-task marker, 80
  for a value outside the Supervisor's codes, and a negative value for a trial
  the bootloader's watchdog ended. The parser accepts only a well-formed marker
  (eight hex digits and a semicolon): a dropped terminator used to let a
  following run of hex digits accumulate into millions, which put the halt
  beyond the watchdog and left the trial silent.
- **The trial ends on a user exception in a thread, not on anything the
  Supervisor does.** After `board_usb_start()` returns (checkpoint 23) the root
  task runs nothing until the services start (checkpoint 73), yet the trial ends
  there: a thread takes **fault type 3, a user exception** - an undefined or
  privileged instruction at EL0 - and a root-task fault with no handler is a
  double fault, which halts the kernel. The kernel now records the fault and
  reports its type and the faulting instruction's page through the length of the
  trial (`100 + type * 32 + ((pc >> 12) & 31)`), and the page's bits 12-16 are
  **9**, which is the P-256, ECDSA and SHA code in the root task's image. The
  timekeeper thread starts at supervisor.c:3044, before `wire()` returns, so it
  is the prime suspect; its stack was 4 KiB and its guard's 1 KiB, and raising
  them to 16 KiB and 8 KiB did not change the fault. The outcome also varies
  between runs - one trial reported a Supervisor stop (52) and the next a fault -
  so it is a race.
- **The trial now ends on a bare `stop()`, not on the cap fault.** The last
  marker decodes to 68, the bare-stop code: the checks added this session turn
  the earlier cap fault - a syscall naming a slot past `boot->empty.end` - into
  a bare stop. Raising the root CNode to 2^18 slots does not remove it, so it
  is not slot exhaustion. A bare stop has no line, so a variant now reports its
  caller's address page; that hook did not reach the Supervisor's compile in
  this build, so the reading was not obtained. The callers to choose between
  are `device_untyped`, `device_index`, `skip_to` and `allocate` (page 0) and
  `private_page`, `fill_frame` and `tokay_touch_carve` (page 5).
- **The baseline build ended differently: the root task printed nothing.** The
  build that records the first tick's depth ended its trial 30.8 seconds into
  the hold, which is the kernel's own value (72) at 0.4 s per unit - so no
  marker from the root task reached the console parser at all. Every other
  build reports a marker, so this is either the root task not starting or its
  console output being lost, and it is worth a second run before the depth
  reading is trusted: the depth itself was not obtained.
- **The kernel's stack is not exhausted at 16 KiB.** The depth at the fault is
  31 units of 256 bytes - 7,936 bytes of the 16 KiB stack, about half - so
  exhaustion is not the current cause. At seL4's default 4 KiB the same path
  would have overrun, which is why the earlier trials faulted before the stack
  was raised. The saved-register sum differs between runs (34 and 30), but so
  does the fault's position, so the difference does not by itself prove a write
  to the TCB. The depth is large for a fault path, which suggests the fault was
  taken while the kernel was already deep.
- **The kernel's stack depth is now recorded, and the register sum with it.**
  The fault hook reads the kernel's own stack pointer and sums the faulting
  thread's 37 saved registers. The stack pointer's page bits read 18, but the
  kernel's stack base is not recorded, so that reading does not yet give the
  depth; the base has to be captured at boot the way the initial thread's TCB
  is. The register sum is recorded and not yet reported.
- **Neither the router store nor the kernel's stack size is the cause.** With
  `GICD_IROUTER<n>` written by one 64-bit store - the upstream form - the fault
  persists (marker 20). The kernel's stack was seL4's default, 12 bits (4 KiB);
  at 14 bits (16 KiB) the fault persists as well (marker 19). Every named
  suspect is now excluded, and the fault stays intermittent with a position
  that drifts with what the build does.
- **`vspace.c` shows no deviation; `gic_v3.c` has one on the interrupt path.**
  The `TOKAY-ABORT` diagnostic in `handleVMFault` only reads - an `at s1e0r`
  and three `mrs` - and changes no PTE or TLB state, and `makeUserPagePTE` is
  the upstream construction with the tokay cacheable/device attribute choice.
  `gic_v3.c`'s three tokay changes are the early return from the SRE enable
  (the loader already did it), the redistributor bank-0 shortcut, and writing
  `GICD_IROUTER<n>` as two 32-bit halves instead of one 64-bit store. On GICv3
  the high half carries the routing-mode bit, so low-then-high can leave an SPI
  routed differently from the single store upstream does.
- **The context path is stock seL4.** This tree's `head.S` and `boot.c` differ
  from the upstream files they replace only by the edits this session made -
  the `SCTLR_EL1` bits and the debug-register clear, and the root-TCB record -
  and the exception vectors, `kernel_enter` and `restore_user_context` are
  upstream and unpatched (`traps.S` is not patched at all). So the corruption
  is not a mismatch in the save/restore path. The two pre-existing tokay
  kernel patches that have not been examined are `vspace.c` (the page-table
  code) and `gic_v3.c` (the interrupt controller, whose bank-0 shortcut is the
  one tokay-specific change on the exception path).
- **The arming, the instrumentation and the loader are ruled out too.** With
  the endpoint programmed but never armed the fault persists (marker 17); a
  build with no report instrumentation at all still ends its trial about 38
  seconds into the hold; and the loader zeroes the whole 4 MiB root window
  before copying `root.bin`, so the root task's stack area is clean. Every
  exclusion now points at the kernel's own context save and restore path,
  which this tree patches in `head.S` and `boot.c`.
- **The context keeps its shape, and neither the GPU nor the timekeeper is the
  trigger.** 19 of the faulting thread's 37 saved registers are non-zero, so
  the context was not written over wholesale. Removing the GPU package from the
  catalog does not remove the fault (it moves earlier, to marker 20), and
  neither does removing the timekeeper and its guard (marker 21, right after
  the USB controller's bring-up). So the corruption is in the root task's own
  path, immediately after `tokay_usb_init` returns, and it is not the
  controller's DMA.
- **Neither the three TCB writers nor the controller's DMA corrupts it.** The
  three `seL4_TCB_WriteRegisters` call sites are handed `p->task.thread`,
  `tk_guard` and the timekeeper's `tcb` - never the root task's
  `seL4_CapInitThreadTCB`, which only `SetPriority` names. And a build that
  leaves the S2MPU protecting, so the USB endpoint's DMA cannot leave the
  Supervisor's RAM, still faults (earlier, at marker 17). So what is left is
  the kernel's own exception entry and return path, or a write to the TCB's
  memory.
- **The faulting thread is the root task, and the exception is an undefined
  instruction.** A diagnostic build that never starts the timekeeper
  (`VIOLET_TOKAY_SKIP_TIMEKEEPER=1`) faults the same way, so the timekeeper is
  not the thread; its stacks are larger anyway (16 KiB and 8 KiB). The image
  holds no privileged instruction - only `mrs CNTVCT_EL0`, `CNTFRQ_EL0`,
  `CNTPCT_EL0` and one `dc civac`, all allowed at EL0 - so a user exception is
  an *undefined* instruction, which means the root task executed at an address
  that is not an instruction boundary: its control flow is corrupted, or it
  jumped into data inside `.text`. The USB log is not the overrun (`plog_char`
  guards `kept < PLOG_KEEP_BYTES`), and the endpoint's DMA buffers are sized
  consistently with the driver's masks.
- **The faulting instruction is inside the built-in catalog: the root task
  executes data as code.** Two builds of the same `root.bin` - one reporting the
  faulting page number's low five bits and the fault type, one its high five
  bits - give page **456** (`0x1c8000`), and the image has no symbol between
  `builtin_catalog` at `0x10baa4` and `builtin_catalog_end` at `0x23eacc`: that
  address is inside the 1.2 MiB catalog blob. The root task's position when it
  faults varies between runs - checkpoint 23 in one trial, 26 (the FILES block
  in `wire()`'s tail) in another - so it is a race.
- **Three addresses on the USB path were virtual where the controller needs
  physical.** The TRB's own address and the event ring's address were given to
  the DWC3 as the root task's virtual addresses, which differ from the physical
  ones by `0xa0300000`; the event ring is where the controller writes the
  events the driver polls, so the endpoint could never have answered a setup
  packet. Three `cache_sync` calls were handed the physical address although
  cache maintenance works by virtual address. All six now use the right one.
- **The root task reaches the health loop, and the fault is a call from normal
  code into the catalog.** The last marker before the fault is now **25** - the
  health loop is running - so `board_usb_start()`, the services, the launcher
  and the first health-loop iteration all complete; the fault follows it,
  between checkpoint 25 and the USB poll (checkpoint 76), where the root task
  runs `open_faulted = ...`, `watch_self(WATCH_SERVE, ...)` and the entry of
  `board_watchdog_tick()`. The faulting thread's **link register is on page
  bits 4**, which is ordinary code (`vm_page_map`, `create`,
  `seL4_DebugPutChar`, `prepare_process`, `grant`, `map_shared`, `surface`,
  `valid_package`, `valid_inbox`, `reply_title`, `ota_storage`,
  `package_version`), while its program counter is inside the catalog: the call
  came from normal code and its target is data. Markers 81-86 bisect the FILES
  block, which the fault does not reach.
- **The stack is intact; the call's target is the catalog, and the call is in
  the health loop's first turn.** The faulting thread's stack pointer is on page
  bits 31, just above `image_end` - the root task's own stack area - so the
  stack did not overflow into the catalog. The last marker before the fault is
  now **24** (every service and the launcher started), and the fault comes
  before the first marker inside `watch_self`, so it is in the health loop's
  prologue: `ota_mark_restart()`, `health[1021] = healthy_since`,
  `check(seL4_TCB_SetPriority(...))` or the call to `watch_self(WATCH_WAIT, 0,
  0)`. The image's C code has no indirect call at all, so a jump into the
  catalog is a jump table indexed out of range - `ota_mark_restart` is Rust
  (`verify::root`) and a `match` on catalog data is the shape that fits.
- **Nothing between checkpoint 24 and the OTA mark can jump into the catalog,
  so the fault follows the marker's own syscall.** The only code in that stretch
  is `ticks()` (`isb; mrs cntvct_el0`) and `ota_mark_restart()` - Rust
  `Mark::restart`, four field assignments, no call and no jump. The faulting
  thread's link register is on page 4, which holds `seL4_DebugPutChar`, the
  syscall stub the checkpoint marker itself calls: so the return from that
  syscall lands in the catalog while the stack pointer is where it should be.
  The writer is therefore something outside the root task's own code, and by
  then the USB endpoint is live with its event ring and endpoint buffers sitting
  directly below the root task's stack.
- **The controller's DMA is not the writer.** A diagnostic build that never arms
  the USB endpoint (`VIOLET_TOKAY_SKIP_USB_INIT=1`, which also leaves the S2MPU
  unconfigured) faults the same way - a user exception with the program counter
  in the catalog - and the last marker moves to 35, inside the GPU block. The
  fault's position varies between runs (24, 35), so it is a race, and the
  faulting thread's stack pointer is in the root task's own stack area, so it is
  the root task and not a process it started. What is still live at that point
  and can write memory is the display engine's scanout (the DPP and DECON windows
  are mapped and `tokay_display_map()` runs before the health loop) and Touch's
  windows.
- **The stop report can now carry the error code or the exact line, and the
  trial reaches the GPU block.** The error-code variant read 46, which is
  error 6, `seL4_FailedLookup`, and the exact-line variant read 37 - which is
  not a line at all but checkpoint 37, inside the GPU block's window loop. So
  the run that stopped on the Touch mapping is not the run this build
  produces: the trial now gets past the Touch windows and ends in the GPU
  block, where the 16-page Open Runtime GPU window is mapped. Which of the
  two it is - a stop or a fault - is the next thing to read.
- **The faulting thread is the root task.** The kernel now records the initial
  thread's TCB at boot and the faulting thread's TCB in the fault hook, and the
  two cases are reported 5.9 seconds apart (121 against 180 tenths) so the
  overhead's drift between builds cannot blur them. Both runs decoded to 118 and
  119 - the root-task side. So the corrupted context is the root task's own,
  restored by the kernel from its TCB; the writers of a TCB here are
  `seL4_TCB_WriteRegisters` in `start()`, `tk_guard_run` and `timekeeper_start`,
  and the kernel's context switch.
- **The overhead has drifted, and the faulting thread's stack pointer is not
  a stack.** A build that reports a known value (120) decoded as 147 with the
  old 92.5 s overhead, so this build's overhead is **95.2 s**. With that, the
  two stack-pointer runs (109.11 s and 109.03 s) decode to page bits 18-19: an
  address around `0x12000`-`0x13fff` or `0x32000`-`0x33fff`, which is inside the
  root task's *text*, not any thread's stack. So the faulting thread's stack
  pointer is corrupted as well as its capability address - its whole context,
  not one bad syscall.
- **The slots did not run out; the fault names an address that was never
  allocated.** A marker before the GPU window loop reports the root CNode's
  free slots in 1024-slot units: it read 48, which is about 8,192 slots left, so
  the CNode was far from exhausted. The cap fault's address is around `0x30000`,
  beyond the root CNode's 65,536 slots, and the threads alive at that point are
  the root task, the timekeeper and its guard - all of which share the root
  CNode. So a thread named a capability address no slot ever held. The
  allocator's fallback now checks the free slots on every attempt, not only the
  first.
- **With the trap gone, the trial ends on a failed `check()` in the Touch
  mapping.** The stop code read 46, which the channel's jitter puts at 44 or
  48 - a check at lines 272-303 - and the only checks in that window that are
  compiled are `tokay_supervisor.h:266` and `:268`, the retype and the map of
  the Touch windows this session added. The stop report does not carry the
  failed check's error code yet, which is what tells a retype failure from a
  map failure.
- **The trap was `dc civac` at EL0: the kernel cleared UCI after setting it.**
  Re-read at half a second per unit, the exception class is exactly **24**,
  `0x18` - a trapped MSR, MRS or system instruction - and this kernel routes
  only `0x20`, `0x24` and `0x15` to a handler, so `0x18` reaches the
  undefined-instruction path. `head.S` sets `SCTLR_EL1.UCI` through
  `CR_USER_CACHE_OPS_SET`, but only when `CONFIG_AARCH64_USER_CACHE_ENABLE`
  is defined; otherwise `CR_BITS_CLEAR` carries UCI and UCT and the `bic`
  runs after the `orr`, so both end up clear. The Supervisor's `cache_sync()`
  cleans every DMA buffer with `dc civac`, which then traps at EL0. UCI, UCT
  and DZE are now set after the clear mask. The trial no longer faults on
  that instruction; it now ends on a failed `check()` in the root task.
- **The remaining exception is in the SVC/HVC/SMC class, and no such
  instruction is in the image.** The ESR's EC field read 19, which with the
  channel's jitter is 0x10 to 0x16. Neither the root task's image nor the Open
  Runtime's 600 KiB package image contains an `smc` or an `hvc`, so an SMC or
  HVC cannot come from the code as built. The faulting program counter is
  inside the Open Runtime's package image, whose code is full of `svc`
  instructions, and this kernel's `ESR_EC_LEL_SVC64` is 0x15 while the
  architecture's SVC-from-AArch64 class is 0x11: if the exception entry
  checks the wrong one, an `svc` executed from the catalog's code lands in
  the undefined-instruction path, which is exactly what a user exception
  with that program counter means.
- **The exception is a trapped system instruction, and the EL0 physical
  timer was one of them.** The kernel's fault hook now reports the user
  exception's ESR, whose EC field names the class: it read 21, which with the
  channel's jitter is 0x12 to 0x18 - an SMC or HVC, or 0x18, a trapped MSR,
  MRS or system instruction. `tk_program()` in the timekeeper programs the EL0
  physical timer (`msr cntp_tval_el0`), and the kernel was built with
  `KernelArmExportPTMRUser` off, so that write trapped. It is on now, and the
  fault moved later, from after checkpoint 21 to after checkpoint 23 (the USB
  hook returned). `SCTLR_EL1.UCI` is set as well, so the Supervisor's
  `dc civac` cannot trap either.
- **The bytes at the faulting address are valid instructions, and clearing
  the debug registers moved the fault into the USB hook.** The catalog bytes
  at `0x1c80cc` decode as ordinary AArch64 code - `mov`, `stp`, `bl`, `tbz`,
  `nop`, `adr`, `add`, `ldr` - so the user exception is not an undefined
  instruction there. Clearing every hardware breakpoint and watchpoint
  control register before the root task runs moved the fault earlier, from
  after checkpoint 24 to right after checkpoint 21 (inside `tokay_usb_start`,
  after the controller bring-up), so the debug registers are not the cause
  either; clearing them is still correct. `seL4_Fault_UserException` carries
  a number that names the exception class, and the kernel's fault hook does
  not report it yet.
- **The faulting value is `pkg->bytes + 0x4c9b0` of package id 24, the Open
  Runtime** - the pointer `prepare_process`'s `private_page` loop computes. In
  the root task's VSpace that address is the catalog, which is where the
  return slot's value points; in the Open Runtime's own VSpace it is beyond
  its package (`0x100000..0x195540`) and beyond its window (`0x1c0000`), so
  no process maps it.
- **`quit_app()` indexed `frames[]` past its end.** It refilled
  `p->frames[off / PAGE]` for `off` from the package's `code` to its `size`,
  but `private_page` records only indices below 64 and the Open Runtime's
  package is 149 pages, so the loop read a cap from past the array and handed
  it to `fill_frame`. The loop is now bounded to the frames that exist. The
  fault survives the fix, so `quit_app` was not its cause.
- **The value is a package pointer, and `parse()`'s writes are in bounds.** The
  faulting address `0x1c80cc` lies inside the catalog, which is where
  `struct package` pointers point. `parse()` keeps them in a local array
  `found[TOTAL]` on the stack and copies them into `procs[i].package`.
  `valid_package` bounds the id (`allowed_id`, and every named id - AUDIO 22,
  OPEN_RT 24, CAMERA 25, SENTINEL 26, PROCMGR 27, NET 28, FILES 29, GPU 31 -
  is below `TOTAL` = 32), so neither write is out of bounds. The stray store
  that puts a package pointer into the root task's return slot is somewhere
  else; the way to name it is a hardware watchpoint on the stack slot, which
  seL4 exposes as `seL4_TCB_SetBreakpoint` and whose fault carries the data
  address and the storing instruction.
- **The value the return used is an aligned catalog address, so it is a
  pointer and not garbage.** The faulting program counter's bits 2-7 read 51,
  which puts the address at `0x1c80cc`: four-byte aligned, an instruction
  boundary. With the stack pointer just below the root task's stack top, the
  root task's stack is shallow and intact, so a pointer into the catalog was
  used as a call target or written into the return slot. The code that holds
  catalog pointers is `parse()`, the package-floor calls and the archive
  accessors (`staged`, `previous`, `local_catalog`, `inbox`, `new_catalog`).
- **Correction: the faulting thread is the root task after all, and no process
  maps the faulting address.** The stack pointer's page bits 31 include
  `0x4ff000`, which is four kilobytes below the root task's stack top
  (`0x100000 + ROOT_BYTES` = `0x500000`): a normal stack pointer, so the earlier
  reading that it belongs to a started process was wrong. `start()` sets a
  process's program counter to `BASE` = `0x100000` and every package window ends
  at or below `0x1c0000`, so `0x1c8xxx` is not inside any package and no
  process's VSpace maps it; the root task's does, and there it is the catalog.
  So the root task's own return slot, near the top of its stack, holds a catalog
  address. The display engine and the USB controller are both ruled out as the
  writer.
- **The faulting thread is a started process, not the root task.** A diagnostic
  build that never programs the display engine (`VIOLET_TOKAY_SKIP_DISPLAY_MAP=1`)
  still faults and the last marker moves *later*, to 25 - the health loop's
  first `timekeeper_receive` returned - so the display engine is not the writer
  either. The faulting thread's stack pointer reads as page bits 31, which is
  `0x1f000`, `0x3f000` or above `0x5f000`: the root task's stack top is
  `0x100000 + ROOT_BYTES` = `0x500000` and its largest frame is 640 bytes, so
  that pointer is nowhere near the root task's stack. It is a started process's
  stack, and the fault is that process's - a process fault with no handler is a
  double fault, which halts the kernel. Its program counter is inside the
  built-in catalog, which is where a process's entry point comes from.
- **The reboot-mode write works; the reset path is what loses it.** Writing `0xfc`
  to `0x15460810` through `el3_write_reg` and reading the register back in the
  same boot gave **12** (`0xc`), so the EL3 write lands and the register holds
  the bootloader mode. What loses it is the reset: the seL4 kernel's timeout
  calls `halt()`, and the loader's `psci_reset` is the same cold
  `SMC 0x84000009`, which does not preserve the mode. A trial that returns to
  Fastboot therefore needs a warm reset, and the kernel's `halt()` is where to
  change it.
- **The startup address is confirmed, and the earlier zeros were Android
  clobbering DRAM.** The calibration write now lives in `loader.c`, so every
  build carries it, and a probe that both writes 15 at `0xa0551770` and reports
  that address read **15** back in one boot: the block runs, the address is
  writable and readable, and the channel carries the value. The zeros read after
  a system trial were not the root task failing to start - they were the trial
  returning to Android, which uses all of DRAM. The Supervisor's startup value
  can only be read after a trial that returns to Fastboot.
- **The load base was wrong by `0xf0000`, and the probe can now tell a zero from
  a fault.** `stage_pv_off = root_pa - 0x100000` = `0xa0400000 - 0x100000` =
  **`0xa0300000`**, not the `0xa03f0000` this carried for several turns. That
  wrong base was in `USB_DMA_OF` - so every DMA address the Supervisor's endpoint
  would have used was `0xf0000` out - and in the address the startup checkpoint
  was read at. The symbol's physical address is `0xa0551770`. The probe's report
  now returns 100 on a read fault, and a control read of the ramoops signature at
  `0xfd3ff000` returned **4**, the low nibble of `"DBGC"`, so the channel reads
  DRAM at a high address correctly. With the corrected address the read does not
  fault and holds **0**, and the loader's calibration pattern is not there either,
  so the calibration block is still not reaching the loader or its write goes
  elsewhere.
- **The probe's report cannot tell a zero from a read fault, and that is the real
  flaw.** `stage.c` *is* compiled into the loader - `loader.o` carries
  `stage_die`, `stage.0` to `stage.3` and `stage_apps_end` - so "stage.c is not
  in this build" was wrong. And the strings I looked for are absent from both
  `loader.o` and `loader.elf`, including `stage.c`'s own "entering seL4" line on
  its main path, so a string's absence is not evidence about a define either.
  What is actually wrong is the read side: the probe's report returns 0 both when
  the address holds 0 and when the read faults, so the 0 at `0xa0641770` cannot
  be told apart from an unmapped address.
- **The length channel is calibrated; the address is not yet.** A probe built with
  `--report-const 7` reported **7**, so the channel carries a known value. The
  address calibration did not land: the pattern the loader is meant to write at
  the Supervisor's startup checkpoint address never appeared in the built loader
  (neither `loader.elf` nor `boot.img` contains the string, though it is in
  `stage.c`), and `stage.c`'s own "entering seL4" line is absent from the loader
  too - so `stage.c` is not in this loader build, or the define is not reaching
  its compile. Until that is settled, a 0 read at `0xa0641770` says nothing about
  the root task.
- **The checkpoint readings of the last two turns were an artefact of my own
  instrumentation.** A checkpoint that resets unconditionally makes everything
  after it dead code, and the linker stripped the Supervisor: `root.bin` fell
  from 1,387,860 bytes to 4,096. The trials that "ran their whole window" were
  running a stub. With the checkpoint recording a value instead - kept in the
  Supervisor's own RAM so it survives the reset, and read back by a probe image
  through `--radio-report` at its physical address `0xa0641770` - `root.bin` is
  whole again and the value read back is **0**: no checkpoint was reached at all,
  so the root task's entry is not reached either. Whether that means the root
  task never runs or the address is wrong is not yet settled: the read channel
  itself has not been calibrated against a known value.
- **A checkpoint does fire before wiring, and its value is unreadable because the
  reset lands in Android.** Checkpoints now sit at the root task's entry, at
  `wire()`'s start, after `build_group()` and after each device request. The
  trial returned at **134 s**, below the 148-159 s of every full-window trial, so
  the hang is in the startup and a checkpoint reached it - but the value cannot
  be read, because the Supervisor's watchdog-register reset lands in Android and
  that boot jitters by tens of seconds. The kernel's own timeout reset preserves
  the reboot mode the loader writes (a trial returned to Fastboot at 154 s); the
  Supervisor's watchdog reset does not.
- **The Supervisor never reaches wiring at all, so the USB windows are not the
  cause.** A checkpoint after every device request in `tokay_wire_devices` - after
  the two watchdogs, after the S2MPU, the eUSB2 PHY and the DWC3, and after the
  display windows - never fired: every trial ran its whole 120-second window. So
  the root task hangs before `board_wire_devices` is called, and neither the stop
  report nor the wiring report can say where. The three USB windows this port adds
  are therefore not what stops the system; the DWC3 window is still mapped as the
  single 4 KiB page at `0x1121c000` that holds every register `usb.c` uses, which
  is the right shape whatever the cause.
- **The Supervisor never reaches `board_usb_start`, so the ported endpoint has
  never run.** A calibration build that resets unconditionally after forty
  seconds at the top of `tokay_usb_start` returned at 154 s, the same as a
  full-window trial - so the hook is not called. That corrects the earlier
  reading: a trial that runs its whole window does not mean the bring-up
  succeeded, it means the hook was never reached. The Supervisor has a stop path
  that records `device_request_pa`, `device_request_stage`, `check_failed` and
  the rest, and a report for it now exists (`VIOLET_TOKAY_STOP_REPORT`); its
  first trial returned to Android at 190 s, which is ambiguous because the
  reboot mode was not honoured that time. The loader's `el3_write_reg(0x15460810,
  0xfc)` before the hand-off does make the OS's reset land in Fastboot - one
  trial returned there at 154 s - but not on every trial.
- **Two of my own claims were wrong, and both are now fixed; the gadget still
  does not enumerate.** The load base is the loader's `stage_pv_off`, which is
  `root_pa - 0x100000` = `0xa03f0000`, not `0xa0400000`; and `dc civac` **is**
  allowed at EL0 on this system - the Supervisor's own `clean_to_memory` and
  Storage's transfers both use it - so the endpoint-0 buffers do not need a
  non-cacheable mapping and the Supervisor now cleans and invalidates them by
  virtual address like the loader does. With both fixed, and the bring-up
  succeeding (the trial runs its whole window), `tokay-host list` is still empty
  for the hold. So what differs between the loader, which enumerates, and the
  Supervisor, which does not, is not yet identified; the loader runs immediately
  after the bootloader had the gadget configured, and the Supervisor runs after
  seL4 has started.
- **The Supervisor's bring-up succeeds and the gadget still does not enumerate;
  the cache is what is left.** A failed bring-up now resets after twenty seconds
  plus the step that stopped it, so the length of a trial says which it was. The
  trial of the ported endpoint ran its **whole 120-second window** - the
  bring-up succeeds. Two causes were then ruled out and fixed:
  - the DMA addresses were virtual: the root task is linked at 0 with its entry
    at `0x100000` and loaded at `0xa0400000`, so `usb_dma_address` handed the
    controller a link address. `USB_DMA_OF` now adds the load base. It made no
    difference.
  - what remains is the cache. The loader drops the cache line before reading
    what the controller wrote and cleans it after writing; the root task runs at
    EL0, where those instructions trap, so the endpoint-0 buffers and the event
    ring have to be mapped non-cacheable, and they are not.
- **The Supervisor's USB endpoint is ported and builds, and the OS does not
  enumerate yet.** `tokay_supervisor.h` now maps the three USB windows into its
  own VSpace (the S2MPU at `0x11070000`, the eUSB2 PHY at `0x11110000` and the
  DWC3 at `0x11210000`, in ascending order with the rest), supplies the five
  symbols the loader's driver needs, includes `loader/usb.c`, calls
  `tokay_usb_init` from `tokay_usb_start` and polls it from the health tick.
  `system.py --timeout-sec 120` builds it (`dd7c7a91...`). A 120-second RAM
  trial of that image ran and the phone never appeared as a Violet device. Why
  is not visible yet: the OS's only log channel is the endpoint that did not
  come up, and the ramoops zone is rewritten by the next boot. The installed
  slot-A image is unchanged - this was a RAM trial.
- **The eUSB2 PHY init was the missing piece, and the loader's USB channel now
  works.** `loader/usb.c` said it would not guess the glue and PHY register
  maps; they are not guesses any more. The zumapro device tree puts the PHY at
  `phy@11110000` with `google,zumapro-eusb2-phy`, and the gs driver
  `drivers/phy/phy-snps-eusb2.c` has an Exynos variant whose init is: hold the
  PHY and its UTMI port in reset (`HS_PHY_CTRL_RST` at `0x0`, bits 1-0 and 5-4),
  wait 50 us, set `RPTR_MODE` (bit 10 of `HS_PHY_CTRL_COMMON` at `0x4`), clear
  the FS/LS reference tune (`PHY_CFG_TX` at `0x14`, bits 2-1), clear `TEST_IDDQ`
  (`UTMI_TESTSE` at `0x20`, bit 6), wait 10 us, release the PHY reset, set
  `PHY_ENABLE` (bit 0 of `HS_PHY_CTRL_COMMON`), then release the UTMI port
  reset. The reference clock's FSEL and dividers are left as the bootloader set
  them. With that sequence the loader's gadget enumerates:

  ```
  t+18s  3 device(s)  1209:0002 class ff  ...   (the phone, for the whole hold)
  tokay-host list     VioletOS Tokay Probe location=0x02300000 port=2-3
  tokay-host          Connected: 'VioletOS Tokay Probe' (1209:0002, ...)
                      === VioletOS probe loader (tokay) ===
                      cpu: CurrentEL 0x2 ... fdt: /compatible "google,ZUMA PRO TOKAY" ...
  ```

  So the loader's log can now be read from the Mac over USB instead of only
  from the panel. The running OS still has no endpoint: the Supervisor's
  `tokay_usb_start` and `tokay_usb_stop` are empty stubs.
- **Clearing the PHY suspend bits helps, and the gadget still does not
  enumerate.** `loader/usb.c` never touched `GUSB2PHYCFG` or `GUSB3PIPECTL`;
  it now does what Linux's `dwc3_phy_setup` does between the core soft reset and
  core init - clear `GUSB2PHYCFG` SUSPHY (bit 6) and ENBLSLPM (bit 8), and
  `GUSB3PIPECTL` SUSPHY (bit 17) and UX_EXIT_PX (bit 27) - with the offsets
  Linux uses (`0xc200` and `0xc2c0`). The bring-up's own report went from **41**
  (device mode, an endpoint enabled, halted, no speed, a controller error) to
  **46** (out of halt and the speed field set, but not device mode and still a
  controller error). The phone is nonetheless absent from the USB bus for the
  whole hold: the two other devices on it never change. So what is left is the
  Samsung glue and the eUSB2 PHY, whose register maps `usb.c` says it will not
  guess.
- **The USB controller's core is alive and configurable, but the link never
  comes up.** Measured 2026-12-31 with three reports added to the loader
  (`--usb-report`, `--usb-report-mode`, `--usb-report-value`), each carried back
  through the length of the hold:
  - **access, 63** - DCTL and DSTS read, the S2MPU write at `0x11070000+0x54`
    takes, the DCTL write takes and the run bit is set afterwards. So the
    controller is not powered down at the register level and the S2MPU does not
    block it.
  - **a minimal re-attach, 26** - out of halt, an endpoint enabled, no
    device-controller error, but GCTL's PrtCapDir is not 2 and no speed is
    negotiated.
  - **the `--usb` path's own bring-up, 41** - `tokay_usb_init` returned 0, the
    controller is in device mode and an endpoint is enabled, but it is halted,
    no speed is negotiated and DSTS bit 21 reports a device-controller error.
    The phone is absent from the USB bus for the whole hold, so the gadget never
    links.

  That is package 1.3's answer, and it is not the branch the plan hoped for: the
  core is fine, the link is not. `loader/usb.c` leaves the Samsung glue and the
  eUSB2 PHY to the bootloader and never touches `GUSB2PHYCFG` or `GUSB3PIPECTL`,
  which the fogona worker does set. The Supervisor's own `tokay_usb_start` and
  `tokay_usb_stop` are still empty stubs, so the OS has no endpoint at all.
- **VioletOS is installed on slot A and runs; Android is untouched on slot B.**
  Installed 2026-12-31. The phone's `vbmeta_a` was already verification-disabled
  (algorithm NONE, flags 3), so only `boot_a` was written; `vbmeta_a`,
  `init_boot_a` and `vendor_boot_a` were left as they were and nothing on slot B
  was touched. The originals are backed up in `build/tokay/backup/`:
  `boot_a` `52ecb93c9b8c695e4ec2c527becce8b8ec9245f85bf69cd0b9a7cf41c88d6ea1`,
  `vbmeta_a` `a8b3e24b3af111036ffdcda4c802e2f274d036705d8fd3d2b82d2719ab59466f`,
  `init_boot_a` `d084ad3b36ed3604d17f895f196245a105a813e5c640b601075e6790d6b16e68`,
  `vendor_boot_a` `0e601ee9a2b164583268ab75209e5cd90d411310e5060950ff0a2098912f7889`.
  The image is `build/sel4/tokay-system/boot.img`, sha256
  `9abfac19f5a1b48cce014d8179f712275667ed97d1d369d84e17dcef0ac94433`, built with
  `system.py --timeout-sec 0` (no reset). A 120-second RAM trial of the same
  system (`c052e87bc6652633cf4b97bb65be7e3ff9ae535eee01f8a542b0ebb9843c5269`)
  ran for its whole window and reset into Android. After `set_active a` and a
  reboot the phone left the USB bus and stayed off it for five minutes without
  falling back to Fastboot, which is what a failed boot would show. VioletOS
  leaves USB disabled, so it cannot be reached from the host: to return to
  Android, hold the power button about 30 seconds to reach Fastboot, then
  `fastboot set_active b` and `fastboot reboot`.
- **The handset's own configuration, read from `/vendor/etc/bluetooth/hal_config.json`**
  (world-readable, no root needed):
  `transport_type_priority` `[100, 101]`, `uart_device_port` `/dev/ttySAC18`,
  `fast_download_enabled`, `sar_backoff_high_resolution_enabled`,
  `ble_non_connection_sar_enabled`, `accelerated_bt_on_enabled`,
  `reg_on_delay_ms` 100, **`bt_power_controlled_by_lpp` true**,
  `low_power_mode_enabled`, `unsupported_hw_stages`
  `["PROTO1.0", "PROTO1.1", "EVT1.0"]`, `hp_uart_skip_suspend_enabled`,
  `using_realtime_thread`. `hw_stages_without_lpp_control_bt_power_pin` is
  absent. So the coprocessor controls the controller's power pin and the AP does
  not have to: the branch where the loader would have to drive `BT_REG_ON` is
  closed on this handset.
- **The union-type-8 message is the HAL's configuration notification, not part of
  the transport preparation.** `NotifyConfigInternal` at `0x9c770` calls the
  six-field builder `0x229fd0` with one object and its members at `0x00`, `0x18`,
  `0x30`, `0x48`, `0x60` and `0x78`. So the six fields come from the HAL's
  configuration, and the message tells the coprocessor what the AP supports -
  `unsupported_hw_stages` names `PROTO1.0`, `PROTO1.1` and `EVT1.0`.
- **The second preparation message's fields are byte vectors, not scalars.**
  The builder's first field write takes the reply's buffer and its length
  (`ldp x21, x26, [x1]` at `0x229ff0`, then the grow at `0x22a034` by that
  length and the write at `0x22a044` of that pointer and length), and the five
  that follow take theirs the same way, as a {length, pointer} pair each, from
  registers the function loads in turn. So the six fields are six byte vectors,
  which fits the configuration's string fields - `uart_device_port`,
  `bqr_event_mask`, `ldac_quality_mode`, the three `lpm_*_proc_node` fields,
  `rfkill_folder_prefix`, `rfkill_type_bluetooth` and the two stage lists -
  rather than its bools and words.
- **Echoing the reply back is not enough.** With the bring-up done, the reply to
  the state query is sent back under union type 8 and the offload's state stays
  0. The HAL's builder does not copy the reply: it writes six fields of its own
  - three bytes, a word, a byte and a word - so the values are chosen, not
  echoed.
- **The HAL's configuration is a public schema, and it says who powers the
  controller.** `hal_config.proto` in
  `hardware/interfaces/bluetooth/bluetooth_hal/config/proto` (AOSP, mirrored in
  LineageOS) carries `bt_power_controlled_by_lpp` - "whether the Bluetooth power
  pin is controlled by the Low Power Processor" - and
  `hw_stages_without_lpp_control_bt_power_pin`, the stages where it is not. The
  loader is `hal_config_loader.cc` in the same tree and reads a JSON file. So
  whether the coprocessor can power the controller at all is a configuration
  question, and the six values the second preparation message carries are most
  likely drawn from it.
- **The HAL's second preparation message is built out of the reply to the
  first.** Its builder `0x229e00` takes the reply's buffer and its length: it
  validates the reply's FlatBuffer - the root offset, the table's offset back to
  its vtable, the vtable's size and its first field - and then writes six fields
  into a new buffer and the union type 8. So the request echoes the reply, and
  the loader can do the same: it now reads the reply and sends it back with the
  union type changed. The coprocessor answers the state query only once its
  hardware interface is enabled and its power is set, so the query has to come
  after the bring-up and not before it.
- **The stock HAL's transport preparation sends two FlatBuffers, and the second
  one is what the loader lacked.** `PrepareTransportInternal` sends a QueryState
  (union type 7, the reply expected) and then, once it has read the reply, a
  second message whose builder is `0x229e00` in `bcmbtlinux.dis` and which
  writes the union type **8**; its subtable has six fields, written in the order
  a byte, a byte, a byte, a word, a byte, a word. The reference transport's
  union types stop at 7 and the loader never sent this one. The loader now sends
  it with every field zero, in the HAL's order, and the offload's state stays 0 -
  so the six values matter. The HAL builds them out of the reply and out of its
  own configuration, which is a protobuf (`bluetooth_hal.config.proto.HalConfig`)
  carrying `uart_device_port`, `hw_stages_without_lpp_control`, `bt_power_pin`,
  `unsupported_hw_stages`, `bqr_event_mask`, `ldac_quality_mode`, the three
  `lpm_*_proc_mode` fields, `rfkill_folder_prefix` and `rfkill_type_bluetooth`.
- **The offload is uninitialized, and the receive ring's credit was missing.**
  The reply to the `QueryState` the bring-up ends with is a FlatBuffer of union
  type 1 carrying the coprocessor's offload state, and on the handset that state
  is 0 - uninitialized. The reference transport also gives the coprocessor back
  the room this side makes in the receive ring, as a control message of type 4
  with the byte count at offset 1 and the ring at offset 5; the loader never
  did, and now does. In EFW mode with the coprocessor's own power control the
  reference drives no power lines of its own - the coprocessor's controller
  drives the regulator over its own mailbox in answer to `SetPower(1, 1)`, which
  the loader sends.
- **ConfigUART silences the coprocessor.** With `ConfigUART(115200, 1)` in the
  bring-up nothing at all comes back on the receive ring; without it every
  message is answered. The reference transport's own default is to leave the
  serial port alone, and the loader now does the same.
- **There is an open-source EFW transport, and it settles the framing.**
  `drivers/bluetooth/hci_lga_aoc.c` in `omamobile/linux-omamobile` (PR 423,
  clean-room, MIT/GPL) speaks the same protocol to the same three services. It
  confirms the 17-byte transmit header (a timestamp it leaves zero, the payload
  size at 8, the sequence at 12, a flags byte at 16), the four-byte message type
  at 17 and the 32-byte alignment - and it names the two bytes this side had
  wrong: the flags byte is 0 for a normal message and 1 for one that expects a
  reply, and the byte after the message type is 1 for an HCI command and 0 for
  data. It also names the coprocessor's header: the payload size at 16, the
  sequence at 20, **the sequence it replies to at 24** and a kind byte at 28 -
  0 a normal message, 1 a reply, 2 an echo, 3 statistics.
- **The bring-up the HAL runs before any HCI is a FlatBuffer message.** Message
  type 39 carries a FlatBuffer whose union type is 2 EnableHWInterface, 3
  SetPower, 4 SetLpm, 5 ConfigUART, 6 DumpDebug or 7 QueryState. The reference
  driver sends `EnableHW(1, 0)`, `SetPower(0, 1)`, waits 30 ms, `SetPower(1, 1)`,
  waits 150 ms and then `QueryState` with the reply flag set. The loader now
  sends that sequence and its messages are answered: every message the loader
  sends comes back as a reply frame. Still no normal frame carrying an HCI event
  arrives, even eight seconds after the Reset, so the controller does not answer
  yet.
- **The data services are rings, and writing them as queues is what the fatal
  error was about.** A service's flags carry its type in bits 16-18: 0 a queue
  of fixed slots, 1 a ring of bytes, 2 a buffer. On the handset the control
  service is a queue and both data services are rings, each with one slot and a
  size in bytes - and the kernel driver (`google-modules/aoc`, `aoc_ipc_core.c`)
  refuses a ring whose regions have more than one slot. A queue write put an
  eight-byte slot header in front of every message, which the coprocessor read
  as a header with no payload and answered with fatal error 5. Written as a ring
  - the message at the write pointer, `tx` advanced by its length, `wp` wrapped
  at the region's size, no slot header - the coprocessor takes the HCI Reset and
  no longer reports an error. The loader now reads the type out of the flags and
  writes each service as what it is.
- **The HAL's own transmit header, read out of `SendHci`.** Seventeen bytes: a
  nanosecond timestamp at 0, the payload size at 8, the sequence at 12 and a
  type byte at 16 - 1 on its direct path, 0 on its queued one. Then the payload,
  which is two pieces: a six-byte head - the selector 8, a flag and the H4 type
  - and the packet. The whole message is rounded up to a multiple of 32 bytes,
  which is `(payload + 48) & ~31`. That is the framing the loader already
  carried; the timestamp was the one field it left zero.
- **The Reset is acknowledged by the coprocessor and not carried to the
  controller.** After the Reset the receive ring, which was empty before it,
  holds a message whose payload size is zero and which carries no Command
  Complete for `0x0c03`. So the command reaches the coprocessor's EFW layer and
  is acknowledged there; what is missing is whatever the HAL does to open the
  path to the controller.
- **The coprocessor answers the HCI Reset with a fatal error.** The answer does
  not come on the data queue at all: it comes on the control queue as a type 5
  message, which the HAL logs as "fatal error (%hhu) notification from AOC side",
  and the code in its second byte is 5. So the transport is configured and the
  command reaches the coprocessor, and what this side puts in the transmit
  header is wrong enough that the coprocessor gives up on the exchange.
- **The coprocessor takes the HCI Reset, and the answer is not being read.** With
  the Reset on the transmit queue, the queue's read index moves - the coprocessor
  consumes it - and both the receive queue and the control queue hold something
  afterwards. The drain after the pause was reading the receive service with ring
  indices, which moved the queue's read index past what it should be; it now
  drains it as the queue it is. HCI Reset is still reported unanswered, so what
  comes back is not yet being parsed.
- **The data services are queues, not rings.** Both the transmit service's down
  region and the receive service's up region carry slots, and the transmit
  region's size is the one the synced message reports - so the loader was
  writing the data path with ring indices into a queue. It now writes and reads
  it as a queue, and the host test's model was rebuilt the same way. On the
  handset HCI Reset still goes unanswered.
- **The coprocessor's receive header is known, and HCI Reset still goes
  unanswered.** The HAL's table gives the AOC header's size by version - 24 for
  version 0 and 30 for versions 1 to 6 - and its parse reads the payload size at
  offset 16, the sequence number at 20 and the kind at 28, with the payload
  starting at the header's size and the whole message rounded up to thirty-two
  bytes. With the transport configured and HCI Reset sent on the data ring,
  nothing arrives on the receive ring within three seconds - so the command is
  not reaching the controller, and the header this side builds for it is the
  next thing to read out of the HAL.
- **The EFW handshake completes.** The HAL's own code builds the sync request as
  a forty-eight byte message: type 2, this side's transmit-header size (17) as a
  word at offset 1, two version bytes at offsets 5 and 6 (1 and 3), a flag at 7
  and the rest zero - and it sends it *after* the pause, having drained the
  queues. With that message the coprocessor answers with the synced message
  (type 3), which carries the AOC transmit-header version and size at offsets 14
  and 9 and the transmit ring's size at offset 1. The transport is configured;
  HCI Reset sent on the data ring has not yet been answered.
- **The vendor HAL's own source names the transport, and it is not public.** The
  binary's strings point at
  `vendor/google/connectivity/bluetooth/bluetooth_hal/pixel/phone/transport/efw/`
  (`hw_control.cc`, `efw_ap_transport_helper.cc`) and show what it logs when the
  exchange finishes: "AOC<->AP transport ready. ApTxHdrV1.%hhu: %zu bytes,
  AocTxHdrV1.%hhu: %u bytes, TX ring: %u bytes". A second client of the same
  protocol exists in `libusf.so`, which the sensors HAL uses over `/dev/aoc`.
  Answering the pause with this side's transmit-header size and the two versions
  in the places the coprocessor's own message puts them does not bring the synced
  message either.
- **What follows the pause is not reproducible.** One trial saw a type 2 and a
  type 3 after this side answered the pause with a type 2 of its own; four
  later trials, including the same loop run again and a version written out in
  the stage rather than called, saw only the pause. The type 2 this side sends
  carries nothing, and the synced message echoes a header size and two versions
  - so what the coprocessor waits for is probably in that message's contents,
  not its type.
- **The EFW transport answers.** On top of the sequence that brings the
  coprocessor up, `MsgSync` on `chre_bt_offload_ctl` is answered with
  `MsgPaused` - the first message the transport has ever sent back - and the
  coprocessor then says nothing until this side answers with a type 2 message,
  after which it sends a type 2 and a type 3 of its own. The ladder's own
  handshake stops at the pause and does not see the synced message within five
  seconds, so the difference between the two paths is still to be found.
- **The coprocessor comes up, and the Bluetooth offload services appear.** The
  measurements that said it wrote nothing were wrong: this side reads the
  coprocessor's memory through a cacheable mapping, and a line read before the
  coprocessor wrote hid its write for good. With the line dropped before every
  read, the control block is there within seconds, `com.google.chre` is in its
  service table, and after the Bluetooth nanoapp is loaded over the CHRE host
  channel all three offload services - `chre_bt_offload_ctl`,
  `chre_bt_offload_data_tx` and `chre_bt_offload_data_rx` - are in it too. The
  sensor regulators are not the blocker: both are `regulator-boot-on` in the
  device tree.
- **The coprocessor's own SRAM still does not read, and its protection unit is
  not this side's.** With the window open and the mapping on, the power control
  unit at `0x17000000 + 0x1400000` does not read at all. The stage-2 protection
  unit's control register does not keep a write, and its windows are not ranges
  but granules in a memory protection table, programmed by the s2mpu driver
  together with the hypervisor's protected module - so this side cannot open it
  the way the driver does.
- **The coprocessor's IOMMU is writable from this side, and its image carries
  its mappings.** A write into the first VM's page-table base at `+0x8404`
  reads back, so the non-secure alias is this side's; the stage-2 protection
  unit's control register does not keep a write, so that one is not. The image's
  authentication header carries the IOMMU's table - seven 64-bit entries of
  twenty bits of virtual page number, twenty-four of physical and twenty of
  size - and this loader now builds a sysmmu v9 page table from them, writes its
  base into `+0x8404`, sets the enable bit and invalidates. With that done the
  coprocessor still writes no control block within six seconds.
- **Running, the coprocessor still writes no control block.** A search of the
  whole twenty-one megabytes after the image body finds no control block
  anywhere, three seconds after the start. With the start
  done properly, six seconds of watching for the control block at the image's
  own offset finds nothing, and the service table never appears. What the stock
  driver does that this loader does not is the coprocessor's memory path: its
  IOMMU at `0x19090000` is attached by the kernel's IOMMU driver, and its
  stage-2 protection unit at `0x190c0000` is opened by code this loader has not
  found.
- **This image's exception level was misread, and the mapping experiment wedged
  the handset.** `read_cpu_state` already shifts `CurrentEL` into the level, so
  the earlier reading of "EL1" was not a measurement at all. Turning the MMU on
  over an identity map for the ladder - so that this side's writes to the
  descriptor and the rings go through the cache Trusty shares instead of
  straight to memory - left the handset off the USB bus: it did not come back
  within 400 seconds and is not in Fastboot or Android. It needs a power hold
  of about thirty seconds, which only the person holding it can do; no further
  trial can run until then.
- **The vring descriptor's own words are known now.** The ring this side binds
  has an alignment of one page, a queue size of 32 and a notify id of 1. With
  those, the split-virtqueue layout puts the used ring at 4096, and a layout that
  also aligns the available ring puts it at 8192.
- **Trusty does write into both rings - somewhere this side does not read.**
  With sixteen kilobytes a ring, a sum over the whole of both rings changes
  after the kick, and the first change in each is in the last kilobyte, beyond
  where the split-virtqueue layout puts the used ring for the queue size and
  alignment the descriptor names. That queue size is under sixty-four, which
  puts this side's used ring at 4096. In one trial of the same build nothing
  changed at all, so the write is not deterministic either.
- **The ring is accepted, and Trusty still writes nothing into it.** With the
  accepted kick, a sum over both pages of both rings is unchanged across the
  wait, and the used index stays zero. The ring Trusty asked for has a queue
  size of at least fifteen and an alignment of one page, so its used ring sits
  in the second page. Sharing the rings and the message buffers uncached, and
  starting the framework's device before the status handshake, change nothing.
- **The virtio device comes up, and Trusty does not look at its ring.** The
  descriptor names a virtio device with the IPC id and two rings; both rings are
  shared and their ids written, the status handshake is done in the virtio
  core's order, `SMC_SC_VIRTIO_START` succeeds, the receive buffers are in the
  ring and kicked - and the ring's used index never moves. Kicking with the
  plain call and with the nop form, putting the buffers in before and after the
  start, resetting the device first, clearing the event-index feature and
  entering Trusty with a nop after each kick all leave it unmoved.
- **The secure monitor answers Trusty's calls, and the way into Trusty's IPC is
  the Firmware Framework.** `SMC_FC_API_VERSION` returns 5, so this Trusty
  speaks the current API; the older way of sharing memory - an object id
  carrying the physical address and its attributes - is refused with
  `SM_ERR_INVALID_PARAMETERS`. The framework itself answers: version 1.x, the
  memory-share feature present, the endpoint ids, and the RX/TX buffers mapped.
  Only `SMC_FC_FFA_MEM_SHARE` refuses, with `FFA_ERROR_INVALID_PARAMETERS`: the
  endpoint id the id call returns reads zero for this image, and sender ids
  one to fifteen are refused as well, with cached and with uncached attributes,
  and for a page Trusty has certainly mapped already. The image runs at EL1, so
  a hypervisor may be assigning the endpoint ids.
- **The coprocessor's stage-2 protection unit is not what keeps it silent.** Its
  control register reads zero - disabled - and clearing the per-VID protection
  (the register the driver's own headers name) before the load and again after
  the start leaves the coprocessor as silent as before.
- **The release-reset command does move the GSA's state to running, and the
  coprocessor still writes nothing.** `GSA_AOC_RELEASE_RESET` (5) after the load
  makes the GSA report state 2 - running - where the start command alone left it
  at 4. With the coprocessor running, a sparse checksum of the whole 48 MiB of
  reserved DRAM, taken twice two seconds apart, shows no change anywhere; no
  control block appears within eight seconds; and no interrupt is raised in any
  of the three mailbox controllers. A coprocessor that cannot reach its own
  memory looks exactly like this, and its memory protection unit is the GSA's to
  configure.
- **The coprocessor's own SRAM does not read even with its power on.** Asking
  for power at `0x154b0000` is acknowledged within two seconds, and the power
  control unit at `0x17000000 + 0x1400000` still faults, as it does cold and
  after a load. So the application processor can neither read the coprocessor's
  boot state nor write the reset trampoline and the reset release itself: only
  the GSA can start this coprocessor.
- **The coprocessor's own SRAM does not read from the application processor.**
  The power control unit at `0x17000000 + 0x1400000` faults both before and
  after a load, so the path the driver takes when `gsa-enabled` is absent -
  writing the reset trampoline and setting the reset release - is not available
  here; the GSA owns the coprocessor's reset.
- **At handoff the coprocessor is not fully started.** A chunked search whose
  report fits its hold finds, in every one of the six eight-megabyte chunks, a
  control block whose table names `control` - and in none of them, across up to
  sixteen blocks a chunk, one that names `com.google.chre`. So the CHRE host
  service is not registered at handoff, and neither are the Bluetooth offload
  services. The loader cannot speak EFW until the coprocessor is brought up,
  which the stock kernel does by loading its firmware through the GSA. That, not
  the message format, is what the EFW path now turns on.
- **The reserved DRAM holds several control blocks.** A chunked search - eight
  megabytes a trial, so the report fits its hold - finds a block whose table
  names the `control` service in every one of the six chunks. So the magic alone
  picks the wrong one, and "the control block" is still not identified: the
  earlier reading of seven megabytes was taken through a dead channel.
- **The recent readings are void, and the reason is the report's own time.** Two
  calibration builds that do the same work and report 1 and 5 both decode to 8,
  with trial lengths identical to a hundredth of a second - a report that
  outlasts its hold makes every value read the same. The stages that walk the
  48 MiB region to find the control block take about twenty seconds, which is
  past the budget. So the "union value 8", the "seven slots", the "soffset 20"
  and the uniform slot offsets of the last several turns cannot be trusted, and
  the measurements have to be redone with a report that fits.
- **The channel's offset is measurable, and it is three seconds.** A calibration
  build does the same work and reports a known constant: reporting 5 decodes to
  8, so every reading from these builds is three units high. With that removed,
  the wide message's container reads a soffset of 20 and a union offset of 20 -
  which still contradicts the finder, whose only acceptance test is a soffset of
  12. The stage and the finder are reading different addresses, and until that
  is settled the payload cannot be located.
- **The container's own words were read, and they disagree with the finder.**
  Dumping the wide message's container word by word gives 8 for all four - a
  soffset of 32, a union type of 8, a union offset of 32 and a host-address word
  of 32 - while the finder that returned that container requires its soffset to
  be 12. Either the two read different addresses or the length of the trial is
  no longer a faithful channel for values this small: a report that walks a
  128 KB ring takes long enough that a few seconds of slack swamp a one-unit
  difference. The report's own running time has to be made deterministic before
  single words can be trusted.
- **The derived request table is not where the message's vtable is.** Scanning
  back from the table the loader derives (`container + 8 + union offset`) for a
  vtable of eighteen bytes whose seven slots rise and stay inside the table
  finds none within sixty-four bytes, so the union offset is not at `+8` or the
  container's layout differs from the AOSP one. The container's own words have
  to be dumped before the payload can be located.
- **A load-request table has not been isolated yet.** Scanning for a container
  whose message table has eight or more slots, with the table close to the
  container and its slots rising and inside the table, still yields slots that
  all read the same offset - so what the scan finds is not a real request
  table, or the vtable arithmetic is wrong for it. Finding a message by its
  byte signature is the wrong tool: the ring's own geometry gives exact message
  boundaries, so the next step is to read the `com.google.chre` ring directly
  and dump a real request from it.
- **The union value is not the AOSP one.** The table the loader found under
  union value 6 carries a vtable of two slots, so on this coprocessor 6 is not
  the load request. The first container whose message has a table of eight or
  more slots carries union value 3, so the device's enum differs from
  `host_messages.fbs`. Rebuilding the load with union value 3 still gets no
  answer, and the slot offsets of the large table have not been read yet.
- **The loader now loads the nanoapp, and the coprocessor does not answer.**
  The CHRE host protocol is FlatBuffers (`platform/shared/idl/host_messages.fbs`):
  the root is a `MessageContainer` whose `message` field is a union, and the
  union value 6 is `LoadNanoappRequest` with `transaction_id`, `app_id`,
  `app_version`, `target_api_version`, `app_binary`, `fragment_id`,
  `total_app_size`, `app_binary_file_name`, `app_flags` and
  `respond_before_start`. The loader builds that message by hand, embeds
  `blue.so` with `--aoc-nanoapp`, sends it in 800-byte fragments over
  `com.google.chre` and then reads the same channel: the trial reports 3, which
  is "the fragments went out and nothing came back". So the message is either
  not the one the coprocessor expects, or the answer arrives on another channel.
- **The table the loader finds varies between trials.** The name bits read 3
  (control and com.google.chre) in one trial and 2 (com.google.chre alone) in
  the next, so more than one control block is left in the region and which one
  the scan keeps is not stable.
- **Every earlier reading of these stages was wrong.** `--aoc-efw` and
  `--aoc-scan` did not define the report path, so the loader fell back to the
  plain radio probe and the client never ran; the "the read faulted" readings
  came from an image that did not contain it. With the report path defined the
  trials return to Fastboot and decode cleanly.
- **The loader cannot yet read the coprocessor's DRAM.** The address translates
  in the loader's tables, and a guarded read of it faults, with and without the
  SSMT bypass the driver writes (`0x80000000` into the non-secure read and write
  PID registers of every stream id in `ssmt_aoc`). Until that window opens the
  rings cannot be bound, so the offload path stops at the first read.

## What remains outside this milestone

- Secondary CPU startup is not implemented; the Pixel image runs on one core. Storage, Wi-Fi, cellular, audio, camera, fingerprint, power management and USB diagnostics remain drivers to port, not claims of a complete daily-phone feature set.
- The bootloader is unlocked and slot A's installation uses verification-disabled metadata. Slot B's signed metadata and stock Android are the recovery path. Restoring factory `vbmeta_a` requires restoring a matching stock slot-A boot chain as well.

## Corrections to earlier documents

- The plan and the target README said a probe trial "resets by itself" back to where a person can continue. After a successful hand-off the phone boots **Android**, so each trial costs a full Android boot and an `adb reboot bootloader` (or manual Fastboot entry while ADB is unavailable), unless the loader writes reboot mode 0xfc first (package 5.2).
- The probe's `--stop-after N` and `--entry-hold` options exist to bisect an early reset by timing. They were built while chasing finding 1 and are still useful, but the timings must be taken from USB enumeration, not from a Fastboot command.

## Next, in order

1. **Interrupt-driven Touch and frame pacing.** The polled backend is usable and much faster without its empty-report delay, but an IRQ ring would avoid the remaining polling latency and dropped intermediate positions.
2. **Persistent storage and boot-control health.** A UFS driver is needed for saved files and for VioletOS to mark slot A successful instead of relying on the bootloader's retry allowance. Slot B remains the recovery path meanwhile.
3. **SMP and the remaining hardware drivers.** Secondary CPU startup, USB diagnostics, Wi-Fi, audio, camera, fingerprint and power management are separate driver packages. Keep each behind host-testable hardware edges and retain the staged QEMU gate.
