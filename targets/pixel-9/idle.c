/*
 * Copyright 2020, Data61, CSIRO (ABN 41 687 119 230)
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * The tokay platform's halt(): write the bootloader's reboot mode through EL3
 * and let the hardware watchdog reset the SoC, instead of the cold PSCI
 * SYSTEM_RESET the stock arm64 halt() issues.
 *
 * Measured on the handset: a probe that writes the reboot mode and then resets
 * through the watchdog comes back to Fastboot every time, and the loader's
 * write before the hand-off does not survive a reset that happens a minute
 * later (the trial lands in Android, which then uses all of DRAM and destroys
 * whatever the Supervisor recorded). Writing the mode here - at the moment of
 * the reset - is what makes a trial's DRAM readable afterwards.
 *
 * The watchdog sequence is the loader's: stop both watchdogs, write their
 * counter and arm them again. That is the path every radio probe has used, and
 * it resets within a second while preserving DRAM and ramoops.
 */

#include <config.h>
#include <mode/machine.h>
#include <api/debug.h>

#ifdef CONFIG_PLAT_TOKAY
#include <stdint.h>
#include <plat/machine/devices_gen.h>
#endif

/** DONT_TRANSLATE */
void NORETURN NO_INLINE VISIBLE halt(void)
{
    MSR("daif", (DAIF_DEBUG | DAIF_SERROR | DAIF_IRQ | DAIF_FIRQ));
#ifdef CONFIG_PLAT_TOKAY
#ifdef CONFIG_PRINTING
    printf("halting -> bootloader mode, watchdog reset...\n");
#endif
#ifdef TOKAY_STARTUP_REPORT
    /* A halt that is not the report's own - a kernel panic, say - waits four
     * seconds first, which decodes as 5 and tells it apart from a trial that
     * ticked for 5.6 seconds with nothing reported (9) and from one the
     * bootloader's watchdog ended (a negative value). */
    {
        extern volatile unsigned tokay_report_halt;
        extern volatile unsigned long tokay_ticks;
        extern volatile unsigned long tokay_fault_info;
        extern unsigned tokay_startup_report_value(void);
        extern volatile unsigned long tokay_fault_lr;
        extern volatile unsigned long tokay_fault_sp;
        extern volatile unsigned long tokay_fault_esr;
        extern volatile unsigned long tokay_fault_addr;
        extern volatile unsigned long tokay_root_tcb;
        extern volatile unsigned long tokay_fault_tcb;
        extern volatile unsigned long tokay_fault_nonzero;
        extern volatile unsigned long tokay_fault_ksp;
        extern volatile unsigned long tokay_fault_sum;
        extern volatile unsigned long tokay_kernel_stack_base;
        extern volatile unsigned long tokay_tick_depth;
        /* The caller's address, so the length can say which call site halted:
         * 100 + its low byte, which decodes with --step 0.1. */
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        if (!tokay_report_halt && tokay_fault_info) {
            /* A root-task fault has no handler, so it becomes a double fault
             * and ends here: report the fault's type and the page the faulting
             * instruction is on, 100 + type * 32 + ((pc >> 12) & 31). */
            unsigned long pc = tokay_fault_info & 0xfffffffful;
            uint64_t hz, started, now, tenths;
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
            if (!hz) hz = 24576000;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(started));
            (void)pc;
#ifdef TOKAY_FAULT_HIGH
            /* The same fault, reporting the page number's high five bits: with
             * the low-bits build this gives the whole page number, and the two
             * builds share root.bin, so their readings combine. */
            tenths = 20u + 100u + ((pc >> 17) & 31u);
#elif defined(TOKAY_FAULT_TICKDEPTH)
            /* The kernel's stack depth at the first timer tick, in 256-byte units:
             * the baseline the fault's 7,936 bytes is compared with. */
            tenths = 20u + 100u + ((tokay_tick_depth / 256u) & 63u);
#elif defined(TOKAY_FAULT_DEPTH)
            /* How deep the kernel's stack was at the fault, in 256-byte units
             * from the pointer recorded at init_kernel's entry. */
            tenths = 20u + 100u + (((tokay_kernel_stack_base - tokay_fault_ksp) / 256u) & 63u);
#elif defined(TOKAY_FAULT_SUM)
            /* The low bits of the sum of the faulting thread's saved registers:
             * a sum that changes between runs says the TCB was written. */
            tenths = 20u + 100u + (tokay_fault_sum & 63u);
#elif defined(TOKAY_FAULT_KSP)
            /* The kernel's own stack pointer's page at the fault: how deep the
             * kernel's stack was when the fault was taken. */
            tenths = 20u + 100u + ((tokay_fault_ksp >> 12) & 31u);
#elif defined(TOKAY_FAULT_NONZERO)
            /* How many of the faulting thread's 37 saved registers are non-zero. */
            tenths = 20u + 100u + (tokay_fault_nonzero & 63u);
#elif defined(TOKAY_FAULT_THREAD)
            /* 101 when the faulting thread is the root task, 160 when it is one of
             * the threads the root task started (the timekeeper or its guard): the
             * two are 5.9 seconds apart, which the overhead's drift between builds
             * cannot blur. */
            tenths = 20u + 100u + (tokay_fault_tcb == tokay_root_tcb ? 1u : 60u);
#elif defined(TOKAY_FAULT_CONST)
            /* A known value, so the trial's length measures the overhead around
             * the hold for this build instead of the fault. */
            tenths = 20u + 100u + 20u;
#elif defined(TOKAY_FAULT_ADDR)
            /* A cap fault's capability address, or a VM fault's address: the page
             * it lies on, so the slot or the mapping can be found. */
            tenths = 20u + 100u + ((tokay_fault_addr >> 12) & 31u);
#elif defined(TOKAY_FAULT_ESR)
            /* The exception class, the ESR's EC field (bits 26-31), at half a
             * second per unit so the channel's jitter cannot blur neighbouring
             * classes: the trial ends 2 + 0.5 * EC seconds in, which decodes
             * with --base 2 --step 0.5 as EC itself. This kernel routes only
             * 0x20, 0x24 and 0x15 (its ESR_EC_LEL_SVC64) to a handler; anything
             * else reaches the undefined-instruction path. */
            tenths = 20u + 5u * ((tokay_fault_esr >> 26) & 63u);
#elif defined(TOKAY_FAULT_PCLOW)
            /* The faulting program counter's bits 2-7: whether the value is
             * four-byte aligned, as a call target is, or not, as an overwritten
             * slot is. */
            tenths = 20u + 100u + ((pc >> 2) & 63u);
#elif defined(TOKAY_FAULT_SP)
            /* The faulting thread's stack pointer's page. */
            tenths = 20u + 100u + ((tokay_fault_sp >> 12) & 31u);
#elif defined(TOKAY_FAULT_LR)
            /* The faulting thread's link register's page: a return address that
             * points into the catalog says the return address was corrupted; a
             * sane one says the call itself went through a bad pointer. */
            tenths = 20u + 100u + ((tokay_fault_lr >> 12) & 31u);
#elif defined(TOKAY_FAULT_MARKER)
            /* The same fault, reporting the last marker the console saw, so the
             * checkpoint the root task had reached is known alongside it. */
            tenths = 20u + 100u + (tokay_startup_report_value() & 127u);
#else
            tenths = 20u + 100u + (tokay_fault_info >> 32) * 32u + ((pc >> 12) & 31u);
#endif
            do {
                __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            } while (now - started < (hz * tenths) / 10);
        } else if (!tokay_report_halt) {
            /* Wait until the length that carries when the halt happened, plus
             * 100 so it cannot be mistaken for the report's own halt: the trial
             * ends 2 + 0.1 * (100 + tenths-of-a-second-since-the-first-tick)
             * seconds in, which decodes with --step 0.1 as 100 + that time in
             * tenths. The last marker is in the log; the time says whether the
             * halt is tied to the Supervisor's progress or to the clock. */
            uint64_t hz, started, now, tenths, elapsed, wait;
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
            if (!hz) hz = 24576000;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(started));
            tenths = 20u + 100u + (uint64_t)(caller & 0xffu);
            elapsed = ((uint64_t)tokay_ticks * 10u) / 500u;   /* tenths of a second */
            wait = tenths > elapsed ? tenths - elapsed : 0;
            do {
                __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            } while (now - started < (hz * wait) / 10);
        }
    }
