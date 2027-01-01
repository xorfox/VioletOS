// Staged seL4 boot for the Pixel 9. Included by loader.c only under
// TOKAY_STAGE so it can share the probe's logging and FDT reader. All placement
// and ELF input is validated before anything is copied or entered.
#include "layout.h"

void drop_to_el1(void (*entry)(u64), u64 arg);
void enter_kernel(u64, u64, u64, u64, u64, u64, u64 entry);
u64 stage_translate(u64 va);

extern const u8 kernel_elf[], kernel_elf_end[];
extern const u8 root_bin[], root_bin_end[];
extern const u8 initfs_cpio[], initfs_cpio_end[];

static struct tokay_layout stage;
static u64 stage_loader_base, stage_k_entry, stage_k_vbase, stage_k_pbase;
static u64 stage_ui_p, stage_ui_end, stage_pv_off, stage_ui_entry, stage_apps_end;

static int stage_layout_error;

static void stage_die(const char *why) {
    u32 color = 0xd05050;
    if (str_starts(why, "live FDT")) {
        switch (stage_layout_error) {
        case TOKAY_LAYOUT_BAD_FDT: color = 0xd00000; break;
        case TOKAY_LAYOUT_NO_RAM: color = 0xd06000; break;
        case TOKAY_LAYOUT_RESERVED: color = 0xd0a000; break;
        case TOKAY_LAYOUT_TOO_BIG: color = 0x3040d0; break;
        case TOKAY_LAYOUT_OVERFLOW: color = 0xa040c0; break;
        default: color = 0xd05050; break;
        }
    }
    else if (str_starts(why, "root.bin")) color = 0xd06000;
    else if (str_starts(why, "empty initfs")) color = 0xd0a000;
    else if (str_starts(why, "kernel") || str_starts(why, "bad")) color = 0x3040d0;
    else if (str_starts(why, "drop_to_el1")) color = 0xa040c0;
    else if (str_starts(why, "seL4 returned")) color = 0x40c0c0;
    display_stage(color);
    out_str("stage: FATAL "); out_str(why); out_char('\n');
    flush_logs();
    hold(10);
    reset_now();
    for (;;) __asm__ volatile("wfe");
}

static void stage_copy(u64 dst, const u8 *src, u64 n) {
    if (((dst | (u64)src) & 7ul) == 0) {
        volatile u64 *d = (volatile u64 *)dst;
        const u64 *s = (const u64 *)src;
        u64 words = n >> 3;
        for (u64 i = 0; i < words; i++) d[i] = s[i];
        dst += words << 3;
        src += words << 3;
        n &= 7ul;
    }
    volatile u8 *d = (volatile u8 *)dst;
    for (u64 i = 0; i < n; i++) d[i] = src[i];
}

static void stage_zero(u64 dst, u64 n) {
    if ((dst & 7ul) == 0) {
        volatile u64 *d = (volatile u64 *)dst;
        u64 words = n >> 3;
        for (u64 i = 0; i < words; i++) d[i] = 0;
        dst += words << 3;
        n &= 7ul;
    }
    volatile u8 *d = (volatile u8 *)dst;
    for (u64 i = 0; i < n; i++) d[i] = 0;
}

static void stage_invalidate(u64 start, u64 end) {
    // ABL may leave the data cache enabled. Clean as well as invalidate so
    // freshly copied kernel pages and boot page tables cannot be discarded.
    for (u64 at = start & ~63ul; at < end; at += 64)
        __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
}

static u64 stage_rd(const u8 *p, int n) {
    u64 value = 0;
    for (int i = n - 1; i >= 0; i--) value = (value << 8) | p[i];
    return value;
}

struct stage_phdr {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
};

static int stage_elf_header(const u8 *elf, u64 len) {
    if (len < 64 || elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F' ||
        elf[4] != 2 || elf[5] != 1 || stage_rd(elf + 18, 2) != 183) return 0;
    u64 phoff = stage_rd(elf + 32, 8), entsize = stage_rd(elf + 54, 2), count = stage_rd(elf + 56, 2);
    if (entsize < 56 || !count || phoff > len || count > (len - phoff) / entsize) return 0;
    return 1;
}

