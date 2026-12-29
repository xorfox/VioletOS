// Bounded, read-only UFSHCI 3.0 probe for the Pixel 9. The bootloader leaves the
// link up and its own transfer list and command descriptor in memory; this
// probe reuses both and sends only NOP OUT, TEST UNIT READY, INQUIRY, READ
// CAPACITY and READ(10). There is no write, flush, format, partition
// modification or device configuration CDB, and no host or device reset.
//
// The order is deliberate. It records the live host state without touching it,
// replays the bootloader's own last transfer request unchanged, and only then
// adds one stock-driver setting at a time. A failure therefore names what the
// handoff was missing, and a success names the smallest state that works.
#include "ufs_gpt.h"
#include "ufs_req.h"

#define UFS_HCI       0x13200000ul
#define UFS_VENDOR    0x13201100ul
#define UFS_PROTECTOR 0x132a0000ul
#define UFS_SYSREG    0x13020000ul
#define UFS_IOCC      0x710ul

#define UFS_SLOTS        32u
#define UFS_LADDER_SLOTS 8u            // slots the ladder may burn; the chain starts above them
#define UFS_TASK_OFFSET  1024u         // the task list, directly above the 32 transfer slots
#define UFS_DATA_OFFSET  4096u         // the data buffer, in the bootloader's own window
#define UFS_BUF_BLOCKS   8u
#define UFS_TIMEOUT_HZ   (24576000ull / 2)   // CNTPCT at 24.576 MHz: half a second
#define UFS_MS_HZ        24576ull            // one millisecond

// The stock command descriptor: a 512-byte command UPIU, a 512-byte response
// UPIU and the PRDT, all relative to the UCD base. The bootloader's own
// descriptor is compact: a 32-byte response directly after its command UPIU.
#define UFS_STOCK_RESPONSE_OFFSET 512u
#define UFS_STOCK_RESPONSE_LENGTH 512u
#define UFS_STOCK_PRDT_OFFSET     1024u
#define UFS_ABL_RESPONSE_OFFSET   32u
#define UFS_ABL_RESPONSE_LENGTH   32u
#define UFS_ABL_PRDT_OFFSET       64u

// The loader's bus-error-tolerant register dump, defined after this file.
static int dump(const char *what, u64 base, u32 from, u32 words);

static uint8_t *ufs_list, *ufs_ucd, *ufs_data;
static uint8_t ufs_abl_upiu[UFS_UPIU_BYTES];
static uint64_t ufs_capacity;
static unsigned ufs_next_slot = UFS_LADDER_SLOTS;
// What the ladder's working INQUIRY used; the read-only chain repeats it.
static int ufs_compact;              // the bootloader's compact layout
static int ufs_byte_granularity;     // byte units instead of dwords
static int ufs_nexus_scsi = 1;       // the nexus bit a SCSI command needs
static uint32_t ufs_data_from_ucd;   // 0: the list window; else an offset from the UCD base

struct ufs_attempt {
    const char *name;
    unsigned slot;
    int abl_request;          // 1: the bootloader's own UTRD and UPIU; 2: its shape with this slot's tag
    int nop;                  // a NOP OUT rather than a SCSI command
    uint8_t cdb[16];
    uint32_t data_bytes;      // expected data transfer length
    int byte_granularity;
    int compact;              // the bootloader's 32-byte response layout
    int nexus;                // -1: leave the register alone, 0: clear the slot's bit, 1: set it
    uint32_t data_from_ucd;   // 0: the list window; else an offset from the UCD base
};

struct ufs_result {
    int completed;            // the controller finished the request, whatever its status
    int answered;             // the response UPIU is a well-formed answer to this request
    uint32_t ocs;
};

static uint32_t ufs_reg(uint64_t address) { return *(volatile uint32_t *)address; }
static void ufs_set(uint64_t address, uint32_t value) { *(volatile uint32_t *)address = value; }
static uint32_t ufs_vreg(uint32_t offset) { return ufs_reg(UFS_VENDOR + offset); }
static void ufs_vset(uint32_t offset, uint32_t value) { ufs_set(UFS_VENDOR + offset, value); }
static void ufs_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static int ufs_expired(uint64_t started, uint64_t ticks) { return read_counter() - started > ticks; }
static void ufs_spin(uint64_t ticks) {
    uint64_t started = read_counter();
    while (read_counter() - started < ticks) {}
}
static uint32_t ufs_slot_word(unsigned slot, uint32_t offset) {
    return *(volatile uint32_t *)(ufs_list + slot * UFS_UTRD_BYTES + offset);
}
static void ufs_slot_put(unsigned slot, uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(ufs_list + slot * UFS_UTRD_BYTES + offset) = value;
}

// ---- reporting -------------------------------------------------------------