#endif
    /* pixel-zuma-reboot.c uses SMC_CMD_PRIV_REG for this protected PMU register. */
    {
        register unsigned long x0 __asm__("x0") = 0x82000504ul;
        register unsigned long x1 __asm__("x1") = 0x15460810ul;
        register unsigned long x2 __asm__("x2") = 1ul;    /* PRIV_REG_OPTION_WRITE */
        register unsigned long x3 __asm__("x3") = 0xfcul;  /* bootloader */
        __asm__ volatile("dsb sy; smc #0" :: "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
    }
    {
        /* Cluster 0. Measured: a reset through cluster 1 from here never fires -
         * the trial ran on to cluster 0's own deadline - so this is the one the
         * radio probe's reset has always used. A watchdog that has been running
         * since the bootloader fires a full period (about 38 seconds) after
         * this sequence rather than at once. */
        volatile uint32_t *wdt = (volatile uint32_t *)WDT0_PPTR;
        wdt[0] &= ~(1u << 5);
        __asm__ volatile("dsb sy" ::: "memory");
        wdt[2] = 1;
        wdt[0] |= 1u << 5;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    for (;;) __asm__ volatile("wfe");
#else
#ifdef CONFIG_PRINTING
    printf("halting -> PSCI reset...\n");
#endif
    register unsigned long x0 __asm__("x0") = 0x84000009ul;
    register unsigned long x1 __asm__("x1") = 0;
    register unsigned long x2 __asm__("x2") = 0;
    register unsigned long x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy; smc #0" :: "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
    idle_thread();
    UNREACHABLE();
#endif
}
