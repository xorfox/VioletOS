// The Pixel 9's radio handoff: where the Wi-Fi and Bluetooth controllers, their
// pins and their buses are, and how to read a register word as a fact.
//
// No hardware access here. radio_probe.c reads and logs; this file holds the
// register map and the decoders, so the host test can check every one.
//
// Sources, all read-only:
//   - the merged stock device tree (vendor tree 0 with overlay 59) for the
//     device addresses and the pins,
//   - Google's drivers/pinctrl/gs/pinctrl-gs.c zuma pin-bank tables for the
//     GPIO bank offsets,
//   - drivers/pci/controller/dwc/pcie-exynos-rc.h and pcie-exynos-common.h for
//     the PCIe root complex words.
#ifndef TOKAY_RADIO_PROBE_H
#define TOKAY_RADIO_PROBE_H

#include <stdint.h>

// ---- Wi-Fi: a Broadcom bcmdhd endpoint on PCIe channel 1 --------------------
// pcie@13120000 with reg-names elbi, soc, udbg, phy, sysreg, dbi, pcs, config
// and ia. One lane, Gen3, ep-device-type EP_BCM_WIFI, no sysmmu, no coherency.
#define RADIO_PCIE1_ELBI   0x13120000ul
#define RADIO_PCIE1_SOC    0x13130000ul
#define RADIO_PCIE1_PCS    0x13140000ul
#define RADIO_PCIE1_UDBG   0x13150000ul
#define RADIO_PCIE1_PHY    0x13160000ul
#define RADIO_PCIE1_DBI    0x13400000ul
#define RADIO_PCIE1_IA     0x13100000ul
#define RADIO_PCIE1_CONFIG 0x60ffe000ul
// The stage-2 memory protection unit in front of that port (s2mpu_s0_hsi2).
#define RADIO_S2MPU_HSI2   0x131f0000ul
// The sysreg block PCIe shares with UFS; the UFS probe already reads +0x710.
#define RADIO_SYSREG                   0x13020000ul
#define RADIO_SYSREG_WIFI0_PHY_CONTROL 0x0c
#define RADIO_SYSREG_SHARABILITY       0x700
#define RADIO_SYSREG_HSI2_SHARABILITY  0x730
// The PMU (system-controller@15460000) with each channel's pmu-offset.
#define RADIO_PMU          0x15460000ul
#define RADIO_PMU_PCIE_CH1 0x3ec8
#define RADIO_PMU_PCIE_CH0 0x3ec4
#define RADIO_PMU_IDLE_IP3 0x3ec
// ELBI offsets.
#define RADIO_ELBI_LTSSM_ENABLE  0x054
#define RADIO_ELBI_RDLH_LINKUP   0x2c8
#define RADIO_ELBI_STATE_HISTORY 0xc00
// DBI offsets: the root port's own configuration space and its port logic.
#define RADIO_DBI_LINK_CTRL_STAT 0x80
#define RADIO_DBI_PORT_LINK_CTRL 0x710

// ---- Bluetooth: a Broadcom controller on UART18 (serial@155D0000) ----------
#define RADIO_UART18 0x155d0000ul
// The USI syscon the three APM serial ports share (syscon@154204E0);
// serial_18 has samsung,usi-offset = <4>.
#define RADIO_USI_SYSREG   0x154204e0ul
#define RADIO_USI18_OFFSET 0x04

// ---- GPIO pins -------------------------------------------------------------
// `bank` is the bank's CON register. DAT is +4, PUD +8 and DRV +0xc; the
// type-6 banks also have CON_PDN at +0x10 and PUD_PDN at +0x14. `want_*` is
// what the stock tree asks the pin to be, which is not what the bootloader
// necessarily left behind.
struct radio_pin {
    const char *name;
    uint64_t bank;
    uint8_t pin;
    uint8_t has_pdn;
    uint8_t want_function;
    uint8_t want_pull;
};

