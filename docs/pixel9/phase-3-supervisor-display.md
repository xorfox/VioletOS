# Phase 3: Supervisor backend and display

Goal of the phase: the Supervisor starts the shared services on the Pixel 9 and Home is visible on the panel.

Background an agent needs first:

- The Supervisor ([system/supervisor/supervisor.c](../../system/supervisor/supervisor.c)) is the seL4 root task. It creates every process and maps each device's registers into exactly one of them.
- The Moto G Play is built as the QEMU AArch64 Supervisor (`VIOLET_QEMU`) with `VIOLET_FOGONA` also defined, and `#include "fogona_supervisor.h"` supplies the board's half. There are 36 `VIOLET_FOGONA` conditionals in `supervisor.c` and a few in `platform/sel4/board/memory.h`, `system/supervisor/timekeeper_thread.h`, `system/supervisor/service_core.h`, `services/touch/events.c` and `image/packages/build.py`.
- Both supported phones are 720 × 1600 and the shared code says so literally (`supervisor.c` near `SURFACE_BYTES` and the scanout loop; the compositor; Display). The Pixel is 1080 × 2424. **Decision for this milestone: the system keeps 720 × 1600 and the board scales by 1.5 to 1080 × 2400.** Do not parameterise the shared code.

## 3.1 Board-neutral hooks (host; touches shared code)

**Why:** adding `VIOLET_TOKAY` beside each `VIOLET_FOGONA` would double the conditionals. [docs/fogona-rebase.md](../fogona-rebase.md) asks for board contracts to land first and in small changes.

**Build:** a pure rename with no behaviour change.

- Introduce `VIOLET_BOARD_HOOKS`, defined when a board header is included, and rename the hooks the Supervisor calls to `board_*`: `board_wire_devices`, `board_map_devices`, `board_open_memory`, `board_camera_frame`, `board_display_map`, `board_usb_start`, `board_usb_stop`, `board_on_stop`, and the later additions `board_fp_attach`, `board_start_modem`, `board_watchdog_tick`. In `fogona_supervisor.h` keep the `fogona_*` functions and add one line each mapping the `board_*` name to them.
- Replace `#ifdef VIOLET_FOGONA` with `#ifdef VIOLET_BOARD_HOOKS` **only** at call sites that are pure hook calls. Sites that choose fogona-specific constants (for example `OPEN_TIMER_IRQ = 18`, the Supervisor line near 256) become a board-provided macro with the QEMU value as the default.
- Leave genuinely fogona-only behaviour (fingerprint, modem) under `VIOLET_FOGONA`.
- List in the hand-off every site left as `VIOLET_FOGONA` and why.

**Check:** `make test-unit` and `make test-local`; build the fogona image if its firmware inputs are on the machine (`python3 targets/moto-g-play-2024/build.py --no-radio --timeout-sec 60` needs only the touch firmware) and compare `root.bin` before and after the rename. Byte-identical is the pass; if the inputs are missing, say the fogona build was not checked.

**Conflict warning:** this is the only package that edits `supervisor.c` broadly, and main changes that file daily. Keep it short-lived: rebase on the integration branch immediately before finishing.

### Result, December 23, 2026

Done. `VIOLET_BOARD_HOOKS` now covers the true board calls: `board_wire_devices`, `board_map_devices`, `board_open_memory`, `board_camera_frame`, `board_display_map`, `board_usb_start`, `board_usb_stop`, `board_on_stop`, `board_fp_attach` and `board_watchdog_tick`. `fogona_config.h` supplies the early constants and stop hook before `memory.h`; `fogona_supervisor.h` keeps the device implementation and maps the remaining names. `BOARD_NET_EXTENT`, `BOARD_OPEN_TIMER_IRQ`, `BOARD_TOUCH_GIC_IRQ` and `BOARD_TOUCH_RING_VA` replace board-specific values without changing them.

The remaining 26 `VIOLET_FOGONA` conditional lines are deliberate: QEMU/Moto exclusions; MDSS/open-surface mappings and frame interrupts; display/touch wake and injection state; extra process-manager memory; GPU interrupt setup; modem start; release/dismantle handling; and Fogona health, start-mask and OTA bookkeeping. No direct `fogona_*` call remains at a board hook site.

