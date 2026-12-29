# Pixel 9 port: work packages

The [bring-up plan](../pixel9-bringup.md) says what the first milestone is and what is known about the hardware. This directory splits Phases 1 to 6 into packages one agent can finish in one session, and says for each what to read, what to write, how to check it without a phone, and what only a person with the phone can do.

Read this page, the plan's two hardware tables, and [AGENTS.md](../../AGENTS.md) before starting a package.

## State on December 23, 2026

- **Read [findings.md](findings.md) first.** It records what the handset has shown so far and what is still unknown.
- The probe loader (Phase 1, package 1.1) is written and runs in QEMU. Timed entry-hold and immediate-reset RAM boots have now **proved that our raw arm64 code executes on the handset**. The full probe's log has not been read back because Android is at its setup wizard and its ADB shell and bugreport services are unavailable.
- The stock device tree is now extracted and reported in [stock-device-tree.md](stock-device-tree.md): eight vendor trees, overlay 59 selected, 2,324 merged nodes, a 2 GiB placeholder memory node, fixed reservations missing from the original plan, and no framebuffer node.
- The pinned seL4 17.0.0 kernel now builds for `tokay` on one core with [kernel.py](../../targets/pixel-9/kernel.py); a clean rebuild is byte-identical. `--console ramoops` is the default and appends after the loader; `--console uart` selects the Exynos UART. A complete RAM-trial image now builds with [system.py](../../targets/pixel-9/system.py), including a real Supervisor and /apps, but seL4 and the Supervisor have not run on the handset yet.
- Every package marked **needs probe data** stays blocked until a probe log exists.
- Everything marked **host** can be done now.

## State on December 28, 2026

- **Home, Touch and app use work on the handset from slot A**; see [findings](findings.md).
- **Storage is the open blocker for anything that needs a file from `/vendor`** (including radio firmware): a read-only UFS probe exists and its transfer requests do not complete. See [ufs](ufs.md).
- **Wi-Fi and Bluetooth** now have a recon document, a read-only handoff probe and a package plan in [wifi-bluetooth.md](wifi-bluetooth.md). The probe has not run on the handset.

## Packages

| Id | Package | Kind | Depends on | Status |
| --- | --- | --- | --- | --- |
| 1.1 | Probe loader, QEMU smoke run, host test | host | none | done |
| 1.2 | Tool that pulls the probe log back from Android | host | 1.1 | done |
| 1.3 | Run the probe on the handset, record the answers | **person** | 1.1 | in progress: see findings |
| 1.4 | Loader stages seL4, the root task and the initfs | host, then person | 2.1 | host done; handset boot pending |
| 1.5 | Extract the stock device tree from the factory image and report it | host | none | done |
| 2.1 | seL4 `tokay` platform and kernel build | host | none | done |
| 2.2 | Kernel console (Exynos UART, ramoops fallback) | host | 2.1 | done |
| 2.3 | First seL4 boot on the handset, one core | **person** | 1.3, 1.4, 2.2 | blocked |
| 3.1 | Board-neutral Supervisor hooks (rename, no behaviour change) | host | none | done |
| 3.2 | `targets/board/tokay.json` and its checks | host, needs probe data to finish | 2.1 | provisional done; live FDT still required |
| 3.3 | 720 × 1600 to 1080 × 2400 scaler with host test | host | none | open |
| 3.4 | `tokay_supervisor.h`: memory, device windows, display map | needs probe data | 1.3, 3.1, 3.2 | provisional backend built; live FDT and handset boot pending |
| 3.5 | Home on the panel | **person** | 2.3, 3.3, 3.4 | blocked |
| 4.1 | Synaptics TCM report parser with host test | host | none | open |
| 4.2 | Polled Exynos SPI master | host | none | open |
| 4.3 | Touch backend wired into the image | needs probe data | 3.4, 4.1, 4.2 | blocked |
| 4.4 | Finger on the glass | **person** | 3.5, 4.3 | blocked |
| 5.1 | Host diagnostics tool shared with the Moto G Play | host | none | done |
| 5.2 | USB status endpoint on the handset | needs probe data | 1.3, 3.4 | blocked |
| 5.3 | Ten timed trials that return to Fastboot | **person** | 5.2 or UART | blocked |
| 6.1 | Tests, README, `make pixel9` | host | all of the above | open |
| 6.2 | Eight cores | host, then person | 2.3 | blocked |
| 7.1 | Wi-Fi and Bluetooth recon, read-only handoff probe, host test | host, then person | none | host done; handset run pending |
| 7.2 | Radio firmware inventory from the factory `vendor.img` | host | 7.1 | done: the image is listed in [wifi-bluetooth.md](wifi-bluetooth.md) and the radio firmware extracted under `build/tokay/firmware` |
| 7.3 | Bluetooth: UART18, the five pins and the Broadcom patch download | host, then person | 7.1, 7.2 | open |
| 7.4 | Wi-Fi: PCIe channel 1 up to a link and an endpoint ID | host, then person | 7.1 | open |
| 7.5 | Wi-Fi: the `bcmdhd` host side and Radio's Wi-Fi interface | host, then person | 7.2, 7.4 | open |