static void ufs_report_host(int uic_errors) {
    out_str("ufs: CAP "); out_hex(ufs_reg(UFS_HCI + UFS_REG_CAP));
    out_str(" VER "); out_hex(ufs_reg(UFS_HCI + UFS_REG_VERSION));
    out_str(" HCS "); out_hex(ufs_reg(UFS_HCI + UFS_REG_HCS));
    out_str(" IS "); out_hex(ufs_reg(UFS_HCI + UFS_REG_IS));
    out_str(" IER "); out_hex(ufs_reg(UFS_HCI + UFS_REG_IER));
    out_str(" AHIT "); out_hex(ufs_reg(UFS_HCI + UFS_REG_AHIT));
    out_char('\n');
    out_str("ufs: UTRLBA "); out_hex((uint64_t)ufs_reg(UFS_HCI + UFS_REG_UTRLBA_H) << 32 |
                                      ufs_reg(UFS_HCI + UFS_REG_UTRLBA_L));
    out_str(" UTRLDBR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTRLDBR));
    out_str(" UTRLRSR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTRLRSR));
    out_str(" UTMRLBA "); out_hex((uint64_t)ufs_reg(UFS_HCI + UFS_REG_UTMRLBA_H) << 32 |
                                   ufs_reg(UFS_HCI + UFS_REG_UTMRLBA_L));
    out_str(" UTMRLDBR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTMRLDBR));
    out_str(" UTMRLRSR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTMRLRSR));
    out_char('\n');
    out_str("ufs: nexus utrl "); out_hex(ufs_vreg(UFS_VENDOR_UTR_NEXUS_TYPE));
    out_str(" utmrl "); out_hex(ufs_vreg(UFS_VENDOR_UTM_NEXUS_TYPE));
    out_str(" force_hcs "); out_hex(ufs_vreg(UFS_VENDOR_FORCE_HCS));
    out_str(" clkstop "); out_hex(ufs_vreg(UFS_VENDOR_CLKSTOP_CTRL));
    out_str(" req_hold "); out_hex(ufs_vreg(UFS_VENDOR_REQ_HOLD_EN));
    out_str(" axi_dma_if "); out_hex(ufs_vreg(UFS_VENDOR_AXI_DMA_IF_CTRL));
    out_str(" IOCC "); out_hex(ufs_reg(UFS_SYSREG + UFS_IOCC));
    out_char('\n');
    if (uic_errors) {
        // Reading a UIC error code acknowledges it, which is how the stock
        // driver clears a latched link-reset indication before issuing commands.
        out_str("ufs: UIC errors");
        for (uint32_t offset = UFS_REG_UECPA; offset <= UFS_REG_UECDME; offset += 4) {
            out_char(' '); out_hex(ufs_reg(UFS_HCI + offset));
        }
        out_char('\n');
    }
}

static void ufs_report_blocks(void) {
    // The UIC error codes are left to ufs_report_host(1): reading them
    // acknowledges whatever the bootloader latched.
    dump("ufs standard HCI", UFS_HCI, 0, UFS_REG_UECPA / 4);
    dump("ufs standard HCI lists", UFS_HCI, UFS_REG_INTR_AGGR,
         (UFS_REG_SPACE - UFS_REG_INTR_AGGR) / 4);
    dump("ufs vendor HCI", UFS_VENDOR, 0, 0x184 / 4);
    dump("ufs vendor AH8", UFS_VENDOR, UFS_VENDOR_AH8_RESET, 4);
    dump("ufs protector", UFS_PROTECTOR, 0, 0x40 / 4);
    dump("ufs protector regions", UFS_PROTECTOR, 0x200, 0x20 / 4);
}

static void ufs_report_abl(void) {
    out_str("ufs: ABL TRD");
    for (unsigned i = 0; i < UFS_UTRD_DWORDS; i++) {
        out_char(' '); out_hex(ufs_slot_word(0, 4 * i));
    }
    out_char('\n');
    out_str("ufs: ABL UCD");
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++) {
        out_char(' '); out_hex(ufs_abl_upiu[i]);
    }
    out_char('\n');
}

static int ufs_uic(uint32_t op, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    uint64_t started = read_counter();
    while (!(ufs_reg(UFS_HCI + UFS_REG_HCS) & UFS_HCS_UIC_READY))
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) return 0;
    ufs_set(UFS_HCI + UFS_REG_IS, UFS_IS_UIC_CMD_COMPL);
    ufs_set(UFS_HCI + UFS_REG_UICARG1, arg1);
    ufs_set(UFS_HCI + UFS_REG_UICARG2, arg2);
    ufs_set(UFS_HCI + UFS_REG_UICARG3, arg3);
    ufs_barrier();
    ufs_set(UFS_HCI + UFS_REG_UICCMD, op);
    started = read_counter();
    while (!(ufs_reg(UFS_HCI + UFS_REG_IS) & UFS_IS_UIC_CMD_COMPL))
        if (ufs_expired(started, 2 * UFS_TIMEOUT_HZ)) return 0;
    uint32_t result = ufs_reg(UFS_HCI + UFS_REG_UICARG2) & 0xff;
    ufs_set(UFS_HCI + UFS_REG_IS, UFS_IS_UIC_CMD_COMPL);
    return !result;
}

static int ufs_dme_get(uint16_t attr, uint32_t *value) {
    if (!ufs_uic(1, (uint32_t)attr << 16, 0, 0))
        return 0;
    *value = ufs_reg(UFS_HCI + UFS_REG_UICARG3);
    return 1;
}

static void ufs_report_link(void) {
    // Two DME reads: the active power mode and the active lane count.
    uint32_t gear = 0, lanes = 0;
    if (!ufs_dme_get(0x1571, &gear) || !ufs_dme_get(0x1580, &lanes)) {
        out_str("ufs: UIC attribute read failed\n");
        return;
    }
    out_str("ufs: UIC power mode "); out_hex(gear);
    out_str(" active RX lanes "); out_dec(lanes);
    out_char('\n');
}

// ---- requests --------------------------------------------------------------

// A request for the read-only chain, in the layout, unit, nexus bit and data
// buffer the ladder's working INQUIRY used.
static struct ufs_attempt ufs_chain(const char *name, const uint8_t cdb[16], uint32_t bytes) {
    struct ufs_attempt a = {.name = name, .data_bytes = bytes, .compact = ufs_compact,
                            .byte_granularity = ufs_byte_granularity, .nexus = ufs_nexus_scsi,
                            .data_from_ucd = ufs_data_from_ucd};
    for (unsigned i = 0; i < 16; i++)
        a.cdb[i] = cdb[i];
    return a;
}

static uint8_t *ufs_data_buffer(uint32_t data_from_ucd) {
    return data_from_ucd ? ufs_ucd + data_from_ucd : ufs_data;
}

static int ufs_ok(const struct ufs_result *r) { return r->completed && !r->ocs && r->answered; }

// Arm `a` in its slot and ring the doorbell. A slot whose doorbell is still set
// from an earlier timeout is refused rather than cleared: the standard clear
// register is only known to work on a request the controller has finished.
static struct ufs_result ufs_send(const struct ufs_attempt *a) {
    struct ufs_result result = {0};
    unsigned slot = a->slot;
    uint64_t ucd = (uint64_t)ufs_ucd;
    int compact = a->compact || a->abl_request;
    uint32_t response_offset = compact ? UFS_ABL_RESPONSE_OFFSET : UFS_STOCK_RESPONSE_OFFSET;
    uint32_t response_length = compact ? UFS_ABL_RESPONSE_LENGTH : UFS_STOCK_RESPONSE_LENGTH;
    result.ocs = UFS_OCS_INVALID;
    if (slot >= UFS_SLOTS || (ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) & (1u << slot))) {
        out_str("ufs: "); out_str(a->name); out_str(": slot "); out_dec(slot);
        out_str(" is not free\n");
        return result;
    }
    // The response area is cleared in every case, so that the answer to the
    // bootloader's own last transfer cannot pass for an answer to this one.
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
        *(volatile uint8_t *)(ucd + response_offset + i) = 0;
    if (a->abl_request == 1) {
        // The bootloader's own descriptor and command UPIU stay as they are;
        // only the command status is preset, so that a completion is visible.
        ufs_slot_put(slot, 8, (ufs_slot_word(slot, 8) & ~UFS_OCS_MASK) | UFS_OCS_INVALID);
    } else {
        struct ufs_request request = {
            .ucd = ucd,
            .scsi = !a->nop,
            .direction = a->data_bytes ? UFS_UTR_DIR_FROM_DEVICE : UFS_UTR_DIR_NONE,
            .response_offset = response_offset,
            .response_length = response_length,
            .prdt_offset = compact ? UFS_ABL_PRDT_OFFSET : UFS_STOCK_PRDT_OFFSET,
            .prdt_entries = a->data_bytes ? 1 : 0,
            .byte_granularity = a->byte_granularity,
        };
        uint32_t dw[UFS_UTRD_DWORDS];
        ufs_trd_fill(dw, &request);
        for (unsigned i = 0; i < UFS_UTRD_DWORDS; i++)
            ufs_slot_put(slot, 4 * i, dw[i]);
        if (a->abl_request == 2) {
            // The bootloader's own command, with this slot's task tag.
            for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
                ufs_ucd[i] = ufs_abl_upiu[i];
            ufs_ucd[3] = (uint8_t)slot;
        } else if (a->nop) {
            ufs_upiu_nop(ufs_ucd, (uint8_t)slot);
        } else {
            ufs_upiu_scsi(ufs_ucd, (uint8_t)slot, a->data_bytes ? UFS_UPIU_FLAG_READ : 0, 0,
                          a->data_bytes, a->cdb);
        }
        if (a->data_bytes) {
            uint8_t *data = ufs_data_buffer(a->data_from_ucd);
            volatile uint32_t *prdt = (volatile uint32_t *)(ucd + request.prdt_offset);
            prdt[0] = (uint32_t)(uint64_t)data;
            prdt[1] = (uint32_t)((uint64_t)data >> 32);
            prdt[2] = 0;
            prdt[3] = a->data_bytes - 1;
            cache_sync((uint64_t)data, a->data_bytes);
        }
    }
    cache_sync(ucd, UFS_STOCK_PRDT_OFFSET + UFS_PRDT_ENTRY_BYTES);
    cache_sync((uint64_t)ufs_list + slot * UFS_UTRD_BYTES, UFS_UTRD_BYTES);
    if (a->nexus >= 0) {
        ufs_vset(UFS_VENDOR_UTR_NEXUS_TYPE,
                 ufs_nexus_xfer(ufs_vreg(UFS_VENDOR_UTR_NEXUS_TYPE), slot, a->nexus));
    }
    ufs_barrier();
    ufs_set(UFS_HCI + UFS_REG_IS, UFS_IS_TRANSFER_COMPL); // a stale completion
    ufs_barrier();
    ufs_set(UFS_HCI + UFS_REG_UTRLDBR, 1u << slot);
    uint64_t started = read_counter();
    uint32_t completion = 0;
    while (!(completion = ufs_reg(UFS_HCI + UFS_REG_IS) & UFS_IS_TRANSFER_COMPL) &&
           (ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) & (1u << slot))) {
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) {
            out_str("ufs: "); out_str(a->name); out_str(" slot "); out_dec(slot);
            out_str(": timeout, UTRLDBR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTRLDBR));
            out_str(" IS "); out_hex(ufs_reg(UFS_HCI + UFS_REG_IS));
            out_str(" HCS "); out_hex(ufs_reg(UFS_HCI + UFS_REG_HCS));
            out_str(" ocs "); out_hex(ufs_trd_ocs(ufs_slot_word(slot, 8)));
            out_str(" nexus "); out_hex(ufs_vreg(UFS_VENDOR_UTR_NEXUS_TYPE));
            out_str(" force_hcs "); out_hex(ufs_vreg(UFS_VENDOR_FORCE_HCS));
            out_str(" clkstop "); out_hex(ufs_vreg(UFS_VENDOR_CLKSTOP_CTRL));
            out_char('\n');
            return result;
        }
    }
    ufs_set(UFS_HCI + UFS_REG_IS, completion & UFS_IS_TRANSFER_COMPL);
    result.completed = 1;
    result.ocs = ufs_trd_ocs(ufs_slot_word(slot, 8));
    uint8_t *rsp = ufs_ucd + response_offset;
    cache_sync((uint64_t)rsp, UFS_UPIU_BYTES);
    uint32_t residual;
    uint8_t status;
    int abl_nop = a->abl_request && ufs_abl_upiu[0] == UFS_UPIU_NOP_OUT;
    result.answered = ufs_response_ok(rsp, a->nop || abl_nop ? UFS_UPIU_NOP_IN : UFS_UPIU_RESPONSE,
                                      a->abl_request == 1 ? ufs_abl_upiu[3] : (uint8_t)slot,
                                      &residual, &status);
    out_str("ufs: "); out_str(a->name); out_str(" slot "); out_dec(slot);
    out_str(": completed, ocs "); out_hex(result.ocs);
    out_str(" rsp");
    for (unsigned i = 0; i < 16; i++) {
        out_char(' '); out_hex(rsp[i]);
    }
    out_str(result.answered ? " ok\n" : " unexpected\n");
    return result;
}

