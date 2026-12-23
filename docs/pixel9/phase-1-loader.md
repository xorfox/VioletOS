# Phase 1: loader

Goal of the phase: a boot image that `fastboot boot` starts, that reports over ramoops or the UART, and that ends in a reset. First as a probe (done), then carrying seL4.

Files: `targets/pixel-9/loader/`, `targets/pixel-9/build.py`, `targets/pixel-9/test_loader.c`, `targets/pixel-9/README.md`.

## 1.1 Probe loader (done)

What exists, so later packages do not rediscover it:

- [head.S](../../targets/pixel-9/loader/head.S): arm64 Image header; saves x0 to x3 and the counter into `boot_regs`; installs one vector table at whichever level it entered; `probe_read32` / `probe_write32` return 1 instead of dying when an access raises a synchronous abort or SError; `psci_reset` is guarded the same way; `cache_flush`.
- [plog.h](../../targets/pixel-9/loader/plog.h): the log, kept in the image and written as a Linux persistent-RAM console zone.
- [fdt.h](../../targets/pixel-9/loader/fdt.h): bounds-checked device tree walker (`fdt_open`, `fdt_next`) and `fdt_report`, which returns a `struct fdt_found` with the framebuffer and ramoops it saw.
- [loader.c](../../targets/pixel-9/loader/loader.c): the probe sequence.
- The image is linked at 0, runs wherever it is loaded, and stays at the entry level with the MMU as it found it.

Verified: QEMU `virt` at EL2 and EL1 (entry, QEMU's own device tree, fault guard, reset); host test with sanitizers; handset entry of the raw arm64 image by the 10.104-second entry-hold/control timing difference recorded in [findings](findings.md). Not verified: the full probe's device reports or ramoops retrieval on the phone.

## 1.2 Log retrieval tool (host)

**Why:** the retail handset has its serial console off, so the probe's only output is the ramoops zone, read after Android boots again.

**Build:** `tools/tokay_log.py` with two commands.

- `extract FILE`: FILE is an `adb bugreport` zip, a bugreport text file, or a raw pstore console file. Find the text between `=== VioletOS probe loader (tokay) ===` and `=== end ===` (the last complete occurrence; also accept a log with no end marker and say it is truncated), print it, and exit 1 if no start marker is found.
- `redact`: replace the value of `androidboot.serialno=` and any `serialno`-named value with `REDACTED`. `extract` redacts by default; `--raw` turns it off.
- Optional `pull`: run `adb bugreport` into `build/tokay/` and then `extract`. It must only read from the phone.

**Test:** `tools/test_tokay_log.py` in the style of the other `tools/test_*.py` files (they are run by `make test-unit`; check `tools/run_unit_tests.py` for how they are listed), with fixtures built in the test: a zip with the log inside a larger text, a truncated log, two logs (take the last), no log, a serial number in the boot arguments.

**Done when:** the test passes and `targets/pixel-9/README.md` names the tool in "Where the log goes".

## 1.3 Run the probe on the handset (person)

**Before:** the phone is backed up and unlocked. Consider repairing slot `a` first (sideload a full OTA) since it is marked unbootable.

**Steps:** the "Trial on a handset" section of the target README. One trial is enough if the log comes back.

**Record in `targets/pixel-9/README.md` under "Handset record":** factory build, image SHA-256, the redacted log, and a table answering each Phase 0 question in the plan. The answers later packages wait for:

| Question | Log lines | Consumer |
| --- | --- | --- |
| Entry level, x0 | `cpu: CurrentEL`, `entry: x0`, `fdt: first word at x0` | 1.4 |
| MMU and caches at entry | `cpu: MMU ...` | 1.4 |
| RAM ranges and reservations | `fdt: memory`, `fdt: reserved`, `fdt: memreserve` | 1.4, 2.1, 3.2 |
| Framebuffer | `fdt: framebuffer ...` or `fdt: no framebuffer node`; the `DECON` and `DSIM` dumps | 3.4 |
| Watchdog armed | `watchdog cl0`, `watchdog cl1` (word 0 is the control register) | 2.3, 5.2 |
| UART usable | `uart: transmitter ...` | 2.2 |
| USB state | `USB DWC3 global`, `USB DWC3 device`, `S2MPU hsi0` | 5.2 |
| Did the log survive the reset | whether there is a log at all | everything |

**If no log comes back:** the bootloader may clear ramoops on reset, or reject the zone. Next tries, in order: a debug serial cable; a build with `--hold-sec 60` and a photo of the panel if a framebuffer banner appears; a variant of the loader that writes the log at the published bootloader-log region instead. Do not start writing storage.

## 1.4 Stage seL4 (host, then person)

**Why:** the probe only reports. The milestone loader must also place the kernel, the root task and the app image, build boot page tables, drop to EL1 and enter seL4.

**Model:** `targets/moto-g-play-2024/loader/loader.c`, functions `check_elf`, `phdr_at`, `fast_copy`, `fast_zero`, `el1_main` (the page tables and the seL4 entry convention), `drop_to_el1` and `enter_kernel` in its `head.S`. In commit `25af2166` the whole of this is 576 lines; read that version first.

**Build:**

- Keep the probe as it is, selected by `build.py --probe` (make it the default until 2.3 passes). Add the staging path in a second file, `loader/stage.c`, and a payload file the build generates with `.incbin` for `kernel.elf`, `root.bin` and the initfs, as `link_loader_image` in the fogona builder does.
- Put the placement arithmetic in a header a host test can include (`loader/layout.h`): given RAM ranges, reservations and the sizes of the three payloads, return their physical addresses or an error. The test must cover overlap with each fixed reserved range in [the stock tree report](stock-device-tree.md#fixed-reservations-for-the-layout-tests), including the ABL region absent from the plan's original table, and a payload too large for its window.
- Constants until 1.3 answers: kernel RAM 256 MiB at 0xa0000000, root task at +4 MiB (as fogona's `ROOT_PA` is to its base), marked unconfirmed.
- The loader must refuse to enter the kernel, with a logged reason, if the live device tree's memory or reservations contradict the layout. fogona's loader does the same against its live memory map.
- Drop from EL2 to EL1 before entering seL4. The kernel is configured for EL1 (see 2.1).

**Check without a phone:** host test for `layout.h`; the image still builds with no relocations; the probe path still passes its QEMU smoke run. The staging path cannot run in QEMU as written because the addresses differ; do not build a QEMU variant of it.

**Done when:** `build.py` produces a boot image containing the kernel from 2.1 and the hand-off lists every constant that is unconfirmed.