`cap_verify` now reads the early config and recognizes `board_*` calls. All 22 of its tests pass, all six theorems pass, and `fogona.cdl` is regenerated. The full integration run exits successfully on both page sizes with 699 passed and 2 ignored; the watchdog source assertion now checks `board_watchdog_tick()` in the same required position.

A byte-identical Fogona `root.bin` comparison was **not** possible: the required 81,076-byte touchscreen firmware and its expected SHA-256 are absent. No substitute was used. The local test loop also needs native-arm64 tools on this Mac; `arch -arm64 /bin/bash` was required to prevent an Intel Bash from producing x86_64 objects.

## 3.2 Board description (host; finish after 1.3)

**Build:** `targets/board/tokay.json`, following `qemu64.json` (the smallest) and `xt2163dl.json` (a real handset). Read [targets/board/README.md](../../targets/board/README.md) for what the validator enforces.

- `name` tokay, `arch` aarch64, `cores` 8, `kernel.platform` tokay, `kernel.timer_hz` 24576000, `interrupt_controller` gic-v3.
- `memory.ram`: 0x80000000 upward; size from the probe (the unit has 12 GiB, but the tree may describe several ranges).
- `memory.kernel_ram` and `regions` (kernel, root, loader): the provisional 0xa0000000 layout, to be replaced with 1.3's answer. Mark the file's `title` "provisional" until then.
- `devices`: GIC distributor 0x10400000 and redistributors 0x10440000 (owner kernel), UART 0x10870000, watchdogs 0x10060000 and 0x10070000, touch SPI 0x111d0000, USB 0x11210000, DSI 0x19440000, DECON 0x19470000. Sizes from the published device tree.
- `absent`: storage, radio, audio, camera, power for this milestone.

**Check:** `python3 targets/board/board.py check` and `list`. Extend `targets/board/test_board.py` only if the new board needs a rule the validator lacks (for example RAM above 4 GiB; the README says every process maps device windows below 4 GiB of virtual address, which is about virtual addresses and still holds).

## 3.3 Scaler (host)

**Build:** `targets/pixel-9/scale.rs`, `no_std`, no allocation.

