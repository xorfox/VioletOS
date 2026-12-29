// Host tests for the Pixel 9 radio probe's register map and decoders.
// radio_probe.h touches no hardware, so this compiles it as it ships.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "loader/radio_probe.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static const struct radio_pin *pin(const char *name) {
    for (unsigned i = 0; i < RADIO_PIN_COUNT; i++)
        if (!strcmp(radio_pins[i].name, name)) return &radio_pins[i];
    return NULL;
}

static void test_pin_table(void) {
    // Ten pins: the PCIe channel 1 reset and clock request, the three Wi-Fi
    // pins and the five Bluetooth pins the stock tree names.
    CHECK(RADIO_PIN_COUNT == 10);
    // Each bank base is its zuma pinctrl block plus 0x20 per bank index, from
    // the driver's zuma_pin_* tables. `type6` banks (HSI2, PERIC0, PERIC1)
    // carry power-down registers; FAR_ALIVE and CUSTOM_ALIVE are type 7 and
    // do not. The PERIC0 entry also reproduces the gpp1 address the touch
    // probe already uses on the handset (0x10840020).
    struct { const char *name; uint64_t block; unsigned index; unsigned pin; int type6; } expected[] = {
        {"pcie1_perst gph3-0",    0x13040000ul, 0,  0, 1},
        {"pcie1_clkreq gph3-1",   0x13040000ul, 0,  1, 1},
        {"wlan_reg_on gph3-4",    0x13040000ul, 0,  4, 1},
        {"wlan_dev_wake gph3-5",  0x13040000ul, 0,  5, 1},
        {"wlan_host_wake gpa5-3", 0x154e0000ul, 0,  3, 0},
        {"bt_reg_on gpn8-0",      0x15060000ul, 8,  0, 0},
        {"bt_dev_wake gpn9-0",    0x15060000ul, 9,  0, 0},
        {"bt_host_wake gpa5-6",   0x154e0000ul, 0,  6, 0},
        {"bt_timesync gpp11-1",   0x10840000ul, 11, 1, 1},
        {"bt_ble_dbo_le gpp24-3", 0x10c40000ul, 3,  3, 1},
    };
    CHECK(sizeof expected / sizeof expected[0] == RADIO_PIN_COUNT);
    for (unsigned i = 0; i < sizeof expected / sizeof expected[0]; i++) {
        const struct radio_pin *p = pin(expected[i].name);
        CHECK(p != NULL);
        if (!p) continue;
        CHECK(p->bank == expected[i].block + 0x20ul * expected[i].index);
        CHECK(p->pin == expected[i].pin);
        CHECK(p->pin < 8);
        CHECK((p->has_pdn != 0) == (expected[i].type6 != 0));
    }
    CHECK(0x10840000ul + 0x20ul * 1 == 0x10840020ul); // gpp1, as touch_probe.c uses it
    for (unsigned i = 0; i < RADIO_PIN_COUNT; i++) {
        CHECK(radio_pins[i].name[0] != 0);
        CHECK(radio_pins[i].want_function == 0 || radio_pins[i].want_function == 1 ||
              radio_pins[i].want_function == 2 || radio_pins[i].want_function == 0xf);
    }
}

static void test_pin_decoders(void) {
    // gph3: pin 4 is WLAN_EN (output, no pull) and pin 5 is dev_wake (input,
    // pulled down). A CON word with those nibbles decodes back to the tree.
    uint32_t con = (0x1u << 16) | (0x0u << 20) | (0x1u << 4);
    uint32_t pud = (0x0u << 16) | (0x1u << 20);
    uint32_t dat = (1u << 4);
    CHECK(radio_pin_function(con, 0) == 0x0);
    CHECK(radio_pin_function(con, 1) == 0x1);
    CHECK(radio_pin_function(con, 4) == 0x1);
    CHECK(radio_pin_function(con, 5) == 0x0);
    CHECK(radio_pin_function(0xffffffffu, 7) == 0xf);
    CHECK(radio_pin_pull(pud, 4) == 0x0);
    CHECK(radio_pin_pull(pud, 5) == 0x1);
    CHECK(radio_pin_level(dat, 4) == 1);
    CHECK(radio_pin_level(dat, 5) == 0);
    CHECK(radio_pin_level(0x80u, 7) == 1);
    CHECK(!strcmp(radio_function_name(0), "input"));
    CHECK(!strcmp(radio_function_name(1), "output"));
    CHECK(!strcmp(radio_function_name(0xf), "eint"));
    CHECK(!strcmp(radio_function_name(2), "other"));
    CHECK(!strcmp(radio_pull_name(0), "none"));
    CHECK(!strcmp(radio_pull_name(1), "down"));
    CHECK(!strcmp(radio_pull_name(3), "up"));
    CHECK(!strcmp(radio_pull_name(2), "other"));
}

