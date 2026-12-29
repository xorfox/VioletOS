# Pixel 9 (tokay)

Experimental. Not yet a fully supported handset. This directory holds the `tokay` seL4 platform, probe/staging loaders and complete one-core system build. Physical Home, Synaptics Touch and app use are verified on the test Pixel 9; staged QEMU checks the same loader and native 1.5x display scaling. Storage, SMP, Wi-Fi, cellular, audio, camera, fingerprint, power management and USB diagnostics remain outside the current milestone; Wi-Fi and Bluetooth now have a read-only handoff probe and a plan ([docs/pixel9/wifi-bluetooth.md](../../docs/pixel9/wifi-bluetooth.md)). Earlier probe history and handset evidence are in [findings](../../docs/pixel9/findings.md); the plan and work packages are in [docs/pixel9](../../docs/pixel9/README.md).

## Build

Needs clang, `ld.lld` and `llvm-objcopy`: the Android NDK the main README asks for, or `brew install llvm lld`.

```sh
python3 targets/pixel-9/build.py            # build/sel4/tokay/boot.img, for the handset
python3 targets/pixel-9/build.py --qemu     # build/sel4/tokay/Image-qemu, for the smoke run
python3 targets/pixel-9/build.py --usb --hold-sec 60 --out build/sel4/tokay-usb
python3 targets/pixel-9/build.py --radio-probe --hold-sec 30 --out build/sel4/tokay-radio
python3 targets/pixel-9/build.py --radio-probe --radio-report 0x155d0004:0:8 --fastboot-reset --out build/sel4/tokay-ucon
```

The build refuses an image that carries relocations, since the bootloader chooses the load address. The boot image is padded to the 64 MiB partition size and ends in an unsigned verified-boot footer: without one the bootloader returns to Fastboot without running the kernel, even unlocked.

`--entry-hold` and `--stop-after N` build variants that wait ten seconds at a chosen point and reset, for finding by timing where a trial dies. Time them from USB enumeration (`ioreg -p IOUSB`), not by sending another Fastboot command.

## seL4 kernel

`python3 targets/pixel-9/kernel.py` builds the pinned seL4 17.0.0 kernel for `tokay` on one core (secondary CPU startup is not implemented). `--console ramoops` is the default and appends seL4 output after the loader's log in the 2 MiB zone at `0xfd3ff000`; `--console uart` selects the Exynos UART at `0x10870000`. The build needs the Android NDK, CMake, Ninja and `make setup`'s Python environment, and writes `build/sel4/tokay/sel4-*/kernel/kernel.elf`. [test_kernel.py](test_kernel.py) checks that console selection changes both `stdout-path` and `seL4,kernel-devices`; the UART build's generated map contains `/serial@10870000` at `UART_PPTR`. The generated mappings and clean rebuild are in [the Phase 2 result](../../docs/pixel9/phase-2-kernel.md#result-december-23-2026), and the console results are in the [2.2 result](../../docs/pixel9/phase-2-kernel.md#result-december-23-2026-1).

