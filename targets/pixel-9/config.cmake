# VioletOS: Google Pixel 9 (tokay, Tensor G4 / Zumapro)
declare_platform(tokay KernelPlatformTokay PLAT_TOKAY KernelArchARM)
if(KernelPlatformTokay)
    declare_seL4_arch(aarch64)
    message(VERBOSE "Tokay console selection: ${VioletTokayConsole}; timeout seconds: ${VioletTokayTimeoutSec}")
    # seL4 17 has no ARMv9.2 CPU selection. A53 restricts code generation to
    # the conservative ARMv8.0 subset. Its PA40 and VIPT-I-cache assumptions
    # are provisional until the live ID_AA64MMFR0 and cache state are read.
    set(KernelArmCortexA53 ON)
    set(KernelArchArmV8a ON)
    set(KernelArmGicV3 ON)
    config_set(KernelARMPlatform ARM_PLAT tokay)
    list(APPEND KernelDTSList "src/plat/tokay/board.dts")
    # EL0 physical timer granted only to supervisor-flagged threads (timekeeper).
    config_set(KernelEllisTimerGrant ELLIS_TIMER_GRANT ON)
    declare_default_headers(TIMER_FREQUENCY 24576000 MAX_IRQ 1019 NUM_PPI 32
        TIMER drivers/timer/arm_generic.h INTERRUPT_CONTROLLER arch/machine/gic_v3.h)
endif()
add_sources(DEP "KernelPlatformTokay" CFILES src/arch/arm/machine/gic_v3.c src/arch/arm/machine/l2c_nop.c)