static void test_pcie_words(void) {
    // The driver's own test: the link is up from RCVRY LOCK to L1 IDLE.
    CHECK(radio_ltssm_state(0x1234u) == 0x34u);
    CHECK(!radio_ltssm_link_up(0x00u));           // DETECT QUIET
    CHECK(!radio_ltssm_link_up(0x0cu));           // CFG IDLE
    CHECK(radio_ltssm_link_up(0x0du));            // RCVRY LOCK
    CHECK(radio_ltssm_link_up(0x11u));            // L0
    CHECK(radio_ltssm_link_up(0x14u));            // L1 IDLE
    CHECK(!radio_ltssm_link_up(0x15u));           // L2 IDLE
    CHECK(!radio_ltssm_link_up(0x19u));           // DISABLED
    CHECK(radio_ltssm_link_up(0x40u | 0x11u));    // only the low six bits count
    CHECK(!strcmp(radio_ltssm_name(0x00), "DETECT QUIET"));
    CHECK(!strcmp(radio_ltssm_name(0x0d), "RCVRY LOCK"));
    CHECK(!strcmp(radio_ltssm_name(0x11), "L0"));
    CHECK(!strcmp(radio_ltssm_name(0x14), "L1 IDLE"));
    CHECK(!strcmp(radio_ltssm_name(0x1f), "HOT RESET"));
    CHECK(!strcmp(radio_ltssm_name(0x3f), "UNKNOWN"));

    CHECK(!radio_pmu_phy_bypass(0));
    CHECK(radio_pmu_phy_bypass(1));
    CHECK(!radio_pmu_phy_bypass(0xfffffffeu));
    CHECK(radio_pmu_idle_rc1(0x80000000u));
    CHECK(!radio_pmu_idle_rc1(0x40000000u));
    CHECK(radio_pmu_idle_rc0(0x40000000u));

    uint32_t phy = (1u << 15) | (1u << 12); // LINK1 and PCS_LANE0 only
    CHECK(radio_sysreg_link1_enabled(phy));
    CHECK(!radio_sysreg_link0_enabled(phy));
    CHECK(!radio_sysreg_pcs_lane1_enabled(phy));
    CHECK(radio_sysreg_pcs_lane0_enabled(phy));
    CHECK(!radio_sysreg_bifurcation_disabled(phy));
    CHECK(radio_sysreg_bifurcation_disabled(phy | (1u << 16)));

    CHECK(radio_sysreg_shareable(0x3u, 0));
    CHECK(!radio_sysreg_shareable(0x1u, 0));
    CHECK(radio_sysreg_shareable(0x300u, 8));
    CHECK(!radio_sysreg_shareable(0x100u, 8));
    CHECK(!radio_sysreg_shareable(0x3u, 8));
}

static void test_uart_words(void) {
    // 8N1 with the transmitter in polling mode and the receiver off.
    uint32_t ulcon = 0x3u;
    CHECK(radio_uart_word_bits(ulcon) == 8);
    CHECK(radio_uart_word_bits(0) == 5);
    CHECK(radio_uart_stop_bits(ulcon) == 1);
    CHECK(radio_uart_stop_bits(ulcon | 0x4u) == 2);
    CHECK(radio_uart_parity(ulcon) == 0);
    CHECK(radio_uart_parity(0x38u) == 7);

    uint32_t ucon = (1u << 2);
    CHECK(radio_uart_tx_mode(ucon) == 1);
    CHECK(radio_uart_rx_mode(ucon) == 0);
    CHECK(radio_uart_tx_enabled(ucon));
    CHECK(!radio_uart_rx_enabled(ucon));
    CHECK(!radio_uart_tx_enabled(0));
    CHECK(radio_uart_rx_enabled(0x2u));

    CHECK(radio_uart_fifo_enabled(0x1u));
    CHECK(!radio_uart_fifo_enabled(0x2u));
    CHECK(radio_uart_rts_enabled(0x1u));
    CHECK(!radio_uart_rts_enabled(0x2u));
}

static void test_addresses(void) {
    // The stock tree's pcie@13120000, s2mpu_s0_hsi2, system-controller and
    // serial@155D0000, with serial_18's usi-offset of 4 into its syscon.
    CHECK(RADIO_PCIE1_ELBI == 0x13120000ul);
    CHECK(RADIO_PCIE1_DBI == 0x13400000ul);
    CHECK(RADIO_PCIE1_CONFIG == 0x60ffe000ul);
    CHECK(RADIO_S2MPU_HSI2 == 0x131f0000ul);
    CHECK(RADIO_SYSREG == 0x13020000ul);
    CHECK(RADIO_PMU == 0x15460000ul);
    CHECK(RADIO_PMU_PCIE_CH1 == 0x3ec8ul && RADIO_PMU_PCIE_CH0 == 0x3ec4ul);
    CHECK(RADIO_UART18 == 0x155d0000ul);
    CHECK(RADIO_USI_SYSREG + RADIO_USI18_OFFSET == 0x154204e4ul);
    // The safe UART window stops before UTXH and URXH.
    CHECK(RADIO_UART_SAFE_WORDS == 0x20u);
    CHECK(RADIO_UART_UBRDIV == 0x28u && RADIO_UART_UFRACVAL == 0x2cu);
    // Every address a probe reads is word aligned.
    CHECK((RADIO_PCIE1_ELBI | RADIO_PCIE1_DBI | RADIO_S2MPU_HSI2 | RADIO_SYSREG |
           RADIO_PMU | RADIO_UART18 | RADIO_USI_SYSREG) % 4 == 0);
}

int main(void) {
    test_pin_table();
    test_pin_decoders();
    test_pcie_words();
    test_uart_words();
    test_addresses();
    if (failures) {
        printf("%d radio probe check(s) failed\n", failures);
        return 1;
    }
    printf("radio probe checks passed\n");
    return 0;
}
