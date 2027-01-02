// Wi-Fi bring-up for the Pixel 9: the Broadcom 4390 endpoint on PCIe channel 1.
//
// This is the first step of the root complex's own sequence, not the whole of
// it: it powers the endpoint (WLAN_EN, PERST), opens the PHY isolation bit in
// the PMU, enables the link and its PCS lane in the sysreg, marks the window
// shareable and opens the S2MPU for the endpoint's DMA. Google's
// `exynos_pcie_rc_establish_link` does much more before it enables the link
// state machine (a PHY reset, calibration and equalisation), so a link that
// does not train here says the rest of that sequence is required, not that
// the chip is absent.
//
// The outcome is a small code the caller turns into the length of the hold:
//   0  a step faulted
//   1  powered, and every readback took the value it was written
//   2  the link state machine was enabled and the link did not come up
//   3  the link came up
// With TOKAY_WIFI_FIELD the code is a nibble of one register read after the
// power-up instead, which is how the Mac sees the state without the log.
//
// Nothing here writes storage or a partition, and no host input is accepted.
#include "radio_probe.h"

int probe_read32(uint64_t addr, uint32_t *out);
int probe_write32(uint64_t addr, uint32_t value);
uint64_t read_counter(void);
void read_cpu_state(uint64_t out[10]);
uint64_t el3_write_reg(uint64_t addr, uint32_t value);

// gph3 holds WLAN_EN (pin 4), PERST (pin 0), the endpoint's DEV_WAKE (pin 5) and
// the clock request (pin 1).
#define WIFI_PIN_BANK     0x13040000ul
#define WIFI_REG_ON_PIN   4u
#define WIFI_PERST_PIN    0u
#define WIFI_DEV_WAKE_PIN 5u
#define WIFI_CLKREQ_PIN   1u

#define WIFI_PMU_CH1      0x15463ec8ul // pmu-offset 0x3ec8 for channel 1
#define WIFI_PMU_PHY_BYPASS 1u
#define WIFI_SYSREG       0x13020000ul
#define WIFI_SYSREG_PHY   0x0cu
#define WIFI_SYSREG_LINK1 (1u << 15)
#define WIFI_SYSREG_PCS_LANE0 (1u << 12)
#define WIFI_SYSREG_SHAR  0x730u
#define WIFI_S2MPU        0x131f0000ul
#define WIFI_S2MPU_VID_CLR 0x54u

#define WIFI_ELBI         0x13120000ul
#define WIFI_ELBI_LTSSM_ENABLE 0x054u
#define WIFI_ELBI_RDLH_LINKUP  0x2c8u

#ifndef TOKAY_WIFI_STAGE
#define TOKAY_WIFI_STAGE 1
#endif

static uint64_t wifi_hz = 24576000ul;

__attribute__((unused)) static void wifi_poll(void);

// The download's phases, announced as they pass. A build can stop at one,
// which is how a step that ends the trial is found without a log.
#ifdef TOKAY_WIFI_STOP_AT
#define WIFI_PHASE(n, name) do { \
    out_str("wifi: phase "); out_dec(n); out_str(" "); out_str(name); out_char('\n'); \
    if (TOKAY_WIFI_STOP_AT == (n)) { \
        out_str("wifi: stopping at this phase\\n"); \
        return 20 + (n); \
    } \
} while (0)
#else
#define WIFI_PHASE(n, name) do { \
    out_str("wifi: phase "); out_dec(n); out_str(" "); out_str(name); out_char('\n'); \
} while (0)
#endif

// Every delay serves the gadget too, so a host read never waits on a long one:
// the log is readable while the probe works.
static void wifi_delay_us(uint64_t us) {
    uint64_t start = read_counter();
    while (read_counter() - start < (us * wifi_hz + 999999u) / 1000000u) wifi_poll();
}

static int wifi_pin_output(unsigned pin, int level) {
    uint32_t con = 0, dat = 0;
    if (probe_read32(WIFI_PIN_BANK, &con) || probe_read32(WIFI_PIN_BANK + 4, &dat)) return 0;
    con = (con & ~(0xfu << (4 * pin))) | (1u << (4 * pin));
    dat = level ? (dat | (1u << pin)) : (dat & ~(1u << pin));
    return !probe_write32(WIFI_PIN_BANK, con) && !probe_write32(WIFI_PIN_BANK + 4, dat);
}

// The clock request is a hardware function, not a GPIO: the stock tree's
// pcie1_clkreq group muxes gph3-1 to function 2. Left as a GPIO the endpoint
// never gets its reference clock, and the link stops in POLL ACTIVE.
// The endpoint's configuration window and the outbound ATU, as the driver
// programs them after the link is up: viewport 0, CFG0, bus 1 device 0
// function 0, mapped at the DTS's config window.
#define WIFI_CFG_BASE 0x60ffe000ul
#define WIFI_CFG_SIZE 0x2000u
// The host addresses the endpoint's three memory BARs are assigned: below the
// configuration window, which stays where the device tree puts it.
#define WIFI_MEM_BASE 0x60000000ul
#ifndef WIFI_RAM_BASE
#define WIFI_RAM_BASE 0x2a0000u
#endif
#ifndef WIFI_RAM_SIZE
#define WIFI_RAM_SIZE 0x320000u
#endif
// The 32 KiB window onto the chip's backplane inside BAR0.
#define WIFI_BP_WINDOW 0x8000u
__attribute__((unused)) static int wifi_atu_cfg0(void) {
    static const struct { uint32_t offset; uint32_t value; } atu[] = {
        { 0x300008, (uint32_t)WIFI_CFG_BASE },                          // lower base
        { 0x30000c, 0u },                                               // upper base
        { 0x300010, (uint32_t)WIFI_CFG_BASE + WIFI_CFG_SIZE - 1u },     // limit
        { 0x300014, (1u << 24) | (0u << 19) | (0u << 16) },             // bus 1, dev 0, func 0
        { 0x300018, 0u },                                               // upper target
        { 0x300000, 0x4u },                                             // CR1: CFG0
        { 0x300004, 0x80000000u },                                      // CR2: enable
    };
    for (unsigned i = 0; i < sizeof atu / sizeof atu[0]; i++)
        if (probe_write32(RADIO_PCIE1_DBI + atu[i].offset, atu[i].value)) return 0;
    // The driver drops the transfer-pending bit once the windows are programmed.
    if (probe_write32(WIFI_ELBI + 0x074, 0u)) return 0;
    return 1;
}

#if defined(TOKAY_WIFI_DOWNLOAD) || defined(TOKAY_WIFI_ASR)
// The driver's cold-start workaround for 4390 chip revision 2 and 5 (this
// handset is revision 5): with the BAR0 window on the PMU, turn indirect
// backplane access on, select the regulator control address register, write
// PMU_VREG11, select the regulator control data register, write
// PMU_PFM_KICKSTART_ENABLE, then restore the window and turn indirect access
// off again. dhd_pcie.c calls it "set asr_pfm_kickstart_en to avoid ASR crash
// during cold start".
static int wifi_asr_war(u64 bar0, u64 cfg) {
    uint32_t ssctrl = 0;
    if (probe_read32(cfg + 0x88u, &ssctrl)) return 0;
    out_str("wifi: subsystem control "); out_hex(ssctrl); out_char('\n');
    if (probe_write32(cfg + 0x80u, 0x18018000u)) return 0;      // PMU_BASE
    wifi_delay_us(200);
    {
        uint32_t pmu = 0;
        (void)probe_read32(bar0 + 0u, &pmu);
        out_str("wifi: PMU first word "); out_hex(pmu); out_char('\n');
    }
    if (probe_write32(cfg + 0x88u, ssctrl | 0x40u)) return 0;   // BPACCESS enable
    if (probe_write32(cfg + 0x98u, 0x658u)) return 0;           // RegulatorControlAddr
    if (probe_write32(cfg + 0x9cu, 0xbu)) return 0;             // PMU_VREG11
    if (probe_write32(cfg + 0x98u, 0x65cu)) return 0;           // RegulatorControlData
    if (probe_write32(cfg + 0x9cu, 0x12000u)) return 0;         // PFM kickstart
    {
        uint32_t data = 0;
        (void)probe_read32(cfg + 0x9cu, &data);
        out_str("wifi: regulator control data "); out_hex(data); out_char('\n');
    }
    if (probe_write32(cfg + 0x88u, ssctrl & ~0x40u)) return 0;  // BPACCESS disable
    if (probe_write32(cfg + 0x80u, 0x18000000u)) return 0;      // si_enum_base
    out_str("wifi: ASR workaround applied\n");
    return 1;
}
#endif

#ifdef TOKAY_USB
static void tokay_usb_poll(void);
#endif

// Serve the log while the probe works, so a step that faults still leaves what
// came before it readable.
__attribute__((unused)) static void wifi_poll(void) {
#ifdef TOKAY_USB
    tokay_usb_poll();
#endif
}

#ifdef TOKAY_WIFI_EROM
// One backplane read through the BAR0 window, which is 4 KiB-granular.
static int wifi_dump_read(u64 bar0, u64 cfg, uint32_t *window, uint32_t addr, uint32_t *value) {
    const uint32_t want = addr & ~0xfffu;
    if (want != *window) {
        if (probe_write32(cfg + 0x80u, want)) return 1;
        wifi_delay_us(200);
        *window = want;
    }
    return probe_read32(bar0 + (addr & 0xfffu), value) ? 1 : 0;
}
#endif

#if defined(TOKAY_WIFI_DOWNLOAD) || defined(TOKAY_WIFI_EROM_WALK)
#include "erom_walk.h"

// The walk's reader. The BAR0 window is 4 KiB-granular and is the path the
// driver uses; when a read through it fails, the same address is tried through
// the BAR1 window, which is 4 MiB-granular, and every later read goes that way.
// The number of reads is bounded.
typedef struct {
    u64 bar0, bar1, cfg;
    uint32_t window, bar1_window;
    unsigned reads;
    int use_bar1;
} wifi_bp_t;

static int wifi_bp_read_cb(void *context, uint32_t address, uint32_t *value) {
    wifi_bp_t *bp = context;
    if (++bp->reads > 4096u) return 1;
    if (!bp->use_bar1) {
        const uint32_t want = address & ~0xfffu;
        if (want != bp->window && !probe_write32(bp->cfg + 0x80u, want)) {
            wifi_delay_us(200);
            bp->window = want;
        }
        if (!probe_read32(bp->bar0 + (address & 0xfffu), value)) {
            if (bp->reads <= 48u) {
                out_str("wifi:   read "); out_hex(address);
                out_str(" = "); out_hex(*value); out_char('\n');
            }
            return 0;
        }
        out_str("wifi:   the BAR0 read of "); out_hex(address); out_str(" failed\n");
        bp->use_bar1 = 1;
    }
    {
        const uint32_t want = address & ~0x3fffffu;
        if (want != bp->bar1_window) {
            if (probe_write32(bp->cfg + 0x84u, want)) return 1;
            wifi_delay_us(200);
            bp->bar1_window = want;
        }
        if (probe_read32(bp->bar1 + (address & 0x3fffffu), value)) {
            out_str("wifi:   the BAR1 read of "); out_hex(address); out_str(" failed\n");
            return 1;
        }
        if (bp->reads <= 48u) {
            out_str("wifi:   read "); out_hex(address);
            out_str(" = "); out_hex(*value); out_char('\n');
        }
        return 0;
    }
}

// The chip's memory through the memory BAR. The BAR1 window is 4 MiB-granular
// and the chip's RAM runs past what one window covers, so an address beyond the
// current window moves the window first - the driver's
// dhdpcie_bus_chkandshift_bpoffset does the same before every access.
typedef struct {
    u64 bar, cfg;
    uint32_t window;
} wifi_ram_t;

static int wifi_ram_read(wifi_ram_t *ram, uint32_t address, uint32_t *value) {
    const uint32_t want = address & ~0x3fffffu;
    if (want != ram->window) {
        if (probe_write32(ram->cfg + 0x84u, want)) return 1;
        wifi_delay_us(200);
        ram->window = want;
    }
    return probe_read32(ram->bar + (address & 0x3fffffu), value) ? 1 : 0;
}