static int stage_phdr_at(const u8 *elf, int i, struct stage_phdr *ph) {
    u64 phoff = stage_rd(elf + 32, 8), entsize = stage_rd(elf + 54, 2), count = stage_rd(elf + 56, 2);
    if ((u64)i >= count) return 0;
    const u8 *p = elf + phoff + (u64)i * entsize;
    ph->type = (u32)stage_rd(p, 4);
    ph->offset = stage_rd(p + 8, 8);
    ph->vaddr = stage_rd(p + 16, 8);
    ph->paddr = stage_rd(p + 24, 8);
    ph->filesz = stage_rd(p + 32, 8);
    ph->memsz = stage_rd(p + 40, 8);
    ph->align = stage_rd(p + 48, 8);
    return 1;
}

static const char *stage_load_kernel(void) {
    const u8 *elf = kernel_elf;
    u64 len = (u64)kernel_elf_end - (u64)kernel_elf;
    if (!stage_elf_header(elf, len)) return "bad or truncated AArch64 kernel ELF";
    struct stage_phdr ph;
    u64 kend = 0;
    int loads = 0;
    stage_k_pbase = ~0ul;
    for (int i = 0; stage_phdr_at(elf, i, &ph); i++) {
        if (ph.type != 1) continue;
        if (ph.filesz > ph.memsz || ph.offset > len || ph.filesz > len - ph.offset)
            return "kernel PT_LOAD lies outside the ELF";
        if (ph.paddr < stage.kernel_base || ph.paddr > stage.root_pa ||
            ph.memsz > stage.root_pa - ph.paddr)
            return "kernel PT_LOAD exceeds its window or overlaps root.bin";
        stage_copy(ph.paddr, elf + ph.offset, ph.filesz);
        stage_zero(ph.paddr + ph.filesz, ph.memsz - ph.filesz);
        if (!loads || ph.paddr < stage_k_pbase) {
            stage_k_pbase = ph.paddr;
            stage_k_vbase = ph.vaddr;
        }
        if (ph.paddr + ph.memsz > kend) kend = ph.paddr + ph.memsz;
        loads++;
    }
    if (!loads || stage_k_pbase != stage.kernel_base || !kend) return "kernel has no loadable image at PHYS_BASE_RAW";
    stage_k_entry = stage_rd(elf + 24, 8);
    out_str("stage: kernel base "); out_hex(stage_k_pbase);
    out_str(" end "); out_hex(kend); out_str(" entry "); out_hex(stage_k_entry); out_char('\n');
    return 0;
}

#define STAGE_PTE_TABLE    3ul
#define STAGE_PTE_BLOCK    1ul
#define STAGE_PTE_AF       (1ul << 10)
#define STAGE_PTE_SH_INNER (3ul << 8)
#define STAGE_PTE_ATTR(i)  ((u64)(i) << 2)
#define STAGE_PTE_PXN      (1ul << 53)
#define STAGE_PTE_UXN      (1ul << 54)
#ifdef TOKAY_QEMU
#define STAGE_MAIR         0x0000aaff440c0400ul // exactly targets/qemu64/entry.S
#else
#define STAGE_MAIR         0x0000bbff440c0400ul
#endif

static u64 stage_lo_l0[512] __attribute__((aligned(4096)));
static u64 stage_lo_l1[512] __attribute__((aligned(4096)));
static u64 stage_hi_l0[512] __attribute__((aligned(4096)));
static u64 stage_hi_l1[512] __attribute__((aligned(4096)));
static u64 stage_hi_l2[512] __attribute__((aligned(4096)));
static u64 stage_hi_l3[512] __attribute__((aligned(4096)));

static void stage_el1_main(u64 unused) {
    (void)unused;
#ifndef TOKAY_QEMU
    // Preserve the handoff when ABL already enabled the system-register GIC
    // interface; a second SRE write can trap on this SoC.
    u64 sre;
    __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));
    if (!(sre & 1)) __asm__ volatile("msr S3_0_C12_C12_5, %0" ::"r"(7ul) : "memory");
    __asm__ volatile("isb" ::: "memory");
#endif
#ifdef TOKAY_QEMU
    // QEMU starts its GIC with SPIs and the boot core's private interrupts in
    // secure Group 0. Match targets/qemu64/entry.S: seL4 expects non-secure
    // Group 1. The Pixel firmware's handoff is handled separately on hardware.
    *(volatile u32 *)0x080b0080ul = 0xffffffffu; // GICR_IGROUPR0 (SGI/PPI)
    u32 lines = *(volatile u32 *)0x08000004ul & 0x1fu; // GICD_TYPER
    for (u32 i = 1; i <= lines; i++) *(volatile u32 *)(0x08000080ul + 4ul * i) = 0xffffffffu;
    __asm__ volatile("dsb sy" ::: "memory");
    /* RAM-backed Tokay display fakes used by the host integration boot. */
    *(volatile u32 *)0x48000040ul = 0x79c00000ul;
    *(volatile u32 *)0x48020000ul = 0;
    *(volatile u32 *)0x48030000ul = 0;
