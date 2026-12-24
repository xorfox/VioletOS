// Provisional Pixel 9 seL4 placement, checked against the live FDT. Pure
// arithmetic shared by stage.c and the host test; no hardware access.
#ifndef TOKAY_LAYOUT_H
#define TOKAY_LAYOUT_H

#include <stdint.h>

#ifdef TOKAY_QEMU
// Reuse the qemu64 kernel and Supervisor layout. The loader itself is staged
// at 0x44000000 by the generated qemu64.json; /apps stays at 0x4a000000.
#define TOKAY_KERNEL_RAM_BASE 0x40000000ul
#define TOKAY_INITFS_OFFSET   0x0a000000ul
#else
#define TOKAY_KERNEL_RAM_BASE 0xa0000000ul
#define TOKAY_INITFS_OFFSET   0x00800000ul
#endif
#define TOKAY_KERNEL_RAM_SIZE 0x10000000ul  // 256 MiB, unconfirmed until 1.3 on the handset
#define TOKAY_ROOT_OFFSET     0x00400000ul
#define TOKAY_ROOT_BYTES      0x00400000ul  // includes root-task stack headroom
#define TOKAY_INITFS_GUARD    0x1000ul

struct tokay_layout {
    uint64_t kernel_base, kernel_end, root_pa, initfs_pa;
};

enum tokay_layout_error {
    TOKAY_LAYOUT_OK = 0,
    TOKAY_LAYOUT_BAD_FDT = -1,
    TOKAY_LAYOUT_NO_RAM = -2,
    TOKAY_LAYOUT_RESERVED = -3,
    TOKAY_LAYOUT_TOO_BIG = -4,
    TOKAY_LAYOUT_OVERFLOW = -5,
};

static inline int tokay_ranges_overlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size) {
    if (!a_size || !b_size || a > UINT64_MAX - a_size || b > UINT64_MAX - b_size) return 1;
    return a < b + b_size && b < a + a_size;
}

static inline int tokay_layout_compute(const struct fdt_found *found, uint64_t initfs_bytes,
                                       struct tokay_layout *out) {
    if (!found || !out) return TOKAY_LAYOUT_BAD_FDT;
    if (!found->ok || found->ranges_overflow) return TOKAY_LAYOUT_BAD_FDT;
    uint64_t base = TOKAY_KERNEL_RAM_BASE, end = base + TOKAY_KERNEL_RAM_SIZE;
    int contained = 0;
    for (uint32_t i = 0; i < found->memory_ranges; i++) {
        struct fdt_range mem = found->memory[i];
        if (mem.addr <= base && mem.size >= base - mem.addr + TOKAY_KERNEL_RAM_SIZE) {
            contained = 1;
            break;
        }
    }
    if (!contained) return TOKAY_LAYOUT_NO_RAM;
    for (uint32_t i = 0; i < found->reserved_ranges; i++) {
        struct fdt_range reserved = found->reserved[i];
        if (tokay_ranges_overlap(base, TOKAY_KERNEL_RAM_SIZE, reserved.addr, reserved.size))
            return TOKAY_LAYOUT_RESERVED;
    }
    if (initfs_bytes > UINT64_MAX - TOKAY_INITFS_GUARD) return TOKAY_LAYOUT_OVERFLOW;
    uint64_t initfs_pa = base + TOKAY_INITFS_OFFSET;
    if (initfs_bytes + TOKAY_INITFS_GUARD > end - initfs_pa) return TOKAY_LAYOUT_TOO_BIG;
    out->kernel_base = base;
    out->kernel_end = end;
    out->root_pa = base + TOKAY_ROOT_OFFSET;
    out->initfs_pa = initfs_pa;
    return TOKAY_LAYOUT_OK;
}

#endif