static int ufs_free_slot(unsigned *slot) {
    for (unsigned s = ufs_next_slot; s < UFS_SLOTS; s++) {
        if (ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) & (1u << s))
            continue;
        *slot = s;
        ufs_next_slot = s + 1;
        return 1;
    }
    return 0;
}

static int ufs_try_fresh(struct ufs_attempt a) {
    if (!ufs_free_slot(&a.slot)) {
        out_str("ufs: "); out_str(a.name); out_str(": no free slot\n");
        return 0;
    }
    struct ufs_result r = ufs_send(&a);
    return ufs_ok(&r);
}

// One ladder step: a SCSI command with these settings, in a fresh slot.
static int ufs_try(const char *name, const uint8_t cdb[16], uint32_t bytes, int compact,
                   int byte_granularity, int nexus, uint32_t data_from_ucd) {
    struct ufs_attempt a = {.name = name, .data_bytes = bytes, .compact = compact,
                            .byte_granularity = byte_granularity, .nexus = nexus,
                            .data_from_ucd = data_from_ucd};
    for (unsigned i = 0; i < 16; i++)
        a.cdb[i] = cdb[i];
    return ufs_try_fresh(a);
}

// The standard clear register's polarity on this handset: a zero bit clears its
// slot and ones leave the others alone. Returns whether the doorbell cleared.
static int ufs_release_slot(unsigned slot) {
    if (!(ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) & (1u << slot)))
        return 1;
    if (!(ufs_reg(UFS_HCI + UFS_REG_UTRLRSR) & UFS_LIST_RUN_STOP))
        return 0;
    ufs_set(UFS_HCI + UFS_REG_UTRLCLR, ~(1u << slot));
    ufs_barrier();
    uint64_t started = read_counter();
    while (ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) & (1u << slot))
        if (ufs_expired(started, 10 * UFS_MS_HZ))
            return 0;
    return 1;
}

