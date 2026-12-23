# Pixel 9 stock device tree

Package 1.5, December 23, 2026. This is the stock tree for the same factory build as the test handset, `CP4A.261205.008.B2`, not a dump of the live tree the bootloader passes to VioletOS. The live tree can have different memory sizes, chosen properties, reservations, and bootloader-added nodes.

## Inputs and selection

[fetch_stock.py](../../targets/pixel-9/fetch_stock.py) retrieved only these two members from Google's factory ZIP:

| File | SHA-256 |
| --- | --- |
| `vendor_kernel_boot.img` | `5062fe2e5b1b0b91f13fd4cf00cf1185a995122f00c73ee34a87328dab15b00f` |
| `dtbo.img` | `ddf2470af78911159ca40801949e8d63eb61f304c2a2b9dd1577b41e81ef05cc` |

The vendor-kernel-boot v4 image has a 2048-byte page size and **eight concatenated DTBs** in its DTB section at `0x63b800`. The first is 385,494 bytes. The DTBO table has 60 entries. The handset reported `ro.boot.dtbo_idx=59`, so entry 59 is the relevant overlay: id `0x60a06`, revision `0x10000`, all four custom words zero, 187,590 bytes.

Applying overlay 59 to vendor tree 0 produces a 539,296-byte tree whose model is `ZUMA PRO TOKAY MP board based on ZUMA PRO`. The probe loader's own `fdt.h` walks **2,324 nodes**. The full redacted report is [stock-fdt-report-2026-12-23.txt](../../targets/pixel-9/logs/stock-fdt-report-2026-12-23.txt).

Reproduce with host tools only:

```sh
mkdir -p build/tokay/stock
python3 targets/pixel-9/fetch_stock.py \
  https://dl.google.com/dl/android/aosp/tokay-cp4a.261205.008.b2-factory-47c089b6.zip \
  build/tokay/stock vendor_kernel_boot.img dtbo.img
python3 targets/pixel-9/stock_dt.py \
  build/tokay/stock/vendor_kernel_boot.img build/tokay/stock/dtbo.img \
  --vendor-index 0 --index 59 --out build/tokay/dt
```

The extractor validates every vendor and overlay tree, writes the selected and merged DTBs and DTS files, and runs the merged tree through [report_dt.c](../../targets/pixel-9/report_dt.c), which uses the shipped [loader/fdt.h](../../targets/pixel-9/loader/fdt.h). `targets/pixel-9/test_stock_dt.py` covers synthetic malformed inputs and, when these stock files are present, repeats this real extraction.

## What the tree answers

### RAM size is still a live-bootloader question

The only memory node is `memory@80000000 [0x80000000 +0x80000000]`: base `0x80000000`, size 2 GiB. This is a placeholder, not the handset's 12 GiB. Package 1.4 must take the final ranges from the live FDT and must not assume this stock size.

### There is no advertised framebuffer

The merged tree ends with `fdt: no framebuffer node`. No `simple-framebuffer` node, address, stride, or format is available from stock. The bootloader could still add one to the live tree, so the probe's live FDT and DECON/DSIM dumps remain necessary. Together with the confirmed command-mode/DSC display path, this means a display package must not assume that mapping a stock-described framebuffer is sufficient.

### Ramoops matches the plan

`ramoops_mem@fd3ff000` is 4 MiB at `0xfd3ff000`, with a 2 MiB console, no record zone, and no ECC. The neighboring fixed debug reservations are:

| Node | Address and size |
| --- | --- |
| DSS log | `0xfd3f0000 +0xe000` |
| Linux debug info | `0xfd3fe000 +0x1000` |
| Ramoops | `0xfd3ff000 +0x400000` |
| Bootloader log | `0xfd800000 +0x100000` |

### Fixed reservations for the layout tests

These ranges are present in the merged tree. The loader's provisional layout must refuse overlap with every applicable live reservation, not just the smaller list in the original plan. In particular, the **32 MiB ABL reservation at `0xf8800000` is new information**.

| Purpose | Nodes and ranges |
| --- | --- |
| ECT, GSA | `0x90000000 +0x60000`; `0x90200000 +0x3ff000`; `0x905ff000 +0x1000` |
| GXP and IIF | `0x91300000 +0x60000`; `0x91360000 +0x20000`; `0x91380000 +0x20000`; `0x91400000 +0x900000`; `0x91d00000 +0x300000`; `0x92000000 +0x400000` |
| TPU, AoC | `0x93000000 +0x1000000`; `0x94000000 +0x3000000` |
| xHCI DMA | `0x17bb5000 +0xb000`; `0x17bc0000 +0x40000`; `0x97000000 +0x400000` |
| ABL | `0xf8800000 +0x2000000` |
| Modem | `0x197fd000 +0x3000`; `0xe8000000 +0x2000000`; `0xea400000 +0xc00000`; `0xf6200000 +0x1000` |
| Security log | `0xc3000000 +0x90000` |
| Fixed log buffers | `0xd8100000 +0x10000`; `0xd8110000 +0x700000`; `0xd8810000 +0x1800000`; `0xda010000 +0xa00000`; `0xdaa10000 +0xa00000`; `0xdb410000 +0x1100000`; `0xdc510000 +0x1100000`; `0xdd610000 +0x400000`; `0xdda10000 +0x10000`; `0xdda20000 +0x600000` |
| Debug and ramoops | The four ranges in the preceding table |

The report also contains 14 reserved-memory nodes with `reg <none>`. These are shared or dynamically allocated pools with `size` and often `alloc-ranges`, not zero-sized reservations and not fixed physical ranges. Package 1.4 should distinguish them from the fixed `reg` ranges above.

The tree has no header memreserve entries in this report. That does not justify using gaps between these nodes: only the live tree establishes what the bootloader actually reserved for this boot.