// Bank bases are the zuma pinctrl block plus the bank's pctl_offset:
//   GPIO_HSI2 0x13040000 gph3 +0x000     GPIO_FAR_ALIVE 0x154e0000 gpa5 +0x000
//   GPIO_CUSTOM_ALIVE 0x15060000 gpn8 +0x100, gpn9 +0x120
//   GPIO_PERIC0 0x10840000 gpp11 +0x160  GPIO_PERIC1 0x10c40000 gpp24 +0x60
__attribute__((unused)) static const struct radio_pin radio_pins[] = {
    {"pcie1_perst gph3-0",    0x13040000ul, 0, 1, 0x1, 0x0},
    {"pcie1_clkreq gph3-1",   0x13040000ul, 1, 1, 0x2, 0x3},
    {"wlan_reg_on gph3-4",    0x13040000ul, 4, 1, 0x1, 0x0},
    {"wlan_dev_wake gph3-5",  0x13040000ul, 5, 1, 0x0, 0x1},
    {"wlan_host_wake gpa5-3", 0x154e0000ul, 3, 0, 0xf, 0x1},
    {"bt_reg_on gpn8-0",      0x15060100ul, 0, 0, 0x1, 0x0},
    {"bt_dev_wake gpn9-0",    0x15060120ul, 0, 0, 0x1, 0x0},
    {"bt_host_wake gpa5-6",   0x154e0000ul, 6, 0, 0xf, 0x1},
    {"bt_timesync gpp11-1",   0x10840160ul, 1, 1, 0xf, 0x1},
    {"bt_ble_dbo_le gpp24-3", 0x10c40060ul, 3, 1, 0x0, 0x0},
};
#define RADIO_PIN_COUNT (sizeof radio_pins / sizeof radio_pins[0])

// CON and PUD are four bits per pin, DAT is one bit (bank types 6 and 7).
static inline uint32_t radio_pin_function(uint32_t con, unsigned pin) { return (con >> (4 * pin)) & 0xfu; }
static inline uint32_t radio_pin_pull(uint32_t pud, unsigned pin) { return (pud >> (4 * pin)) & 0xfu; }
static inline unsigned radio_pin_level(uint32_t dat, unsigned pin) { return (dat >> pin) & 1u; }

// The pin functions the stock tree uses: 0 input, 1 output, 0xf external
// interrupt. Anything else is a peripheral function this probe does not name.
static inline const char *radio_function_name(uint32_t function) {
    switch (function) {
    case 0x0: return "input";
    case 0x1: return "output";
    case 0xf: return "eint";
    default: return "other";
    }
}
static inline const char *radio_pull_name(uint32_t pull) {
    switch (pull) {
    case 0x0: return "none";
    case 0x1: return "down";
    case 0x3: return "up";
    default: return "other";
    }
}

// ---- PCIe root complex words ----------------------------------------------
// The link training state machine's state is the low six bits of RDLH_LINKUP,
// and the driver calls the link up from RCVRY LOCK (0x0d) to L1 IDLE (0x14).
#define RADIO_LTSSM_MASK       0x3fu
#define RADIO_LTSSM_RCVRY_LOCK 0x0du
#define RADIO_LTSSM_L1_IDLE    0x14u

static inline uint32_t radio_ltssm_state(uint32_t rdlh) { return rdlh & RADIO_LTSSM_MASK; }
static inline int radio_ltssm_link_up(uint32_t rdlh) {
    uint32_t state = radio_ltssm_state(rdlh);
    return state >= RADIO_LTSSM_RCVRY_LOCK && state <= RADIO_LTSSM_L1_IDLE;
}
__attribute__((unused)) static inline const char *radio_ltssm_name(uint32_t state) {
    switch (state) {
    case 0x00: return "DETECT QUIET";
    case 0x01: return "DETECT ACT";
    case 0x02: return "POLL ACTIVE";
    case 0x03: return "POLL COMPLIANCE";
    case 0x04: return "POLL CONFIG";
    case 0x06: return "DETECT WAIT";
    case 0x07: return "CFG LINKWD START";
    case 0x08: return "CFG LINKWD ACCEPT";
    case 0x09: return "CFG LANENUM WAIT";
    case 0x0a: return "CFG LANENUM ACCEPT";
    case 0x0b: return "CFG COMPLETE";
    case 0x0c: return "CFG IDLE";
    case 0x0d: return "RCVRY LOCK";
    case 0x0e: return "RCVRY SPEED";
    case 0x0f: return "RCVRY RCVRCFG";
    case 0x10: return "RCVRY IDLE";
    case 0x11: return "L0";
    case 0x12: return "L0s";
    case 0x13: return "L123 SEND EIDLE";
    case 0x14: return "L1 IDLE";
    case 0x15: return "L2 IDLE";
    case 0x16: return "L2 WAKE";
    case 0x17: return "DISABLED ENTRY";
    case 0x18: return "DISABLED IDLE";
    case 0x19: return "DISABLED";
    case 0x1e: return "HOT RESET ENTRY";
    case 0x1f: return "HOT RESET";
    default: return "UNKNOWN";
    }
}

