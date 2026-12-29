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
- `targets/pixel-9/loader/ufs_gpt.h` has host-tested GPT parsing, including
  header and entry CRCs, bounds/overlap checks and UTF-16 names, plus separate
  Android `BCAB` and AVB `\0AB0` A/B record decoders.
- `targets/pixel-9/loader/ufs_req.h` builds the transfer request descriptor, the
  command UPIU, the Exynos per-slot nexus mask and the response check with no
  hardware access, and decides which bootloader commands may be replayed.
- `targets/pixel-9/test_ufs.c` passes: descriptors in both unit systems, UPIUs,
  the nexus mask, GPT, CRCs, partition names, `BCAB` and AVB A/B metadata. It is
  registered in `tools/run_unit_tests.py` as `tokay_ufs`.
- `targets/pixel-9/build.py --ufs-probe` builds a bounded read-only probe with
  on-panel progress and a watchdog reset that preserves ramoops. It sends only
  NOP OUT, TEST UNIT READY, INQUIRY, READ CAPACITY and READ(10), never mounts a
  volume, and does not reset the host or the device.

## Established on the handset

- ABL leaves the link at HS-G4 with two active lanes (`PA_PWRMODE = 0x11`) and
  `bBootLunEn = 2`. The controller is version 3.0 and HCS is `0x10f`.
- UFS IO coherency at `sysreg_ufs + 0x710` is `0x13`; read/write shareable bits
  are already set. The UFS device-tree node lists no S2MPU, so there is nothing
  to bypass; the probe stays inside the bootloader's own DMA window anyway.
- ABL's transfer-list base is `0xf8cab000`. Its last completed TRD is:
  `11000000 00000000 00000000 00000000 f8d2d380 00000000 00080008 00000000`.
  DW0 `0x11000000` is a SCSI command with the interrupt bit and no data. DW2 is
  zero, which is the overall command status "success". DW6 is a 32-byte response
  at offset 8 dwords and DW7 is zero, so there was no PRDT. It was a SCSI
  command without data, not a NOP.
- The probe can issue UIC attribute reads successfully. Transfer requests time
  out without `IS.UTP_TRANSFER_REQ_COMPL` or a doorbell clear. That was seen for
  NOP and INQUIRY, in slots 0 and 1, with both new RAM and ABL's exact list and
  UCD addresses.
- ABL leaves `HCI_UTRL_NEXUS_TYPE = 0xfffffffe`: slot 0's bit clear, every other
  bit set. Writing the Exynos post-link all-ones masks did not fix completion.
- `HCI_CLKSTOP_CTRL` is zero and the core clock is enabled at handoff.
- Host reset plus HCE restart drops `DEVICE_PRESENT` and link startup fails.
  Repeating that path is not useful without the full PHY/link restore sequence,
  so the probe no longer contains it.

## What the stock driver says

Read from branch `android-gs-caimito-6.1-android16`: `kernel/common`
(`include/ufs/ufshci.h`, `include/ufs/ufs.h`, `drivers/ufs/core/ufshcd.c`),
`kernel/google-modules/soc/gs` (`drivers/ufs/ufs-exynos.c`, `ufs-vs-regs.h`,
`ufs-exynos-crypto.c`) and `kernel/devices/google/zuma` (`dts/zuma-ufs.dtsi`,
which `zumapro.dtsi` includes).

1. **Units.** `zuma-ufs.dtsi` names `fixed-prdt-req_list-ocs`. That clears
   `UFSHCD_QUIRK_PRDT_BYTE_GRAN` (with the broken request-list-clear, broken-OCS
   and skip-reset-interrupt-aggregation quirks), so on this handset DW6 and DW7
   count dwords and PRDT lengths in entries. The stock descriptor is response
   offset 128 dwords and length 128 dwords (`0x00800080`) with the PRDT at 256
   dwords (`0x01000001` for one entry). ABL's `0x00080008` is the same unit. The
   previous probe wrote byte units, `0x02000200` and `0x04000010`, which on this
   handset puts the response at UCD + 2048 and the PRDT at UCD + 4096.
2. **Command status.** The overall command status is DW2's low four bits, preset
   to `0x0f`; DW0 carries only the command type, the data direction and the
   interrupt bit. The previous probe zeroed DW2, so "success" was preset and a
   completion could not be told from the preset.
3. **Nexus.** `ufshcd_send_command` calls `exynos_ufs_set_nexus_t_xfer_req`
   before ringing the doorbell: a SCSI command sets its slot's bit in
   `HCI_UTRL_NEXUS_TYPE` (vendor + 0x40) and device management (NOP, QUERY)
   clears it. The previous probe wrote all ones before every request, so it
   never tried ABL's own combination, slot 0 with its bit clear.
4. **Clocks.** `exynos_ufs_ctrl_auto_hci_clk(false)` clears
   `HCI_CORECLK_STOP_EN` (`HCI_FORCE_HCS` bit 4), `exynos_ufs_ctrl_clk(true)`
   sets `CLK_STOP_CTRL_EN_ALL` (`0xdf0`) and `exynos_ufs_gate_clk(false)` clears
   `CLK_STOP_ALL` (`0x1d`) in `HCI_CLKSTOP_CTRL`. The previous probe set bit 4
   and cleared the stop-control enables, the opposite of the driver.