static int wifi_ram_write(wifi_ram_t *ram, uint32_t address, uint32_t value) {
    const uint32_t want = address & ~0x3fffffu;
    if (want != ram->window) {
        if (probe_write32(ram->cfg + 0x84u, want)) return 1;
        wifi_delay_us(200);
        ram->window = want;
    }
    return probe_write32(ram->bar + (address & 0x3fffffu), value) ? 1 : 0;
}

// The WL backplane's power. This chip is multi-backplane and the domain that
// holds the ARM, the TCM and the MACs is powered by the host: chipcommon's
// PowerControl register at 0x1e8 takes a request bit at 8 + domain and answers
// with a status bit at 16 + domain. Without it every RAM write is dropped and
// every read returns 0xffffffff.
static int wifi_srpwr_request(u64 bar0, u64 cfg, unsigned domain) {
    uint32_t value = 0, want = 0;
    if (probe_write32(cfg + 0x80u, 0x18000000u)) return 0;
    wifi_delay_us(200);
    if (probe_read32(bar0 + 0x1e8u, &value)) return 0;
    out_str("wifi: PowerControl "); out_hex(value); out_char('\n');
    want = value | (1u << (8u + domain));
    if (probe_write32(bar0 + 0x1e8u, want)) return 0;
    for (unsigned i = 0; i < 1500; i++) {          // 15000 us, the driver's limit
        uint32_t now = 0;
        if (probe_read32(bar0 + 0x1e8u, &now)) return 0;
        if (now & (1u << (16u + domain))) {
            out_str("wifi: the WL domain is powered, PowerControl "); out_hex(now);
            out_char('\n');
            return 1;
        }
        wifi_delay_us(10);
    }
    out_str("wifi: the WL domain did not power\n");
    return 0;
}

#ifndef TOKAY_WIFI_NO_SRPWR_ALL
// Every domain the chip has - PCIe, ARM/BP/SDIO, MAC/Phy Aux and MAC/Phy Main -
// as the driver's power-reload workaround requests them. The firmware's radio
// bring-up may need the MAC domains up before it can finish.
static int wifi_srpwr_all(u64 bar0, u64 cfg) {
    uint32_t value = 0, want = 0;
    if (probe_write32(cfg + 0x80u, 0x18000000u)) return 0;
    wifi_delay_us(200);
    if (probe_read32(bar0 + 0x1e8u, &value)) return 0;
    want = value | 0xf00u;                        // request bits 11:8
    if (probe_write32(bar0 + 0x1e8u, want)) return 0;
    for (unsigned i = 0; i < 1500; i++) {
        uint32_t now = 0;
        if (probe_read32(bar0 + 0x1e8u, &now)) return 0;
        if ((now & 0xf0000u) == 0xf0000u) {
            out_str("wifi: every domain is powered, PowerControl "); out_hex(now);
            out_char('\n');
            return 1;
        }
        wifi_delay_us(10);
    }
    out_str("wifi: not every domain powered\n");
    return 0;
}
#endif

#if !defined(TOKAY_WIFI_NO_WRAPPER_RESET) && !defined(TOKAY_WIFI_NO_DANCE)
// One interface's reset: configuration register 0x70 maps the interface's node
// pointer into the second 4 KiB of BAR0, and idm_reset_control is at 0x140 in
// it. Bit 0 asserts the reset, clearing it releases the attached device.
static int wifi_wrapper_reset(u64 bar0, u64 cfg, uint32_t node_ptr, int assert_reset) {
    uint32_t value = 0, want = 0;
    if (probe_write32(cfg + 0x70u, node_ptr)) return 0;
    wifi_delay_us(200);
    if (probe_read32(bar0 + 0x1140u, &value)) return 0;
    want = assert_reset ? (value | 1u) : (value & ~1u);
    if (probe_write32(bar0 + 0x1140u, want)) return 0;
    for (unsigned i = 0; i < 500; i++) {           // 5000 us, the driver's limit
        uint32_t now = 0;
        if (probe_read32(bar0 + 0x1140u, &now)) return 0;
        if ((now & 1u) == (want & 1u)) return 1;
        wifi_delay_us(10);
    }
    out_str("wifi: the wrapper at "); out_hex(node_ptr);
    out_str(assert_reset ? " did not enter reset\n" : " did not leave reset\n");
    return 0;
}

#endif

// Chipcommon's EromPtrOffset, then the chip's cores: the ARM's DMP control
// register and its interfaces' node pointers, which is what the driver's reset
// sequence needs. The OOBR is the fallback when EROM2 stops early.
static int wifi_find_arm(u64 bar0, u64 bar1, u64 cfg, erom_core_t *arm, erom_core_t *all,
                         unsigned *count) {
    wifi_bp_t bp = { bar0, bar1, cfg, 0xffffffffu, 0u, 0, 0 };
    uint32_t ptr = 0;
    int stopped = 0;
    if (probe_write32(cfg + 0x80u, 0x18000000u)) return 0;
    bp.window = 0x18000000u;
    if (probe_read32(bar0 + 0xfcu, &ptr)) return 0;
    out_str("wifi: EromPtrOffset "); out_hex(ptr); out_char('\n');
    unsigned found = erom_walk(wifi_bp_read_cb, &bp, ptr, all, EROM_MAX_CORES, &stopped);
    out_str("wifi: EROM2 named "); out_dec(found);
    out_str(stopped == 1 ? " cores and ended\n" : " cores before it ran out\n");
    const erom_core_t *hit = 0;
    for (unsigned i = 0; i < found; i++)
        if (all[i].id == EROM_ARM_CA7 || all[i].id == EROM_ARM_CR4) hit = &all[i];
    if (!hit) {
        // EROM2 stopped before the ARM's entry: the OOBR still names it, without
        // its interfaces.
        found = erom_oobr_cores(wifi_bp_read_cb, &bp, ptr, all, EROM_MAX_CORES);
        out_str("wifi: the OOBR holds "); out_dec(found); out_str(" cores\n");
        for (unsigned i = 0; i < found; i++)
            if (all[i].id == EROM_ARM_CA7 || all[i].id == EROM_ARM_CR4) hit = &all[i];
    }
    if (count) *count = found;
    out_str(bp.use_bar1 ? "wifi: the walk read through the BAR1 window\n"
                        : "wifi: the walk read through the BAR0 window\n");
    if (bp.use_bar1) (void)probe_write32(cfg + 0x84u, 0u);
    if (!hit) { out_str("wifi: no ARM core in the tables\n"); return 0; }
    *arm = *hit;
    out_str("wifi: the ARM core's DMP control register is "); out_hex(arm->dmpctrl);
    out_str(" and it has "); out_dec(arm->ifaces); out_str(" interfaces\n");
    for (unsigned i = 0; i < arm->ifaces && i < EROM_MAX_IFACES; i++) {
        out_str("wifi:   interface "); out_dec(i);
        out_str(" node "); out_hex(arm->iface[i].node_ptr);
        out_str(arm->iface[i].master ? " master" : " slave");
        out_str(" type "); out_dec(arm->iface[i].node_type);
        out_str(" bpid "); out_dec(arm->iface[i].bpid); out_char('\n');
    }
    return 1;
}

#if !defined(TOKAY_WIFI_NO_WRAPPER_RESET) && !defined(TOKAY_WIFI_NO_DANCE)
// True when an interface's node pointer is shared with another core: the driver
// skips those in both reset loops.
static int wifi_node_is_shared(const erom_core_t *all, unsigned count, uint32_t node_ptr,
                               unsigned self) {
    for (unsigned i = 0; i < count; i++) {
        if (i == self) continue;
        for (unsigned k = 0; k < all[i].ifaces && k < EROM_MAX_IFACES; k++)
            if (all[i].iface[k].node_ptr == node_ptr) return 1;
    }
    return 0;
}
#endif
#endif
#ifdef TOKAY_WIFI_DOWNLOAD
// The same read-modify-write against a shadow of the register instead of the
// register itself. Once the core is halted its DMP control register stops
// answering reads - a read there never completes - so every step after the halt
// has to work from the value the last read gave.
static int wifi_arm_cflags_shadow(u64 bar0, u64 cfg, uint32_t addr, uint32_t mask, uint32_t val,
                                  uint32_t *shadow) {
    const uint32_t want = (*shadow & ~mask) | (val & mask);
    if (probe_write32(cfg + 0x80u, addr & ~0xfffu)) return 0;
    wifi_delay_us(200);
    if (probe_write32(bar0 + (addr & 0xfffu), want)) return 0;
    *shadow = want;
    return 1;
}

#endif

static int wifi_clkreq_function(void) {
    uint32_t con = 0;
    if (probe_read32(WIFI_PIN_BANK, &con)) return 0;
    con = (con & ~(0xfu << (4 * WIFI_CLKREQ_PIN))) | (0x2u << (4 * WIFI_CLKREQ_PIN));
    return !probe_write32(WIFI_PIN_BANK, con);
}

// The stock tree's pinctrl state for a gph3 pin: a function, a pull and a drive
// strength, four bits each. The probe set only the function, and the tree asks
// for a strong drive on PERST and the clock request and a pull on the clock
// request - a pin the endpoint cannot see is a link that never leaves DETECT.
#define WIFI_PIN_DRV 0x0c
static int wifi_pin_setup(unsigned pin, uint32_t function, uint32_t pull, uint32_t drive) {
    uint32_t con = 0, pud = 0, drv = 0;
    if (probe_read32(WIFI_PIN_BANK, &con) || probe_read32(WIFI_PIN_BANK + 8, &pud) ||
        probe_read32(WIFI_PIN_BANK + WIFI_PIN_DRV, &drv)) return 0;
    con = (con & ~(0xfu << (4 * pin))) | (function << (4 * pin));
    pud = (pud & ~(0xfu << (4 * pin))) | (pull << (4 * pin));
    drv = (drv & ~(0xfu << (4 * pin))) | (drive << (4 * pin));
    return !probe_write32(WIFI_PIN_BANK, con) && !probe_write32(WIFI_PIN_BANK + 8, pud) &&
           !probe_write32(WIFI_PIN_BANK + WIFI_PIN_DRV, drv);
}

// The five groups the stock pcie node selects, in its order.
static int wifi_pinctrl(void) {
    int ok = wifi_pin_setup(WIFI_CLKREQ_PIN, 0x2u, 0x3u, 0x3u);   // pcie1_clkreq
    ok &= wifi_pin_setup(WIFI_PERST_PIN, 0x1u, 0x0u, 0x3u);      // pcie1_perst
    ok &= wifi_pin_setup(WIFI_REG_ON_PIN, 0x1u, 0x0u, 0x0u);     // cfg_wlanen
    ok &= wifi_pin_setup(WIFI_DEV_WAKE_PIN, 0x0u, 0x1u, 0x0u);   // wlan_dev_wake
    return ok;
}

static int wifi_pin_input(unsigned pin) {
    uint32_t con = 0;
    if (probe_read32(WIFI_PIN_BANK, &con)) return 0;
    return !probe_write32(WIFI_PIN_BANK, con & ~(0xfu << (4 * pin)));
}

// ---- the endpoint's clocks, from Google's cmucal tables --------------------
// The endpoint sits on HSI2's single-lane controller (PCIE_GEN3A_1), whose
// gates live in CMU_HSI2 at 0x13000000. The root complex's own registers fault
// until the block has a clock, which is what an unclocked block does, and the
// bootloader leaves these gates wherever it liked.
#define WIFI_CMU_HSI2 0x13000000ul
static const uint64_t wifi_gate_list[] = {
    WIFI_CMU_HSI2 + 0x209c, // PHY APB pclk
    WIFI_CMU_HSI2 + 0x20a4, // the integration layer's clock
    WIFI_CMU_HSI2 + 0x2088, // DBI aclk
    WIFI_CMU_HSI2 + 0x208c, // master aclk
    WIFI_CMU_HSI2 + 0x2090, // slave aclk
    WIFI_CMU_HSI2 + 0x2094, // the sub-controller's driver APB clock
    WIFI_CMU_HSI2 + 0x201c, // the PHY reference clock in
    WIFI_CMU_HSI2 + 0x2098, // PHY debug APB pclk
};
#define WIFI_GATE_COUNT (sizeof wifi_gate_list / sizeof wifi_gate_list[0])
#define WIFI_CLK_CG_VAL (1u << 21)
#define WIFI_CLK_MANUAL (1u << 20)
#define WIFI_CLK_AUTO   (1u << 28)

