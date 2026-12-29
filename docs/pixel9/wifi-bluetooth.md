# Pixel 9 Wi-Fi and Bluetooth

December 28, 2026. Packages 7.1 and 7.2: what the two radios are, what the
bootloader leaves of them, a read-only probe that reports that state from a
`fastboot boot` RAM trial, a host tool that inventories the factory firmware,
and the packages that follow. Nothing here has run on the handset yet; every
hardware fact below comes from the merged stock device tree, from Google's
published kernel sources, or from the bootloader's own log, and each says
which.

Read [findings.md](findings.md) first for the handset's state, and
[ufs.md](ufs.md) for the storage work the firmware depends on.

## What the hardware is

### Wi-Fi: a Broadcom 4390 endpoint on PCIe channel 1

The merged stock tree (vendor tree 0 with overlay 59) describes:

| Item | Value | Where it comes from |
| --- | --- | --- |
| Root port | `pcie@13120000`, `samsung,exynos-pcie-rc`, channel 1, one lane, Gen3 | stock tree |
| Endpoint kind | `ep-device-type = <1>` (`EP_BCM_WIFI`) | stock tree; `zumapro-board-pcie.dtsi` says "pcie ch1 used for the connection with WiFi" |
| Endpoint driver | `wlan { compatible = "android,bcmdhd_wlan"; }` inside the port | stock tree; `zuma-caimito-wlan.dtsi` |
| Pins | `wl_reg_on` gph3-4, `wl_dev_wake` gph3-5, `wl_host_wake` gpa5-3; PERST gph3-0, CLKREQ gph3-1 | stock tree |
| IOMMU | `use-sysmmu = "false"`, `use-cache-coherency = "false"` | stock tree |
| Memory protection | `s2mpu_s0_hsi2@131f0000` sits in front of this port | stock tree |

