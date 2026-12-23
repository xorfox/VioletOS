# Phase 4: touch

Goal of the phase: a finger on the glass moves Home and opens Settings.

Hardware, from the published device tree and confirmed on the handset: a Synaptics controller speaking the TouchComm (TCM) protocol on SPI controller `spi_20` at 0x111d0000, chip select 0, mode 0, up to 10 MHz; interrupt on `gpn0` line 0, active low; reset on `gpp1` line 1, active low, 2 ms pulse then 50 ms wait; power from two PMIC regulators (1.8 V and 3.3 V), 200 ms power-on delay. Reports are in tenths of a pixel, ten contacts. The firmware lives in the controller's own flash (the stock driver has a `synaptics.img` for updates), so unlike the Moto G Play's Chipone no upload is expected at boot; confirm with the identify report.

Unknowns: whether the rails are on at handoff (if not, see 4.3); whether the always-on coprocessor, which shares the bus on stock through a "touch bus negotiator", leaves it alone when never started.

## The contract a touch backend implements

`image/packages/build.py` takes `touch_backend=<path to a .rs file>`; the Touch process's C side ([services/touch/events.c](../../services/touch/events.c)) calls into it. `targets/moto-g-play-2024/touch.rs` exports, with `#[no_mangle] extern "C"`: `touch_initialize(error)`, `touch_sample`, `touch_sample_multi`, `touch_sample_multi_liveness`, `touch_sample_multi_irq`, `touch_sample_inject`, and `touch_irq_start` / `touch_irq_take` / `touch_irq_still_low` / `touch_irq_stop`. Coordinates handed up are logical pixels (`X_MAX` 720, `Y_MAX` 1600 there). `events.c` has 14 `VIOLET_FOGONA` conditionals selecting the multi-touch path; 4.3 decides whether the Pixel uses that path or the simpler single-touch one.

## 4.1 TCM report parser (host)

**Build:** `targets/pixel-9/tcm.rs`, `no_std`, pure.

- Message framing: parse a TCM read (marker byte, report or status code, little-endian payload length, payload, and continuation reads for long payloads). Take the exact layout from the Synaptics TouchComm driver source; **its repository was not located** (see the reference table in the index). If it cannot be found in Google's public kernel repositories, stop and report rather than reconstructing the protocol from memory.
- The identify report (firmware mode, build id, part number) and the touch report configured by the stock driver, decoded into up to ten contacts of (id, x, y, pressure, down).
- Commands as byte builders only: identify, get application info, enable report. No I/O in this file.

**Test:** `targets/pixel-9/test_tcm.rs`, one-file `rustc --test` listed in `tools/run_unit_tests.py`. Fixtures built in the test from the documented layout; include a truncated message, a bad marker, a length larger than the buffer, and two contacts with one lifting.

## 4.2 Polled Exynos SPI master (host)

**Build:** `targets/pixel-9/spi.rs`: `transfer(tx: &[u8], rx: &mut [u8])` over a register block passed in as a trait with `read32`/`write32`, so the host test supplies a model.

- Source for the register sequence: `drivers/spi/spi-s3c64xx.c` in `kernel/google-modules/soc/gs` (checked to exist). Polled FIFO mode only: no DMA (the stock node uses DMA; that is a choice of the Linux driver, not a requirement), no interrupt.
- The stock node sets `swap-mode = <1>`; read what that does in the driver and handle it.
- Clock: assume the bootloader left the controller's clock running and record the divider it programmed rather than computing one. If the block is unclocked the first read faults; return an error, do not hang.
- Chip select and the reset line are GPIO writes through pin controllers at other addresses. Put them behind the same trait; their register offsets come from the pinctrl nodes in the published tree.

**Test:** `targets/pixel-9/test_spi.rs` against a register model that checks the write order and returns scripted FIFO data; include FIFO-level waits that time out.

Compare with `targets/moto-g-play-2024/geni.rs`, the Qualcomm equivalent, for how the existing code shapes this layer.

## 4.3 Wire it in (needs probe data)

**Blocked on:** 3.4, 4.1, 4.2, and 1.3's answer about the rails.

- `targets/pixel-9/touch.rs` implementing the contract above with `tcm.rs`, `spi.rs` and `scale.rs`'s `touch_to_logical`. Poll at the panel's frame rate first; add the interrupt after it works.
- The Supervisor maps the SPI block and the two pin-controller pages into the Touch process only (in `tokay_supervisor.h`), and they go into `tokay.json`.
- Add a one-off loader probe, as `fogona_probe_touch_spi` was in fogona's first loader: send identify from the probe loader and log the reply. This answers "are the rails on" and "does the bus answer" before any Supervisor work.
- If the rails are off: the PMIC is reached through the firmware mailbox (`acpm_ipc` at 0x15110000). That is a separate package; write it up from the probe result instead of starting it here.

## 4.4 Finger on the glass (person)

Pass, as the Moto G Play guide requires: a person swipes Home and taps an app on the glass; the controller reports a valid firmware id; touch errors stay at zero. Taps injected over USB do not count.