static void ufs_release_all(void) {
    uint32_t pending = ufs_reg(UFS_HCI + UFS_REG_UTRLDBR);
    if (!pending || !(ufs_reg(UFS_HCI + UFS_REG_UTRLRSR) & UFS_LIST_RUN_STOP))
        return;
    ufs_set(UFS_HCI + UFS_REG_UTRLCLR, 0);
    ufs_barrier();
    ufs_spin(UFS_MS_HZ);
    out_str("ufs: pending doorbells "); out_hex(pending);
    out_str(" -> "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTRLDBR));
    out_char('\n');
}

// ---- the stock driver's settings, one group at a time -----------------------

static void ufs_apply_clocks(void) {
    // exynos_ufs_ctrl_auto_hci_clk(false), exynos_ufs_ctrl_clk(true) and
    // exynos_ufs_gate_clk(false): the clocks run, and the controller may stop
    // them itself instead of being left ungated by the bootloader.
    uint32_t force = ufs_vreg(UFS_VENDOR_FORCE_HCS);
    ufs_vset(UFS_VENDOR_FORCE_HCS, (force & ~UFS_CORECLK_STOP_EN) | UFS_CLK_STOP_CTRL_EN_ALL);
    ufs_vset(UFS_VENDOR_CLKSTOP_CTRL, ufs_vreg(UFS_VENDOR_CLKSTOP_CTRL) & ~UFS_CLK_STOP_ALL);
    out_str("ufs: clocks: force_hcs "); out_hex(force);
    out_str(" -> "); out_hex(ufs_vreg(UFS_VENDOR_FORCE_HCS));
    out_str(", clkstop -> "); out_hex(ufs_vreg(UFS_VENDOR_CLKSTOP_CTRL));
    out_char('\n');
}

