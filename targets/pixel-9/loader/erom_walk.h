// The chip's core table, walked the way nciutils.c's nci_scan walks it.
//
// No hardware access here: the caller supplies a reader, so the host test runs
// this file as it is and the loader's version supplies one that moves the BAR0
// window. The walk only ever reads the EROM1, EROM2 and OOBR regions the chip's
// own EromPtrOffset describes, and it is bounded, so a malformed table cannot
// run away into unmapped address space - a read there never completes.
#ifndef TOKAY_EROM_WALK_H
#define TOKAY_EROM_WALK_H

#include <stdint.h>

// A reader for one 32-bit backplane word. Returns 0 on success.
typedef int (*erom_read_fn)(void *context, uint32_t address, uint32_t *value);

#define EROM_ID_ENDMARKER      0xffffffffu
#define EROM_NODEPTR_MASK      0xfffffff8u
#define EROM_COREINFOPTR_MASK  0x00001fffu
#define EROM_CORETYPE_SHIFT    27
#define EROM_MI_SHIFT          26
#define EROM_NADDR_SHIFT       24
#define EROM_WORDOFFSET_SHIFT  28
#define EROM_COREID_MASK       0x00000fffu
#define EROM_IFACECNT_SHIFT    12
#define EROM_VENDOR_BRCM       0x00000800u
#define EROM_DMPCTRL_OFFSET    8u
#define EROM_SLAVE_64BIT       0x00000020u
#define EROM_SLAVE_BOUND       0x00000040u
#define EROM_ARM_CA7           0x00000847u
#define EROM_ARM_CR4           0x0000083eu
#define EROM_MAX_CORES         32u
#define EROM_MAX_SPAN          0x4000u
// nciutils.c: the OOBR's cores start OOBR_CORE0_OFFSET into it, their
// information block is OOBR_COREINFO_OFFSET into each entry, and each entry is
// OOBR_CORE_SIZE long.
#define EROM_OOBR_CORE0_OFFSET    0x100u
#define EROM_OOBR_COREINFO_OFFSET 0x40u
#define EROM_OOBR_CORE_SIZE       0x80u

#define EROM_MAX_IFACES 8u

typedef struct {
    uint32_t node_ptr;  // iface_desc_0 & ~7: where the wrapper's registers are
    uint8_t node_type;  // 0 = Booker, 1 = IDM/NIC400
    uint8_t master;     // a master interface carries no address regions
    uint8_t bpid;       // bits 23:20 of iface_desc_1
} erom_iface_t;

typedef struct {
    uint32_t id;        // the core id, with the Broadcom vendor bit when the EROM's is small
    uint32_t info;      // the core information block's backplane address
    uint32_t dmpctrl;   // its DMP control register: info + 8
    unsigned ifaces;    // the interface descriptors that follow in EROM2
    erom_iface_t iface[EROM_MAX_IFACES];
} erom_core_t;

// Walk EROM2 from the pointer chipcommon's EromPtrOffset gives. Returns the
// number of cores recorded; `stopped` is 1 when the walk reached the table's end,
// 2 when a read failed or the walk hit its own bound. A truncated table therefore
// still yields the cores that came before the gap.
static inline unsigned erom_walk(erom_read_fn read, void *context, uint32_t erom_ptr,
                                 erom_core_t *cores, unsigned max_cores, int *stopped) {
    const uint32_t erom2 = erom_ptr & EROM_NODEPTR_MASK;
    const uint32_t erom1 = erom2 & ~0xfffu;
    const uint32_t oobr = erom2 & ~0x1fffu;
    unsigned found = 0;
    uint32_t at = erom2;
    if (stopped) *stopped = 0;
    for (unsigned core = 0; core < EROM_MAX_CORES && at < erom2 + EROM_MAX_SPAN; core++) {
        uint32_t d0 = 0, d1 = 0, info = 0, iface_cfg = 0;
        if (read(context, at, &d0)) { if (stopped) *stopped = 2; return found; }
        if (d0 == EROM_ID_ENDMARKER) { if (stopped) *stopped = 1; return found; }
        if (read(context, at + 4u, &d1)) { if (stopped) *stopped = 2; return found; }
        const uint32_t base = ((d1 >> EROM_CORETYPE_SHIFT) & 1u) ? erom1 + (d1 & EROM_COREINFOPTR_MASK)
                                                                 : oobr + (d1 & EROM_COREINFOPTR_MASK);
        if (read(context, base, &info)) { if (stopped) *stopped = 2; return found; }
        if (read(context, base + 4u, &iface_cfg)) { if (stopped) *stopped = 2; return found; }
        uint32_t id = info & EROM_COREID_MASK;
        if (id < 0xffu) id |= EROM_VENDOR_BRCM;
        const unsigned ifaces = (iface_cfg >> EROM_IFACECNT_SHIFT) & 0xfu;
        erom_core_t *entry = found < max_cores ? &cores[found] : 0;
        if (entry) {
            entry->id = id;
            entry->info = base;
            entry->dmpctrl = base + EROM_DMPCTRL_OFFSET;
            entry->ifaces = ifaces;
            found++;
        }
        uint32_t wordoffset = 0;
        for (unsigned i = 0; i < ifaces; i++) {
            uint32_t i0 = 0, i1 = 0;
            if (read(context, at, &i0)) { if (stopped) *stopped = 2; return found; }
            if (read(context, at + 4u, &i1)) { if (stopped) *stopped = 2; return found; }
            at += 8u;
            wordoffset = (i1 >> EROM_WORDOFFSET_SHIFT) & 0xfu;
            const int master = (i1 >> EROM_MI_SHIFT) & 1u;
            if (entry && i < EROM_MAX_IFACES) {
                entry->iface[i].node_ptr = i0 & EROM_NODEPTR_MASK;
                entry->iface[i].node_type = i0 & 0x7u;
                entry->iface[i].master = (uint8_t)master;
                entry->iface[i].bpid = (uint8_t)((i1 >> 20) & 0xfu);
            }
            if (!master) {
                // nci_save_iface1_reg: the region count is one less than the real
                // one, so it is incremented when the word offset is above one, or
                // when it is zero and the next word is not the end marker.
                unsigned regions = (i1 >> EROM_NADDR_SHIFT) & 3u;
                if (wordoffset > 1u) {
                    regions++;
                } else if (wordoffset == 0u) {
                    uint32_t next = 0;
                    if (read(context, at, &next)) { if (stopped) *stopped = 2; return found; }
                    if (next != EROM_ID_ENDMARKER) regions++;
                }
                for (unsigned r = 0; r < regions; r++) {
                    uint32_t adesc = 0;
                    if (read(context, at, &adesc)) { if (stopped) *stopped = 2; return found; }
                    at += 4u;
                    if (adesc & EROM_SLAVE_64BIT) at += 12u;
                    else if (adesc & EROM_SLAVE_BOUND) at += 4u;
                }
            }
        }
        if (wordoffset == 0u) { if (stopped) *stopped = 1; return found; }
    }
    if (stopped) *stopped = 2;
    return found;
}

