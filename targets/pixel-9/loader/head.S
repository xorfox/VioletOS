// VioletOS AArch64 probe loader for the Pixel 9 (tokay, Tensor G4).
// Entered from the bootloader as an arm64 Image, expected at EL2 with x0 = FDT.
// Nothing here is assumed: the entry registers and exception level are recorded
// and reported. The code is position independent and stays at the entry level.
    .section .text.head, "ax"
    .globl _start
_start:
    b       entry
    .long   0
    .quad   0                       // text_offset
    .quad   _image_end - _start     // image_size
    .quad   0xa                     // LE, 4K pages, place anywhere
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .long   0

    .global tokay_image_stamp
tokay_image_stamp:
    .ascii  "TKIMAGE1"

// Write or read the current exception level's copy of a system register.
    .macro  msr_el reg, src
    mrs     x17, CurrentEL
    cmp     x17, #(2 << 2)
    b.ne    101f
    msr     \reg\()_el2, \src
    b       102f
101: msr    \reg\()_el1, \src
102:
    .endm
    .macro  mrs_el dst, reg
    mrs     x17, CurrentEL
    cmp     x17, #(2 << 2)
    b.ne    101f
    mrs     \dst, \reg\()_el2
    b       102f
101: mrs    \dst, \reg\()_el1
102:
    .endm

entry:
#ifdef TOKAY_ENTRY_HOLD
    // Bisecting: touch no memory, wait ten seconds on the counter, reset. If
    // the phone resets sooner than that, the image never ran.
    ldr     x9, =245760000          // ten seconds at 24.576 MHz
    mrs     x10, cntpct_el0
    add     x9, x9, x10
0:  mrs     x10, cntpct_el0
    cmp     x10, x9
    b.lo    0b
    ldr     x0, =0x84000009
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    smc     #0
1:  b       1b
    .ltorg
#endif
    msr     daifset, #0xf
    mov     x19, x0
    mov     x20, x1
    mov     x21, x2
    mov     x22, x3
    mrs     x23, cntpct_el0
    // Match the proven freestanding handoff: ABL is expected to enter with
    // MMU/caches off, but do not depend on that for page-table addresses or
    // the copies below. The macro selects the current exception level.
    mrs_el  x0, sctlr
    bic     x0, x0, #(1 << 0)
    bic     x0, x0, #(1 << 2)
    bic     x0, x0, #(1 << 12)
    msr_el  sctlr, x0
    isb
    adrp    x1, _bss_start
    add     x1, x1, :lo12:_bss_start
    adrp    x2, _bss_end
    add     x2, x2, :lo12:_bss_end
0:  cmp     x1, x2
    b.hs    0f
    str     xzr, [x1], #8
    b       0b
