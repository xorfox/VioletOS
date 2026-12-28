# Pixel 9 UFS and boot-control investigation

December 28, 2026. Test handset `47220DLAQ007Z3`, `tokay`, factory build
`CP4A.261205.008.B2`, unlocked. VioletOS remains installed on slot A; stock
Android on slot B remains the recovery path. All UFS trials were `fastboot boot`
RAM images. No partition was flashed and no SCSI WRITE, SYNCHRONIZE CACHE,
format, discard, or partition-metadata write was issued.

## Existing pieces reused

- The full VioletFS/encrypted Storage service and Fogona's synchronous UFSHCI
  transfer-slot design already exist and have host tests. Pixel needs an Exynos
  backend and partition/boot-control adapter, not a new filesystem.
- `targets/pixel-9/loader/ufs_gpt.h` now has host-tested GPT parsing, including
  header and entry CRCs, bounds/overlap checks and UTF-16 names, plus separate
  Android `BCAB` and AVB `\0AB0` A/B record decoders.
- `targets/pixel-9/test_ufs.c` passes: GPT, CRCs, partition names, `BCAB` and
  AVB A/B metadata. It is registered in `tools/run_unit_tests.py` as `tokay_ufs`.
- `targets/pixel-9/build.py --ufs-probe` builds a bounded read-only probe with
  on-panel progress and a watchdog reset that preserves ramoops. The probe
  sends only INQUIRY, READ CAPACITY and READ(10), and never mounts a volume.

## Established on the handset

- ABL leaves the link at HS-G4 with two active lanes (`PA_PWRMODE = 0x11`) and
  `bBootLunEn = 2`. The controller is version 3.0 and HCS is `0x10f`.
- UFS IO coherency at `sysreg_ufs + 0x710` is `0x13`; read/write shareable bits
  are already set. `s2mpu_s0_hsi2` belongs to PCIe, not to this UFS node, so an
  S2MPU bypass is not justified.
- ABL's transfer-list base is `0xf8cab000`. Its last completed TRD is:
  `11000000 00000000 00000000 00000000 f8d2d380 00000000 00080008 00000000`.
  Thus its no-data response is 32 bytes at offset 8 dwords and DW7 is zero.
- The stock DTS names `fixed-prdt-req_list-ocs`. Exynos PRDT_BYTE_GRAN requires
  byte offsets/lengths for response and PRDT descriptors. PRDT for one entry is
  offset 1024 and length 16 bytes. A no-data command must still have DW7 zero.
- The probe can issue UIC attribute reads successfully. Transfer requests time
  out without `IS.UTP_TRANSFER_REQ_COMPL` or a doorbell clear, leaving OCS at
  its preset `0x0f`. This affects NOP and INQUIRY, in slots 0 and 1, using both
  new RAM and ABL's exact list/UCD addresses.
- ABL leaves `HCI_UTRL_NEXUS_TYPE = 0xfffffffe`. The Exynos post-link mask is
  all 32 transfer bits and all 8 task bits, but setting those masks did not fix
  completion. `HCI_CLKSTOP_CTRL` is zero and the core clock is enabled.
- `UECPA = 0x80000010` (LINERESET during link startup) was cleared by a read as
  Google's driver requires; it did not unblock UTRD.
- Host reset plus HCE restart drops `DEVICE_PRESENT` and link startup fails.
  Repeating that path is not useful without the full PHY/link restore sequence.
  No further host-reset attempt has been booted after that finding.

## Current conclusion and next requirement

The missing work is a correct Exynos UTRD handoff, not GPT or VioletFS. Do not
enable persistent writes until a read-only NOP and INQUIRY complete, followed
by a valid GPT read. In particular, boot-control success marking is not yet
safe to implement on the handset.

The next implementation must either:

1. reproduce the complete Exynos host/link initialization needed after ABL,
   including its calibrated PHY and power-mode restore, or
2. identify the missing live handoff setting by comparing ABL's working
   transfer with a stock-kernel transfer at register level.

After NOP and INQUIRY work, validate `misc` and GPT read-only, then implement
storage and A/B success marking with readback. The parser and probe source are
kept so this can be tested incrementally instead of re-diagnosed from zero.
