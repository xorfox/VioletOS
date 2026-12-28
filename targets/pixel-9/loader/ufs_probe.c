// Bounded, read-only UFSHCI 3.0 probe for the Pixel 9. The bootloader leaves
// the link active. Only INQUIRY, READ CAPACITY and READ(10) are sent: there is
// no write, flush, format, partition modification or device configuration CDB.
#include "ufs_gpt.h"

#define UFS_HCI 0x13200000ul
#define UFS_BUF_BLOCKS 8u
#define UFS_DMA_BYTES (4096u + UFS_BUF_BLOCKS * UFS_GPT_BLOCK)
#define UFS_UCD 1024u
#define UFS_RESPONSE (UFS_UCD + 512u)
#define UFS_PRDT (UFS_UCD + 1024u)
#define UFS_DATA 4096u
#define UFS_TIMEOUT_HZ 24576000ull

// Use ABL's own idle transfer-list handoff window for this standalone probe.
// It is the address the controller already used before the OS took over.
static uint8_t *ufs_dma, *ufs_ucd;
static uint64_t ufs_capacity;
static int ufs_usable;

static uint32_t ufs_reg(uint64_t address) {
    return *(volatile uint32_t *)address;
}
static void ufs_set(uint64_t address, uint32_t value) {
    *(volatile uint32_t *)address = value;
}
static uint8_t *ufs_ptr(uint32_t offset) {
    return offset < UFS_UCD ? ufs_dma + offset : ufs_ucd + (offset - UFS_UCD);
}
static uint32_t ufs_word(uint32_t offset) {
    return *(volatile uint32_t *)ufs_ptr(offset);
}
static void ufs_put(uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)ufs_ptr(offset) = value;
}
static uint64_t ufs_pa(uint32_t offset) {
    return (uint64_t)ufs_ptr(offset);
}
static void ufs_barrier(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}
static void ufs_sync(void) {
    cache_sync((uint64_t)ufs_dma, 32);
    cache_sync((uint64_t)ufs_ucd, UFS_DMA_BYTES - UFS_UCD);
}
static int ufs_expired(uint64_t started, uint64_t ticks) {
    return read_counter() - started > ticks;
}

static int ufs_uic(uint32_t op, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    uint64_t started = read_counter();
    while (!(ufs_reg(UFS_HCI + 0x30) & (1u << 3)))
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) return 0;
    ufs_set(UFS_HCI + 0x20, 1u << 10);
    ufs_set(UFS_HCI + 0x94, arg1);
    ufs_set(UFS_HCI + 0x98, arg2);
    ufs_set(UFS_HCI + 0x9c, arg3);
    ufs_barrier();
    ufs_set(UFS_HCI + 0x90, op);
    started = read_counter();
    while (!(ufs_reg(UFS_HCI + 0x20) & (1u << 10)))
        if (ufs_expired(started, 2 * UFS_TIMEOUT_HZ)) return 0;
    uint32_t result = ufs_reg(UFS_HCI + 0x98) & 0xff;
    ufs_set(UFS_HCI + 0x20, 1u << 10);
    return !result;
}

static int ufs_dme_get(uint16_t attr, uint32_t *value) {
    if (!ufs_uic(1, (uint32_t)attr << 16, 0, 0)) return 0;
    *value = ufs_reg(UFS_HCI + 0x9c);
    return 1;
}

static int ufs_dme_set(uint16_t attr, uint32_t value) {
    return ufs_uic(2, (uint32_t)attr << 16, 0, value);
}