#endif
    for (u64 i = 0; i < 512; i++) {
        u64 pa = i << 30, attr;
        if (pa == (stage_loader_base & ~((1ul << 30) - 1)))
            attr = STAGE_PTE_ATTR(3) | STAGE_PTE_SH_INNER;
        else if (pa < 0x40000000ul)
            attr = STAGE_PTE_ATTR(0) | STAGE_PTE_PXN | STAGE_PTE_UXN;
        else if (pa < 0xc0000000ul)
            attr = STAGE_PTE_ATTR(3) | STAGE_PTE_SH_INNER;
        else
            attr = STAGE_PTE_ATTR(4) | STAGE_PTE_SH_INNER;
        stage_lo_l1[i] = pa | attr | STAGE_PTE_AF | STAGE_PTE_BLOCK;
    }
    stage_lo_l0[0] = (u64)stage_lo_l1 | STAGE_PTE_TABLE;

    u64 vgb = stage_k_vbase & ~((1ul << 30) - 1), pgb = stage_k_pbase;
    // vbase is 1 GiB-aligned but the Pixel physical base is only 2 MiB-aligned.
    // Do not round the physical base down: this table starts at the ELF's exact
    // virtual-to-physical pair, not at independent 1 GiB boundaries.
    if (pgb & ((1ul << 21) - 1)) stage_die("kernel physical base is not 2 MiB aligned");
    stage_hi_l0[(vgb >> 39) & 511] = (u64)stage_hi_l1 | STAGE_PTE_TABLE;
    stage_hi_l1[(vgb >> 30) & 511] = (u64)stage_hi_l2 | STAGE_PTE_TABLE;
    for (u64 i = 0; i < 512; i++)
        stage_hi_l2[i] = (pgb + (i << 21)) | STAGE_PTE_ATTR(4) | STAGE_PTE_SH_INNER |
                         STAGE_PTE_AF | STAGE_PTE_BLOCK;
    u64 first = (vgb >> 21) & 511;
    stage_hi_l2[first] = (u64)stage_hi_l3 | STAGE_PTE_TABLE;
    for (u64 i = 0; i < 512; i++)
        stage_hi_l3[i] = (pgb + (first << 21) + (i << 12)) | STAGE_PTE_ATTR(4) |
                         STAGE_PTE_SH_INNER | STAGE_PTE_AF | STAGE_PTE_TABLE;

    u64 mmfr0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    u64 ips = mmfr0 & 0xf;
    if (ips > 5) ips = 5;
    u64 tcr = 16ul | (1ul << 8) | (1ul << 10) | (3ul << 12) |
              (16ul << 16) | (1ul << 24) | (1ul << 26) | (3ul << 28) | (2ul << 30) |
              (ips << 32);
    if (((mmfr0 >> 4) & 0xf) == 2) tcr |= 1ul << 36;

    stage_invalidate(stage_k_pbase, stage_ui_end);
    stage_invalidate(stage.initfs_pa, stage_apps_end);
    stage_invalidate((u64)stage_lo_l0, (u64)stage_hi_l3 + 4096);
    __asm__ volatile(
        "dsb sy\n"
        "msr mair_el1, %0\n"
        "msr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\n"
        "msr ttbr1_el1, %3\n"
        "isb\n"
        "tlbi vmalle1\n"
        "dsb sy\n"
        "ic iallu\n"
        "dsb sy\n"
        "isb\n"
        "mrs x9, sctlr_el1\n"
        "orr x9, x9, #(1 << 0)\n"
        "orr x9, x9, #(1 << 2)\n"
        "orr x9, x9, #(1 << 12)\n"
        "msr sctlr_el1, x9\n"
        "isb\n" ::"r"(STAGE_MAIR), "r"(tcr), "r"((u64)stage_lo_l0), "r"((u64)stage_hi_l0)
        : "x9", "memory");
    u64 entry_par = stage_translate(stage_k_entry);
    out_str("stage: entry translation PAR "); out_hex(entry_par); out_char('\n');
    if (entry_par & 1) stage_die("upper kernel translation failed");
    if ((entry_par & 0x0000fffffffff000ul) != stage_k_pbase)
        stage_die("upper kernel translation has the wrong physical base");
    out_str("stage: MMU on, entering seL4\n");
    display_stage(0x40c080);