0:
    adrp    x1, _stack_top
    add     x1, x1, :lo12:_stack_top
    mov     sp, x1
    adr     x1, vectors
    msr_el  vbar, x1
    isb
    adrp    x1, boot_regs
    add     x1, x1, :lo12:boot_regs
    stp     x19, x20, [x1]
    stp     x21, x22, [x1, #16]
    str     x23, [x1, #32]
    adrp    x0, _start
    add     x0, x0, :lo12:_start
    adrp    x1, _image_end
    add     x1, x1, :lo12:_image_end
    bl      loader_main
9:  wfe
    b       9b

// Every exception lands here. A guarded probe (probe_read32, probe_write32)
// names its recovery address in probe_resume; the trap returns there. Anything
// else is fatal and reported with the syndrome.
trap:
    adrp    x16, probe_resume
    add     x16, x16, :lo12:probe_resume
    ldr     x17, [x16]
    cbz     x17, fatal
    str     xzr, [x16]
    mrs     x16, CurrentEL
    cmp     x16, #(2 << 2)
    b.ne    1f
    msr     elr_el2, x17
    mrs     x17, esr_el2
    b       2f
1:  msr     elr_el1, x17
    mrs     x17, esr_el1
2:  adrp    x16, probe_esr
    add     x16, x16, :lo12:probe_esr
    str     x17, [x16]
    eret

fatal:
    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #2
    b.ne    3f
    mrs     x1, esr_el2
    mrs     x2, elr_el2
    mrs     x3, far_el2
    b       4f
3:  mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, far_el1
4:  adrp    x5, _stack_top
    add     x5, x5, :lo12:_stack_top
    mov     sp, x5
    bl      loader_fault
5:  wfe
    b       5b

    .balign 2048
vectors:
    .rept   16
    b       trap
    .balign 128
    .endr

// int probe_read32(u64 addr, u32 *out): 0 and *out on success, 1 if the read
// raised a synchronous abort or an SError (probe_esr holds the syndrome).
// SError is unmasked only around the access so a bus error is taken here.
    .globl probe_read32
probe_read32:
    adr     x9, 7f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    msr     daifclr, #4
    ldr     w11, [x0]
    dsb     sy
    isb
    nop
    nop
    msr     daifset, #4
    isb
    str     xzr, [x10]
    str     w11, [x1]
    mov     w0, #0
    ret
7:  msr     daifset, #0xf
    isb
    mov     w0, #1
    ret

// int probe_write32(u64 addr, u32 value): as probe_read32, for one write.
    .globl probe_write32
probe_write32:
    adr     x9, 8f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    msr     daifclr, #4
    str     w1, [x0]
    dsb     sy
    isb
    nop
    nop
    msr     daifset, #4
    isb
    str     xzr, [x10]
    mov     w0, #0
    ret
8:  msr     daifset, #0xf
    isb
    mov     w0, #1
    ret

// void read_cpu_state(u64 out[10]): CurrentEL, MIDR, MPIDR, CNTFRQ, SCTLR at
// this level, ID_AA64PFR0, ID_AA64MMFR0, DAIF, CNTPCT, ID_AA64ISAR0.
    .globl read_cpu_state
read_cpu_state:
    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    str     x1, [x0, #0]
    mrs     x1, midr_el1
    str     x1, [x0, #8]
    mrs     x1, mpidr_el1
    str     x1, [x0, #16]
    mrs     x1, cntfrq_el0
    str     x1, [x0, #24]
    mrs_el  x1, sctlr
    str     x1, [x0, #32]
    mrs     x1, id_aa64pfr0_el1
    str     x1, [x0, #40]
    mrs     x1, id_aa64mmfr0_el1
    str     x1, [x0, #48]
    mrs     x1, daif
    str     x1, [x0, #56]
    mrs     x1, cntpct_el0
    str     x1, [x0, #64]
    mrs     x1, id_aa64isar0_el1
    str     x1, [x0, #72]
    ret

// Enter a C function at EL1, preserving the current stack and vector table.
    .globl drop_to_el1
drop_to_el1:
    mov     x2, #7                  // CNTKCTL_EL1: EVNTEN plus root counter reads
    msr     cntkctl_el1, x2         // Required for both EL1 and EL2 loader entries.
    mrs     x2, CurrentEL
    cmp     x2, #(2 << 2)
    b.ne    6f
    mov     x2, #(1 << 31)         // HCR_EL2.RW: EL1 is AArch64
    msr     hcr_el2, x2
    mov     x2, #3
    msr     cnthctl_el2, x2
    msr     cntvoff_el2, xzr
    mov     x2, #0x33ff
    msr     cptr_el2, x2
    msr     hstr_el2, xzr
    msr     vttbr_el2, xzr
    mrs     x2, S3_4_C12_C9_5
    orr     x2, x2, #0xf
    msr     S3_4_C12_C9_5, x2
    isb
    ldr     x2, =0x30d00800
    msr     sctlr_el1, x2
    mov     x2, sp
    msr     sp_el1, x2
    adr     x2, vectors
    msr     vbar_el1, x2
    mov     x2, #0x3c5             // EL1h, all exceptions masked
    msr     spsr_el2, x2
    msr     elr_el2, x0
    mov     x0, x1
    isb
    eret
6:  mov     x2, x0
    mov     x0, x1
    br      x2

// seL4's AArch64 entry convention: x0..x5 are root-task arguments, x6 entry.
    .globl enter_kernel
enter_kernel:
    msr     cntp_ctl_el0, xzr      // no stale ABL physical-timer interrupt
    msr     tpidr_el1, xzr         // seL4's boot-core logical ID
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    br      x6

    // u64 stage_translate(u64 va): EL1 read translation and the resulting PAR.
    .globl stage_translate
stage_translate:
    at      s1e1r, x0
    isb
    mrs     x0, par_el1
    ret

    .globl read_counter
read_counter:
    mrs     x0, cntpct_el0
    ret

// void cache_flush(u64 addr, u64 bytes): write the range's data cache lines to
// memory, so a log written with the cache on survives the reset.
    .globl cache_flush
cache_flush:
    add     x1, x0, x1
    bic     x0, x0, #63
0:  cmp     x0, x1
    b.hs    1f
    dc      cvac, x0
    add     x0, x0, #64
    b       0b
1:  dsb     sy
    ret

// void cache_sync(u64 addr, u64 bytes): clean and invalidate DMA buffers.
// Cleaning publishes CPU-written TRBs and data; invalidating prevents stale
// cache lines from hiding controller-written events and SETUP packets.
    .globl cache_sync
cache_sync:
    add     x1, x0, x1
    bic     x0, x0, #63
0:  cmp     x0, x1
    b.hs    1f
    dc      civac, x0
    add     x0, x0, #64
    b       0b
1:  dsb     sy
    ret

// u64 el3_write_reg(u64 addr, u32 value): Google's SMC_CMD_PRIV_REG service.
// x0 is the result. Used for the protected reboot-mode register; unlike an
// ordinary MMIO store, this is the path pixel-zuma-reboot.c takes.
    .globl el3_write_reg
el3_write_reg:
    adr     x9, 9f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    mov     x3, x1
    mov     x1, x0
    ldr     x0, =0x82000504
    mov     x2, #1                  // PRIV_REG_OPTION_WRITE
    smc     #0
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     xzr, [x10]
9:  ret

// u64 tokay_smc(u64 func, u64 a0, u64 a1, u64 a2): one secure monitor call,
// guarded: an SMC that is undefined at this level traps and returns 0xffff0000
// instead of resetting the handset, so a probe can report that it is not there.
    .globl tokay_smc
tokay_smc:
    adr     x9, 9f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    smc     #0
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     xzr, [x10]
    ret
9:  ldr     x0, =0xffff0000
    ret

// void tokay_smc8(u64 func, u64 a0, u64 a1, u64 a2, u64 out[4]): one secure
// monitor call whose four result registers are stored, for the calls that
// answer in more than one. Guarded like tokay_smc; the out pointer is kept on
// the stack because the monitor may not preserve x4.
    .globl tokay_smc8
tokay_smc8:
    stp     x4, x30, [sp, #-16]!
    adr     x9, 9f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    // The framework's calls check that the registers above the arguments are
    // zero - a memory share with a non-zero fourth argument is refused as
    // invalid - so the out pointer stays on the stack and x4 to x7 are cleared.
    mov     x4, xzr
    mov     x5, xzr
    mov     x6, xzr
    mov     x7, xzr
    smc     #0
    ldp     x4, x30, [sp], #16
    stp     x0, x1, [x4]
    stp     x2, x3, [x4, #16]
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     xzr, [x10]
    ret
9:  ldp     x4, x30, [sp], #16
    ldr     x0, =0xffff0000
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    stp     x0, x1, [x4]
    stp     x2, x3, [x4, #16]
    ret
    .ltorg

// PSCI SYSTEM_RESET through the secure monitor. Returns only if it failed,
// including when the SMC itself is undefined at this level (the probe guard
// catches that, so a failed reset cannot fault in a loop).
    .globl psci_reset
psci_reset:
    adr     x9, 9f
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     x9, [x10]
    ldr     x0, =0x84000009
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    smc     #0
    adrp    x10, probe_resume
    add     x10, x10, :lo12:probe_resume
    str     xzr, [x10]
9:  ret
    .ltorg