static int ufs_full_reinit(void) {
    // Complete Exynos host/device reset, with the calibrated PHY left in
    // place. This is the only remaining way to repair a stale transfer engine.
    ufs_set(0x13201170ul, 0);
    uint64_t started = read_counter();
    while (read_counter() - started < 5 * 24) {} // about 5 us at 24.576 MHz
    ufs_set(0x13201170ul, 1);
    ufs_set(0x13201150ul, 3);
    started = read_counter();
    while (ufs_reg(0x13201150ul))
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) return 0;
    out_str("ufs: host/device reset complete\n");
    ufs_set(UFS_HCI + 0x34, 0);
    started = read_counter();
    while (ufs_reg(UFS_HCI + 0x34) & 1)
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) return 0;
    ufs_set(UFS_HCI + 0x34, 1);
    started = read_counter();
    while (!(ufs_reg(UFS_HCI + 0x34) & 1))
        if (ufs_expired(started, UFS_TIMEOUT_HZ)) return 0;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (ufs_uic(0x16, 0, 0, 0) && (ufs_reg(UFS_HCI + 0x30) & 1)) {
            out_str("ufs: link restored\n");
            return 1;
        }
        started = read_counter();
        while (read_counter() - started < UFS_TIMEOUT_HZ / 10) {}
    }
    return 0;
}

static int ufs_transact(uint8_t transaction, uint8_t expected,
                        const uint8_t cdb[16], uint32_t bytes, int to_device) {
    if (!ufs_usable || bytes > UFS_BUF_BLOCKS * UFS_GPT_BLOCK || ufs_reg(UFS_HCI + 0x58))
        return 0;
    uint32_t direction = !bytes ? 0 : to_device ? 1 : 2;
    uint32_t flags = (uint32_t[]){0, 0x20, 0x40}[direction];
    const uint32_t trd = 32; // tag 1; tag 0 is reserved by ABL on this handoff
    const uint32_t tag = 1;
    uint32_t response_at = transaction ? UFS_UCD + 512 : UFS_UCD + 32;
    for (uint32_t off = 0; off < 32; off += 4) {
        ufs_put(trd + off, 0);
        ufs_put(UFS_UCD + off, 0);
        ufs_put(response_at + off, 0);
    }
    ufs_put(trd, (1u << 28) | (direction << 25) | (1u << 24));
    ufs_put(trd + 8, 15);
    ufs_put(trd + 16, (uint32_t)ufs_pa(UFS_UCD));
    ufs_put(trd + 20, (uint32_t)(ufs_pa(UFS_UCD) >> 32));
    // Match ABL's NOP exactly: 32-byte response at offset 8 dwords and no
    // PRDT. SCSI responses use 512 bytes. Exynos PRDT itself is byte-granular.
    if (!transaction) {
        ufs_put(trd + 24, 0x00080008);
        ufs_put(trd + 28, 0);
    } else {
        ufs_put(trd + 24, (512u << 16) | 512u);
        ufs_put(trd + 28, bytes ? (1024u << 16) | 16u : 0u);
    }
    uint8_t *request = ufs_ptr(UFS_UCD);
    request[0] = transaction;
    request[1] = (uint8_t)flags;
    request[2] = 0; // main LUN 0
    request[3] = (uint8_t)tag;
    for (unsigned i = 0; i < 16; i++) request[16 + i] = cdb[i];
    ufs_put(UFS_UCD + 12, __builtin_bswap32(bytes));
    if (bytes) {
        ufs_put(UFS_PRDT, (uint32_t)ufs_pa(UFS_DATA));
        ufs_put(UFS_PRDT + 4, (uint32_t)(ufs_pa(UFS_DATA) >> 32));
        ufs_put(UFS_PRDT + 8, 0);
        ufs_put(UFS_PRDT + 12, bytes - 1);
    }
    ufs_sync();
    if (!transaction) {
        out_str("ufs: new TRD");
        for (uint32_t off = 0; off < 32; off += 4)
            out_str(" "), out_hex(ufs_word(trd + off));
        out_char('\n');
        out_str("ufs: new UPIU");
        for (uint32_t off = UFS_UCD; off < UFS_UCD + 32; off += 4)
            out_str(" "), out_hex(ufs_word(off));
        out_char('\n');
    }
    ufs_set(UFS_HCI + 0x20, 1); // clear any stale transfer completion
    ufs_set(UFS_HCI + 0x58, 1u << tag);
    uint64_t started = read_counter();
    uint32_t completion = 0;
    while (!(completion = ufs_reg(UFS_HCI + 0x20) & 1) && (ufs_reg(UFS_HCI + 0x58) & (1u << tag))) {
        if (ufs_expired(started, 2 * UFS_TIMEOUT_HZ)) {
            ufs_usable = 0;
            out_str("ufs: command timeout, UTRLDBR "); out_hex(ufs_reg(UFS_HCI + 0x58));
            out_str(" IS "); out_hex(ufs_reg(UFS_HCI + 0x20));
            out_str(" descriptor status "); out_hex(ufs_word(trd + 8)); out_char('\n');
            out_str("ufs: HCS "); out_hex(ufs_reg(UFS_HCI + 0x30));
            out_str(" CAP "); out_hex(ufs_reg(UFS_HCI));
            out_str(" UTRLCLR "); out_hex(ufs_reg(UFS_HCI + 0x5c)); out_char('\n');
            out_str("ufs: UIC errors ");
            for (uint32_t off = 0x38; off <= 0x48; off += 4) {
                out_str(" "); out_hex(ufs_reg(UFS_HCI + off));
            }
            out_char('\n');
            out_str("ufs: vendor DMA/errors ");
            for (uint32_t off = 0x40; off <= 0x6c; off += 4) {
                if (off == 0x50 || off == 0x64) continue;
                out_str(" "); out_hex(ufs_reg(0x13201100ul + off));
            }
            for (uint32_t off = 0x78; off <= 0x88; off += 4)
                out_str(" "), out_hex(ufs_reg(0x13201100ul + off));
            out_char('\n');
            return 0;
        }
    }
    // Completion is either the interrupt-status bit or the doorbell clearing.
    // UTRLRSR staying one only means the list remains enabled.
    ufs_set(UFS_HCI + 0x20, completion & 1);
    ufs_sync();
    uint32_t status = ufs_word(trd + 8), response = ufs_word(response_at);
    uint32_t response_flags = ufs_word(response_at + 4), residual = ufs_word(response_at + 12);
    if ((status & 15) || (response & 0xff) != expected || (response_flags & 0xffff0000u) || residual) {
        out_str("ufs: command status "); out_hex(status);
        out_str(" response "); out_hex(response);
        out_str(" flags "); out_hex(response_flags);
        out_str(" residual "); out_hex(residual); out_char('\n');
        return 0;
    }
    return 1;
}