// Force one clock gate on: manual, clock running, no automatic gating. The
// Bluetooth probe does the same for UART18's gates.
static int wifi_clock_gate_on(uint64_t address) {
    uint32_t word = 0;
    if (probe_read32(address, &word)) return 0;
    word = (word | WIFI_CLK_MANUAL | WIFI_CLK_CG_VAL) & ~WIFI_CLK_AUTO;
    if (probe_write32(address, word)) return 0;
    if (probe_read32(address, &word)) return 0;
    return (word & WIFI_CLK_CG_VAL) && (word & WIFI_CLK_MANUAL);
}

__attribute__((unused)) static unsigned wifi_clocks_enable(void) {
    unsigned bits = 0;
    for (unsigned i = 0; i < WIFI_GATE_COUNT && i < 8; i++)
        if (wifi_clock_gate_on(wifi_gate_list[i])) bits |= 1u << i;
    out_str("wifi: clock bits "); out_hex(bits); out_char('\n');
    return bits;
}

#ifdef TOKAY_WIFI_CLOCKS
// Which of the endpoint's clock gates take a forced-on write: one bit each.
int tokay_wifi_clocks(void) {
    uint64_t state[10];
    read_cpu_state(state);
    if (state[3]) wifi_hz = state[3];
    return (int)wifi_clocks_enable();
}
#endif

int tokay_wifi_bringup(void) {
    uint64_t state[10];
    read_cpu_state(state);
    if (state[3]) wifi_hz = state[3];
    out_str("wifi: Broadcom endpoint on PCIe channel 1, stage ");
    out_dec(TOKAY_WIFI_STAGE); out_char('\n');
#ifdef TOKAY_WIFI_FORCE_CLOCKS
    // Before anything reads the root complex: its registers fault until the
    // block has a clock.
    wifi_clocks_enable();
#endif

    // Power: WLAN_EN high for 10 ms, as bcmdhd does, then PERST high for the
    // 15 ms the stock tree's perst-delay-us asks for.
    if (!wifi_pinctrl() ||
        !wifi_pin_output(WIFI_REG_ON_PIN, 0) || !wifi_pin_input(WIFI_DEV_WAKE_PIN) ||
        !wifi_pin_output(WIFI_PERST_PIN, 0) || !wifi_clkreq_function()) {
        out_str("wifi: pin setup failed\n");
        return 0;
    }
    if (!wifi_pin_output(WIFI_REG_ON_PIN, 1)) { out_str("wifi: WLAN_EN failed\n"); return 0; }
#ifndef TOKAY_WIFI_REGON_DELAY_US
#define TOKAY_WIFI_REGON_DELAY_US 10000
#endif
    wifi_delay_us(TOKAY_WIFI_REGON_DELAY_US);
    if (!wifi_pin_output(WIFI_PERST_PIN, 1)) { out_str("wifi: PERST failed\n"); return 0; }
    wifi_delay_us(15000);

    // The PHY isolation bit is protected: the driver writes it through the
    // secure monitor first and falls back to plain MMIO.
    uint32_t pmu = 0;
    if (probe_read32(WIFI_PMU_CH1, &pmu)) { out_str("wifi: PMU read failed\n"); return 0; }
    out_str("wifi: PMU "); out_hex(pmu); out_char('\n');
    if (!(pmu & WIFI_PMU_PHY_BYPASS)) {
        uint64_t smc = el3_write_reg(WIFI_PMU_CH1, pmu | WIFI_PMU_PHY_BYPASS);
        out_str("wifi: EL3 write result "); out_hex(smc); out_char('\n');
        if (probe_read32(WIFI_PMU_CH1, &pmu) || !(pmu & WIFI_PMU_PHY_BYPASS)) {
            if (probe_write32(WIFI_PMU_CH1, pmu | WIFI_PMU_PHY_BYPASS) ||
                probe_read32(WIFI_PMU_CH1, &pmu)) {
                out_str("wifi: PMU write failed\n");
                return 0;
            }
        }
        out_str("wifi: PMU now "); out_hex(pmu); out_char('\n');
    }

    // The sysreg: link 1 and its PCS lane 0, and the HSI2 window shareable.
    uint32_t phy = 0, shar = 0;
    if (probe_read32(WIFI_SYSREG + WIFI_SYSREG_PHY, &phy)) { out_str("wifi: sysreg read failed\n"); return 0; }
    out_str("wifi: sysreg PHY "); out_hex(phy); out_char('\n');
    if (!(phy & (WIFI_SYSREG_LINK1 | WIFI_SYSREG_PCS_LANE0)) &&
        probe_write32(WIFI_SYSREG + WIFI_SYSREG_PHY, phy | WIFI_SYSREG_LINK1 | WIFI_SYSREG_PCS_LANE0)) {
        out_str("wifi: sysreg write failed\n");
        return 0;
    }
    if (probe_read32(WIFI_SYSREG + WIFI_SYSREG_SHAR, &shar) ||
        probe_write32(WIFI_SYSREG + WIFI_SYSREG_SHAR, shar | 3u)) {
        out_str("wifi: sharability write failed\n");
        return 0;
    }

    // The S2MPU in front of the port: without a hypervisor it allows DMA when
    // the per-VID protection is cleared, as the USB probe does for HSI0.
    if (probe_write32(WIFI_S2MPU + WIFI_S2MPU_VID_CLR, 0xffu)) {
        out_str("wifi: S2MPU write failed\n");
        return 0;
    }
    uint32_t s2mpu = 0;
    if (probe_read32(WIFI_S2MPU, &s2mpu)) { out_str("wifi: S2MPU read failed\n"); return 0; }
    out_str("wifi: S2MPU word 0 "); out_hex(s2mpu); out_char('\n');

#if TOKAY_WIFI_STAGE >= 2
    // The link, in the order Google's exynos_pcie_rc_establish_link does it:
    // the reference clock and the channel's idle state, equalisation off, the
    // ELBI words, the root complex's own configuration and the state history
    // buffer, and only then the link state machine. Enabling the state machine
    // on its own faulted and reset the loader.
    //
    // The report is the number of writes that went through, so a trial says
    // how far the sequence got; a write the probe guard catches returns 0, and
    // a write that takes the loader down shows as a trial that comes back as
    // Android. --wifi-stop-after N stops after N writes, which is how the
    // first faulting write is found.
#ifndef TOKAY_WIFI_STOP_AFTER
#define TOKAY_WIFI_STOP_AFTER 0
#endif
    unsigned steps = 0;
#define WIFI_WRITE(address, value)                                                        \
    do {                                                                                   \
        if (probe_write32((address), (value))) {                                           \
            out_str("wifi: write failed at "); out_hex(address); out_char('\n');           \
            return 0;                                                                      \
        }                                                                                  \
        steps++;                                                                           \
        if (TOKAY_WIFI_STOP_AFTER && steps >= TOKAY_WIFI_STOP_AFTER) return (int)steps;    \
    } while (0)
#define WIFI_RMW(address, clear, set)                                                      \
    do {                                                                                   \
        uint32_t held = 0;                                                                 \
        if (probe_read32((address), &held) ||                                              \
            probe_write32((address), (held & ~(clear)) | (set))) {                         \
            out_str("wifi: read-modify-write failed at "); out_hex(address); out_char('\n'); \
            return 0;                                                                      \
        }                                                                                  \
        steps++;                                                                           \
        if (TOKAY_WIFI_STOP_AFTER && steps >= TOKAY_WIFI_STOP_AFTER) return (int)steps;    \
    } while (0)

    // The two steps the driver's power-on does before establish_link: a word in
    // the SOC block, and clearing the PHY's power-down bits. Without the second
    // the endpoint never presents a receiver and the link stops in DETECT.
    WIFI_WRITE(RADIO_PCIE1_SOC + 0x4000, 0x15u);
    {
        uint32_t udbg = 0;
        if (probe_read32(RADIO_PCIE1_UDBG + 0xc700, &udbg) ||
            probe_write32(RADIO_PCIE1_UDBG + 0xc700, udbg | 0x1u)) {
            out_str("wifi: external PLL gating failed\n");
            return 0;
        }
        wifi_delay_us(100);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x000c, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x0928, 0x55u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x0580, 0x02u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x0208, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x1044, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x1048, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x104c, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x1050, 0x00u);
        WIFI_WRITE(RADIO_PCIE1_PHY + 0x185c, 0x00u);
        wifi_delay_us(10);
        steps += 10;   // the reads above are not counted by the macro
    }

    // The channel's PMU word: establish_link sets bit 10 before the PHY reset.
    {
        uint32_t pmu = 0;
        if (probe_read32(WIFI_PMU_CH1, &pmu)) { out_str("wifi: PMU read failed\n"); return 0; }
        if (!(pmu & 0x400u)) {
            el3_write_reg(WIFI_PMU_CH1, pmu | 0x400u);
            if (probe_read32(WIFI_PMU_CH1, &pmu) || !(pmu & 0x400u)) {
                if (probe_write32(WIFI_PMU_CH1, pmu | 0x400u) ||
                    probe_read32(WIFI_PMU_CH1, &pmu)) { out_str("wifi: PMU bit 10 failed\n"); return 0; }
            }
        }
        out_str("wifi: PMU word "); out_hex(pmu); out_char('\n');
    }

    // The endpoint is held in reset while the PHY is configured, and released
    // before the link state machine starts: establish_link sets PERST high
    // after the PHY reset and the equalisation, not at the beginning.
    if (!wifi_pin_output(WIFI_PERST_PIN, 0)) { out_str("wifi: PERST low failed\n"); return 0; }
    wifi_delay_us(1000);

    // The PHY configuration Google's exynos_pcie_rc_pcie_phy_config does for
    // channel 1 with a Broadcom endpoint, which establish_link calls before
    // anything else: the input clock, the external PLL, the PMA and per-lane
    // settings and the PCS, with the PMA reset asserted and released around
    // them. Without it the link trains and never locks.
    static const struct { uint64_t address; uint32_t value; } phy_setup[] = {
        { RADIO_PCIE1_PHY + 0x032c, 0x3 },   // input clock un-gating
        { RADIO_PCIE1_ELBI + 0x0080, 0x4 },  // device type
        { RADIO_PCIE1_ELBI + 0x3a4, 0xf },   // soft power reset
        { RADIO_PCIE1_ELBI + 0x3a4, 0xd },
        { RADIO_PCIE1_ELBI + 0x3a4, 0xf },
        { RADIO_PCIE1_ELBI + 0x1404, 0x1 },  // PMA reset assert
        { RADIO_PCIE1_ELBI + 0x1408, 0x1 },
        { RADIO_PCIE1_ELBI + 0x1400, 0x1 },
        { RADIO_PCIE1_ELBI + 0x1404, 0x0 },
        { RADIO_PCIE1_ELBI + 0x1408, 0x0 },
        { RADIO_PCIE1_ELBI + 0x1400, 0x0 },
        { RADIO_PCIE1_ELBI + 0x3d8, 0x1 },   // slave pending NAK
        // The common PMA settings.
        { RADIO_PCIE1_PHY + 0x0000, 0x88 },
        { RADIO_PCIE1_PHY + 0x001c, 0x66 },
        { RADIO_PCIE1_PHY + 0x01f4, 0x00 },
        { RADIO_PCIE1_PHY + 0x0514, 0x59 },
        { RADIO_PCIE1_PHY + 0x051c, 0x11 },
        { RADIO_PCIE1_PHY + 0x062c, 0x0e },
        { RADIO_PCIE1_PHY + 0x0644, 0x22 },
        { RADIO_PCIE1_PHY + 0x0688, 0x03 },
        { RADIO_PCIE1_PHY + 0x06d4, 0x28 },
        { RADIO_PCIE1_PHY + 0x0788, 0x64 },
        { RADIO_PCIE1_PHY + 0x078c, 0x64 },
        { RADIO_PCIE1_PHY + 0x0790, 0x50 },
        { RADIO_PCIE1_PHY + 0x0794, 0x50 },
        { RADIO_PCIE1_PHY + 0x0944, 0x05 },
        { RADIO_PCIE1_PHY + 0x0948, 0x05 },
        { RADIO_PCIE1_PHY + 0x094c, 0x05 },
        { RADIO_PCIE1_PHY + 0x0950, 0x05 },
        // The 38.4 MHz reference into the external PLL path.
        { RADIO_PCIE1_PHY + 0x0590, 0x02 },
        { RADIO_PCIE1_PHY + 0x07f8, 0xb0 },
        { RADIO_PCIE1_PHY + 0x0730, 0x08 },
        { RADIO_PCIE1_PHY + 0x0344, 0xc0 },  // L1.2 delay
        { RADIO_PCIE1_PHY + 0x0040, 0x04 },
        { RADIO_PCIE1_PHY + 0x0204, 0x03 },
        { RADIO_PCIE1_PHY + 0x02d4, 0x1f },
        { RADIO_PCIE1_PHY + 0x0358, 0x10 },
        { RADIO_PCIE1_PHY + 0x0018, 0x01 },  // ERIO on
        // The lane settings.
        { RADIO_PCIE1_PHY + 0x0514, 0x5b },
        { RADIO_PCIE1_PHY + 0x0608, 0x0c },
        { RADIO_PCIE1_PHY + 0x060c, 0x0f },
        { RADIO_PCIE1_PHY + 0x0610, 0x0f },
        { RADIO_PCIE1_PHY + 0x0614, 0x0f },
        { RADIO_PCIE1_PHY + 0x0618, 0x0f },
        { RADIO_PCIE1_PHY + 0x0510, 0x80 },
        { RADIO_PCIE1_PHY + 0x0688, 0x03 },
        { RADIO_PCIE1_PHY + 0x0644, 0x23 },
        { RADIO_PCIE1_PHY + 0x0624, 0x11 },
        { RADIO_PCIE1_PHY + 0x0630, 0x0f },  // PLL margin for ERIO
        { RADIO_PCIE1_PHY + 0x06d0, 0x53 },
        // The one lane's own block.
        { RADIO_PCIE1_PHY + 0x1140, 0x04 },
        { RADIO_PCIE1_PHY + 0x1144, 0x04 },
        { RADIO_PCIE1_PHY + 0x1148, 0x04 },
        { RADIO_PCIE1_PHY + 0x114c, 0x02 },
        { RADIO_PCIE1_PHY + 0x1150, 0x00 },
        { RADIO_PCIE1_PHY + 0x1154, 0x00 },
        { RADIO_PCIE1_PHY + 0x1158, 0x00 },
        { RADIO_PCIE1_PHY + 0x115c, 0x00 },
        { RADIO_PCIE1_PHY + 0x12cc, 0x1c },
        { RADIO_PCIE1_PHY + 0x12dc, 0x6c },
        { RADIO_PCIE1_PHY + 0x130c, 0x29 },
        { RADIO_PCIE1_PHY + 0x13b4, 0x2f },
        { RADIO_PCIE1_PHY + 0x1a64, 0x05 },
        { RADIO_PCIE1_PHY + 0x1a68, 0x05 },
        { RADIO_PCIE1_PHY + 0x1a84, 0x05 },
        { RADIO_PCIE1_PHY + 0x1a88, 0x05 },
        { RADIO_PCIE1_PHY + 0x1a98, 0x00 },
        { RADIO_PCIE1_PHY + 0x1a9c, 0x00 },
        { RADIO_PCIE1_PHY + 0x1aa8, 0x07 },
        { RADIO_PCIE1_PHY + 0x1ab8, 0x00 },
        { RADIO_PCIE1_PHY + 0x1abc, 0x00 },
        { RADIO_PCIE1_PHY + 0x1af8, 0x90 },
        { RADIO_PCIE1_PHY + 0x1b34, 0x03 },
        { RADIO_PCIE1_PHY + 0x1bb0, 0x03 },
        { RADIO_PCIE1_PHY + 0x1bb4, 0x03 },
        { RADIO_PCIE1_PHY + 0x1bc0, 0x06 },
        { RADIO_PCIE1_PHY + 0x1bc4, 0x06 },
        { RADIO_PCIE1_PHY + 0x1be8, 0x01 },
        { RADIO_PCIE1_PHY + 0x1bf8, 0x04 },
        { RADIO_PCIE1_PHY + 0x1c98, 0x00 },
        { RADIO_PCIE1_PHY + 0x1ca4, 0x81 },
        // The Broadcom endpoint's L1SS exit workaround.
        { RADIO_PCIE1_PHY + 0x1b20, 0x02 },
        { RADIO_PCIE1_PHY + 0x1340, 0x23 },
        { RADIO_PCIE1_PHY + 0x002c, 0x3c },
        // The PCS.
        { RADIO_PCIE1_PCS + 0x190, 0x100b0604 },
        { RADIO_PCIE1_PCS + 0x154, 0x000700d5 },
        { RADIO_PCIE1_PCS + 0x100, 0x16400000 },
        { RADIO_PCIE1_PCS + 0x104, 0x08600000 },
        { RADIO_PCIE1_PCS + 0x114, 0x18500000 },
        { RADIO_PCIE1_PCS + 0x124, 0x60700000 },
        { RADIO_PCIE1_PCS + 0x174, 0x00000007 },
        { RADIO_PCIE1_PCS + 0x178, 0x00000100 },
        { RADIO_PCIE1_PCS + 0x17c, 0x00000700 },
        { RADIO_PCIE1_PCS + 0x110, 0x01600202 },
        // PMA reset release, then the input clock back off and no DBI L1 exit.
        { RADIO_PCIE1_ELBI + 0x1404, 0x1 },
        { RADIO_PCIE1_ELBI + 0x1408, 0x1 },
        { RADIO_PCIE1_ELBI + 0x1400, 0x1 },
        { RADIO_PCIE1_PHY + 0x032c, 0x0 },
        { RADIO_PCIE1_ELBI + 0x1078, 0x1 },
    };
    for (unsigned i = 0; i < sizeof phy_setup / sizeof phy_setup[0]; i++) {
        WIFI_WRITE(phy_setup[i].address, phy_setup[i].value);
        if (phy_setup[i].address == RADIO_PCIE1_ELBI + 0x3a4 ||
            phy_setup[i].address == RADIO_PCIE1_ELBI + 0x1404) wifi_delay_us(10);
    }
    // The external PLL: release its initialisation, override its reset, and
    // select it as the PHY's input clock.
    WIFI_RMW(RADIO_PCIE1_UDBG + 0xc700, 0u, 0x1u);
    WIFI_RMW(RADIO_PCIE1_UDBG + 0xc700, 0x2u, 0u);
    WIFI_RMW(RADIO_PCIE1_SOC + 0x4004, 0x4u, 0u);
    WIFI_RMW(RADIO_PCIE1_SOC + 0x4004, 0u, 0x3u << 4);
    WIFI_RMW(RADIO_PCIE1_PHY + 0x1350, 0u, 0x1u);

    // The reference clock and the channel's idle state.
    WIFI_WRITE(RADIO_PCIE1_UDBG + 0xc800, 0x421u);
    WIFI_WRITE(RADIO_PCIE1_PHY + 0x32c, 0u);

    // Equalisation off, then the endpoint comes out of reset.
    WIFI_WRITE(RADIO_PCIE1_DBI + 0x890, 0x12000u);
    if (!wifi_pin_output(WIFI_PERST_PIN, 1)) { out_str("wifi: PERST high failed\n"); return 0; }
    // The stock tree asks for fifteen milliseconds; a Broadcom endpoint whose
    // own core has to start first may want longer before it answers the poll.
