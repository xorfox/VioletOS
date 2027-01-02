/*
 * Copyright 2020, Data61, CSIRO (ABN 41 687 119 230)
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <config.h>
#include <mode/machine.h>

/* ARM generic timer implementation */
#ifdef CONFIG_KERNEL_MCS
#include <model/statedata.h>
#include <api/types.h>
/** DONT_TRANSLATE **/
static inline ticks_t getCurrentTime(void)
{
    ticks_t time;
    SYSTEM_READ_64(CNT_CT, time);
    return time;
}

/** DONT_TRANSLATE **/
static inline void setDeadline(ticks_t deadline)
{
    SYSTEM_WRITE_64(CNT_CVAL, deadline);
}

static inline void ackDeadlineIRQ(void)
{
    ticks_t deadline = UINT64_MAX;
    setDeadline(deadline);
    /* Ensure that the timer deasserts the IRQ before GIC EOIR/DIR.
     * This is sufficient to remove the pending state from the GICR
     * and avoid the interrupt happening twice because of the level
     * sensitive configuration. */
    isb();
}
#else /* CONFIG_KERNEL_MCS */
#include <arch/machine/timer.h>
#ifdef ENABLE_SMP_SUPPORT
#include <mode/smp/smp.h>
#endif
static inline void resetTimer(void)
{
#ifdef CONFIG_PLAT_TOKAY
#include <tokay_timeout.h>
#include <tokay-diagnostic.h>
#if TOKAY_EL1_TIMEOUT_TICKS > 0
    extern void halt(void);
    static unsigned long tokay_el1_ticks = 0;
#ifdef ENABLE_SMP_SUPPORT
    if (getCurrentCPUIndex() == 0)
#endif
    {
#ifdef TOKAY_STARTUP_REPORT
        extern volatile unsigned long tokay_ticks;
        extern volatile unsigned long tokay_tick_depth;
        extern volatile unsigned long tokay_kernel_stack_base;
        tokay_ticks = tokay_el1_ticks;
        if (!tokay_el1_ticks) {
            /* The first tick's stack pointer is the reference the fault's depth
             * is measured from, and the tick's own depth is 0 by construction:
             * a fault's depth is then how much deeper than a timer tick the
             * kernel was when it faulted. */
            unsigned long sp;
            __asm__ volatile("mov %0, sp" : "=r"(sp));
            tokay_kernel_stack_base = sp;
            tokay_tick_depth = 0;
        }
#endif
        tokay_el1_ticks++;
        if (tokay_el1_ticks >= (unsigned long)TOKAY_EL1_TIMEOUT_TICKS)
            halt();
#ifdef TOKAY_STARTUP_REPORT
        /* The Supervisor's startup value, as a length: halt at BASE + STEP
         * seconds for the value the console saw. No value means the root task
         * never reported, and the trial runs its whole window. */
        {
            unsigned seen = tokay_startup_report_value();
            /* Anything past the codes the Supervisor uses is a parse the
             * strict parser should have rejected; report it as 80 rather than
             * compute a halt beyond the bootloader's watchdog. */
            if (seen > 100u) seen = 80u;
            /* Nothing reported in 5.6 seconds (2800 ticks, which decodes as 9 -
             * a value no checkpoint uses): halt, so a trial that never reports
             * anything ends early and is told apart from one that halts at once
             * because a value overflowed the threshold. */
            {
                extern volatile unsigned tokay_report_halt;
                if (!seen && tokay_el1_ticks >= (unsigned long)(TOKAY_STARTUP_BASE + 9u * TOKAY_STARTUP_STEP)) {
                    tokay_report_halt = 1;
                    halt();
                }
                if (seen && tokay_el1_ticks >=
                    (unsigned long)(TOKAY_STARTUP_BASE + seen * TOKAY_STARTUP_STEP)) {
                    tokay_report_halt = 1;
                    halt();
                }
            }
        }
#endif
    }
#endif
#ifdef TOKAY_QEMU
    /* QEMU's virt model delivers the architectural virtual timer (INTID 27). */
    SYSTEM_WRITE_WORD(CNT_TVAL, TIMER_RELOAD);
#else
    /* Zuma Pro delivers the non-secure physical timer (INTID 30) to this EL1
     * boot CPU, not the virtual timer. Program and enable it on every tick. */
    {
        uint64_t reload = TIMER_RELOAD, enable = 1;
        __asm__ volatile("msr cntp_tval_el0, %x0" :: "r"(reload) : "memory");
        __asm__ volatile("msr cntp_ctl_el0, %x0" :: "r"(enable) : "memory");
    }
#endif
#else
    SYSTEM_WRITE_WORD(CNT_TVAL, TIMER_RELOAD);
#endif
    /* Ensure that the timer deasserts the IRQ before GIC EOIR/DIR.
     * This is sufficient to remove the pending state from the GICR
     * and avoid the interrupt happening twice because of the level
     * sensitive configuration. */
    isb();
}
#endif /* !CONFIG_KERNEL_MCS */

BOOT_CODE void initGenericTimer(void);

#ifdef CONFIG_ARM_HYPERVISOR_SUPPORT
#include <arch/object/vcpu.h>

/** MODIFIES: */
/** DONT_TRANSLATE */
static inline uint64_t read_cntpct(void) UNUSED;
/* Save virtual timer state if there is a VCPU, and stop the timer */
static inline void disable_virt_timer(vcpu_t *vcpu);
/* Restore virtual timer state */
static inline void restore_virt_timer(vcpu_t *vcpu);
/* Check export arch timer */
static inline void check_export_arch_timer(void);
#endif
