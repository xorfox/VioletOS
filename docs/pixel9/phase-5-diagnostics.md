# Phase 5: diagnostics and trial control

Goal of the phase: read status from a running system on the Mac, and end every trial with a reset to the bootloader without touching the phone.

## What exists on the Moto G Play

- In the Supervisor (`fogona_supervisor.h`): a worker thread that drives the USB controller the bootloader already initialised (a Synopsys DWC3 in device mode), answers vendor control requests on endpoint 0 with a text status report and log pages, and performs a reset to the bootloader or a normal reboot on request. Functions `fg_dwc3_init`, `fg_dwc3_poll`, `fg_handle_setup`, `fg_build_status`, `fg_do_reset`; hooks `fogona_usb_start`, `fogona_usb_stop`, `fogona_usb_tick`.
- On the Mac ([targets/moto-g-play-2024/fogona_host.c](../../targets/moto-g-play-2024/fogona_host.c)): a libusb tool with `status`, `log`, `all`, `touch`, `screenshot`, `reboot`, `reboot-bootloader`. USB id 1209:0001.
- A build option for a timed trial (`--timeout-sec`) after which the system requests its own reset.

The Pixel's controller is also a DWC3 (0x11210000, interrupt 434), so the endpoint-0 logic carries over. What differs is everything around it: Samsung's glue and PHY instead of Qualcomm's, an eUSB2 PHY, and an S2MPU in front of the controller's DMA (0x11070000).

## 5.1 Shared host tool (host)

**Build:** make the host tool usable for both phones without forking it.

- Move the commands that are not Moto-specific (`list`, `status`, `log`, `all`, `screenshot`, `reboot`, `reboot-bootloader`) so a `tokay` build of the tool has them; leave audio, fingerprint and Wi-Fi commands Moto-only. Simplest acceptable form: one source file with a compile-time board switch and two build lines.
- Screenshot geometry comes from the status report or a parameter, not a 720 × 1600 literal.
- Give the Pixel build a distinct USB product id; pick it next to the existing one and record it in the target README.

**Check:** it builds for both boards (`cc ... $(pkg-config --cflags --libs libusb-1.0)`); there is an existing host test for the fogona USB logic (`tests/integration/kernel/fogona_usb.c`, built by `tools/run_unit_tests.py`); extend it if the control-request parsing is shared.

### Host result, December 26, 2026

[tokay_host.c](../../targets/pixel-9/tokay_host.c) selects the Tokay build of the shared [fogona_host.c](../../targets/moto-g-play-2024/fogona_host.c) implementation. The Pixel uses `1209:0002` and accepts both the `VioletOS Tokay` diagnostics product and the existing read-only `VioletOS Tokay Probe`. With no command, `tokay-host` retains the original probe-log behavior; `log` is equivalent. The common commands are `list`, `status`, `log`, `all`, `touch`, `screenshot`, `reboot` and `reboot-bootloader`; Wi-Fi, fingerprint, audio and install commands stay Fogona-only.

`--location HEX` and `TOKAY_LOCATION` select a handset. Screenshot source geometry defaults to 1080 × 2424 on Tokay and 720 × 1600 on Fogona, with `--panel WIDTHxHEIGHT` as an explicit override; the transfer and PPM writer use the selected half-resolution dimensions rather than shared literals. Both host binaries compile with `-Wall -Wextra -Werror` against the installed x86_64 libusb. `python3 tools/test_usb_access.py` passes 38 tests against the fake phone, including product selection, probe-log compatibility, common commands and screenshot sizes. The native-ARM `make test-unit` run passes 369 tests, and `make test-system` and `make test-ci` pass. `make test-system32` builds, but this base branch's slot-A viewer-status check failed twice under TCG; this package changes no phone or QEMU code. This is host-side evidence only: the full-system USB device endpoint remains 5.2, and no new handset USB trial has been performed.

## 5.2 USB status endpoint (needs probe data)

**Blocked on:** 1.3 (the DWC3 and S2MPU dumps) and 3.4.

Decide from the probe log:

- **DWC3 alive in device mode and S2MPU not blocking:** port the fogona worker. Its DMA buffers must sit below 4 GiB (fogona's `board.dts` comment explains the same constraint for its controller).
- **Controller alive but DMA blocked by the S2MPU:** find out from the probe dump and the stock `pkvm_s2mpu` module source what "bypass" looks like, and whether EL1 may set it. If only EL2 can, the loader must do it before dropping to EL1; that belongs in 1.4.
- **Controller or PHY powered down:** no USB in this milestone. Fall back to the UART if 1.3 showed it works; otherwise the system logs to ramoops and resets by timeout, and 5.3 is judged on that.

Also here: the reset. PSCI `SYSTEM_RESET` returns the phone to Android, not to Fastboot. The published `zumapro.dtsi` has a `pixel-reboot` node (`compatible = "google,pixel-reboot"`, `reboot-cmd-offset = <0x0810>` in the PMU system controller it points at). Read that driver under `kernel/google-modules/soc/gs` for the value that means "bootloader" and write it before the reset, so trials can be chained without touching the phone. If a watchdog was armed at handoff, this package also owns servicing it.

## 5.3 Ten trials (person)

Pass: ten consecutive `fastboot boot` trials each report status on the Mac (or a complete log by the fallback) and return to Fastboot by themselves.
