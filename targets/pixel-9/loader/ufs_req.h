// UTP request construction for the Tokay read-only UFS probe: the UFSHCI and
// Exynos vendor register map, the transfer request descriptor (UTRD), command
// UPIUs, the per-slot nexus mask and response checks. No hardware access; the
// host test includes this file.
//
// Sources, branch android-gs-caimito-6.1-android16:
//   kernel/common include/ufs/ufshci.h and include/ufs/ufs.h
//   kernel/google-modules/soc/gs drivers/ufs/ufs-vs-regs.h and ufs-exynos.c
//   kernel/devices/google/zuma dts/zuma-ufs.dtsi, which names
//   fixed-prdt-req_list-ocs. That property clears the Exynos byte-granularity
//   quirk, so on this handset DW6 and DW7 count dwords and PRDT lengths in
//   entries, and the request-list clear register has the standard polarity.
#ifndef TOKAY_UFS_REQ_H
#define TOKAY_UFS_REQ_H

#include <stdint.h>

// UFSHCI standard registers, offsets from the HCI base.
#define UFS_REG_CAP        0x00
#define UFS_REG_VERSION    0x08
#define UFS_REG_AHIT       0x18
#define UFS_REG_IS         0x20
#define UFS_REG_IER        0x24
#define UFS_REG_HCS        0x30
#define UFS_REG_HCE        0x34
#define UFS_REG_UECPA      0x38
#define UFS_REG_UECDL      0x3c
#define UFS_REG_UECN       0x40
#define UFS_REG_UECT       0x44
#define UFS_REG_UECDME     0x48
#define UFS_REG_INTR_AGGR  0x4c
#define UFS_REG_UTRLBA_L   0x50
#define UFS_REG_UTRLBA_H   0x54
#define UFS_REG_UTRLDBR    0x58
#define UFS_REG_UTRLCLR    0x5c
#define UFS_REG_UTRLRSR    0x60
#define UFS_REG_UTMRLBA_L  0x70
#define UFS_REG_UTMRLBA_H  0x74
#define UFS_REG_UTMRLDBR   0x78
#define UFS_REG_UTMRLCLR   0x7c
#define UFS_REG_UTMRLRSR   0x80
#define UFS_REG_UICCMD     0x90
#define UFS_REG_UICARG1    0x94
#define UFS_REG_UICARG2    0x98
#define UFS_REG_UICARG3    0x9c
#define UFS_REG_SPACE      0xa0

// Interrupt status bits, and the set the stock driver enables.
#define UFS_IS_TRANSFER_COMPL 0x00000001u
#define UFS_IS_UIC_ERROR      0x00000004u
#define UFS_IS_LINK_LOST      0x00000080u
#define UFS_IS_TASK_COMPL     0x00000200u
#define UFS_IS_UIC_CMD_COMPL  0x00000400u
#define UFS_IS_DEVICE_FATAL   0x00000800u
#define UFS_IER_STOCK         0x00070a85u

// Host controller status and enable bits.
#define UFS_HCS_DEVICE_PRESENT 0x01u
#define UFS_HCS_UTRL_READY     0x02u
#define UFS_HCS_UTMRL_READY    0x04u
#define UFS_HCS_UIC_READY      0x08u
#define UFS_HCS_READY          0x0eu
#define UFS_HCS_HOST_ERROR     0x10u
#define UFS_HCS_DEVICE_ERROR   0x20u
#define UFS_HCE_ENABLE         0x01u
#define UFS_LIST_RUN_STOP      0x01u