static void ufs_apply_host_config(void) {
    // exynos_ufs_config_host, without the parts that need a clock rate or a
    // calibrated PHY, and without its all-ones nexus masks: the ladder sets the
    // nexus bit of the slot it uses, as the stock driver does per request.
    ufs_vset(UFS_VENDOR_DATA_REORDER, UFS_DATA_REORDER_STOCK);
    ufs_vset(UFS_VENDOR_TXPRDT_ENTRY_SIZE, UFS_PRDT_PREFETCH_EN | UFS_PRDT_ENTRY_DWORDS);
    ufs_vset(UFS_VENDOR_RXPRDT_ENTRY_SIZE, UFS_PRDT_ENTRY_DWORDS);
    ufs_vset(UFS_VENDOR_AXIDMA_BURST_LEN, UFS_AXIDMA_WLU_EN | UFS_AXIDMA_BURST_LEN_3);
    ufs_vset(UFS_VENDOR_IOP_ACG_DISABLE, ufs_vreg(UFS_VENDOR_IOP_ACG_DISABLE) & ~UFS_IOP_ACG_DISABLE_EN);
    out_str("ufs: host config applied: txprdt "); out_hex(ufs_vreg(UFS_VENDOR_TXPRDT_ENTRY_SIZE));
    out_str(" rxprdt "); out_hex(ufs_vreg(UFS_VENDOR_RXPRDT_ENTRY_SIZE));
    out_str(" reorder "); out_hex(ufs_vreg(UFS_VENDOR_DATA_REORDER));
    out_str(" axidma "); out_hex(ufs_vreg(UFS_VENDOR_AXIDMA_BURST_LEN));
    out_char('\n');
}