`python3 targets/pixel-9/build.py --stage --root ROOT.bin --initfs INITFS.cpio` adds the kernel automatically and produces a RAM-trial boot image that validates the live FDT, stages all three payloads and enters seL4. `--kernel PATH` selects an existing kernel instead. The default without `--stage` remains the probe. Host staging checks are recorded in [the Phase 1 result](../../docs/pixel9/phase-1-loader.md#host-result-december-23-2026); seL4 and Supervisor execution on the handset are not yet verified.

For a complete trial, `python3 targets/pixel-9/system.py --timeout-sec 60` builds seL4, all components, the Supervisor and /apps, then stages them with a 60-second reset. Add `--console uart` to send loader and seL4 output to the Exynos UART instead of ramoops. On the test handset `fastboot oem uart enable` changed the bootloader's `apc` UART from disabled to enabled at 115200 baud; a USB-Cereal or equivalent SBU adapter is required to read it. Display uses the proven DPP0 live framebuffer and DECON trigger `0x3061`; the handset includes an experimental polled Synaptics Touch backend, staged QEMU uses a no-hardware Touch fixture, and USB remains disabled. With the ramoops console, `VIOLET_TOKAY_FB_CONSOLE=1` also draws kernel output on the panel; adding `VIOLET_TOKAY_FB_CONSOLE_SLOW=1` presents every glyph immediately for photographing a failure before the first newline. `VIOLET_TOKAY_QUIET_FDT=1` suppresses only the verbose FDT report, keeping its parsing and every later validation and stage log; use it when the per-glyph FDT dump would consume the trial's watchdog window. See [the provisional backend result](../../docs/pixel9/phase-3-supervisor-display.md#provisional-backend-result-december-23-2026).

Before a handset trial, run the **same staging loader** around the known-good one-core QEMU kernel, Supervisor and apps. This checks live-FDT handling, ELF placement, the EL1 page tables and entry convention, seL4, the Supervisor, Open Runtime and Home. It does not model Pixel MMIO:

```sh
VIOLET_CORES=1 python3 targets/qemu64/stack.py --out build/sel4/qemu-aarch64-1core
VIOLET_CORES=1 python3 targets/pixel-9/build.py --stage --qemu \
  --kernel build/sel4/qemu-aarch64-1core/kernel/kernel.elf \
  --root build/sel4/qemu-aarch64-1core/root.bin \
  --initfs build/sel4/qemu-aarch64-1core/initfs.cpio \
  --out build/sel4/tokay-qemu-stage-1core
python3 targets/qemu/test_system.py --tokay-stage build/sel4/tokay-qemu-stage-1core
```

Pass: the existing harness reports the process manager, Open Runtime, Home ready/shown and a drawn 720 × 1600 screen. This opt-in boot adds no default CI or local-loop boot.

## Slot-A installation on an unlocked test handset

Keep stock Android and its signed metadata on slot B. First RAM-boot the **exact** `boot.img` and verify Home, app launches, Touch and scrolling. The installed path verifies the boot chain, unlike `fastboot boot`: the old signed `vbmeta_a` rejects a custom `boot_a` before the loader runs. With the owner's explicit permission for both slot-A partitions, fetch the matching factory metadata and create a verification-disabled copy:

```sh
python3 targets/pixel-9/fetch_stock.py FACTORY_ZIP_URL build/tokay/stock vbmeta.img
python3 targets/pixel-9/vbmeta.py \
  build/tokay/stock/vbmeta.img build/tokay/vbmeta-a-unlocked.img
fastboot -s SERIAL flash boot_a build/sel4/tokay-pixel9-final84/boot.img
fastboot -s SERIAL flash vbmeta_a build/tokay/vbmeta-a-unlocked.img
fastboot -s SERIAL set_active a
fastboot -s SERIAL reboot
```

`vbmeta.py` verifies the factory signature, preserves every descriptor and rollback value, and emits algorithm `NONE`, flags `3`; this is only for an unlocked handset. Never flash this metadata to `vbmeta_b`. The factory `build/tokay/stock/vbmeta.img` is the restoration input, but restoring it also requires a matching stock slot-A boot chain. VioletOS does not yet have the UFS/boot-control driver needed to mark slot A successful, so repeated reboots consume its retry allowance; use Fastboot `set_active a` to renew it or `set_active b` to return to stock. See [findings](../../docs/pixel9/findings.md) for the tested images' hashes and AVB failure evidence.

## What the probe does

In order, logging each step before it happens:

1. Records x0 to x3, the exception level, and the CPU identification and control registers.
2. Checks that x0 points at a device tree and reports its memory ranges, reservations, every `/chosen` property, and any framebuffer or ramoops node ([loader/fdt.h](loader/fdt.h)). Seeds are not printed. **The boot arguments are, and they include the phone's serial number.**
3. Reads, and only reads, the interrupt controller, both watchdogs, the debug UART's configuration, two S2MPUs, the USB controller, the DSI host and the display controller. Each read survives a bus error and is reported as `FAULT` ([loader/head.S](loader/head.S), `probe_read32`). A read that hangs the bus cannot be survived; the last log line names it.
4. If the device tree describes a 32-bit framebuffer, paints the Violet band into it.
5. Waits `--hold-sec` seconds (default 5) and makes a PSCI `SYSTEM_RESET`.

By default it writes to three places only: the ramoops console zone, the UART transmitter if the bootloader left it enabled, and a framebuffer the device tree describes. The experimental `--usb` variant additionally resets and configures the generic DWC3 device core; it does not implement Samsung PHY or S2MPU setup. The standalone `--display-probe` variant instead follows the caiman-xnu handoff: read DPP0's live framebuffer at `0x19900040`, paint an uncompressed 1080 × 2424 banner, then unmask DECON0's trigger with `0x3061`. That sequence produced a confirmed purple banner on the Pixel; earlier DPP5-only attempts did not work. The standalone `--ufs-probe` variant reuses the bootloader's own UFS transfer list and command descriptor, replays its last transfer request, then adds one stock-driver setting at a time until a read-only INQUIRY completes; it never writes storage and never resets the host or the device. [docs/pixel9/ufs.md](../../docs/pixel9/ufs.md) records what the handset has shown, what the stock driver says and how to read each step's result.

The `--radio-probe` variant reads the Wi-Fi and Bluetooth handoff state and nothing else: the ten radio pins, the PCIe channel 1 PMU, sysreg and S2MPU words, and the Bluetooth UART's registers. It never reads the UART's transmit or receive register, and it powers nothing. `--radio-probe-pcie` adds the root complex's own registers, which the bootloader may have left unclocked, so it is opt-in and announces every such read. Both end in the watchdog reset that keeps the log in ramoops. The bootloader rewrites that zone on every boot, so the log cannot be read back from the Mac and the panel is the only place it appears; `--radio-report ADDR:SHIFT:BITS` and `--report-const N` therefore carry a value through the length of the hold instead, and [radio_trial.py](radio_trial.py) measures it. What the two radios are, and the packages that follow, are in [docs/pixel9/wifi-bluetooth.md](../../docs/pixel9/wifi-bluetooth.md).

## Where the log goes

- **ramoops.** The log is written as a Linux persistent-RAM console zone at 0xfd3ff000 ([loader/plog.h](loader/plog.h)), so the Android boot that follows the reset should present it as the previous boot's console. Read it back with `adb bugreport` (the "LAST KMSG" section) or, on a rooted build, `/sys/fs/pstore/console-ramoops-0`. Whether the bootloader preserves that memory across the reset on this phone is **not yet known**.
- **Extraction.** `python3 tools/tokay_log.py extract tokay-probe.zip` accepts an `adb bugreport` ZIP, its text equivalent, or a raw pstore console file, prints the last complete probe log, and redacts serial numbers by default. It accepts and labels a truncated log; `--raw` disables redaction. `python3 tools/tokay_log.py redact [FILE]` redacts an arbitrary text file or standard input.
- **UART.** Only if the bootloader left the transmitter enabled. The retail unit measured has the serial console off.
- **USB (experimental, not working on the handset yet).** `--usb` adds a generic DWC3 endpoint with USB ID `1209:0002`; vendor request `0x52` returns the probe log in 256-byte chunks and no host write request is accepted. Build the Mac reader with `cc -arch x86_64 -O2 targets/pixel-9/tokay_host.c $(pkg-config --cflags --libs libusb-1.0) -o build/tokay/tokay-host` when the installed libusb is x86_64, then run `build/tokay/tokay-host > build/tokay/usb-probe.txt` (or `tokay-host log`). The December 24 trial did not enumerate and appeared to hang before its timed reset; **do not repeat that image**. Details and the image hash are in [findings](../../docs/pixel9/findings.md).
- **Shared diagnostics host.** The same `tokay-host` source builds the common `list`, `status`, `log`, `all`, `touch`, `screenshot`, `reboot` and `reboot-bootloader` commands from the Fogona host implementation. `--location HEX` or `TOKAY_LOCATION` selects one handset. Screenshots default to the 1080 × 2424 panel and save half-resolution 540 × 1212 RGB PPM; `--panel WIDTHxHEIGHT` overrides the source geometry. Both Tokay products, `VioletOS Tokay` and the read-only `VioletOS Tokay Probe`, use `1209:0002`. The full-system device endpoint and its access policy are still package 5.2, so only the probe's `log` command is implemented on the handset today. `tools/test_usb_access.py` exercises both host builds against a fake phone without USB hardware.

## Trial on a handset

Requires an unlocked bootloader; unlocking erases the phone. Slot `a` of the unit measured in the plan is unbootable, so never write to `boot_b`. A person runs this, not an agent, unless the owner asks:

```sh
fastboot getvar product            # must say tokay
fastboot boot build/sel4/tokay/boot.img
# the phone resets by itself and boots Android (not Fastboot); once it is back:
adb bugreport tokay-probe.zip
```

If it does not reset within a minute, hold the power button for about 30 seconds. Never run `fastboot fetch` on a name the bootloader does not list: it accepts the name, transfers nothing and wedges the command parser, and only a power hold recovers it. [fastboot_raw.c](fastboot_raw.c) is a raw libusb client for a bootloader in that state. Record the result, the image SHA-256 that `build.py` printed and the factory build in this file.

## Smoke run in QEMU

QEMU's `virt` machine has none of the phone's devices, so this checks the entry code, the device tree reader on QEMU's own tree, the fault guard and the reset, at both exception levels:

```sh
python3 targets/pixel-9/build.py --qemu --hold-sec 0
qemu-system-aarch64 -M virt,virtualization=on,gic-version=3 -cpu cortex-a76 -m 1G \
  -nographic -no-reboot -kernel build/sel4/tokay/Image-qemu
```

Expected: `cpu: CurrentEL 0x2`, `fdt: walked 57 nodes`, `probe: unmapped address (self-test) FAULT`, `=== end ===`, and QEMU exits by itself. With `virtualization=off` it reports `CurrentEL 0x1` and ends with `PSCI SYSTEM_RESET returned` (QEMU has no secure monitor there); stop it with Ctrl-A X. Device reads come back as 0xffffffff in QEMU.

Checked on December 23, 2026: both runs behaved as described.

## Factory vendor image

[vendor_firmware.py](vendor_firmware.py) lists and extracts files from a factory `vendor.img`, which is a plain ext4 filesystem (4 KiB blocks, extents, metadata checksums) deflated inside the factory zip, so it has to be inflated whole before a file can be read:

```sh
python3 targets/pixel-9/vendor_firmware.py fetch FACTORY_ZIP_URL build/tokay/vendor.img
python3 targets/pixel-9/vendor_firmware.py list build/tokay/vendor.img '*bcmdhd*' '*.hcd'
python3 targets/pixel-9/vendor_firmware.py extract build/tokay/vendor.img build/tokay/firmware '*bcmdhd*' '*.hcd'
```

The Wi-Fi and Bluetooth firmware lives there, and VioletOS cannot read `/vendor` at runtime until the UFS host works, so it has to be embedded in the boot image. `make test-unit` runs [test_vendor_firmware.py](test_vendor_firmware.py) against a small ext4 image the test builds itself. The test handset's factory image was fetched on December 28, 2026 (`vendor.img`, 1,086,099,456 bytes, SHA-256 `873ed8f9368c155477119158004c25e09ecc6414bcebb4a59f38a208c657e9ce`); [docs/pixel9/wifi-bluetooth.md](../../docs/pixel9/wifi-bluetooth.md) lists the radio firmware it holds.

## Host test

`make test-unit` runs [test_loader.c](test_loader.c) for both handset and QEMU layouts (the ramoops header rules Linux checks, the device tree report against a tree shaped like the published one, and truncated and corrupted trees), [test_usb.c](test_usb.c) (the generic DWC3 endpoint against a fake register file, descriptors, read-only log chunks and control events), [test_ufs.c](test_ufs.c) (the UFS probe's request descriptors in both unit systems, command UPIUs, nexus mask, GPT and Android A/B records), [test_display.c](test_display.c) (DPP descriptor validation, cropping, compression rejection and pixel packing), [test_radio_probe.c](test_radio_probe.c) (the radio probe's pin table, decoders and addresses, none of which touch hardware) and [test_radio_probe_run.c](test_radio_probe_run.c) (the probe's body against a fake register file, with and without the PCIe registers and in report mode). Alone:

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_loader.c -o /tmp/tokay-loader && /tmp/tokay-loader
cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_usb.c -o /tmp/tokay-usb && /tmp/tokay-usb
cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_display.c -o /tmp/tokay-display && /tmp/tokay-display
cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_radio_probe.c -o /tmp/tokay-radio-probe && /tmp/tokay-radio-probe
cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_radio_probe_run.c -o /tmp/tokay-radio-run && /tmp/tokay-radio-run
cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_RADIO_PCIE targets/pixel-9/test_radio_probe_run.c -o /tmp/tokay-radio-run-pcie && /tmp/tokay-radio-run-pcie
```

## Stock device tree

[stock_dt.py](stock_dt.py) extracts the eight vendor-kernel-boot DTBs, applies a selected DTBO overlay with `fdtoverlay`, decompiles the trees with `dtc`, and reports the merged tree through the loader's own `fdt.h` via [report_dt.c](report_dt.c). For the tested handset use vendor tree 0 and overlay 59:

```sh
python3 targets/pixel-9/stock_dt.py \
  build/tokay/stock/vendor_kernel_boot.img build/tokay/stock/dtbo.img \
  --vendor-index 0 --index 59 --out build/tokay/dt
```

[docs/pixel9/stock-device-tree.md](../../docs/pixel9/stock-device-tree.md) records the input hashes, the 2,324-node result, the 2 GiB placeholder memory node, every fixed reservation, and the absence of a framebuffer node. The full redacted `fdt.h` output is in [logs/stock-fdt-report-2026-12-23.txt](logs/stock-fdt-report-2026-12-23.txt). `python3 targets/pixel-9/test_stock_dt.py` tests malformed synthetic images and repeats the real extraction when the fetched stock files are present.

## Handset record

December 23, 2026, retail Pixel 9 (`tokay`), factory build `CP4A.261205.008.B2`. Three RAM-only trials were timed from Fastboot's USB disconnect (product `0x4ee0`) to Android's USB enumeration (product `0x4ee7`), using macOS `ioreg`; no partition was written.

| Image | SHA-256 | Android USB appeared |
| --- | --- | ---: |
| Full probe, `--hold-sec 0` | `44c563e5ad5082631f1e18678e6ed4ca0a979d9ab662f598046f5edd026df837` | 33.383 s |
| Entry-only ten-second hold, `--entry-hold` | `59ba52c2b18289412415d7bd4630673fec94cc0c66e21c6e48bf78ded0c8b1e6` | 40.212 s |
| Entry-only immediate-reset control | `fc0fbbea90b2de303ace9732862aba9735274666c4784b7acb49685f5c238e18` | 30.108 s |

The control was the entry-hold image with only its `movz x9, #0xea6, lsl #16` instruction changed to `movz x9, #0`, then packed and footed again. The entry-hold and control trials differ by **10.104 seconds**, proving that the handset executes the raw image's first instructions. The full probe also returned to Android, but its log could not be retrieved: Android showed the setup wizard, `adb shell` and `adb reboot` answered `error: closed`, and `adb bugreport` could not connect to its service.

Earlier trials, the bootloader's log and what they showed are in [docs/pixel9/findings.md](../../docs/pixel9/findings.md); the bootloader log itself is in [logs](logs/bootloader-dmesg-2026-12-23.txt). [fetch_stock.py](fetch_stock.py) fetches single files from Google's factory image for comparison. The read-only measurements taken from stock Android are in [docs/pixel9-bringup.md](../../docs/pixel9-bringup.md#measured-on-a-handset-december-23-2026).
