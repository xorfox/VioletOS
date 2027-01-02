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

typedef struct {
    uint32_t id;        // the core id, with the Broadcom vendor bit when the EROM's is small
    uint32_t info;      // the core information block's backplane address
    uint32_t dmpctrl;   // its DMP control register: info + 8
    unsigned ifaces;    // the interface descriptors that follow in EROM2
} erom_core_t;

// Walk EROM2 from the pointer chipcommon's EromPtrOffset gives. Returns the
// number of cores recorded, or 0 when a read failed. `stopped` says whether the
// walk reached the table's end marker or its last core.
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
        if (read(context, at, &d0)) return 0;
        if (d0 == EROM_ID_ENDMARKER) { if (stopped) *stopped = 1; break; }
        if (read(context, at + 4u, &d1)) return 0;
        const uint32_t base = ((d1 >> EROM_CORETYPE_SHIFT) & 1u) ? erom1 + (d1 & EROM_COREINFOPTR_MASK)
                                                                 : oobr + (d1 & EROM_COREINFOPTR_MASK);
        if (read(context, base, &info)) return 0;
        if (read(context, base + 4u, &iface_cfg)) return 0;
        uint32_t id = info & EROM_COREID_MASK;
        if (id < 0xffu) id |= EROM_VENDOR_BRCM;
        if (found < max_cores) {
            cores[found].id = id;
            cores[found].info = base;
            cores[found].dmpctrl = base + EROM_DMPCTRL_OFFSET;
            cores[found].ifaces = (iface_cfg >> EROM_IFACECNT_SHIFT) & 0xfu;
            found++;
        }
        uint32_t wordoffset = 0;
        const unsigned ifaces = (iface_cfg >> EROM_IFACECNT_SHIFT) & 0xfu;
        for (unsigned i = 0; i < ifaces; i++) {
            uint32_t i1 = 0;
            if (read(context, at + 4u, &i1)) return 0;
            at += 8u;
            wordoffset = (i1 >> EROM_WORDOFFSET_SHIFT) & 0xfu;
            if (!((i1 >> EROM_MI_SHIFT) & 1u)) {
                const unsigned regions = (i1 >> EROM_NADDR_SHIFT) & 3u;
                for (unsigned r = 0; r < regions; r++) {
                    uint32_t adesc = 0;
                    if (read(context, at, &adesc)) return 0;
                    at += 4u;
                    if (adesc & EROM_SLAVE_64BIT) at += 12u;
                    else if (adesc & EROM_SLAVE_BOUND) at += 4u;
                }
            }
        }
        if (wordoffset == 0u) { if (stopped) *stopped = 1; break; }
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
    return 0;
}

#endif