- `pub fn scale_rows(src: &[u32], dst: &mut [u32], first_row: usize, rows: usize)`: `src` is 720 × 1600, `dst` is 1080 × 2400 at a stride the caller gives (add a stride parameter; the real framebuffer's stride may exceed 1080 × 4). Output pixel (x, y) takes source pixel (x × 2 / 3, y × 2 / 3), integer division. Only output rows that depend on source rows `first_row .. first_row + rows` are written, so Display can pass its dirty rows.
- `pub fn touch_to_logical(x: u32, y: u32) -> Option<(u32, u32)>`: the touch controller reports tenths of a physical pixel (0 to 10799 by 0 to 24239, measured). Logical = raw / 15. Rows below the scaled area (physical rows 2400 to 2423) return `None`.
- An optional `offset_y` of 0 or 12 to centre the 2400 rows in the 2424; default 0, keep the top band at the top.

**Test:** `targets/pixel-9/test_scale.rs` listed in `tools/run_unit_tests.py` beside `intf_beam` (a one-file `rustc --test`). Cases: a single lit source pixel lands on the expected 1 or 2 by 1 or 2 output pixels; every output pixel is written exactly once for a full-frame call; a dirty-row call writes only the dependent rows; touch corners and the dead rows.

Nearest-neighbour at 1.5 gives uneven pixel widths. That is accepted for the milestone; do not add filtering.

## 3.4 `tokay_supervisor.h` (needs probe data)

**Blocked on:** 1.3 (memory map, framebuffer), 3.1, 3.2.

**Model:** `fogona_supervisor.h` as of commit `25af2166` (704 lines), not today's 141 KB file. Read `fogona_wire_devices`, `fogona_map_devices`, `fogona_open_memory`, `fogona_camera_frame` and `fogona_display_map` there.

**Build:**

- Device untypeds must be consumed in ascending physical address order (a comment in `supervisor.c` near the `devices[]` loop says so). Keep one sorted table.
- Memory: place the Open Runtime's app image, its two surfaces and the process manager's pools clear of the reservations in the probe log. `fogona_open_memory` shows the set of things that need placing; [docs/fogona-rebase.md](../fogona-rebase.md) describes the ownership each has today (the process manager owns the app pool; Display alone writes scanout).
- Display, if the probe found a usable framebuffer: give Display a 720 × 1600 RAM buffer where it expects scanout (virtual 0x08000000 in Display, `SCANOUT` in `services/display/process.rs`) and map the real framebuffer at a second address; a `tokay_board` configuration in Display calls `scale_rows` after each composition. The alternative, scaling in a Supervisor thread, keeps Display unchanged but adds a frame of delay; prefer the first unless Display's change exceeds about 50 lines.
- Display, if the probe found no framebuffer or a command-mode panel: **stop and report.** That turns this package into a DECON and DSIM driver, which the plan calls out as the milestone's largest risk; it needs its own package written from the probe's register dumps.
- Stub the services the milestone does not have (storage, power, radio, audio, camera) the way fogona's first commit did: its loader pre-seeded a fake battery page (`POWER_PA`) and the camera used a RAM fixture.
- `image/packages/build.py` gains `target="tokay"` handling beside `"fogona"`; keep the change to the minimum set of `--cfg` flags.

**Check without a phone:** the image builds; `board.py check` agrees with the header's windows; host integration tests still pass.

### Provisional backend result, December 23, 2026

`targets/board/tokay.json` validates with `board.py check` and `list`. [tokay_config.h](../../targets/pixel-9/tokay_config.h) supplies INTID 30 for the generic timer and SPI 0 (INTID 32) for `gpn0-0`; [tokay_supervisor.h](../../targets/pixel-9/tokay_supervisor.h) maps only RAM: a 96 MiB initfs window, two 8 MiB surfaces, a 384 MiB app pool (matching `PROCMGR_BITS=18`), a 4.5 MiB RAM scanout and a 4 MiB camera fixture. No MMIO is accessed. Display is therefore a compositor fixture, not a working panel driver, and touch is a no-hardware fixture.

`python3 targets/pixel-9/system.py --timeout-sec 60` builds a complete image: a 1,457,564-byte Supervisor at entry `0x100000`, 54 files in a 15,831,547-byte initfs, and a 67,108,864-byte `boot.img` with SHA-256 `5c38aa68b7f8de275d2571fce299e7de5ccb809136989cedf4c19e127f928436`. `root.bin` SHA-256 is `eb5d0d01a64d7fdef62846303923a4e43b7059eb229d0730f346703d7f0ea03c`; initfs SHA-256 is `6f2cfe18314514f884d36a25f6abce96d8a41806d14a55f78e702e14722a2b93`. seL4 and Supervisor execution on the handset remains unverified. ADB still answers `error: closed`, so a ramoops log has not been retrieved.

## 3.5 Home on the panel (person)

Timed `fastboot boot`. Pass: Home is visible, correctly proportioned, and stable until the reset. Photograph it. Record the image SHA-256.

### Native scaler result, December 26, 2026

[scale.rs](../../targets/pixel-9/scale.rs) and its four host tests implement the planned nearest-neighbour scaler and dirty-row bounds. Display retains a 720 × 1600 logical buffer and scales into an independent 1080 × 2424 native mapping with cache cleaning. The existing staged test, run with the actual Tokay QEMU system (`VIOLET_TOKAY_QEMU=1`), reached `home: shown`, counted 25,664 nonblack native samples, matched every sampled native pixel to its logical source, and found all bottom 24 rows black. The original generic qemu64 staging check also remains green.

A handset RAM image with SHA-256 `f1b720910fff00c881f9db781e8aaf6e8321a9e17ab3b9e7ce148647fc63806f` returned to Android after 188 seconds. No observer was present, so this is not visual confirmation of the panel output; section 3.5 remains open until a person confirms correctly proportioned Home on the handset.