static void ufs_restart_lists(void) {
    // ufshcd_make_hba_operational's shape on the live lists: enable the
    // interrupts, switch interrupt aggregation off, program both list bases and
    // restart the lists.
    ufs_set(UFS_HCI + UFS_REG_IER, ufs_reg(UFS_HCI + UFS_REG_IER) | UFS_IER_STOCK);
    ufs_set(UFS_HCI + UFS_REG_INTR_AGGR, 0);
    ufs_set(UFS_HCI + UFS_REG_UTRLRSR, 0);
    ufs_barrier();
    ufs_spin(UFS_MS_HZ);
    ufs_set(UFS_HCI + UFS_REG_UTRLBA_L, (uint32_t)(uint64_t)ufs_list);
    ufs_set(UFS_HCI + UFS_REG_UTRLBA_H, (uint32_t)((uint64_t)ufs_list >> 32));
    ufs_set(UFS_HCI + UFS_REG_UTMRLBA_L, (uint32_t)(uint64_t)(ufs_list + UFS_TASK_OFFSET));
    ufs_set(UFS_HCI + UFS_REG_UTMRLBA_H, (uint32_t)((uint64_t)(ufs_list + UFS_TASK_OFFSET) >> 32));
    *(volatile uint32_t *)(ufs_list + UFS_TASK_OFFSET) = 0;
    ufs_barrier();
    ufs_set(UFS_HCI + UFS_REG_UTMRLRSR, UFS_LIST_RUN_STOP);
    ufs_set(UFS_HCI + UFS_REG_UTRLRSR, UFS_LIST_RUN_STOP);
    out_str("ufs: lists restarted: UTRLRSR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTRLRSR));
    out_str(" UTMRLRSR "); out_hex(ufs_reg(UFS_HCI + UFS_REG_UTMRLRSR));
    out_str(" UTRLRDY "); out_hex((ufs_reg(UFS_HCI + UFS_REG_HCS) & UFS_HCS_UTRL_READY) != 0);
    out_char('\n');
}

// ---- the ladder ------------------------------------------------------------

// Returns 1 when INQUIRY completed, after setting the descriptor unit and the
// nexus bit the working request used.
static int ufs_ladder(void) {
    static const uint8_t unit_ready[16] = {0};
    static const uint8_t inquiry[16] = {0x12, 0, 0, 0, 36};
    // A and B send the bootloader's own last command again, so it is only
    // replayed when its UPIU is a NOP or a SCSI command that reads or flushes.
    uint32_t abl_expected = (uint32_t)ufs_abl_upiu[12] << 24 | (uint32_t)ufs_abl_upiu[13] << 16 |
                            (uint32_t)ufs_abl_upiu[14] << 8 | ufs_abl_upiu[15];
    int replayable = ufs_replay_safe(ufs_abl_upiu[0], ufs_abl_upiu[16], abl_expected);
    out_str("ufs: ABL command: transaction "); out_hex(ufs_abl_upiu[0]);
    out_str(" opcode "); out_hex(ufs_abl_upiu[16]);
    out_str(" expected bytes "); out_dec(abl_expected);
    out_str(replayable ? ", replayable\n" : ", not replayed: not a read-only command\n");
    int a_done = 0, b_done = 0;
    if (replayable) {
        // A: the request itself, re-armed in its own slot, nothing else touched.
        struct ufs_attempt a = {.name = "A replay-abl", .slot = 0, .abl_request = 1, .nexus = -1};
        struct ufs_result r = ufs_send(&a);
        a_done = r.completed;

        // B: the same request with the one register write the stock driver
        // makes for a SCSI command, its slot's nexus bit.
        unsigned b_slot = 0;
        int b_abl = 1;
        if (!ufs_release_slot(0)) {
            b_slot = 1;
            b_abl = 2;
            out_str("ufs: slot 0 stayed busy, B uses slot 1\n");
        }
        struct ufs_attempt b = {.name = "B replay-nexus-set", .slot = b_slot, .abl_request = b_abl, .nexus = 1};
        r = ufs_send(&b);
        b_done = r.completed;
    }

    // Environment, once the two pure steps are over: acknowledge the latched
    // UIC errors, restore IO coherency if the bootloader left it off, and
    // report the link's power mode.
    ufs_report_host(1);
    uint32_t iocc = ufs_reg(UFS_SYSREG + UFS_IOCC);
    if ((iocc & 3) != 3) {
        ufs_set(UFS_SYSREG + UFS_IOCC, iocc | 3);
        out_str("ufs: IOCC "); out_hex(iocc);
        out_str(" -> "); out_hex(ufs_reg(UFS_SYSREG + UFS_IOCC));
        out_char('\n');
    }
    ufs_report_link();

    // C: neither pure step completed, so add the stock driver's own settings
    // one group at a time and send a command of our own after each.
    int c1 = 0, c2 = 0, c3 = 0;
    if (!a_done && !b_done) {
        ufs_apply_clocks();
        c1 = ufs_try("C1 unit-ready compact dwords nexus-set, clocks", unit_ready, 0, 1, 0, 1, 0);
        if (!c1) {
            ufs_apply_host_config();
            c2 = ufs_try("C2 unit-ready compact dwords nexus-set, host config", unit_ready, 0, 1, 0, 1, 0);
        }
        if (!c1 && !c2) {
            ufs_restart_lists();
            c3 = ufs_try("C3 unit-ready compact dwords nexus-set, lists restarted", unit_ready, 0, 1, 0, 1, 0);
        }
    }

    // D: the requests the storage driver actually needs, each in a fresh slot.
    // The no-data commands come first; INQUIRY then adds the PRDT and a data
    // buffer, so a chain that stops at INQUIRY has a data-path problem, not a
    // transfer-engine one.
    int d1 = ufs_try("D1 unit-ready compact dwords nexus-set", unit_ready, 0, 1, 0, 1, 0);
    int d2 = ufs_try("D2 unit-ready stock dwords nexus-set", unit_ready, 0, 0, 0, 1, 0);
    int d3 = ufs_try("D3 unit-ready stock dwords nexus-clear", unit_ready, 0, 0, 0, 0, 0);
    int d4 = ufs_try("D4 inquiry stock dwords nexus-set", inquiry, 36, 0, 0, 1, 0);
    int d5 = d4 ? 0 : ufs_try("D5 inquiry stock bytes nexus-set", inquiry, 36, 0, 1, 1, 0);
    int d6 = (d4 || d5) ? 0 : ufs_try("D6 inquiry stock dwords nexus-clear", inquiry, 36, 0, 0, 0, 0);
    struct ufs_attempt nop = {.name = "D7 nop compact dwords nexus-clear", .nop = 1, .compact = 1, .nexus = 0};
    int d7 = ufs_try_fresh(nop);
    int d8 = (d4 || d5 || d6) ? 0 :
             ufs_try("D8 inquiry compact dwords nexus-set, data in the UCD", inquiry, 36, 1, 0, 1, 2048);
    out_str("ufs: ladder A "); out_dec(a_done);
    out_str(" B "); out_dec(b_done);
    out_str(" C1 "); out_dec(c1);
    out_str(" C2 "); out_dec(c2);
    out_str(" C3 "); out_dec(c3);
    out_str(" D1 "); out_dec(d1);
    out_str(" D2 "); out_dec(d2);
    out_str(" D3 "); out_dec(d3);
    out_str(" D4 "); out_dec(d4);
    out_str(" D5 "); out_dec(d5);
    out_str(" D6 "); out_dec(d6);
    out_str(" D7 "); out_dec(d7);
    out_str(" D8 "); out_dec(d8);
    out_char('\n');
    if (!d4 && !d5 && !d6 && !d8)
        return 0;
    ufs_compact = !d4 && !d5 && !d6;
    ufs_byte_granularity = !d4 && !d6 && !d8 && d5;
    ufs_nexus_scsi = d4 || d5 || d8;
    ufs_data_from_ucd = ufs_compact ? 2048 : 0;
    return 1;
}

// ---- the read-only chain ---------------------------------------------------

static int ufs_read_capacity(void) {
    static const uint8_t cdb[16] = {0x25};
    if (!ufs_try_fresh(ufs_chain("READ CAPACITY", cdb, 8)))
        return 0;
    const uint8_t *data = ufs_data_buffer(ufs_data_from_ucd);
    if (ufs_be32(data + 4) != UFS_GPT_BLOCK) {
        out_str("ufs: logical block is not 4096 bytes\n");
        return 0;
    }
    ufs_capacity = (uint64_t)ufs_be32(data) + 1;
    out_str("ufs: capacity "); out_dec(ufs_capacity);
    out_str(" native blocks\n");
    return 1;
}

static int ufs_read_blocks(uint64_t lba, uint32_t count) {
    if (!count || count > UFS_BUF_BLOCKS || lba >= ufs_capacity || count > ufs_capacity - lba)
        return 0;
    uint8_t cdb[16] = {0};
    cdb[0] = 0x28; // READ(10)
    cdb[2] = (uint8_t)(lba >> 24);
    cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);
    cdb[5] = (uint8_t)lba;
    cdb[7] = (uint8_t)(count >> 8);
    cdb[8] = (uint8_t)count;
    return ufs_try_fresh(ufs_chain("READ(10)", cdb, count * UFS_GPT_BLOCK));
}