static int ufs_command(const uint8_t cdb[16], uint32_t bytes, int to_device) {
    return ufs_transact(1, 0x21, cdb, bytes, to_device);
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
    return ufs_command(cdb, count * UFS_GPT_BLOCK, 0);
}

static int ufs_open(void) {
    ufs_usable = 1;
    // Stock ufs-iocc: read and write shareable, not an S2MPU bypass.
    uint32_t iocc = ufs_reg(0x13020710ul);
    if ((iocc & 3) != 3) ufs_set(0x13020710ul, iocc | 3);
    out_str("ufs: IOCC "); out_hex(iocc);
    out_str(" -> "); out_hex(ufs_reg(0x13020710ul)); out_char('\n');
    if (ufs_reg(UFS_HCI + 8) != 0x300 || !(ufs_reg(UFS_HCI + 0x34) & 1) ||
        (ufs_reg(UFS_HCI + 0x30) & 0x0e) != 0x0e || ufs_reg(UFS_HCI + 0x58)) {
        out_str("ufs: unexpected host state\n");
        return 0;
    }
    // Stop ABL's request list before replacing its base address. Starting a
    // new list while the old one is running leaves the controller unable to
    // complete the new descriptor.
    ufs_set(UFS_HCI + 0x60, 0);
    ufs_barrier();
    if (ufs_reg(UFS_HCI + 0x60) & 1) {
        out_str("ufs: request list is busy\n");
        return 0;
    }
    uint32_t previous_base = ufs_reg(UFS_HCI + 0x50);
    out_str("ufs: ABL UTRLBA "); out_hex(previous_base); out_char('\n');
    if (!previous_base) return 0;
    ufs_dma = (uint8_t *)(uint64_t)previous_base;
    out_str("ufs: ABL TRD");
    for (uint32_t off = 0; off < 32; off += 4)
        out_str(" "), out_hex(ufs_word(off));
    out_char('\n');
    ufs_ucd = (uint8_t *)((uint64_t)ufs_word(16) | (uint64_t)ufs_word(20) << 32);
    if (!ufs_ucd) return 0;
    out_str("ufs: ABL UCD");
    for (uint32_t off = UFS_UCD; off < UFS_UCD + 32; off += 4)
        out_str(" "), out_hex(ufs_word(off));
    out_char('\n');
    if (!ufs_full_reinit()) {
        out_str("ufs: full host/device reinit failed\n");
        return 0;
    }
    ufs_set(UFS_HCI + 0x50, (uint32_t)ufs_pa(0));
    ufs_set(UFS_HCI + 0x54, (uint32_t)(ufs_pa(0) >> 32));
    // ufshcd_make_hba_operational also supplies and enables UTMRL. Keep its
    // descriptor in the unused second page of ABL's list allocation.
    uint32_t task = (uint32_t)(uint64_t)(ufs_dma + 0x1000);
    ufs_set(UFS_HCI + 0x70, task);
    ufs_set(UFS_HCI + 0x74, 0);
    *(volatile uint32_t *)(ufs_dma + 0x1000) = 0;
    ufs_barrier();
    ufs_set(UFS_HCI + 0x80, 1);
    ufs_set(UFS_HCI + 0x60, 1);
    // ABL leaves tag zero masked out. Enable every transfer/task slot as
    // exynos_ufs_post_link does before issuing new commands.
    ufs_set(0x13201140ul, 0xffffffffu);
    ufs_set(0x13201144ul, 0xffu);
    out_str("ufs: UTRLBA "); out_hex(ufs_reg(UFS_HCI + 0x50));
    out_str(" descriptor "); out_hex(ufs_pa(0));
    out_str(" UCD "); out_hex(ufs_pa(UFS_UCD)); out_char('\n');
    // Match ufshcd_link_startup: clear the latched LINERESET indication once
    // before issuing UTP commands. The read itself acknowledges UECPA.
    (void)ufs_reg(UFS_HCI + 0x38);
    // Ungate the transfer engine (exynos_ufs_setup_clocks): UIC can respond
    // while this engine is stopped, but UTRD completion never arrives.
    uint32_t clkstop = ufs_reg(0x132011b0ul);
    if (clkstop & 0x1f) ufs_set(0x132011b0ul, clkstop & ~0x1fu);
    uint32_t misc = ufs_reg(0x132011b4ul);
    ufs_set(0x132011b4ul, (misc & ~0xf0u) | 0x10u);
    out_str("ufs: clocks "); out_hex(clkstop);
    out_str(" / "); out_hex(misc);
    out_str(" -> "); out_hex(ufs_reg(0x132011b0ul));
    out_str(" / "); out_hex(ufs_reg(0x132011b4ul)); out_char('\n');
    uint32_t gear = 0, lanes = 0;
    if (!ufs_dme_get(0x1571, &gear) || !ufs_dme_get(0x1580, &lanes)) {
        out_str("ufs: UIC attribute read failed\n");
        return 0;
    }
    out_str("ufs: UIC power mode "); out_hex(gear);
    out_str(" active RX lanes "); out_dec(lanes); out_char('\n');
    if (gear != 0x11 || lanes != 2) {
        static const uint16_t attrs[] = {0x1583, 0x1580, 0x1584, 0x1568, 0x1560, 0x1569, 0x156a, 0x1571};
        static const uint32_t values[] = {4, 2, 1, 4, 2, 1, 2, 0x11};
        for (unsigned i = 0; i < 8; i++)
            if (!ufs_dme_set(attrs[i], values[i])) {
                out_str("ufs: power mode restore failed\n");
                return 0;
            }
        out_str("ufs: restored HS-G4, two lanes, series B\n");
    }
    // NOP and SCSI use different Exynos nexus types. Test the operation the
    // storage driver actually needs rather than treating NOP as a gate.
    uint8_t inquiry[16] = {0};
    inquiry[0] = 0x12;
    inquiry[4] = 36;
    if (!ufs_command(inquiry, 36, 0)) {
        out_str("ufs: INQUIRY failed\n");
        return 0;
    }
    out_str("ufs: standard INQUIRY ok\n");
    uint8_t capacity[16] = {0};
    capacity[0] = 0x25;
    if (!ufs_command(capacity, 8, 0))
        return 0;
    if (__builtin_bswap32(ufs_word(UFS_DATA + 4)) != UFS_GPT_BLOCK) {
        out_str("ufs: logical block is not 4096 bytes\n");
        return 0;
    }
    ufs_capacity = (uint64_t)__builtin_bswap32(ufs_word(UFS_DATA)) + 1;
    out_str("ufs: capacity "); out_dec(ufs_capacity); out_str(" native blocks\n");
    return 1;
}