#ifndef TOKAY_WIFI_PERST_DELAY_US
#define TOKAY_WIFI_PERST_DELAY_US 15000
#endif
    wifi_delay_us(TOKAY_WIFI_PERST_DELAY_US);

    // The ELBI words: exit L1 on request, a manual link-down reset, transfers
    // pending, no clock gating in L1, NAK while the AXI is pending, and no DBI
    // exit from L1.
    WIFI_RMW(WIFI_ELBI + 0x3bc, 0u, 0x1u | (0x1u << 4));
    WIFI_WRITE(WIFI_ELBI + 0x3a0, 0x2u);
    WIFI_WRITE(WIFI_ELBI + 0x074, 0x1u);
    WIFI_RMW(WIFI_ELBI + 0x3a8, (0xfu << 8) | (0xfu << 4) | 0xfu, 0u);
    WIFI_WRITE(WIFI_ELBI + 0x474, 0x1u);
    WIFI_WRITE(WIFI_ELBI + 0x1078, 0x1u);

    // The root complex's own configuration: writes to its read-only registers
    // first, then the auxiliary clock, the L1 substates and the power control.
    WIFI_WRITE(RADIO_PCIE1_DBI + 0x8bc, 0x1u);
    WIFI_WRITE(RADIO_PCIE1_DBI + 0xb40, 0x1au);
    WIFI_WRITE(RADIO_PCIE1_DBI + 0xb44, 0xeau);
    WIFI_WRITE(RADIO_PCIE1_DBI + 0x44, 0u);

    // The state history buffer the driver's link-up path enables.
    WIFI_RMW(WIFI_ELBI + 0xc00, 0x4u, 0u);
    WIFI_WRITE(WIFI_ELBI + 0xc04, 0xffffffffu);
    WIFI_WRITE(WIFI_ELBI + 0xc08, 0xffffffffu);
    WIFI_RMW(WIFI_ELBI + 0xc00, 0u, 0x3u);

    // The link state machine, then watch it.
    if (probe_write32(WIFI_ELBI + WIFI_ELBI_LTSSM_ENABLE, 1u)) {
        out_str("wifi: LTSSM enable failed\n");
        return 0;
    }
    steps++;
    if (TOKAY_WIFI_STOP_AFTER && steps >= TOKAY_WIFI_STOP_AFTER) return (int)steps;
    uint32_t word = 0;
#ifdef TOKAY_WIFI_LINK_ONCE
    // One read after the training has had time to finish: a read while the link
    // is still training took the loader down, so the trial says whether the
    // single later read works and what it says. The driver's own loop waits
    // about two seconds.
#ifndef TOKAY_WIFI_LINK_DELAY_US
#define TOKAY_WIFI_LINK_DELAY_US 50000
#endif
    wifi_delay_us(TOKAY_WIFI_LINK_DELAY_US);
    if (probe_read32(WIFI_ELBI + WIFI_ELBI_RDLH_LINKUP, &word)) {
        out_str("wifi: link state read failed\n");
        return 0;
    }
    out_str("wifi: link word "); out_hex(word);
    out_str(" state "); out_hex(radio_ltssm_state(word)); out_char('\n');
    // 0x11 is L0: the state the driver waits for before it programs the windows.
    if (radio_ltssm_state(word) != 0x11u) {
        // One more than the state, so 0 still means the read failed: where the
        // training stops says what is missing.
        return 1 + (int)radio_ltssm_state(word);
    }
#ifdef TOKAY_WIFI_ENDPOINT
    // The link is up: program the outbound configuration window the driver
    // programs after establish_link, then read the endpoint's first
    // configuration word. The report is one byte of it, so four trials spell out
    // the vendor and device identifiers.
    if (!wifi_atu_cfg0()) { out_str("wifi: ATU programming failed\n"); return 0; }
    uint32_t id = 0;
    if (probe_read32(WIFI_CFG_BASE, &id)) { out_str("wifi: config read failed\n"); return 0; }
    out_str("wifi: endpoint id "); out_hex(id); out_char('\n');
#ifdef TOKAY_WIFI_BP_REG
    // One of the endpoint's backplane window registers, which the published
    // driver names as configuration-space offsets 0x80, 0x84 and 0x8c. The
    // report is one byte of it, so a few trials spell out what the bootloader
    // left there - which is what decides how the window is addressed.
    {
        static const uint32_t offsets[3] = { 0x80u, 0x84u, 0x8cu };
        uint32_t word = 0;
        if (probe_read32(WIFI_CFG_BASE + offsets[TOKAY_WIFI_BP_REG], &word)) {
            out_str("wifi: window register read failed\n");
            return 0;
        }
        out_str("wifi: window register "); out_hex(offsets[TOKAY_WIFI_BP_REG]);
        out_str(" = "); out_hex(word); out_char('\n');
        return (int)((word >> (8 * TOKAY_WIFI_BP_BYTE)) & 0xffu);
    }