static void ufs_partition_report(const struct ufs_partition *p) {
    out_str("  "); out_str(p->name);
    out_str(" first "); out_dec(p->first_lba);
    out_str(" last "); out_dec(p->last_lba);
    out_char('\n');
}

static int ufs_gpt_report(void) {
    uint8_t *data = ufs_data_buffer(ufs_data_from_ucd);
    if (!ufs_read_blocks(1, 1)) {
        out_str("ufs: GPT header read failed\n");
        return 0;
    }
    uint8_t *header = data;
    uint32_t entries_crc;
    uint32_t count = ufs_gpt_header(header, ufs_capacity, &entries_crc);
    if (!count) {
        out_str("ufs: invalid GPT header\n");
        return 0;
    }
    uint64_t first_usable = ufs_le64(header + 40), last_usable = ufs_le64(header + 48);
    uint32_t blocks = (count + 31) / 32;
    if (!ufs_read_blocks(2, blocks)) {
        out_str("ufs: GPT entries read failed\n");
        return 0;
    }
    if (!ufs_gpt_entries_valid(data, count, entries_crc, first_usable, last_usable)) {
        out_str("ufs: invalid GPT entries\n");
        return 0;
    }
    struct ufs_partition misc = {0};
    int have_misc = 0;
    out_str("ufs: GPT entries "); out_dec(count);
    out_char('\n');
    for (uint32_t i = 0; i < count; i++) {
        struct ufs_partition p;
        int present = ufs_gpt_entry(data + i * UFS_GPT_ENTRY_SIZE,
                                    first_usable, last_usable, &p);
        if (present > 0) {
            ufs_partition_report(&p);
            if (!ufs_strcmp(p.name, "misc")) {
                misc = p;
                have_misc = 1;
            }
        }
    }
    if (!have_misc) {
        out_str("ufs: no misc partition\n");
        return 1; // GPT itself was still read successfully.
    }
    if (!ufs_read_blocks(misc.first_lba, 1)) {
        out_str("ufs: misc read failed\n");
        return 0;
    }
    const uint8_t *avb = data;
    if (ufs_avb_ab_valid(avb)) {
        out_str("ufs: AVB A/B slot A priority "); out_dec(ufs_avb_priority(avb, 0));
        out_str(" tries "); out_dec(ufs_avb_tries(avb, 0));
        out_str(" successful "); out_dec(ufs_avb_successful(avb, 0));
        out_str("; slot B priority "); out_dec(ufs_avb_priority(avb, 1));
        out_str(" tries "); out_dec(ufs_avb_tries(avb, 1));
        out_str(" successful "); out_dec(ufs_avb_successful(avb, 1));
        out_char('\n');
    } else {
        out_str("ufs: misc + 0 has no valid AVB A/B record\n");
    }
    const uint8_t *control = data + 0x800;
    if (!ufs_control_valid(control)) {
        out_str("ufs: misc + 0x800 has no valid bootloader_control\n");
        return 1;
    }
    out_str("ufs: bootloader_control slot A halfword "); out_hex(ufs_control_slot(control, 0));
    out_str(" B halfword "); out_hex(ufs_control_slot(control, 1));
    out_char('\n');
    out_str("ufs: misc and Android A/B record read-only checks complete\n");
    return 1;
}

