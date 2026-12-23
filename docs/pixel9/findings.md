# Pixel 9 port: findings from the handset

What has been observed on the test handset, in the order it was learned. Read this before any package that touches the loader, the boot image, the display or the trial procedure. Each entry says how it was observed, so it can be repeated.

Handset: retail Pixel 9 (`tokay`), build `CP4A.261205.008.B2`, bootloader `ripcurrentpro-17.0-16433847`, hardware MP1.0. All of this is from December 23, 2026.

## State of the handset right now

- **Bootloader unlocked** (`fastboot getvar unlocked` says yes). The phone was factory-reset by the unlock.
- After the last trial it booted Android's **setup wizard**. `adb devices` lists it as `device`, but `adb shell` and `adb reboot` answer `error: closed`, and `adb bugreport` cannot reach its service. Until setup is completed and ADB works, the only way into the bootloader is by hand: Power + Volume Up opens the power menu; after power-off, hold Volume Down + Power to enter Fastboot.
- Slot `a` is still marked unbootable. Nothing has been written to any partition.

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
- Boot header v4, `ramdisk_size` 0, `os_version` 0, empty command line: the same header [build.py](../../targets/pixel-9/build.py) writes.
- Kernel: **LZ4 legacy frame** (magic `02 21 4c 18`), 16.7 MB.
- AVB footer signed SHA256_RSA4096, with properties for OS version, fingerprint and patch level.
- The same zip holds `vendor_kernel_boot.img` and `dtbo.img`, which carry the device tree the bootloader hands to the kernel, and `kernel_16k`. **Nobody has extracted the device tree yet**; it would answer most of the memory-map questions without running anything (see "Next" below).

## What is not established

- **Whether the full probe reaches its report and reset, and whether the ramoops log survives.** The full footed probe returned to Android, but the setup wizard prevented every attempt to read its log.
- Everything the probe was written to report: entry level, x0, live memory map, framebuffer, watchdog, UART and USB state.

## Corrections to earlier documents

- The plan and the target README said a probe trial "resets by itself" back to where a person can continue. After a successful hand-off the phone boots **Android**, so each trial costs a full Android boot and an `adb reboot bootloader` (or manual Fastboot entry while ADB is unavailable), unless the loader writes reboot mode 0xfc first (package 5.2).
- The probe's `--stop-after N` and `--entry-hold` options exist to bisect an early reset by timing. They were built while chasing finding 1 and are still useful, but the timings must be taken from USB enumeration, not from a Fastboot command.

## Next, in order

1. **Finish Android's setup wizard and get `adb` working** (including USB debugging). Until then entering Fastboot requires the hardware key sequence documented above.
2. **Run the full probe again** (`python3 targets/pixel-9/build.py`, then `fastboot boot build/sel4/tokay/boot.img`), wait for Android, and retrieve the log with `adb bugreport tokay-probe.zip` followed by `python3 tools/tokay_log.py extract tokay-probe.zip`. The extractor also accepts bugreport text or a raw pstore console file and redacts serial numbers by default.
3. **If no log appears,** follow package 1.3's fallback order: a debug serial cable, a long-hold framebuffer attempt, then a log in the published bootloader-log region. Entry execution and raw arm64 acceptance are already proven; do not repeat the timing or LZ4 experiments.
4. **Independently, on the host (new package 1.5):** fetch `vendor_kernel_boot.img` and `dtbo.img` with `fetch_stock.py`, unpack the device tree blobs (the vendor boot v4 format has a DTB section; `dtbo.img` is a table of overlays selected by the bootloader, index 59 on this unit per `ro.boot.dtbo_idx`), and run them through `dtc` and through [loader/fdt.h](../../targets/pixel-9/loader/fdt.h)'s report in a host test. That yields the reserved-memory map and shows whether any framebuffer node exists before the bootloader's own edits.
5. **Display:** with command mode and DSC confirmed, package 3.4's "stop and report" branch is the expected one. The open question for a new display package is whether the bootloader leaves window 5, the DSC encoders and the hardware trigger running at hand-off, so that writing pixels into the window's buffer still reaches the glass on the next tearing-effect pulse. The probe's `DECON` and `DSIM` dumps are the evidence to collect.