#endif
#ifdef TOKAY_WIFI_ATU_SCAN
    // Which outbound viewport stride does this root complex use? Write the
    // enable bit to a candidate CR2 offset and read it back: the report is the
    // index of the first candidate that holds it, 0 when none does. Viewport 0
    // is known to be at 0x300000; this finds where viewport 1 is.
    {
        static const uint32_t candidates[] = { 0x300100u, 0x300200u, 0x301000u, 0x310000u, 0x300400u };
        for (unsigned i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
            uint32_t readback = 0;
            if (probe_write32(RADIO_PCIE1_DBI + candidates[i] + 0x004u, 0x80000000u)) continue;
            if (probe_read32(RADIO_PCIE1_DBI + candidates[i] + 0x004u, &readback)) continue;
            out_str("wifi: ATU candidate "); out_hex(candidates[i]);
            out_str(" CR2 "); out_hex(readback); out_char('\n');
            if (readback & 0x80000000u) return (int)(i + 1);
        }
        return 0;
    }
#endif
#ifdef TOKAY_WIFI_MEM
    // Program the endpoint's three memory BARs and the root complex's outbound
    // memory window, then prove the window: write the value bcmdhd writes to say
    // the host is ready (BAR0 + 0x144) and read it back. 1 = the round trip
    // matched, 2 = it did not, 0 = a step failed.
    {
        // Each base is aligned to its own BAR's length: BAR2 is 4 MiB, and an
        // address that is not 4 MiB-aligned does not read back (the endpoint
        // rejects it), which is what the bar check showed.
        static const uint32_t bases[3] = { WIFI_MEM_BASE, WIFI_MEM_BASE + 0x00400000u,
                                           WIFI_MEM_BASE + 0x00800000u };
        static const uint32_t sizes[3] = { 0x00010000u, 0x00400000u, 0x00100000u };
        static const unsigned slots[3] = { 0, 2, 4 };
        uint32_t command = 0, readback = 0;
        if (probe_read32(WIFI_CFG_BASE + 0x04u, &command)) return 0;
        // Memory Space Enable, and bus mastering for the chip's own DMA.
        if (probe_write32(WIFI_CFG_BASE + 0x04u, command | 0x6u)) return 0;
        for (unsigned i = 0; i < 3; i++) {
            if (probe_write32(WIFI_CFG_BASE + 0x10u + 4u * slots[i], bases[i])) return 0;
            if (probe_write32(WIFI_CFG_BASE + 0x14u + 4u * slots[i], 0u)) return 0;
        }
        // Outbound viewport 1, memory type, identity target.
        {
            // Outbound viewport 1 sits one viewport (0x100) above viewport 0,
            // which this probe already uses for configuration cycles.
            static const struct { uint32_t offset; uint32_t value; } atu[] = {
                { 0x300108, bases[0] },
                { 0x30010c, 0u },
                { 0x300110, bases[0] + 0x00900000u - 1u },
                { 0x300114, bases[0] },
                { 0x300118, 0u },
                { 0x300100, 0x0u },                                       // CR1: MEM
                { 0x300104, 0x80000000u },                                // CR2: enable
            };
            for (unsigned i = 0; i < sizeof atu / sizeof atu[0]; i++)
                if (probe_write32(RADIO_PCIE1_DBI + atu[i].offset, atu[i].value)) return 0;
            // The driver drops the transfer-pending bit once every window is
            // programmed; without it the configuration cycles and the memory
            // cycles of this sequence can still be pending.
            if (probe_write32(WIFI_ELBI + 0x074u, 0u)) return 0;
            uint32_t cr2 = 0;
            if (probe_read32(RADIO_PCIE1_DBI + 0x300104u, &cr2)) return 0;
            out_str("wifi: memory window CR2 "); out_hex(cr2); out_char('\n');
        }
#ifdef TOKAY_WIFI_BP_SCAN
        // Every 4 KiB of BAR0 and the four window registers in configuration
        // space: where the chip's backplane window sits and what it holds. The
        // report is the 4 KiB page whose first word's low half is the chip id
        // 0x4390, or 0 when no page holds it.
        {
            for (unsigned i = 0; i < 4; i++) {
                uint32_t word = 0;
                if (probe_read32(WIFI_CFG_BASE + 0x80u + 4u * i, &word)) continue;
                out_str("wifi: window register +"); out_hex(0x80u + 4u * i);
                out_str(" = "); out_hex(word); out_char('\n');
            }
            unsigned page = 0;
            for (unsigned i = 0; i < 16; i++) {
                uint32_t word = 0, next = 0;
                if (probe_read32(bases[0] + i * 0x1000u, &word)) {
                    out_str("wifi: BAR0 +"); out_hex(i * 0x1000u);
                    out_str(" FAULT\n");
                    continue;
                }
                (void)probe_read32(bases[0] + i * 0x1000u + 4u, &next);
                out_str("wifi: BAR0 +"); out_hex(i * 0x1000u);
                out_str(" = "); out_hex(word); out_str(" "); out_hex(next);
                out_char('\n');
                if ((word & 0xffffu) == 0x4390u) page = i + 1;
            }
            out_str("wifi: chip id page "); out_dec(page); out_char('\n');
            return (int)page;
        }
#endif
#ifdef TOKAY_WIFI_WIN_SCAN
        // Which BAR0 page each window register controls, and what the register
        // holds: dump the endpoint's configuration space, then write a known
        // backplane address into one window register at a time and dump every
        // 4 KiB page of BAR0 again. A page whose contents change is that
        // register's window. The chip's own RAM in BAR2 is checked the same way:
        // the firmware download writes it at 0x2a0000 and polls 0x5bfffc.
        {
            for (unsigned i = 0; i < 64; i++) {
                uint32_t word = 0;
                if (probe_read32(WIFI_CFG_BASE + 4u * i, &word)) continue;
                out_str("wifi: cfg +"); out_hex(4u * i);
                out_str(" = "); out_hex(word); out_char('\n');
            }
            for (unsigned i = 0; i < 16; i++) {
                uint32_t word = 0;
                if (probe_read32(bases[0] + i * 0x1000u, &word)) continue;
                out_str("wifi: base BAR0 +"); out_hex(i * 0x1000u);
                out_str(" = "); out_hex(word); out_char('\n');
            }
            {
                uint32_t word = 0, back = 0;
                if (!probe_read32(bases[1] + 0x2a0000u, &word)) {
                    out_str("wifi: BAR2 RAM base = "); out_hex(word); out_char('\n');
                }
                if (!probe_read32(bases[1] + 0x5bfffcu, &word)) {
                    out_str("wifi: BAR2 RAM last word = "); out_hex(word); out_char('\n');
                }
                if (!probe_write32(bases[1] + 0x2a0000u + 8u, 0xa5a5a5a5u) &&
                    !probe_read32(bases[1] + 0x2a0000u + 8u, &back)) {
                    out_str("wifi: BAR2 RAM round trip "); out_hex(back); out_char('\n');
                }
                if (!probe_read32(bases[2] + 0u, &word)) {
                    out_str("wifi: BAR4 first word = "); out_hex(word); out_char('\n');
                }
            }
            static const uint32_t regs[2] = { 0x80u, 0x8cu };
            static const uint32_t targets[2] = { 0x18000000u, 0x18100000u };
            for (unsigned r = 0; r < 2; r++) {
                uint32_t original = 0;
                (void)probe_read32(WIFI_CFG_BASE + regs[r], &original);
                for (unsigned t = 0; t < 2; t++) {
                    if (probe_write32(WIFI_CFG_BASE + regs[r], targets[t])) {
                        out_str("wifi: window write FAULT\n");
                        continue;
                    }
                    wifi_delay_us(200);
                    out_str("wifi: window +"); out_hex(regs[r]);
                    out_str(" = "); out_hex(targets[t]); out_char('\n');
                    for (unsigned i = 0; i < 16; i++) {
                        uint32_t word = 0;
                        if (probe_read32(bases[0] + i * 0x1000u, &word)) continue;
                        out_str("wifi:   BAR0 +"); out_hex(i * 0x1000u);
                        out_str(" = "); out_hex(word); out_char('\n');
                    }
                }
                (void)probe_write32(WIFI_CFG_BASE + regs[r], original);
                out_str("wifi: window +"); out_hex(regs[r]);
                out_str(" restored to "); out_hex(original); out_char('\n');
            }
            return 0;
        }
#endif
#ifdef TOKAY_WIFI_BP_MAP
        // The backplane map, read through the BAR1 window the driver calls
        // PCI_BAR1_WIN (configuration offset 0x84): with the window at 0, the
        // first word of BAR1 is backplane address 0, the FLOPS reset vector the
        // driver reads to tell whether the vector is secured; then every 4 KiB
        // page of six 64 KiB ranges. A page whose first two words are all ones
        // is not logged.
        {
            uint32_t word = 0, next = 0;
            if (!probe_read32(bases[1] + 0u, &word)) {
                out_str("wifi: FLOPS vector "); out_hex(word); out_char('\n');
            }
            next = 0;
            (void)probe_read32(bases[1] + 4u, &next);
            out_str("wifi: FLOPS +4 "); out_hex(next); out_char('\n');
            static const uint32_t mapbases[6] = { 0x18000000u, 0x18100000u, 0x18200000u,
                                                  0x18300000u, 0x18400000u, 0x18500000u };
            for (unsigned b = 0; b < 6; b++) {
                if (probe_write32(WIFI_CFG_BASE + 0x84u, mapbases[b])) {
                    out_str("wifi: BAR1 window write FAULT\n");
                    continue;
                }
                wifi_delay_us(200);
                out_str("wifi: backplane "); out_hex(mapbases[b]); out_char('\n');
                for (unsigned i = 0; i < 16; i++) {
                    word = 0;
                    next = 0;
                    if (probe_read32(bases[1] + i * 0x1000u, &word)) continue;
                    (void)probe_read32(bases[1] + i * 0x1000u + 4u, &next);
                    if (word == 0xffffffffu && next == 0xffffffffu) continue;
                    out_str("wifi:   +"); out_hex(i * 0x1000u);
                    out_str(" = "); out_hex(word); out_str(" "); out_hex(next);
                    out_char('\n');
                }
            }
            (void)probe_write32(WIFI_CFG_BASE + 0x84u, 0u);
            out_str("wifi: BAR1 window back at 0\n");
            return 0;
        }
#endif
#ifdef TOKAY_WIFI_EROM_WALK
        // The EROM walk on its own: read-only, and it names the ARM core's DMP
        // control register if the table has one. 1 = found, 2 = no ARM core,
        // 0 = a read failed.
        {
            erom_core_t arm, all[EROM_MAX_CORES];
            unsigned cores = 0;
            if (!wifi_find_arm(bases[0], bases[1], WIFI_CFG_BASE, &arm, all, &cores)) return 2;
            return 1;
        }
#endif
#ifdef TOKAY_WIFI_EROM
        // The chip's core table, dumped rather than parsed: EROM1 (two words per
        // core), EROM2 (the interface and address descriptors) and the OOBR, from
        // chipcommon's EromPtrOffset. EROM2 stops at the table's 0xffffffff end
        // marker.
        {
            uint32_t window = 0xffffffffu, ptr = 0;
            if (probe_write32(WIFI_CFG_BASE + 0x80u, 0x18000000u)) {
                out_str("wifi: window write FAULT\n");
                return 0;
            }
            window = 0x18000000u;
            if (probe_read32(bases[0] + 0xfcu, &ptr)) {
                out_str("wifi: EromPtr read failed\n");
                return 0;
            }
            const uint32_t erom2 = ptr & 0xfffffff8u, erom1 = erom2 & ~0xfffu;
            out_str("wifi: EromPtrOffset "); out_hex(ptr);
            out_str(" EROM1 base "); out_hex(erom1);
            out_str(" length "); out_hex(erom2 - erom1);
            out_str(" cores "); out_dec((erom2 - erom1) / 8u); out_char('\n');
            {
                unsigned words = (erom2 - erom1) / 4u;
                if (words > 128) words = 128;
                for (unsigned i = 0; i < words; i++) {
                    uint32_t word = 0;
                    if (wifi_dump_read(bases[0], WIFI_CFG_BASE, &window, erom1 + 4u * i, &word)) {
                        out_str("wifi: EROM1 +"); out_hex(4u * i); out_str(" FAULT\n");
                        continue;
                    }
                    out_str("wifi: EROM1 +"); out_hex(4u * i);
                    out_str(" = "); out_hex(word); out_char('\n');
                }
            }
            for (unsigned i = 0; i < 400; i++) {
                uint32_t word = 0;
                const uint32_t at = erom2 + 4u * i;
                if (wifi_dump_read(bases[0], WIFI_CFG_BASE, &window, at, &word)) {
                    out_str("wifi: EROM2 "); out_hex(at); out_str(" FAULT\n");
                    break;
                }
                out_str("wifi: EROM2 "); out_hex(at);
                out_str(" = "); out_hex(word); out_char('\n');
                if (word == 0xffffffffu) break;
            }
            {
                const uint32_t oobr = erom2 & ~0x1fffu;
                out_str("wifi: OOBR base "); out_hex(oobr); out_char('\n');
                for (unsigned i = 0; i < 128; i++) {
                    uint32_t word = 0;
                    const uint32_t at = oobr + 4u * i;
                    if (wifi_dump_read(bases[0], WIFI_CFG_BASE, &window, at, &word)) {
                        out_str("wifi: OOBR "); out_hex(at); out_str(" FAULT\n");
                        break;
                    }
                    out_str("wifi: OOBR "); out_hex(at);
                    out_str(" = "); out_hex(word); out_char('\n');
                    if (word == 0xffffffffu) break;
                }
            }
            (void)probe_write32(WIFI_CFG_BASE + 0x80u, 0x18000000u);
            return 0;
        }
#endif
#ifdef TOKAY_WIFI_ASR
        // The cold-start workaround this chip revision needs, on its own.
        {
            uint32_t before = 0, after = 0;
            (void)probe_read32(bases[0] + 0u, &before);
            if (!wifi_asr_war(bases[0], WIFI_CFG_BASE)) {
                out_str("wifi: the ASR workaround failed\n");
                return 0;
            }
            (void)probe_read32(bases[0] + 0u, &after);
            out_str("wifi: chipcommon first word "); out_hex(before);
            out_str(" then "); out_hex(after); out_char('\n');
            return 1;
        }
#endif
#ifdef TOKAY_WIFI_DOWNLOAD
        // The driver's download, in the order dhd_pcie.c does it: the cold-start
        // workaround, the ARM halted through its DMP control register, the last
        // word of RAM cleared for the shared structure, the firmware at the RAM
        // base, the nvram just below the top of RAM with its length token in the
        // last word, the reset vector at backplane address 0, then the halt
        // released and the last word polled for the chip's answer.
        {
            extern const uint32_t tokay_wifi_fw_size;
            extern const uint32_t tokay_wifi_nv_size;
            extern const unsigned char tokay_wifi_fw_start[];
            extern const unsigned char tokay_wifi_nv_start[];
            const uint32_t ram_base = WIFI_RAM_BASE, ram_size = WIFI_RAM_SIZE;
            const uint32_t last_word = ram_base + ram_size - 4u;
            uint32_t dmp = 0, nvram_csm = 0;
            wifi_ram_t ram = { bases[1], WIFI_CFG_BASE, 0u };
            erom_core_t arm, all[EROM_MAX_CORES];
            unsigned cores = 0, self = 0;
            if (!wifi_find_arm(bases[0], bases[1], WIFI_CFG_BASE, &arm, all, &cores)) {
                out_str("wifi: no ARM core to halt\n");
                return 4;
            }
            const uint32_t arm_dmpctrl = arm.dmpctrl;
            WIFI_PHASE(0, "the tables named the ARM");
            for (unsigned i = 0; i < cores; i++)
                if (all[i].dmpctrl == arm.dmpctrl) self = i;
            (void)self;   // only the interface resets use it

            // The ARM core's whole OOBR entry, and its control and status
            // registers: what the wrapper holds decides whether a release
            // actually starts the CPU.
            {
                wifi_bp_t entry = { bases[0], bases[1], WIFI_CFG_BASE, 0xffffffffu, 0u, 0, 0 };
                for (unsigned k = 0; k < 32; k++) {
                    uint32_t value = 0;
                    if (wifi_bp_read_cb(&entry, arm_dmpctrl - 0x48u + 4u * k, &value)) continue;
                    out_str("wifi:   arm entry +"); out_hex(4u * k);
                    out_str(" = "); out_hex(value); out_char('\n');
                }
                uint32_t status = 0;
                if (wifi_bp_read_cb(&entry, arm_dmpctrl + 4u, &status))
                    out_str("wifi: the ARM's status did not read\n");
                else {
                    out_str("wifi: the ARM's status before the halt "); out_hex(status);
                    out_char('\n');
                }
            }
            wifi_poll();
            {
                // The driver turns on the coherent-access bits for the CA7's BAR
                // windows (PCIE_BARCOHERENTACCEN_MASK) before anything else.
                uint32_t ssctrl = 0;
                if (!probe_read32(WIFI_CFG_BASE + 0x88u, &ssctrl) &&
                    !probe_write32(WIFI_CFG_BASE + 0x88u, ssctrl | 0x300u))
                    out_str("wifi: coherent access on, subsystem control ");
                else
                    out_str("wifi: subsystem control ");
                (void)probe_read32(WIFI_CFG_BASE + 0x88u, &ssctrl);
                out_hex(ssctrl); out_char('\n');
            }
            if (!wifi_asr_war(bases[0], WIFI_CFG_BASE)) {
                out_str("wifi: the ASR workaround failed\n");
                return 0;
            }
            WIFI_PHASE(1, "the cold-start workaround is applied");
            // The domain that holds the ARM, the TCM and the MACs has to be
            // powered before anything else: without it every RAM write is dropped
            // and every read is 0xffffffff.
            if (!wifi_srpwr_request(bases[0], WIFI_CFG_BASE, 1u)) {
                out_str("wifi: the WL domain did not power\n");
                return 5;
            }
            WIFI_PHASE(2, "the WL domain is powered");
            wifi_poll();
            {
                wifi_bp_t probe = { bases[0], bases[1], WIFI_CFG_BASE, 0xffffffffu, 0u, 0, 0 };
                if (wifi_bp_read_cb(&probe, arm_dmpctrl, &dmp))
                    out_str("wifi: the DMP control register did not read\n");
                else {
                    out_str("wifi: the DMP control register before the halt "); out_hex(dmp);
                    out_char('\n');
                }
            }
#ifdef TOKAY_WIFI_SOFT_RESET
            {
                // A reduced reset that never takes the core's clock away: each
                // interface's reset is pulsed, and the halt bit is cleared at the
                // end with everything else. Clearing the clock enable first - as
                // the driver's dance does - leaves the DMP register unable to
                // answer, and a write there then never completes.
                uint32_t shadow = dmp;
                // The force-gated clock is pulsed without ever clearing the clock
                // enable: clearing it leaves the DMP register unable to answer,
                // and the next access never completes.
                {
                    if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, 0x2u, 0x2u,
                                                &shadow)) {
                        out_str("wifi: forcing the gated clock did not take\n");
                        return 3;
                    }
                    out_str("wifi:   the gated clock is forced, dmpctrl "); out_hex(shadow);
                    out_char('\n');
                    wifi_delay_us(1);
                    if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, 0x2u, 0x0u,
                                                &shadow)) {
                        out_str("wifi: clearing the gated clock did not take\n");
                        return 3;
                    }
                    out_str("wifi:   the gated clock is released, dmpctrl "); out_hex(shadow);
                    out_char('\n');
                    dmp = shadow;
                }
                for (unsigned i = arm.ifaces; i-- > 0;) {
                    if (i >= EROM_MAX_IFACES) continue;
                    if (wifi_node_is_shared(all, cores, arm.iface[i].node_ptr, self)) {
                        out_str("wifi:   interface "); out_dec(i);
                        out_str(" node "); out_hex(arm.iface[i].node_ptr);
                        out_str(" is also another core's\n");
#ifndef TOKAY_WIFI_RESET_ALL_INTERFACES
                        continue;
#endif
                    }
                    if (!wifi_wrapper_reset(bases[0], WIFI_CFG_BASE, arm.iface[i].node_ptr, 1)) {
                        out_str("wifi: interface "); out_dec(i); out_str(" did not enter reset\n");
                        return 3;
                    }
                    out_str("wifi:   interface "); out_dec(i); out_str(" is in reset\n");
                }
                for (unsigned i = arm.ifaces; i-- > 0;) {
                    if (i >= EROM_MAX_IFACES) continue;
#ifndef TOKAY_WIFI_RESET_ALL_INTERFACES
                    if (wifi_node_is_shared(all, cores, arm.iface[i].node_ptr, self)) continue;
#endif
                    if (!wifi_wrapper_reset(bases[0], WIFI_CFG_BASE, arm.iface[i].node_ptr, 0)) {
                        out_str("wifi: interface "); out_dec(i); out_str(" did not leave reset\n");
                        return 3;
                    }
                    out_str("wifi:   interface "); out_dec(i); out_str(" is out of reset\n");
                }
                dmp = shadow;
            }