// Exynos vendor HCI registers, offsets from the vendor base.
#define UFS_VENDOR_TXPRDT_ENTRY_SIZE  0x00
#define UFS_VENDOR_RXPRDT_ENTRY_SIZE  0x04
#define UFS_VENDOR_1US_TO_CNT_VAL     0x0c
#define UFS_VENDOR_UTR_NEXUS_TYPE     0x40
#define UFS_VENDOR_UTM_NEXUS_TYPE     0x44
#define UFS_VENDOR_SW_RST             0x50
#define UFS_VENDOR_DATA_REORDER       0x60
#define UFS_VENDOR_MAX_DOUT_SIZE      0x64
#define UFS_VENDOR_AXIDMA_BURST_LEN   0x6c
#define UFS_VENDOR_GPIO_OUT           0x70
#define UFS_VENDOR_ERROR_EN_DL        0x7c
#define UFS_VENDOR_ERROR_EN_N         0x80
#define UFS_VENDOR_ERROR_EN_T         0x84
#define UFS_VENDOR_V2P1_CTRL          0x8c
#define UFS_VENDOR_REQ_HOLD_EN        0xac
#define UFS_VENDOR_CLKSTOP_CTRL       0xb0
#define UFS_VENDOR_FORCE_HCS          0xb4
#define UFS_VENDOR_AXI_DMA_IF_CTRL    0xf8
#define UFS_VENDOR_UFS_ACG_DISABLE    0xfc
#define UFS_VENDOR_IOP_ACG_DISABLE    0x100
#define UFS_VENDOR_DBR_DUPLICATION    0x120
#define UFS_VENDOR_DBR_TIMER_CONFIG   0x140
#define UFS_VENDOR_UTRL_DBR_TIMER_EN  0x144
#define UFS_VENDOR_UTRL_DBR_TIMER_ST  0x148
#define UFS_VENDOR_UTMRL_DBR_TIMER_EN 0x14c
#define UFS_VENDOR_UTMRL_DBR_TIMER_ST 0x150
#define UFS_VENDOR_AH8_RESET          0x500
#define UFS_VENDOR_AH8_STATE          0x50c

// Vendor values exynos_ufs_config_host and the clock callbacks write.
#define UFS_CLK_STOP_ALL         0x1du          // REFCLKOUT, REFCLK, UNIPRO MCLK and PCLK
#define UFS_CORECLK_STOP_EN      0x10u
#define UFS_CLK_STOP_CTRL_EN_ALL 0xdf0u
#define UFS_PRDT_PREFETCH_EN     0x80000000u
#define UFS_PRDT_ENTRY_DWORDS    12u            // PRDT_SET_SIZE(12)
#define UFS_AXIDMA_WLU_EN        0x80000000u
#define UFS_AXIDMA_BURST_LEN_3   ((3u << 27) | 3u)
#define UFS_IOP_ACG_DISABLE_EN   0x01u
#define UFS_DATA_REORDER_STOCK   0x0au

// UTP transfer request descriptor. DW0 carries the command type, the data
// direction and the interrupt bit; DW2's low four bits are the overall command
// status, which the host presets to "invalid" so a completion is visible.
#define UFS_UTRD_DWORDS          8u
#define UFS_UTRD_BYTES           32u
#define UFS_OCS_INVALID          0x0fu
#define UFS_OCS_MASK             0x0fu
#define UFS_UTR_CMD_SCSI         (1u << 28)
#define UFS_UTR_INTERRUPT        (1u << 24)
#define UFS_UTR_DIR_NONE         0u
#define UFS_UTR_DIR_TO_DEVICE    (1u << 25)
#define UFS_UTR_DIR_FROM_DEVICE  (2u << 25)
#define UFS_PRDT_ENTRY_BYTES     16u

// UPIU transaction codes and command flags.
#define UFS_UPIU_BYTES     32u
#define UFS_UPIU_NOP_OUT   0x00u
#define UFS_UPIU_COMMAND   0x01u
#define UFS_UPIU_NOP_IN    0x20u
#define UFS_UPIU_RESPONSE  0x21u
#define UFS_UPIU_FLAG_READ 0x20u
#define UFS_UPIU_FLAG_WRITE 0x40u

struct ufs_request {
    uint64_t ucd;              // command descriptor base address
    int scsi;                  // UTRD command type: SCSI (1) or device management (0)
    uint32_t direction;        // UFS_UTR_DIR_*
    uint32_t response_offset;  // bytes from the UCD base
    uint32_t response_length;  // bytes
    uint32_t prdt_offset;      // bytes from the UCD base, ignored without entries
    uint32_t prdt_entries;     // 16-byte PRDT entries
    int byte_granularity;      // the Exynos byte-granularity form instead of dwords
};

// DW6: response UPIU offset and length. DW7: PRDT offset and length, which the
// stock driver leaves at zero for a request without data.
static uint32_t ufs_trd_dw6(uint32_t offset, uint32_t length, int byte_granularity) {
    if (byte_granularity)
        return (offset << 16) | (length & 0xffffu);
    return ((offset / 4) << 16) | (length / 4);
}