// ---- entry -----------------------------------------------------------------

static int ufs_open(void) {
    uint32_t version = ufs_reg(UFS_HCI + UFS_REG_VERSION);
    uint32_t hcs = ufs_reg(UFS_HCI + UFS_REG_HCS);
    uint64_t base = (uint64_t)ufs_reg(UFS_HCI + UFS_REG_UTRLBA_H) << 32 |
                    ufs_reg(UFS_HCI + UFS_REG_UTRLBA_L);
    out_str("ufs: version "); out_hex(version);
    out_str(" HCS "); out_hex(hcs);
    out_str(" UTRLBA "); out_hex(base);
    out_char('\n');
    if (version != 0x300 || !(ufs_reg(UFS_HCI + UFS_REG_HCE) & UFS_HCE_ENABLE) ||
        (hcs & UFS_HCS_READY) != UFS_HCS_READY || !base || ufs_reg(UFS_HCI + UFS_REG_UTRLDBR) ||
        !(ufs_reg(UFS_HCI + UFS_REG_UTRLRSR) & UFS_LIST_RUN_STOP)) {
        out_str("ufs: unexpected host state\n");
        ufs_report_host(1);
        ufs_report_blocks();
        return 0;
    }
    ufs_list = (uint8_t *)base;
    // The command descriptor the bootloader's own last transfer request used.
    ufs_ucd = (uint8_t *)((uint64_t)ufs_slot_word(0, 16) | (uint64_t)ufs_slot_word(0, 20) << 32);
    ufs_data = ufs_list + UFS_DATA_OFFSET;
    if (!ufs_ucd) {
        out_str("ufs: the bootloader left no command descriptor\n");
        return 0;
    }
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
        ufs_abl_upiu[i] = ufs_ucd[i];
    ufs_report_host(0);
    ufs_report_abl();
    ufs_report_blocks();
    return 1;
}

static int ufs_probe(void) {
    out_str("ufs: starting bounded read-only probe\n");
    if (!ufs_open()) {
        out_str("ufs: host open failed\n");
        return 0;
    }
    int ok = ufs_ladder();
    if (ok && !ufs_read_capacity()) {
        out_str("ufs: READ CAPACITY failed\n");
        ok = 0;
    }
    if (ok && !ufs_gpt_report()) {
        out_str("ufs: GPT report failed\n");
        ok = 0;
    }
    ufs_release_all();
    out_str(ok ? "ufs: read-only checks complete\n" : "ufs: no read-only chain; see the steps above\n");
    return ok;
}