#elif !defined(TOKAY_WIFI_NO_DANCE)
            // nci_core_reset_enable's order, with SICF_CPUHALT: clear both clock
            // bits, apply the core bits, assert each interface's reset, enable
            // the clock, force the gated clock, clear both, release each
            // interface's reset, then the clock bits again and the force-gated
            // clock off. An interface whose node pointer is shared with another
            // core is skipped, as the driver skips it.
            {
                // The read above is the last one: from here on the shadow carries it.
                uint32_t shadow = dmp;
                if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, 0x3u, 0x0u,
                                            &shadow)) {
                    out_str("wifi: clearing the clock bits did not take\n");
                    return 3;
                }
                out_str("wifi:   the clock bits are cleared, dmpctrl "); out_hex(shadow);
                out_char('\n');
                wifi_delay_us(1);
                WIFI_PHASE(3, "the clock bits are cleared");
                if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, ~0x3u, 0x20u,
                                            &shadow)) {
                    out_str("wifi: applying the halt bit did not take\n");
                    return 3;
                }
                out_str("wifi:   the halt bit is applied, dmpctrl "); out_hex(shadow);
                out_char('\n');
                wifi_delay_us(1);
                WIFI_PHASE(4, "the halt bit is applied");
#if !defined(TOKAY_WIFI_NO_WRAPPER_RESET) && !defined(TOKAY_WIFI_NO_DANCE)
                for (unsigned i = arm.ifaces; i-- > 0;) {
                    if (i >= EROM_MAX_IFACES) continue;
                    if (wifi_node_is_shared(all, cores, arm.iface[i].node_ptr, self)) {
                        out_str("wifi:   interface "); out_dec(i);
                        out_str(" node "); out_hex(arm.iface[i].node_ptr);
                        out_str(" is also another core's\n");
#ifndef TOKAY_WIFI_RESET_ALL_INTERFACES
                        continue;
#endif
                    }
                    if (!wifi_wrapper_reset(bases[0], WIFI_CFG_BASE, arm.iface[i].node_ptr, 1)) {
                        out_str("wifi: interface "); out_dec(i); out_str(" did not enter reset\n");
                        return 3;
                    }
                    out_str("wifi:   interface "); out_dec(i); out_str(" is in reset\n");
                }
                WIFI_PHASE(5, "the interfaces are in reset");
#endif
                static const struct { uint32_t mask, val; const char *what; } clock[] = {
                    { 0x1u, 0x1u, "enable the clock" },
                    { 0x2u, 0x2u, "force the gated clock" },
                    { 0x3u, 0x0u, "clear both clock bits" },
                };
                for (unsigned s = 0; s < 3; s++) {
                    if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, clock[s].mask,
                                                clock[s].val, &shadow)) {
                        out_str("wifi: "); out_str(clock[s].what); out_str(" did not take\n");
                        return 3;
                    }
                    out_str("wifi:   "); out_str(clock[s].what);
                    out_str(", dmpctrl "); out_hex(shadow); out_char('\n');
                    if (s == 1) wifi_delay_us(1);
                    wifi_poll();
                }
                WIFI_PHASE(6, "the clock bits are set");
#if !defined(TOKAY_WIFI_NO_WRAPPER_RESET) && !defined(TOKAY_WIFI_NO_DANCE)
                for (unsigned i = arm.ifaces; i-- > 0;) {
                    if (i >= EROM_MAX_IFACES) continue;
#ifndef TOKAY_WIFI_RESET_ALL_INTERFACES
                    if (wifi_node_is_shared(all, cores, arm.iface[i].node_ptr, self)) continue;
#endif
                    if (!wifi_wrapper_reset(bases[0], WIFI_CFG_BASE, arm.iface[i].node_ptr, 0)) {
                        out_str("wifi: interface "); out_dec(i); out_str(" did not leave reset\n");
                        return 3;
                    }
                    out_str("wifi:   interface "); out_dec(i); out_str(" is out of reset\n");
                }
                WIFI_PHASE(7, "the interfaces are out of reset");
