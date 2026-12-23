# Phase 6: landing

Goal of the phase: the port is in the tree in a state the next person can build, test and repeat.

## 6.1 Tests, README, make target (host)

- `Makefile`: a `pixel9` target that runs `targets/pixel-9/build.py`, beside `moto`. No new `test-*` targets.
- `make test-unit` and `make test-local` pass with the new board present. CI must stay under five minutes: everything this port adds to CI is a host test.
- `targets/pixel-9/README.md` in the shape of the Moto G Play's: the factory build tested, how to reproduce the image, each Phase 0 answer, on-device checkpoints with dates and image SHA-256, and a plain list of what does not work (storage, power, Wi-Fi, cellular, audio, GPU, camera, fingerprint).
- `targets/board/README.md`: add the board to the table.
- Root `README.md` and `AGENTS.md`: list the Pixel 9 as **experimental**. Do not list it beside the two supported handsets.
- Update [docs/pixel9-bringup.md](../pixel9-bringup.md): replace assumptions with what was measured.

## 6.2 Eight cores

In [Phase 2](phase-2-kernel.md#62-eight-cores-host-then-person). Repeat gates 3.5, 4.4 and 5.3 on the eight-core image.

## After the milestone

Not planned here, in the order the Moto G Play port took them: storage (UFS at 0x13200000), power and battery (behind the firmware mailbox), Wi-Fi and Bluetooth (a Broadcom chip on PCIe), cellular (an Exynos 5400 modem), audio (through the always-on coprocessor), GPU (Mali), camera, fingerprint. Each needs its own plan. The `boot` partition is 64 MiB, smaller than the Moto G Play's Wi-Fi image.
