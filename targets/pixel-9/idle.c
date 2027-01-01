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