#endif
                static const struct { uint32_t mask, val; const char *what; } tail[] = {
                    { 0x1u, 0x1u, "enable the clock again" },
                    { 0x2u, 0x2u, "force the gated clock again" },
                    { 0x2u, 0x0u, "drop the force-gated clock" },
                };
                for (unsigned s = 0; s < 3; s++) {
                    if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, tail[s].mask,
                                                tail[s].val, &shadow)) {
                        out_str("wifi: "); out_str(tail[s].what); out_str(" did not take\n");
                        return 3;
                    }
                    out_str("wifi:   "); out_str(tail[s].what);
                    out_str(", dmpctrl "); out_hex(shadow); out_char('\n');
                    if (s == 1) wifi_delay_us(1);
                }
                dmp = shadow;
            }
            WIFI_PHASE(8, "the ARM is halted");
#endif
            out_str("wifi: the ARM is halted, dmpctrl "); out_hex(dmp); out_char('\n');
            if (wifi_ram_write(&ram, last_word, 0u)) {
                out_str("wifi: the shared-structure word write failed\n");
                return 0;
            }
            {
            WIFI_PHASE(9, "the shared-structure word is cleared");
                uint32_t size = tokay_wifi_fw_size, words = (size + 3u) / 4u;
                out_str("wifi: firmware "); out_dec(size); out_str(" bytes\n");
                for (uint32_t i = 0; i < words; i++) {
                    const unsigned char *p = tokay_wifi_fw_start + 4u * i;
                    uint32_t value = 0;
                    for (unsigned b = 0; b < 4; b++) {
                        uint32_t at = 4u * i + b;
                        value |= (uint32_t)(at < size ? p[b] : 0xffu) << (8u * b);
                    }
                    if (wifi_ram_write(&ram, ram_base + 4u * i, value)) {
                        out_str("wifi: firmware write failed at "); out_hex(4u * i); out_char('\n');
                        return 0;
                    }
                    if ((i & 0x3fffu) == 0u) {
                        out_str("wifi:   wrote "); out_hex(4u * i); out_char('\n');
                        wifi_poll();
                    }
                }
            }
            {
            WIFI_PHASE(10, "the firmware is written");
                uint32_t size = tokay_wifi_nv_size;
                uint32_t varsize = (size + 3u) & ~3u;
                uint32_t varaddr = ram_base + (ram_size - 4u) - varsize;
                for (uint32_t i = 0; i < varsize / 4u; i++) {
                    const unsigned char *p = tokay_wifi_nv_start + 4u * i;
                    uint32_t value = 0;
                    for (unsigned b = 0; b < 4; b++) {
                        uint32_t at = 4u * i + b;
                        value |= (uint32_t)(at < size ? p[b] : 0u) << (8u * b);
                    }
                    if (wifi_ram_write(&ram, varaddr + 4u * i, value)) {
                        out_str("wifi: nvram write failed\n");
                        return 0;
                    }
                }
                uint32_t varsizew = varsize / 4u;
                varsizew = (~varsizew << 16) | (varsizew & 0xffffu);
                nvram_csm = varsizew;
                if (wifi_ram_write(&ram, last_word, varsizew)) {
                    out_str("wifi: the length token write failed\n");
                    return 0;
                }
                out_str("wifi: nvram at "); out_hex(varaddr);
                out_str(" token "); out_hex(varsizew); out_char('\n');
                {
                    uint32_t back = 0;
                    (void)wifi_ram_read(&ram, last_word, &back);
                    out_str("wifi:   the token read back "); out_hex(back); out_char('\n');
                }
            }
            {
            WIFI_PHASE(11, "the nvram is written");
                const unsigned char *p = tokay_wifi_fw_start;
                uint32_t resetinstr = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                      ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
                uint32_t back = 0;
                out_str("wifi: reset vector "); out_hex(resetinstr); out_char('\n');
            wifi_poll();
                if (wifi_ram_write(&ram, 0u, resetinstr)) {
                    out_str("wifi: the FLOPS write failed\n");
                    return 0;
                }
                (void)wifi_ram_read(&ram, 0u, &back);
                out_str("wifi: FLOPS readback "); out_hex(back); out_char('\n');
            }
            // The driver's release for a CA7 is one nci_core_cflags(SICF_CPUHALT, 0):
            // the halt bit goes and the clock enable stays. The register is not
            // read afterwards: a read there never completes once the core has
            // been halted.
            {
                uint32_t shadow = dmp;
                if (!wifi_arm_cflags_shadow(bases[0], WIFI_CFG_BASE, arm_dmpctrl, 0x20u, 0u,
                                            &shadow)) {
                    out_str("wifi: the halt bit did not clear\n");
                    return 3;
                }
                dmp = shadow;
            }
            WIFI_PHASE(12, "the reset vector is written");
            out_str("wifi: ARM released, dmpctrl "); out_hex(dmp); out_char('\n');
            wifi_poll();
#ifndef TOKAY_WIFI_NO_SRPWR_ALL
            (void)wifi_srpwr_all(bases[0], WIFI_CFG_BASE);
#endif
#ifdef TOKAY_WIFI_PRESET_WINDOW
            {
                // Set the memory BAR's window to the one the observation will
                // need, before the quiet period, so nothing after it has to move
                // the window while the firmware is running.
                uint32_t answer = 0;
                for (unsigned i = 0; i < 20; i++) {       // the chip answers within a second
                    wifi_delay_us(100000);
                    if (wifi_ram_read(&ram, last_word, &answer)) continue;
                    if (answer != 0u && answer != nvram_csm && answer >= ram_base &&
                        answer <= ram_base + ram_size) break;
                    answer = 0;
                }
                if (answer) {
                    const uint32_t want = answer & ~0x3fffffu;
                    if (!probe_write32(WIFI_CFG_BASE + 0x84u, want)) {
                        ram.window = want;
                        out_str("wifi: the chip answered "); out_hex(answer);
                        out_str(" and the memory window is preset to "); out_hex(want);
                        out_char('\n');
                    }
                } else {
                    out_str("wifi: the chip had not answered before the quiet period\n");
                }
            }
#endif
            // Leave the chip alone while it brings its radio up: a host read of
            // its memory at that moment may be what its interconnect objects to.
#ifdef TOKAY_WIFI_QUIET_SECONDS
            out_str("wifi: leaving the chip alone for "); out_dec(TOKAY_WIFI_QUIET_SECONDS);
            out_str(" s\n");
#ifdef TOKAY_WIFI_QUIET_POLL
            {
                // The same quiet period, but the PCIe link is kept busy with the
                // cheapest access there is - a configuration-space read - so it
                // cannot idle into a low-power state.
                const uint64_t until = read_counter() +
                                       (uint64_t)TOKAY_WIFI_QUIET_SECONDS * wifi_hz;
                uint32_t id = 0;
                while (read_counter() < until) {
#ifdef TOKAY_WIFI_QUIET_POLL_MEMORY
                    // The memory path is kept warm instead: the chip seems to
                    // object to the first access after a long silence.
                    (void)wifi_ram_read(&ram, last_word, &id);
#else
                    (void)probe_read32(WIFI_CFG_BASE + 0x00u, &id);
#endif
                    wifi_delay_us(10000);
                }
                out_str("wifi: the quiet period is over; the endpoint reads "); out_hex(id);
                out_char('\n');
            }
#else
            wifi_delay_us((uint64_t)TOKAY_WIFI_QUIET_SECONDS * 1000000ull);
#endif
#endif
            {
                for (unsigned k = 0; k < 4; k++) {
                    uint32_t value = 0;
                    if (wifi_ram_read(&ram, ram_base + 4u * k, &value)) continue;
                    out_str("wifi:   RAM +"); out_hex(4u * k);
                    out_str(" = "); out_hex(value); out_char('\n');
                }
                // Where the chip's RAM really ends: a pattern is written and read
                // back at a ladder of addresses below the top this build assumes.
                // The chip's RAM, mapped in 128 KiB steps from its base: which
                // addresses keep a written pattern, and where the memory ends.
                for (uint32_t at = ram_base; at < 0x600000u; at += 0x20000u) {
                    uint32_t back = 0;
                    const uint32_t pattern = 0xa5a50000u + (at >> 16);
                    if (wifi_ram_write(&ram, at, pattern)) {
                        out_str("wifi:   RAM "); out_hex(at); out_str(" FAULT\n");
                        continue;
                    }
                    (void)wifi_ram_read(&ram, at, &back);
                    out_str("wifi:   RAM "); out_hex(at);
                    out_str(back == pattern ? " keeps a pattern\n" : " does not\n");
                }
            }
#ifdef TOKAY_WIFI_RELEASE_STEPS
            out_str("wifi: stopping after "); out_dec(TOKAY_WIFI_RELEASE_STEPS);
            out_str(" release steps\n");
            return 20 + TOKAY_WIFI_RELEASE_STEPS;