static uint32_t ufs_trd_dw7(uint32_t offset, uint32_t entries, int byte_granularity) {
    if (!entries)
        return 0;
    if (byte_granularity)
        return (offset << 16) | (entries * UFS_PRDT_ENTRY_BYTES);
    return ((offset / 4) << 16) | entries;
}

static void ufs_trd_fill(uint32_t dw[UFS_UTRD_DWORDS], const struct ufs_request *r) {
    dw[0] = (r->scsi ? UFS_UTR_CMD_SCSI : 0) | r->direction | UFS_UTR_INTERRUPT;
    dw[1] = 0;
    dw[2] = UFS_OCS_INVALID;
    dw[3] = 0;
    dw[4] = (uint32_t)r->ucd;
    dw[5] = (uint32_t)(r->ucd >> 32);
    dw[6] = ufs_trd_dw6(r->response_offset, r->response_length, r->byte_granularity);
    dw[7] = ufs_trd_dw7(r->prdt_offset, r->prdt_entries, r->byte_granularity);
}

static uint32_t ufs_trd_ocs(uint32_t dw2) { return dw2 & UFS_OCS_MASK; }

// A NOP OUT is twelve zero bytes and the task tag.
static void ufs_upiu_nop(uint8_t *upiu, uint8_t tag) {
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
        upiu[i] = 0;
    upiu[3] = tag;
}

// A SCSI command UPIU: the header, the expected data transfer length and the
// 16-byte CDB. Byte 4 is the command set type, which is zero for SCSI.
static void ufs_upiu_scsi(uint8_t *upiu, uint8_t tag, uint8_t flags, uint8_t lun,
                          uint32_t expected_bytes, const uint8_t cdb[16]) {
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
        upiu[i] = 0;
    upiu[0] = UFS_UPIU_COMMAND;
    upiu[1] = flags;
    upiu[2] = lun;
    upiu[3] = tag;
    upiu[12] = (uint8_t)(expected_bytes >> 24);
    upiu[13] = (uint8_t)(expected_bytes >> 16);
    upiu[14] = (uint8_t)(expected_bytes >> 8);
    upiu[15] = (uint8_t)expected_bytes;
    for (unsigned i = 0; i < 16; i++)
        upiu[16 + i] = cdb[i];
}

// A response UPIU echoes the transaction code and task tag, then carries the
// SCSI status in byte 7 and the residual transfer count in bytes 12 to 15.
static int ufs_response_ok(const uint8_t *rsp, uint8_t transaction, uint8_t tag,
                           uint32_t *residual, uint8_t *status) {
    *status = rsp[7];
    *residual = (uint32_t)rsp[12] << 24 | (uint32_t)rsp[13] << 16 |
                (uint32_t)rsp[14] << 8 | rsp[15];
    return rsp[0] == transaction && rsp[3] == tag && !rsp[7] && !*residual;
}

// exynos_ufs_set_nexus_t_xfer_req: a SCSI command sets its slot's nexus bit
// before the doorbell and device management (NOP, QUERY) clears it.
static uint32_t ufs_nexus_xfer(uint32_t type, unsigned slot, int scsi) {
    if (slot >= 32)
        return type;
    return scsi ? type | (1u << slot) : type & ~(1u << slot);
}

// Whether the bootloader's own last command may be sent again by a read-only
// probe: a NOP OUT, or a SCSI command that moves no data and whose operation
// code only reads or flushes what is already there. Everything else, including
// every write, format, erase, unmap and start/stop command, is refused.
static int ufs_replay_safe(uint8_t transaction, uint8_t opcode, uint32_t expected_bytes) {
    if (expected_bytes)
        return 0;
    if (transaction == UFS_UPIU_NOP_OUT)
        return 1;
    if (transaction != UFS_UPIU_COMMAND)
        return 0;
    switch (opcode) {
    case 0x00: // TEST UNIT READY
    case 0x03: // REQUEST SENSE
    case 0x12: // INQUIRY
    case 0x1a: // MODE SENSE(6)
    case 0x25: // READ CAPACITY(10)
    case 0x28: // READ(10)
    case 0x35: // SYNCHRONIZE CACHE(10)
    case 0x5a: // MODE SENSE(10)
    case 0x88: // READ(16)
    case 0x91: // SYNCHRONIZE CACHE(16)
    case 0x9e: // READ CAPACITY(16)
    case 0xa0: // REPORT LUNS
        return 1;
    default:
        return 0;
    }
}

#endif