// PMU bit 0 of a channel's pmu-offset register is the PHY isolation control;
// the driver writes 1 (PCIE_PHY_BYPASS) to let the PHY through. IDLE_IP3's top
// two bits report whether each root complex is idle.
static inline int radio_pmu_phy_bypass(uint32_t word) { return word & 1; }
static inline int radio_pmu_idle_rc1(uint32_t word) { return (word >> 31) & 1; }
static inline int radio_pmu_idle_rc0(uint32_t word) { return (word >> 30) & 1; }

// SYSREG +0x0c is the Wi-Fi PCIe PHY control: which links and PCS lanes exist
// and whether the two channels are bifurcated.
static inline int radio_sysreg_bifurcation_disabled(uint32_t word) { return (word >> 16) & 1; }
static inline int radio_sysreg_link1_enabled(uint32_t word) { return (word >> 15) & 1; }
static inline int radio_sysreg_link0_enabled(uint32_t word) { return (word >> 14) & 1; }
static inline int radio_sysreg_pcs_lane1_enabled(uint32_t word) { return (word >> 13) & 1; }
static inline int radio_sysreg_pcs_lane0_enabled(uint32_t word) { return (word >> 12) & 1; }
// Sharability: 0x3 in a two-bit field marks the window shareable. The field
// sits at bits 9:8 of +0x700 and at bits 1:0 of +0x730; the UFS probe found
// the storage window at +0x710 already shareable.
static inline int radio_sysreg_shareable(uint32_t word, unsigned shift) {
    return ((word >> shift) & 3u) == 3u;
}

// ---- Exynos UART words ----------------------------------------------------
// ULCON 0x00, UCON 0x04, UFCON 0x08, UMCON 0x0c, UTRSTAT 0x10, UERSTAT 0x14,
// UFSTAT 0x18, UMSTAT 0x1c, UTXH 0x20, URXH 0x24, UBRDIV 0x28, UFRACVAL 0x2c.
// The probe never reads UTXH or URXH: reading the receive register would take
// a byte out of the controller's FIFO.
#define RADIO_UART_SAFE_WORDS 0x20u
#define RADIO_UART_UBRDIV     0x28u
#define RADIO_UART_UFRACVAL   0x2cu

static inline unsigned radio_uart_word_bits(uint32_t ulcon) { return (ulcon & 3u) + 5u; }
static inline unsigned radio_uart_stop_bits(uint32_t ulcon) { return ((ulcon >> 2) & 1u) + 1u; }
static inline unsigned radio_uart_parity(uint32_t ulcon) { return (ulcon >> 3) & 7u; }
// UCON bits 3:2 are the transmit mode and bits 1:0 the receive mode; 0 is off.
static inline unsigned radio_uart_tx_mode(uint32_t ucon) { return (ucon >> 2) & 3u; }
static inline unsigned radio_uart_rx_mode(uint32_t ucon) { return ucon & 3u; }
static inline int radio_uart_tx_enabled(uint32_t ucon) { return radio_uart_tx_mode(ucon) != 0; }
static inline int radio_uart_rx_enabled(uint32_t ucon) { return radio_uart_rx_mode(ucon) != 0; }
static inline int radio_uart_fifo_enabled(uint32_t ufcon) { return ufcon & 1; }
static inline int radio_uart_rts_enabled(uint32_t umcon) { return umcon & 1; }

#endif