static void ufs_partition_report(const struct ufs_partition *p) {
    out_str("  "); out_str(p->name);
    out_str(" first "); out_dec(p->first_lba);
    out_str(" last "); out_dec(p->last_lba); out_char('\n');
}

static int ufs_gpt_report(void) {
    if (!ufs_read_blocks(1, 1)) {
        out_str("ufs: GPT header read failed\n");
        return 0;
    }
    uint8_t *header = ufs_ptr(UFS_DATA);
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
    if (!ufs_gpt_entries_valid(ufs_ptr(UFS_DATA), count, entries_crc, first_usable, last_usable)) {
        out_str("ufs: invalid GPT entries\n");
        return 0;
    }
    struct ufs_partition misc = {0};
    int have_misc = 0;
    out_str("ufs: GPT entries "); out_dec(count); out_char('\n');
    for (uint32_t i = 0; i < count; i++) {
        struct ufs_partition p;
        int present = ufs_gpt_entry(ufs_ptr(UFS_DATA) + i * UFS_GPT_ENTRY_SIZE,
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
    const uint8_t *avb = ufs_ptr(UFS_DATA);
    if (ufs_avb_ab_valid(avb)) {
        out_str("ufs: AVB A/B slot A priority "); out_dec(ufs_avb_priority(avb, 0));
        out_str(" tries "); out_dec(ufs_avb_tries(avb, 0));
        out_str(" successful "); out_dec(ufs_avb_successful(avb, 0));
        out_str("; slot B priority "); out_dec(ufs_avb_priority(avb, 1));
        out_str(" tries "); out_dec(ufs_avb_tries(avb, 1));
        out_str(" successful "); out_dec(ufs_avb_successful(avb, 1)); out_char('\n');
    } else {
        out_str("ufs: misc + 0 has no valid AVB A/B record\n");
    }
    const uint8_t *control = ufs_ptr(UFS_DATA) + 0x800;
    if (!ufs_control_valid(control)) {
        out_str("ufs: misc + 0x800 has no valid bootloader_control\n");
        return 1;
    }
    out_str("ufs: bootloader_control slot A halfword ");
    out_hex(ufs_control_slot(control, 0));
    out_str(" B halfword "); out_hex(ufs_control_slot(control, 1)); out_char('\n');
    out_str("ufs: misc and Android A/B record read-only checks complete\n");
    return 1;
}

static int ufs_probe(void) {
    out_str("ufs: starting bounded read-only probe\n");
    if (!ufs_open()) {
        out_str("ufs: host open failed\n");
        return 0;
    }
    if (!ufs_gpt_report()) {
        out_str("ufs: GPT report failed\n");
        return 0;
    }
    return 1;
}