5. **Host configuration.** `exynos_ufs_config_host` writes `HCI_DATA_REORDER`
   = `0xA`, the TX PRDT entry size as 12 dwords with prefetch, the RX PRDT entry
   size as 12 dwords, the AXI DMA burst length as `WLU_EN | BURST_LEN(3)` and
   clears IOP ACG disable. The previous probe never read or wrote them. What the
   12 dwords mean is not documented in the driver; the probe's requests use a
   single 16-byte entry, so the stride does not matter to them.
6. **Lists.** `ufshcd_make_hba_operational` enables `UFSHCD_ENABLE_INTRS`
   (`0x70a85`), configures interrupt aggregation, programs both list bases and
   then sets `UTMRLRSR` and `UTRLRSR`.
7. **UPIU.** A command UPIU is a 12-byte header (transaction code `0x01`, flags,
   LUN, task tag; command set type 0 for SCSI), the expected data transfer
   length in bytes 12 to 15 and the CDB at byte 16. The previous probe had this
   right. A response is transaction code `0x21` (`0x20` for NOP IN), with the
   SCSI status in byte 7 and the residual count in bytes 12 to 15. A PRDT entry
   is the 8-byte address, a reserved dword and the 0-based byte count.
8. **Slot reuse.** With the same property the request-list clear register has
   the standard polarity: a zero bit clears its slot and ones leave the others
   alone.

## The probe's ladder

The probe records the live state without touching it, then takes one step at a
time, so a failure names what the handoff was missing. Each step uses a slot
whose doorbell is clear. A slot that timed out is reused only after the standard
clear register freed it; otherwise the ladder moves to a fresh slot.

| Step | What it sends | What it changes first |
| --- | --- | --- |
| A | ABL's own last request, re-armed in slot 0 | nothing; only DW2 is preset to `0x0f` |
| B | the same request | its slot's nexus bit, as the stock driver does for a SCSI command |
| C1 | TEST UNIT READY, ABL's compact layout, dwords | the stock clock settings |
| C2 | the same | plus the stock host configuration |
| C3 | the same | plus interrupts, aggregation off, both list bases, lists restarted |
| D1 | TEST UNIT READY, ABL's compact layout, dwords | its slot's nexus bit |
| D2 | TEST UNIT READY, the stock layout, dwords | its slot's nexus bit |
| D3 | TEST UNIT READY, the stock layout, dwords | its slot's nexus bit cleared |
| D4 | INQUIRY, the stock layout, dwords, data in the list window | its slot's nexus bit |
| D5 | INQUIRY, the stock layout, byte units | its slot's nexus bit |
| D6 | INQUIRY, the stock layout, dwords | its slot's nexus bit cleared |
| D7 | NOP OUT, ABL's compact layout, dwords | its slot's nexus bit cleared |
| D8 | INQUIRY, ABL's compact layout, dwords, data inside the UCD | its slot's nexus bit |

A and B send the bootloader's own last command again, and only when its UPIU is
a NOP OUT or a SCSI command that moves no data and only reads or flushes
(`ufs_replay_safe`); anything else is logged and skipped. C runs only when
neither A nor B completed, and stops at its first success. D5 runs only when D4
did not, D6 only when neither did, D8 only when none of D4 to D6 did. After A and B the
probe acknowledges the latched UIC error codes, restores IO coherency if the
bootloader left it off, and reads the link's power mode. When an INQUIRY step
completes, the read-only chain repeats that step's layout, unit, nexus bit and
data buffer: READ CAPACITY, the GPT header and entries, and `misc` with its AVB
and `bootloader_control` records.

## Reading the result

- **A completes.** The handoff is usable as the bootloader left it, and the
  earlier timeouts came from what the probe changed. B then says whether the
  stock driver's nexus bit is also accepted.
- **A fails, B completes.** The nexus bit is what the earlier trials got wrong.
- **A and B are skipped.** The log names the transaction code, operation code
  and expected length of the bootloader's last command. It is not one a
  read-only probe may send again.
- **A and B fail, a C step completes.** That step's settings are what the
  handoff was missing.
- **Only D1 to D3 complete.** The transfer engine works and the data path does
  not: the PRDT, the data buffer address or the entry size.
- **D8 completes and D4 to D6 do not.** The stock layout reaches outside the
  window the bootloader left, and the compact layout does not.
- **Nothing completes.** The full vendor register dump at the top of the log is
  the next thing to read, in particular `HCI_REQ_HOLD_EN`, `HCI_UFS_AXI_DMA_IF_CTRL`,
  `HCI_DBR_DUPLICATION_INFO`, the doorbell timer registers and the two nexus
  masks.

## Trial

    python3 targets/pixel-9/build.py --ufs-probe --out build/sel4/tokay-ufs-probe
    fastboot boot build/sel4/tokay-ufs-probe/boot.img

The image built on December 28, 2026 has sha256
`2e86c17dcc7a51bb09a5d2dafa390384a9361cc885ed1f57b71e021ed05f6ed9`. Each
request waits half a second, so a ladder in which nothing completes takes about
eight seconds. The log goes to the panel, to ramoops and to the UART if the
bootloader left it enabled; `python3 tools/tokay_log.py extract tokay-probe.zip`
reads it back from an `adb bugreport` ZIP and redacts serial numbers. The boot
arguments contain the handset's serial number, so redact a log before committing
it.

## Not yet justified

- Persistent writes. Do not enable them until a read-only NOP and INQUIRY
  complete, followed by a valid GPT read.
- Marking a boot slot successful. That needs the read-only chain above first,
  then a write with readback.
- A host or device reset, which drops `DEVICE_PRESENT`, and the calibrated PHY
  and power-mode restore it would need.