Google's driver for this branch is
[`kernel/google-modules/wlan/bcmdhd/bcm4390`](https://android.googlesource.com/kernel/google-modules/wlan/bcmdhd/bcm4390/+/refs/heads/android-gs-caimito-6.1-android16/),
built as `bcmdhd4390.ko`, which binds `android,bcmdhd_wlan` from
`dhd_linux_platdev.c`. That is Broadcom's proprietary FullMAC driver: nothing
in VioletOS drives anything like it today (the Moto G Play 2024 port is a
Qualcomm stack, the Moto G Pure a MediaTek one).

- **Chip identity.** PCI `14e4:4438` with OTP, `14e4:4390` without, class
  `0x0280` (`dhd_pcie_linux.c`, `include/bcmdevs.h`). The chipcommon id
  `0x4390` and its revision are read over the backplane, not from
  configuration space; "a0" in the device tree file names is revision 0.
- **The two `wonder` nodes are not this.** `wlan-device
  { compatible = "android,bcmdhd_wlan-wonder"; }` and `wonder-device
  { compatible = "google,wonder-drv-v1"; }` belong to Google's separate
  Wonder soft-MAC layer, published as `kernel/common-modules/wonder` on other
  branches as an auxiliary driver named `bcmdhd4390.wondertap`. Nothing in the
  published sources for this branch binds those compatible strings, and they
  are irrelevant to getting a first reply from the chip.
- **`wifi-chip` is not a bcmdhd property.** Boards with a 4390A0 part include
  `*-wifi-4390a0.dtsi`, whose whole content is `&aoc { wifi-chip = <1>; };`.
  Only the always-on coprocessor's driver reads it. Overlay 59, the one this
  handset uses, does not set it.

The root complex's register windows, from the stock tree's `reg-names` and
[`pcie-exynos-rc.h`](https://android.googlesource.com/kernel/google-modules/soc/gs/+/refs/heads/android-gs-caimito-6.1-android16/drivers/pci/controller/dwc/pcie-exynos-rc.h):

| Window | Address | What the driver uses it for |
| --- | --- | --- |
| elbi | `0x13120000` | `PCIE_APP_LTSSM_ENABLE` +0x054, `PCIE_ELBI_RDLH_LINKUP` +0x2c8 (link state in the low six bits), state history +0xc00 |
| soc | `0x13130000` | SoC glue |
| pcs, phy | `0x13140000`, `0x13160000` | the PHY and its calibration (`pcie-exynos-zuma-rc-cal.c`) |
| dbi | `0x13400000` | the root port's own configuration space and port logic (link control and status +0x80, port link control +0x710, the outbound ATU at +0x900) |
| config | `0x60ffe000` | the window the driver programs the ATU into for endpoint configuration cycles |
| sysreg | `0x13020000` | shared with UFS; Wi-Fi PHY control +0x0c, sharability +0x700 and +0x730 |
| PMU | `0x15460000` + `pmu-offset` `0x3ec8` (channel 1), `0x3ec4` (channel 0) | bit 0 is the PHY isolation control the driver writes through `rmw_priv_reg` first and plain MMIO second |

What the host must do to reach the chip, as far as the published driver shows
(`dhd_pcie.c`, `include/pcicfg.h`, `include/pcie_core.h`):

- **BARs.** PCI resource 0 is the chip's registers plus a 32 KiB window onto
  its backplane; resource 2 is device memory, which the driver calls "BAR1"
  and needs to be at least 4 MiB (`pci_resource_len(pdev, 2) == 0` makes it
  give up with "BAR1 Not enabled for this device"); resource 4 is optional
  and used by one path to download *Bluetooth* firmware over PCIe. The window
  registers are configuration-space offsets `0x80`, `0x84` and `0x8c`.
- **RAM geometry**, fixed for this chip: RAM base `0x2a0000`, size 3,276,800
  bytes, so the last word is `0x5bfffc`.
- **Download.** Halt the chip's ARM (`SICF_CPUHALT`, `0x20`), copy the
  firmware into BAR1 at `0x2a0000` in 2 KiB blocks keeping the first word as
  the reset vector, write the nvram just below the top of RAM, point the reset
  vector at backplane address 0, release the halt, then poll `0x5bfffc`: it
  first holds the nvram length token and then a pointer to the chip's shared
  structure.
- **Alive.** That last word, within five seconds or on the firmware-boot
  interrupt, is the chip answering. The shared structure then gives a console
  address, and the host writes `0x12345678` to BAR0 `0x144` to say it is
  ready; the host-to-device doorbell is BAR0 `0x140`.
- **Power.** `bcmdhd` drives `wl_reg_on` (gph3-4) high itself and waits 10 ms;
  `wl_host_wake` is only an out-of-band wake interrupt. The Exynos root
  complex driver *also* owns that pin (`pcie,wlan-gpio`) and parks it low when
  it probes, and `bcmdhd` powers the root complex through
  `exynos_pcie_pm_resume`. The order of those two therefore matters.

### Bluetooth: a Broadcom controller on UART18

[`zumapro-board-bluetooth.dtsi`](https://android.googlesource.com/kernel/devices/google/zumapro/+/refs/heads/android-gs-caimito-6.1-android16/dts/zumapro-board-bluetooth.dtsi)
enables `&serial_18` and adds the power management node:

| Item | Value |
| --- | --- |
| Transport | `serial@155D0000`: `samsung,exynos-uart`, `samsung,usi-serial-v2`, 256-byte FIFO, `samsung,usi-phandle` → `syscon@154204E0` with `samsung,usi-offset = <4>`, clocks `gate_uart_clk18` and `ipclk_uart18`, GIC SPI 71 |
| Power management | `btbcm { compatible = "goog,nitrous"; }` |
| Pins | `shutdown-gpios` gpn8-0, `device-wakeup-gpios` gpn9-0, `host-wakeup-gpios` gpa5-6 (external interrupt, pull-down), `timesync-gpios` gpp11-1 (function F, pull-down), `bt-ble-dbo-le-gpios` gpp24-3 (input); all active high |

[`nitrous.c`](https://android.googlesource.com/kernel/google-modules/bluetooth/broadcom/+/refs/heads/android-gs-caimito-6.1-android16/nitrous.c)
is power management only — rfkill, the five GPIOs, runtime PM, a
`/proc/bluetooth/sleep/*` interface and a timesync queue. It registers no HCI
device and reads none of the properties its own binding document lists
(`uart-port`, `power-gpio`, the polarities). What it does:

- **Power on**: REG_ON low, a DBO pulse, 30 ms, REG_ON high, a DBO pulse,
  DEV_WAKE high, the timesync interrupt armed, 10 to 20 ms.
- **Power off**: DEV_WAKE low, REG_ON low, a DBO pulse, 10 to 20 ms.
- **DBO** (`bt-ble-dbo-le`, gpp24-3) is a 1 µs low, 1 µs high flip-flop pulse;
  tokay does not set `off-mode-latch`, so it is driven on every power change.
- **Defaults on tokay** (its node sets no `wake-polarity`, `off-mode-latch` or
  `goog,wakelock-ctrl`): active-high wake, DBO toggling on, a 1000 ms receive
  wakelock and 100 ms transmit autosuspend.
- **DEV_WAKE** is asserted only through runtime PM on nitrous's own device,
  and its transmit hook is reachable only by writing to
  `/proc/bluetooth/sleep/btwrite`, which is strong evidence that a userspace
  component owns the UART and toggles DEV_WAKE around its writes.

Two things the tree does *not* say:

- **How HCI reaches the controller.** No `brcm,*-bt` or `hci` child and no
  `max-speed` exists on any zumapro, zuma or caimito Bluetooth include or in
  the merged tree, so the kernel's serdev `hci_bcm` driver cannot bind; only
  the `N_HCI` line discipline or a userspace transport can. The kernel does
  build the Broadcom UART stack (`CONFIG_BT_HCIUART_BCM=y`, which selects H4),
  but nothing in the tree connects it.
- **Whether the UART's pins are muxed at handoff.** `serial@155D0000` is the
  only one of the three APM serial ports with no `pinctrl-0`.

Bluetooth is *not* carried over the Wi-Fi chip's PCIe link: that port has its
own three pins and the `bcmdhd` sources for this chip contain no HCI code.

The Broadcom UART start-up sequence, as the Android common kernel implements
it (`drivers/bluetooth/hci_bcm.c`, `btbcm.c`): HCI Reset (`0x0c03`) and 100 ms,
Read Local Version, vendor command `0xfc79` for the chip id, `0xfc6e`,
`0x0c14`, then `0xfc2e` (Download Minidrv) and 50 ms, every record of the
patch file as an HCI command, 250 ms, Read Local Version again and Read
BD_ADDR. The baud switch is `0xfc45` for a 48 MHz clock followed by `0xfc18`;
the initial baud is 115200, 8N1 with hardware flow control. Patch file
candidates, under `firmware_class.path=/vendor/firmware`, are
`brcm/<HW>.<board>.hcd`, `brcm/<HW>.hcd`, `brcm/BCM.<board>.hcd` and
`brcm/BCM.hcd`, with `board` = `google,ZUMA PRO TOKAY`. Which one applies
depends on a chip id nobody has read yet.

Two nodes in the tree are easy to mistake for Bluetooth and are not:
`qcom,qbt-handler` under `/odm` is the fingerprint sensor (its pinctrl group is
`qcomfp_intr1`, its pin gpa7-6), and `gnssif` is the GNSS function of the
connectivity chip.

## What the bootloader leaves

The bootloader's own log (`targets/pixel-9/logs/bootloader-dmesg-2026-12-23.txt`)
initialises the I2C USIs, the display, the PMIC regulators and USB, and says
nothing about PCIe, WLAN or Bluetooth. So the expected handoff is: WLAN_EN and
PERST low, the PCIe channel 1 block unclocked with its link down, BT REG_ON
low and UART18 unconfigured. That is an expectation from an absent log line,
not a measurement, which is what the probe is for.

## The probe (package 7.1)

`python3 targets/pixel-9/build.py --radio-probe --hold-sec 30` builds a
standalone RAM image that reads the handoff state and resets itself with the
watchdog, which keeps the log in ramoops for the Android boot that follows.

It reads, and only reads:

1. **The ten radio pins** — PERST and CLKREQ, the three Wi-Fi pins and the five
   Bluetooth pins — reporting each bank's CON, DAT, PUD and DRV words, the
   decoded function, pull and level, and what the stock tree asks for. Bank
   addresses come from the zuma tables in Google's
   [`pinctrl-gs.c`](https://android.googlesource.com/kernel/google-modules/soc/gs/+/refs/heads/android-gs-caimito-6.1-android16/drivers/pinctrl/gs/pinctrl-gs.c);
   the same derivation gives `0x10840020`, the gpp1 address the touch probe
   already uses on the handset.
2. **The PCIe channel 1 power and glue state**: the PMU control words of both
   channels and `IDLE_IP3`, the sysreg Wi-Fi PHY control and sharability words,
   and sixteen words of `s2mpu_s0_hsi2`. The sysreg block is the one the UFS
   probe already reads at `+0x710`.
3. **The Bluetooth UART**: the four words of the USI syscon the APM serial
   ports share, and UART18's registers from `ULCON` to `UMSTAT` plus `UBRDIV`
   and `UFRACVAL`. It never reads `UTXH` or `URXH`, because reading the receive
   register would take a byte out of the controller's FIFO.

`--radio-probe-pcie` adds the root complex's own registers: the ELBI link
state and history, and the DBI root port words. The bootloader may have left
that block unclocked, and a read that hangs the bus cannot be survived, so the
flag is off by default and every such read is announced in the log before it
happens. The safe variant is the one to run first.

### Reading a value back

The image ends in the same watchdog reset as the UFS probe, and **its log
cannot be read back from the Mac**: the bootloader rewrites the ramoops console
zone on every boot, so Android's pstore holds the bootloader's log and not the
probe's, and this handset has no serial adapter ([findings](findings.md),
December 28). The panel still shows the log during the hold.

So the probe also has a channel that needs no log. `--radio-report
ADDR:SHIFT:BITS` reads one register and holds for `--report-base` plus the
value in that field; `--report-const N` reports a constant without touching
hardware, which calibrates the reset and bootloader time around the hold.
[radio_trial.py](../../targets/pixel-9/radio_trial.py) boots the image and
measures how long the phone stays off the bus:

```sh
python3 targets/pixel-9/build.py --radio-probe --report-const 0 --report-base 1 \
  --fastboot-reset --radio-watchdog --radio-no-watchdog-service --out build/sel4/tokay-cal0
python3 targets/pixel-9/radio_trial.py --batch targets/pixel-9/radio_plan.json \
  --base 1 --overhead 88.76 --json build/tokay/radio.jsonl
```

What the handset showed on December 29 (see [findings](findings.md)):

- **One second per unit, and an overhead of 88.76 s** on the Fastboot return
  path: a reported 0, 7 and 15 measured 89.74, 96.69 and 104.49 seconds, and a
  repeat of the same hold differs by about 0.05 s.
- **Only the Fastboot path is usable.** Writing reboot mode `0xfc` and then
  resetting with the watchdog brings the phone back to Fastboot; a PSCI reset,
  or a plain watchdog reset, brings it back to Android about 30 seconds later
  and with ±6 s of noise. `radio_trial.py` retries a sample that came back as
  Android.
- **The hold must not reload the watchdogs** (`--radio-no-watchdog-service`):
  kicking them during the hold ended the trial at once.
- **A hold beyond about 30 seconds is cut short** by the watchdog the
  bootloader leaves armed, so the usable window is a 1-second base plus a value
  up to about 20. [radio_plan.json](../../targets/pixel-9/radio_plan.json)
  therefore reads four-bit fields, one trial each.

`radio_trial.py --selftest` checks the measurement and decoding against a
simulated phone.

Host tests, both registered in `tools/run_unit_tests.py`:
[test_radio_probe.c](../../targets/pixel-9/test_radio_probe.c) checks the pin
table against the block and bank index it was derived from, every decoder and
the address constants; [test_radio_probe_run.c](../../targets/pixel-9/test_radio_probe_run.c)
runs the probe's own body against a fake register file, with and without the
PCIe registers and in report mode, and checks what it reads — including that it
never reads the UART's transmit or receive register — and what it says about
it.

## Firmware (package 7.2)

Both controllers need firmware from the stock `/vendor` partition, and VioletOS
cannot read `/vendor` at runtime: the UFS host does not complete a transfer yet
([ufs.md](ufs.md)). The firmware therefore has to be embedded in the boot image,
as the Moto ports do.

`targets/pixel-9/vendor_firmware.py` lists and extracts files from a factory
`vendor.img`:

```sh
python3 targets/pixel-9/vendor_firmware.py fetch FACTORY_ZIP_URL build/tokay/vendor.img
python3 targets/pixel-9/vendor_firmware.py list build/tokay/vendor.img '*bcmdhd*' '*.hcd'
python3 targets/pixel-9/vendor_firmware.py extract build/tokay/vendor.img build/tokay/firmware '*bcmdhd*' '*.hcd'
```

`vendor.img` is a **plain ext4 filesystem**, not a sparse image: volume name
`vendor`, 4 KiB blocks, 260,955 blocks, 4,480 inodes of 256 bytes, extents and
metadata checksums. In the factory zip it is deflated (540 MB compressed,
1.086 GB inflated), so unlike `boot.img` it cannot be read with range requests
and has to be inflated whole before a file can be extracted. The reader is host
tested (`targets/pixel-9/test_vendor_firmware.py`) against a small ext4 image
this repository builds byte by byte: two block groups, a hole, an uninitialized
extent, a depth-one extent tree, a fast symlink and checksum directory tails.

The factory image for the test handset's build was fetched and listed on
December 28, 2026: `vendor.img` is 1,086,099,456 bytes, SHA-256
`873ed8f9368c155477119158004c25e09ecc6414bcebb4a59f38a208c657e9ce`. What it
holds for the two radios:

| Path under `/vendor` | Bytes | Notes |
| --- | --- | --- |
| `firmware/fw_bcmdhd.bin` | 2,852,472 | byte-identical to `fw_bcmdhd.bin_4390_a0` |
| `firmware/fw_bcmdhd.bin_4390_a0` | 2,852,472 | revision A0 |
| `firmware/fw_bcmdhd.bin_4390_b0` | 2,407,507 | revision B0 |
| `firmware/fw_bcmdhd.bin_4390_b1` | 2,525,335 | revision B1 |
| `firmware/bcmdhd.cal_4390_a0` | 18,763 | text nvram, `# nvram for bcm94390f10rfem board.` |
| `firmware/bcmdhd.cal_4390_b0`, `_b1` | 22,190, 22,335 | |
| `firmware/bcmdhd.cal_USI_G6BB_6313_V13`, `_6321_V21`, `_6325_V25`, `_6327_V27` | 19,404 to 22,564 | the OTP-VID names the driver tries first |
| `firmware/bcmdhd_clm.blob_4390_a0`, `_b0`, `_b1` | 23,040, 25,984, 25,984 | |
| `firmware/bcmdhd_txcap.blob_4390_a0`, `_b0`, `_b1` | 3,185, 1,793, 1,793 | |
| `firmware/fw_bcmdhd.map*` | about 2.3 MB each | coredump symbols only; not needed |
| `firmware/brcm/BCM.hcd` | 829,025 | the fallback patch name |
| `firmware/brcm/BCM_188_S.hcd`, `BCM_188_U.hcd` | 952,229, 951,225 | |
| `firmware/brcm/BCM_200.hcd`, `BTFW_B.hcd` | 818,034, 826,981 | |

Three things follow:

- **Three chip revisions ship**, so which firmware and blobs apply depends on
  the revision read over the chip's backplane. There is **no bare
  `bcmdhd.cal`, `bcmdhd_clm.blob` or `bcmdhd_txcap.blob`** in the image, so the
  driver's suffixed names are the only ones that resolve.
- **The Bluetooth patch name depends on the controller's chip id.** Five
  candidates exist; the `.hcd` format is a sequence of HCI commands (the first
  record of each is opcode `0xfc4c`, a length byte and its parameters).
- **It fits.** One revision plus one board-data file, the two blobs and one
  patch is about 3.8 MB; every revision, board-data file and patch together is
  about 15 MB. The boot partition is 64 MiB and the current image about 12 MiB.

`firmware/aoc.bin` (29 MB) is the always-on coprocessor's own firmware, the
one that reads `wifi-chip`; `bcmdhd` does not need it.

The extracted radio firmware is in this worktree's ignored `build/` directory,
under `build/tokay/firmware/` with the image's own `firmware/` layout inside
it; the inflated `vendor.img` was deleted afterwards and can be fetched again
with the command above.

What the drivers ask for:

| Controller | Files | Notes |
| --- | --- | --- |
| Wi-Fi firmware | `fw_bcmdhd.bin_4390_a0`, then `fw_bcmdhd.bin` | may be a signed package; limited by the chip's 3,276,800 bytes of RAM |
| Wi-Fi board data | `bcmdhd.cal` plus an OTP-VID suffix, then `bcmdhd.cal_4390_a0`, then `bcmdhd.cal` | at most 48 KiB |
| Wi-Fi blobs | `bcmdhd_clm.blob…` (64 KiB) and `bcmdhd_txcap.blob…` (16 KiB) | loaded after the chip boots, through the `clmload` and `txcapload` iovars |
| Wi-Fi map | `fw_bcmdhd.map…` | coredump symbol decoding only; never downloaded |
| Bluetooth patch | `brcm/<HW>.<board>.hcd`, `brcm/<HW>.hcd`, `brcm/BCM.<board>.hcd`, `brcm/BCM.hcd` | which one depends on the chip id |

The Wi-Fi names are bare, so the stock command line
(`firmware_class.path=/vendor/firmware`) resolves them to `/vendor/firmware`.
The load order is firmware, nvram, then the CLM and TXCAP blobs once the chip
is running.

## What a tokay Bluetooth backend has to do

The Bluetooth service and `/dev/violet/hci` need no change: they are board
independent, and `image/packages/build.py` always builds
`services/bluetooth/process.rs`. A tokay backend replaces only the controller
side that `targets/moto-g-pure/bt.rs` provides on that phone:

- **Serve the two shared "HCI1" pages** with their existing layout: word 0 the
  magic `0x31494348`, word 1 the state, words 3 to 8 the power request, byte
  counts and drops, words 12 to 15 the controller's address and version, the
  2048-byte command ring in the second half of the first page and the event
  ring in the whole second page. It powers the controller from word 3 (there
  is no connectivity chip to piggyback on), accepts H4 command and ACL packets
  out, delivers only H4 event and ACL packets in, publishes the address and
  version, and answers the HCI Reset the multiplexer writes after a fault.
- **Own UART18 and the five pins**, which means new device windows in
  `tokay_supervisor.h` and `hardware.yml`: the UART at `0x155d0000`, the USI
  syscon at `0x154204e0`, the GPIO banks at `0x15060000` (REG_ON, DEV_WAKE),
  `0x154e0000` (HOST_WAKE) and `0x10c40000` (DBO), the clock controller at
  `0x26040000`, and GIC SPI 71. The timesync bank `0x10840000` already belongs
  to Touch; timesync is optional.
- **Reproduce nitrous's power sequence** and the Broadcom start-up sequence
  above, including the patch download if VioletOS does it itself.

## Packages

| Id | Package | Kind | Depends on | Status |
| --- | --- | --- | --- | --- |
| 7.1 | Recon and a read-only handoff probe with a host test | host, then person | none | host done; handset run pending |
| 7.2 | Firmware inventory from the factory `vendor.img` | host | 7.1 | tool and host test done; factory download not run |
| 7.3 | Bluetooth: UART18, the five pins and the Broadcom patch download behind the existing HCI pages | host, then person | 7.1, 7.2 | open |
| 7.4 | Wi-Fi: the PCIe channel 1 root complex up to a link and an endpoint ID | host, then person | 7.1 | open |
| 7.5 | Wi-Fi: the `bcmdhd` host side and Radio's Wi-Fi interface | host, then person | 7.2, 7.4 | open |

Bluetooth comes first. It needs a UART, five pins, a patch file and the HCI
pages VioletOS already has. It needs no PCIe, no PHY calibration, no S2MPU and
no DMA. Wi-Fi needs all four before the chip answers its first configuration
read.

## Risks, in order

1. **The endpoint's DMA.** `s2mpu_s0_hsi2` is in front of the Wi-Fi port and on
   stock is owned by a hypervisor VioletOS does not have. Whether it is in
   bypass at handoff decides whether the chip's first DMA works or fails in a
   way that looks like a driver bug. The probe reports its first sixteen words.
2. **PHY calibration.** Google's root complex driver calibrates the PHY from
   `pcie-exynos-zuma-rc-cal.c`; whether the bootloader left a usable PHY is
   unknown, and redoing the calibration is a port of that file.
3. **Protected PMU writes.** The driver reaches for `rmw_priv_reg` (an SMC)
   before plain MMIO for the PHY isolation bit. VioletOS can make the same SMC
   it already uses for the reboot-mode register, but that is unproven.
4. **The BAR the driver insists on.** `bcmdhd` refuses to attach when PCI
   resource 2 has zero length. Whether this endpoint's memory BAR is that
   resource is a question for the first endpoint configuration read.
5. **Firmware size.** The boot partition is 64 MiB and the current image is
   about 12 MiB. One chip revision's firmware, board data, blobs and a
   Bluetooth patch come to about 3.8 MB and every revision and patch together
   to about 15 MB, so both fit; the Moto G Pure's 71 MiB Wi-Fi image would not.
6. **Disk.** Inflating `vendor.img` needs about 1.1 GB of free space on the
   build machine, which is nearly full.

## Open questions

- Which of `14e4:4438` and `14e4:4390` this endpoint reports, and its chip
  revision — the factory image ships firmware and blobs for revisions A0, B0
  and B1.
- Which component attaches HCI to UART18 on a retail Pixel 9: the kernel's
  Broadcom line discipline or a vendor userspace transport.
- The Bluetooth controller's chip id: the factory image ships five candidate
  patch files (`BCM.hcd`, `BCM_188_S.hcd`, `BCM_188_U.hcd`, `BCM_200.hcd`,
  `BTFW_B.hcd`), and the chip id decides which one the driver asks for.
- The register offsets behind the `samsung,zuma-clock` clock ids `0x0b` and
  `0x10` that gate UART18.
- Whether UART18's pins are muxed at handoff, and at what baud the controller
  would answer.
- Whether the PCIe channel 1 block is clocked at handoff (the probe's
  `--radio-probe-pcie` variant).