#endif
            // The last word first holds the nvram length token and then a pointer
            // to the chip's shared structure. The driver calls an address valid
            // when it is not zero, not the token, inside the chip's RAM and not
            // above its top; the same test here, and then the structure itself
            // is dumped so the next step - the console and the rings - has its
            // addresses.
            for (unsigned i = 0; i < 50; i++) {
                uint32_t alive = 0;
                wifi_delay_us(100000);
                if (wifi_ram_read(&ram, last_word, &alive)) break;
                out_str("wifi:   last word "); out_hex(alive); out_char('\n');
                if (alive == 0u || alive == nvram_csm || alive < ram_base ||
                    alive > ram_base + ram_size) continue;
#ifndef TOKAY_WIFI_AFTER_QUIET
#define TOKAY_WIFI_AFTER_QUIET 3
#endif
#if TOKAY_WIFI_AFTER_QUIET >= 1
                {
                    const uint32_t want = alive & ~0x3fffffu;   // the BAR1 window is 4 MiB-granular
                    if (want != 0u && probe_write32(WIFI_CFG_BASE + 0x84u, want)) break;
                    wifi_delay_us(200);
                    for (unsigned k = 0; k < 64; k++) {
                        uint32_t value = 0;
                        if (probe_read32(bases[1] + (alive & 0x3fffffu) + 4u * k, &value)) break;
                        out_str("wifi:   shared +"); out_hex(4u * k);
                        out_str(" = "); out_hex(value); out_char('\n');
                    }
                    (void)probe_write32(WIFI_CFG_BASE + 0x84u, 0u);
                    ram.window = 0u;   // the helper now has to move the window itself
                }
#endif
                out_str("wifi: the chip answered with its shared structure\n");
                // Say the host is ready: the negotiated IPC version and the
                // host-ready capability go into the shared structure, and
                // 0x12345678 goes into the chip's doorbell at BAR0 + 0x144. Then
                // the firmware publishes its console and its ring information.
                {
                    uint32_t flags = 0, console = 0, rings = 0, ewp = 0, idx = 0, dbg = 0;
#if TOKAY_WIFI_AFTER_QUIET >= 2
                    if (wifi_ram_write(&ram, alive + 0x54u, 0x00000409u))
                        out_str("wifi: host_cap did not write\n");
                    if (probe_write32(bases[0] + 0x144u, 0x12345678u))
                        out_str("wifi: the host-ready doorbell did not write\n");
                    out_str("wifi: host_cap and the doorbell are written\n");
#endif
#if TOKAY_WIFI_AFTER_QUIET >= 3
                    // The firmware publishes its console and its ring information
                    // some time after the doorbell: watch for them for ten
                    // seconds, and watch the firmware's own console index too.
                    {
                        uint32_t magic = 0, at = 0;
                        (void)wifi_ram_read(&ram, alive + 0x80u, &ewp);
                        out_str("wifi: ewp_info_addr "); out_hex(ewp); out_char('\n');
                        for (unsigned k = 0; k < 8 && ewp; k++) {
                            uint32_t value = 0;
                            if (wifi_ram_read(&ram, ewp + 4u * k, &value)) break;
                            out_str("wifi:   ewp +"); out_hex(4u * k);
                            out_str(" = "); out_hex(value); out_char('\n');
                        }
                        // The firmware's debug area names its console even while
                        // the shared structure's console address is still zero:
                        // hnd_debug_t at ewp_info + 0x08, console at its +0x30.
                        (void)wifi_ram_read(&ram, ewp + 0x08u, &dbg);
                        (void)wifi_ram_read(&ram, dbg + 0x00u, &magic);
                        out_str("wifi: hnd_debug "); out_hex(dbg);
                        out_str(" magic "); out_hex(magic); out_char('\n');
                        out_str("wifi: epivers ");
                        for (unsigned k = 0; k < 32u; k += 4u) {
                            uint32_t word = 0;
                            if (wifi_ram_read(&ram, dbg + 0x0cu + k, &word)) break;
                            for (unsigned b = 0; b < 4; b++) {
                                const char c = (char)((word >> (8u * b)) & 0xffu);
                                if (c) out_char(c >= 32 && c < 127 ? c : '.');
                            }
                        }
                        out_char('\n');
                        (void)wifi_ram_read(&ram, dbg + 0x30u, &at);
                        dbg = at;
                        out_str("wifi: the debug area's console "); out_hex(at);
                        out_char('\n');
                        if (at) {
                            uint32_t buf = 0, size = 0;
                            (void)wifi_ram_read(&ram, at + 0x08u, &buf);
                            (void)wifi_ram_read(&ram, at + 0x0cu, &size);
                            (void)wifi_ram_read(&ram, at + 0x10u, &idx);
                            out_str("wifi: console buffer "); out_hex(buf);
                            out_str(" size "); out_dec(size);
                            out_str(" index "); out_dec(idx); out_char('\n');
                            // The newest text ends at the write index: print the
                            // 1024 bytes before it.
                            const uint32_t span = size < 1024u ? size : 1024u;
                            const uint32_t from = idx >= span ? idx - span : 0u;
                            out_str("wifi: console text: ");
                            for (uint32_t i = from; i < idx && i < size; i += 4u) {
                                uint32_t word = 0;
                                if (wifi_ram_read(&ram, buf + (i & ~3u), &word)) break;
                                for (unsigned b = 0; b < 4; b++) {
                                    const uint32_t at = (i & ~3u) + b;
                                    if (at < i || at >= idx) continue;
                                    const char c = (char)((word >> (8u * b)) & 0xffu);
                                    out_char(c >= 32 && c < 127 ? c : '.');
                                }
                            }
                            out_char('\n');
                        }
                    }
                    for (unsigned i = 0; i < 100; i++) {
                        wifi_delay_us(100000);
                        (void)wifi_ram_read(&ram, alive + 0x00u, &flags);
                        (void)wifi_ram_read(&ram, alive + 0x14u, &console);
                        (void)wifi_ram_read(&ram, alive + 0x30u, &rings);
                        {
                            uint32_t where = 0, at = 0;
                            (void)wifi_ram_read(&ram, ewp + 0x08u, &where);
                            (void)wifi_ram_read(&ram, where + 0x30u, &at);
                            if (at) (void)wifi_ram_read(&ram, at + 0x10u, &idx);
                            if (i % 10u == 9u) {
                                out_str("wifi:   second "); out_dec(i + 1);
                                out_str(": the console index is "); out_dec(idx);
                                out_char('\n');
                            }
                        }
                        if (console || rings) {
                            out_str("wifi: after "); out_dec(i + 1);
                            out_str(" tenths of a second: flags "); out_hex(flags);
                            out_str(" console "); out_hex(console);
                            out_str(" rings "); out_hex(rings); out_char('\n');
                            break;
                        }
                    }
#endif
                    // The observation, the same in every build: the shared
                    // structure's fields and the firmware's own console. Whatever
                    // a bisection build skips, this is what it still does, so the
                    // trap a build provokes can be told from the trap the
                    // observation provokes.
                    (void)wifi_ram_read(&ram, alive + 0x00u, &flags);
                    (void)wifi_ram_read(&ram, alive + 0x14u, &console);
                    (void)wifi_ram_read(&ram, alive + 0x30u, &rings);
                    (void)wifi_ram_read(&ram, alive + 0x80u, &ewp);
                    (void)wifi_ram_read(&ram, ewp + 0x08u, &dbg);
                    {
                        uint32_t at = 0, buf = 0, size = 0;
                        (void)wifi_ram_read(&ram, dbg + 0x30u, &at);
                        if (at) {
                            (void)wifi_ram_read(&ram, at + 0x08u, &buf);
                            (void)wifi_ram_read(&ram, at + 0x0cu, &size);
                            (void)wifi_ram_read(&ram, at + 0x10u, &idx);
                        }
                        out_str("wifi: observed: flags "); out_hex(flags);
                        out_str(" console "); out_hex(console);
                        out_str(" rings "); out_hex(rings);
                        out_str(" console index "); out_dec(idx); out_char('\n');
                        if (at && buf) {
                            out_str("wifi: the console: ");
                            for (uint32_t i = 0; i < idx && i < size && i < 4096u; i += 4u) {
                                uint32_t word = 0;
                                if (wifi_ram_read(&ram, buf + (i & ~3u), &word)) break;
                                for (unsigned b = 0; b < 4; b++) {
                                    const uint32_t where = (i & ~3u) + b;
                                    if (where < i || where >= idx) continue;
                                    const char c = (char)((word >> (8u * b)) & 0xffu);
                                    out_char(c >= 32 && c < 127 ? c : '.');
                                }
                            }
                            out_char('\n');
                        }
                    }
                }
                return 2;
            }
            out_str("wifi: the chip did not answer\n");
            return 1;
        }
#endif
#ifdef TOKAY_WIFI_BAR_CHECK
        // Which of the programmed registers read back: bit 0 the command
        // register's Memory Space Enable, bits 1-3 the three BARs. A BAR that
        // did not take is why a memory window cannot reach the endpoint.
        {
            unsigned bits = 0;
            uint32_t value = 0;
            if (!probe_read32(WIFI_CFG_BASE + 0x04u, &value) && (value & 0x2u)) bits |= 1u;
            for (unsigned i = 0; i < 3; i++) {
                value = 0;
                if (!probe_read32(WIFI_CFG_BASE + 0x10u + 4u * slots[i], &value) &&
                    (value & ~0xfu) == bases[i])
                    bits |= 1u << (i + 1);
            }
            out_str("wifi: programmed registers "); out_hex(bits); out_char('\n');
            return (int)bits;
        }
#endif
        if (probe_write32(bases[0] + 0x144u, 0x12345678u)) return 0;
        if (probe_read32(bases[0] + 0x144u, &readback)) return 0;
        out_str("wifi: host-ready "); out_hex(readback); out_char('\n');
        (void)sizes;
#ifdef TOKAY_WIFI_BP_WORD
        // The backplane window inside BAR0: the bootloader left the window
        // register at 0x18000f00, which is the chipcommon's base, so a word of
        // the window is a chipcommon register. The report is one byte of it.
        {
            uint32_t word = 0;
            if (probe_read32(bases[0] + WIFI_BP_WINDOW + TOKAY_WIFI_BP_WORD, &word)) {
                out_str("wifi: backplane read failed\n");
                return 0;
            }
            out_str("wifi: backplane "); out_hex(TOKAY_WIFI_BP_WORD);
            out_str(" = "); out_hex(word); out_char('\n');
            return (int)((word >> (8 * TOKAY_WIFI_BP_BYTE)) & 0xffu);
        }
#else
        return readback == 0x12345678u ? 1 : 2;
#endif
    }
#endif
#ifdef TOKAY_WIFI_BAR
    // One of the endpoint's six base address registers: read it as the
    // bootloader left it, size it the way PCI does - write all ones and read the
    // mask back - restore it, and report log2 of the length. 0 means the BAR is
    // unused or an I/O BAR; the bring-up's own code says when the link never
    // came up, so the two are told apart.
    {
        unsigned bar = TOKAY_WIFI_BAR;
        uint32_t original = 0, mask = 0;
        if (probe_read32(WIFI_CFG_BASE + 0x10u + 4u * bar, &original)) {
            out_str("wifi: BAR read failed\n");
            return 0;
        }
        if (probe_write32(WIFI_CFG_BASE + 0x10u + 4u * bar, 0xffffffffu)) {
            out_str("wifi: BAR size write failed\n");
            return 0;
        }
        if (probe_read32(WIFI_CFG_BASE + 0x10u + 4u * bar, &mask)) {
            out_str("wifi: BAR mask read failed\n");
            return 0;
        }
        probe_write32(WIFI_CFG_BASE + 0x10u + 4u * bar, original);
        out_str("wifi: BAR "); out_dec(bar);
        out_str(" original "); out_hex(original);
        out_str(" mask "); out_hex(mask); out_char('\n');
        if (!(mask & 1u) && mask) {
            uint32_t length = (~(mask & ~0xfu)) + 1u;
            unsigned bits = 0;
            while ((1u << bits) < length && bits < 32) bits++;
            return (int)bits;                 /* log2 of the length */
        }
        return 0;                            /* unused, or an I/O BAR */
    }
#else
    return (int)((id >> (8 * TOKAY_WIFI_ENDPOINT_BYTE)) & 0xffu);
#endif
#else
    // One more than the link state machine's state, so 0 still means the read
    // failed: where the training stops says what is missing.
    return 1 + (int)radio_ltssm_state(word);
#endif
#endif
    for (unsigned i = 0; i < 200; i++) {
        if (probe_read32(WIFI_ELBI + WIFI_ELBI_RDLH_LINKUP, &word)) {
            out_str("wifi: link state read failed\n");
            return 0;
        }
        uint32_t ltssm = radio_ltssm_state(word);
        if (i == 0 || radio_ltssm_link_up(word)) {
            out_str("wifi: LTSSM "); out_hex(ltssm);
            out_str(" "); out_str(radio_ltssm_name(ltssm)); out_char('\n');
        }
        if (radio_ltssm_link_up(word)) return 3;
        wifi_delay_us(1000);
    }
    out_str("wifi: the link did not come up\n");
    return 2;
#else
    out_str("wifi: powered; the link state machine was not started\n");
    return 1;
#endif
}

#ifdef TOKAY_WIFI_RC
// Can the root complex's own registers be read at all, with the endpoint
// powered and its clock gates forced? 0 = the read faulted, 1 = it answered
// zero, 2 = it answered something else.
int tokay_wifi_rc(void) {
    int outcome = tokay_wifi_bringup();
    if (outcome == 0) return 0;
    wifi_clocks_enable();
    // One bit per register the root complex exposes, in the order the driver
    // touches them: a bit is set when the read did not fault.
    static const uint64_t registers[] = {
        RADIO_PCIE1_ELBI,                       // the ELBI window's first word
        RADIO_PCIE1_ELBI + WIFI_ELBI_LTSSM_ENABLE,
        RADIO_PCIE1_ELBI + WIFI_ELBI_RDLH_LINKUP,
        RADIO_PCIE1_DBI,                        // the design's own registers
        RADIO_PCIE1_SOC,
        RADIO_PCIE1_PCS,
        RADIO_PCIE1_PHY,
        RADIO_PCIE1_IA,
    };
    unsigned bits = 0;
    for (unsigned i = 0; i < 8; i++) {
        uint32_t word = 0;
        if (probe_read32(registers[i], &word)) {
            out_str("wifi: read faulted at "); out_hex(registers[i]); out_char('\n');
            continue;
        }
        out_str("wifi: "); out_hex(registers[i]); out_str(" = "); out_hex(word); out_char('\n');
        bits |= 1u << i;
    }
    return (int)bits;
}
#endif

#ifdef TOKAY_WIFI_FIELD
// A nibble of one register read after the power-up, for a Mac that cannot read
// the log. The power sequence runs first; a failure there reports its code.
int tokay_wifi_field(void) {
    int outcome = tokay_wifi_bringup();
    if (outcome == 0) return 0;
    uint32_t word = 0;
    if (probe_read32(TOKAY_WIFI_FIELD_ADDR, &word)) {
        out_str("wifi: field read failed\n");
        return 0;
    }
    uint32_t value = (word >> TOKAY_WIFI_FIELD_SHIFT) & ((1u << TOKAY_WIFI_FIELD_BITS) - 1u);
    out_str("wifi: field word "); out_hex(word);
    out_str(" value "); out_dec(value); out_char('\n');
    return (int)value;
}
#endif
