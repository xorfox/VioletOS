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

// gph3 holds WLAN_EN (pin 4), PERST (pin 0) and the endpoint's DEV_WAKE (pin 5).
#define WIFI_PIN_BANK     0x13040000ul
#define WIFI_REG_ON_PIN   4u
#define WIFI_PERST_PIN    0u
#define WIFI_DEV_WAKE_PIN 5u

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

static void wifi_delay_us(uint64_t us) {
    uint64_t start = read_counter();
    while (read_counter() - start < (us * wifi_hz + 999999u) / 1000000u) {}
}

static int wifi_pin_output(unsigned pin, int level) {
    uint32_t con = 0, dat = 0;
    if (probe_read32(WIFI_PIN_BANK, &con) || probe_read32(WIFI_PIN_BANK + 4, &dat)) return 0;
    con = (con & ~(0xfu << (4 * pin))) | (1u << (4 * pin));
    dat = level ? (dat | (1u << pin)) : (dat & ~(1u << pin));
    return !probe_write32(WIFI_PIN_BANK, con) && !probe_write32(WIFI_PIN_BANK + 4, dat);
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

static unsigned wifi_clocks_enable(void) {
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
    if (!wifi_pin_output(WIFI_REG_ON_PIN, 0) || !wifi_pin_input(WIFI_DEV_WAKE_PIN) ||
        !wifi_pin_output(WIFI_PERST_PIN, 0)) {
        out_str("wifi: pin setup failed\n");
        return 0;
    }
    if (!wifi_pin_output(WIFI_REG_ON_PIN, 1)) { out_str("wifi: WLAN_EN failed\n"); return 0; }
    wifi_delay_us(10000);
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
    // Enable the link state machine and watch it. A read of the root complex's
    // own registers can hang the bus if the block is unclocked, which is why
    // this is a separate stage.
    uint32_t word = 0;
    if (probe_write32(WIFI_ELBI + WIFI_ELBI_LTSSM_ENABLE, 1u)) {
        out_str("wifi: LTSSM enable failed\n");
        return 0;
    }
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