// The cores the OOBR holds. On this chip they are the ones that matter: its
// EROM1 lists only the peripheral cores (DAP, ACPHY, PMU, SRCB, SDTC, SPMI, the
// OOBR itself, SR, the SerDes, CCI-400), and chipcommon and the ARM core are
// here. Their information block is at
// OOBR + OOBR_CORE0_OFFSET + OOBR_COREINFO_OFFSET + n * OOBR_CORE_SIZE, and the
// walk stops below EROM1's base - which is where the OOBR ends - or at the
// first all-ones word.
static inline unsigned erom_oobr_cores(erom_read_fn read, void *context, uint32_t erom_ptr,
                                       erom_core_t *cores, unsigned max_cores) {
    const uint32_t erom2 = erom_ptr & EROM_NODEPTR_MASK;
    const uint32_t oobr = erom2 & ~0x1fffu;
    const uint32_t limit = erom2 & ~0xfffu;
    unsigned found = 0;
    for (uint32_t at = oobr + EROM_OOBR_CORE0_OFFSET + EROM_OOBR_COREINFO_OFFSET;
         at + 8u <= limit && found < max_cores; at += EROM_OOBR_CORE_SIZE) {
        uint32_t info = 0, iface_cfg = 0;
        if (read(context, at, &info)) break;
        // An unpopulated slot reads as zero or as all ones; the walk stops there
        // rather than inventing cores from whatever follows.
        if (info == EROM_ID_ENDMARKER || info == 0u) break;
        if (read(context, at + 4u, &iface_cfg)) break;
        uint32_t id = info & EROM_COREID_MASK;
        if (id < 0xffu) id |= EROM_VENDOR_BRCM;
        cores[found].id = id;
        cores[found].info = at;
        cores[found].dmpctrl = at + EROM_DMPCTRL_OFFSET;
        cores[found].ifaces = (iface_cfg >> EROM_IFACECNT_SHIFT) & 0xfu;
        for (unsigned i = 0; i < EROM_MAX_IFACES; i++) {
            cores[found].iface[i].node_ptr = 0;
            cores[found].iface[i].node_type = 0;
            cores[found].iface[i].master = 0;
            cores[found].iface[i].bpid = 0;
        }
        found++;
    }
    return found;
}

// The ARM core's DMP control register, or 0 when the table holds no ARM core.
static inline uint32_t erom_arm_dmpctrl(erom_read_fn read, void *context, uint32_t erom_ptr,
                                        unsigned *cores) {
    erom_core_t table[EROM_MAX_CORES];
    const unsigned found = erom_walk(read, context, erom_ptr, table, EROM_MAX_CORES, 0);
    if (cores) *cores = found;
    for (unsigned i = 0; i < found && i < EROM_MAX_CORES; i++)
        if (table[i].id == EROM_ARM_CA7 || table[i].id == EROM_ARM_CR4) return table[i].dmpctrl;
    // A table whose EROM2 stops early still names the ARM in the OOBR.
    const unsigned oobr = erom_oobr_cores(read, context, erom_ptr, table, EROM_MAX_CORES);
    for (unsigned i = 0; i < oobr && i < EROM_MAX_CORES; i++)
        if (table[i].id == EROM_ARM_CA7 || table[i].id == EROM_ARM_CR4) return table[i].dmpctrl;
    return 0;
}

#endif