#ifdef TOKAY_STARTUP_CAL
    // A calibration build: write a known value where the Supervisor's startup
    // checkpoint lives, before the hand-off. A probe that reads it back then
    // proves both the channel and the address, so a 0 read afterwards is a
    // statement about the root task and not about the probe.
    {
        volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)TOKAY_STARTUP_CAL_PA;
        *slot = 15u;                    // no checkpoint uses 15
        out_str("stage: startup calibration written\n");
    }
#endif
#ifdef TOKAY_FASTBOOT_RESET
    // The reboot mode the bootloader reads, written before the hand-off so the
    // running system's own reset lands in Fastboot rather than Android: the
    // trial then returns in seconds and its length says what it found. The
    // register is zumapro's (pixel-zuma-reboot.c), and 0xfc means bootloader.
    {
        uint64_t el3_write_reg(uint64_t addr, uint32_t value);
        uint64_t mode_result = el3_write_reg(0x15460810ul, 0xfcu);
        out_str("stage: reboot mode write "); out_hex(mode_result); out_char('\n');
    }
#endif
    enter_kernel(stage_ui_p, stage_ui_end, stage_pv_off, stage_ui_entry, 0, 0, stage_k_entry);
    stage_die("seL4 returned");
}

static void stage_boot(u64 image, u64 initfs_bytes, const struct fdt_found *found) {
    display_stage(0x7b4bc4);
    stage_loader_base = image;
    int layout_result = tokay_layout_compute(found, initfs_bytes, &stage);
#ifndef TOKAY_QEMU
    if (layout_result == TOKAY_LAYOUT_BAD_FDT) {
        // The measured retail tokay tree reserves nothing in a0000000..b0000000.
        // Keep the other layout failures fatal, but let this handset continue
        // when its ABL handoff tree is unreadable by the small loader parser.
        stage.kernel_base = TOKAY_KERNEL_RAM_BASE;
        stage.kernel_end = TOKAY_KERNEL_RAM_BASE + TOKAY_KERNEL_RAM_SIZE;
        stage.root_pa = TOKAY_KERNEL_RAM_BASE + TOKAY_ROOT_OFFSET;
        stage.initfs_pa = TOKAY_KERNEL_RAM_BASE + TOKAY_INITFS_OFFSET;
        layout_result = TOKAY_LAYOUT_OK;
        out_str("stage: live FDT rejected; using the measured stock RAM window\n");
    }
#endif
    if (layout_result != TOKAY_LAYOUT_OK) {
        stage_layout_error = layout_result;
        out_str("stage: layout error "); out_dec((u64)(-layout_result)); out_char('\n');
        stage_die("live FDT contradicts the provisional layout");
    }
    out_str("stage: RAM window "); out_hex(stage.kernel_base); out_str(" .. ");
    out_hex(stage.kernel_end); out_str(" root "); out_hex(stage.root_pa);
    out_str(" initfs "); out_hex(stage.initfs_pa); out_char('\n');

    u64 root_len = (u64)root_bin_end - (u64)root_bin;
    if (!root_len || root_len > TOKAY_ROOT_BYTES - 8192ul) stage_die("root.bin exceeds its window");
    if (!initfs_bytes) stage_die("empty initfs");
    const char *kernel_error = stage_load_kernel();
    if (kernel_error) stage_die(kernel_error);

    stage_zero(stage.root_pa, TOKAY_ROOT_BYTES);
    stage_copy(stage.root_pa, root_bin, root_len);
    stage_copy(stage.initfs_pa, initfs_cpio, initfs_bytes);
    stage_zero(stage.initfs_pa + initfs_bytes, TOKAY_INITFS_GUARD);
    stage_apps_end = (stage.initfs_pa + initfs_bytes + TOKAY_INITFS_GUARD + 63ul) & ~63ul;
    stage_ui_p = stage.root_pa;
    stage_ui_end = stage.root_pa + TOKAY_ROOT_BYTES;
    stage_pv_off = stage.root_pa - 0x100000ul;
    stage_ui_entry = 0x100000ul;
    out_str("stage: root bytes "); out_hex(root_len); out_str(" initfs bytes ");
    out_hex(initfs_bytes); out_str(" entry "); out_hex(stage_ui_entry); out_char('\n');
#ifndef TOKAY_QEMU
    if (probe_write32(0x101f0054ul, 0xffu)) {
        out_str("stage: GIC S2MPU protection clear faulted\n");
    } else {
        out_str("stage: GIC S2MPU protection cleared\n");
    }
#endif
    drop_to_el1(stage_el1_main, 0);
    stage_die("drop_to_el1 returned");
}