Packages with no dependency between them can run in parallel: today that is 3.3, 4.1, 4.2 and 5.1, and among the radio packages 7.2 and 7.4.

## Rules for every package

1. **One package, one worktree, one branch.** The integration branch is `pixel9-bringup-plan` on the `xorfox` remote, not `origin/main`:
   `git fetch xorfox && git worktree add -b pixel9/<id>-<short-name> ../VioletOS-pixel9-<id> xorfox/pixel9-bringup-plan`
2. **Stay inside the files your package lists.** 3.1 is the only package that edits `system/supervisor/supervisor.c` freely; later packages add to the hooks it creates.
3. **Do not touch a phone unless the owner asks in that session.** Never run `fastboot flash`, `fastboot flashing unlock` or `lock`, `fastboot erase`, `fastboot set_active` or anything that writes a partition. The only permitted way to run code on the handset in this milestone is `fastboot boot` of a RAM image, and a person starts it. `adb` reads and `fastboot getvar` are fine when asked.
4. **Do not guess hardware.** If a value is not in the plan's tables, the probe log or the Google kernel sources, write the package so the value is a named constant with a comment saying it is unconfirmed, and say so in the hand-off.
5. **Keep the supported phones working.** `make test-unit` must pass; if you changed shared code, `make test-local` too. Say which you ran.
6. **Test on the host.** New logic goes behind a function a host test can call, with the hardware access at a narrow edge, as [loader/fdt.h](../../targets/pixel-9/loader/fdt.h) and [test_loader.c](../../targets/pixel-9/test_loader.c) do. Do not add QEMU suites or `make test-*` targets.
7. **Finish with a hand-off.** In the pull request: what you built, what you ran, what you could not check, and any value the next package must confirm. Change your row in the table above to `done` in the same pull request.
8. **Serial numbers stay out of the repository.** Probe logs contain the boot arguments, which include the phone's serial number. Redact it before committing a log.

## Reference sources

Google's Pixel 9 kernel, branch `android-gs-caimito-6.1-android16` on android.googlesource.com. Read files with `?format=TEXT` (base64).

| What | Repository and path | Checked |
| --- | --- | --- |
| SoC device tree | `kernel/devices/google/zumapro`, `dts/zumapro*.dtsi` | yes |
| Board device tree | `kernel/devices/google/caimito`, `dts/zuma*-tokay-*.dtsi`, `dts/zuma-caimito-common-touch.dtsi` | yes |
| SPI controller driver | `kernel/google-modules/soc/gs`, `drivers/spi/spi-s3c64xx.c` | yes |
| Touch common code | `kernel/google-modules/touch/common` | exists; the Synaptics driver's own repository was not found |
| Display drivers | `kernel/google-modules/display/samsung` | exists; the `tk4c` panel driver was not found there |
| Some shared `zuma/*.dtsi` includes (USB, display) | under `dts/zuma/` in the zumapro repository | download failed; likely a link to another repository |

In this repository the Moto G Play 2024 port is the model for everything: [targets/moto-g-play-2024](../../targets/moto-g-play-2024/README.md), its first commit `25af2166` (15 files) for the minimum, and [docs/fogona-rebase.md](../fogona-rebase.md) for what made that port hard to keep current.

## Phase briefs

- [Findings from the handset](findings.md)
- [Stock device tree](stock-device-tree.md)
- [UFS and boot control](ufs.md)
- [Wi-Fi and Bluetooth](wifi-bluetooth.md)
- [Phase 1: loader](phase-1-loader.md)
- [Phase 2: seL4 platform](phase-2-kernel.md)
- [Phase 3: Supervisor backend and display](phase-3-supervisor-display.md)
- [Phase 4: touch](phase-4-touch.md)
- [Phase 5: diagnostics and trial control](phase-5-diagnostics.md)
- [Phase 6: landing](phase-6-landing.md)
