// Host test for the Pixel 9 Wi-Fi bring-up: loader/wifi_probe.c run against a
// fake gph3 bank, PMU, sysreg, S2MPU and root complex. It checks the power
// sequence, the protected PMU write and its fallback, the outcome codes and the
// field nibble a second trial reads back. Alone:
//   cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_wifi_probe.c -o /tmp/tokay-wifi && /tmp/tokay-wifi
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_WIFI_STAGE=2 targets/pixel-9/test_wifi_probe.c -o /tmp/tokay-wifi2 && /tmp/tokay-wifi2
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_WIFI_FIELD -DTOKAY_WIFI_FIELD_ADDR=0x15463ec8ul \
//      -DTOKAY_WIFI_FIELD_SHIFT=0 -DTOKAY_WIFI_FIELD_BITS=4 targets/pixel-9/test_wifi_probe.c -o /tmp/tokay-wifi3 && /tmp/tokay-wifi3
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static char text[1 << 16];
static size_t text_len;
static void out_char(char c) { if (text_len + 1 < sizeof text) text[text_len++] = c, text[text_len] = 0; }
static void out_str(const char *s) { while (*s) out_char(*s++); }
static void out_hex(uint64_t v) {
    char b[24];
    int n = snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    for (int i = 0; i < n; i++) out_char(b[i]);
}
static void out_dec(uint64_t v) {
    char b[24];
    int n = snprintf(b, sizeof b, "%llu", (unsigned long long)v);
    for (int i = 0; i < n; i++) out_char(b[i]);
}

// ---- the fake device ------------------------------------------------------
#define FAKE_WORDS 64
static struct { uint64_t addr; uint32_t value; } fake[FAKE_WORDS];
static size_t fake_count;
static uint64_t counter;
static int smc_applies, fault_all;

int probe_read32(uint64_t addr, uint32_t *out) {
    if (fault_all) return 1;
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == addr) { *out = fake[i].value; return 0; }
    *out = 0;
    return 0;
}

int probe_write32(uint64_t addr, uint32_t value) {
    if (fault_all) return 1;
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == addr) { fake[i].value = value; return 0; }
    if (fake_count < FAKE_WORDS) { fake[fake_count].addr = addr; fake[fake_count].value = value; fake_count++; }
    return 0;
}

uint64_t read_counter(void) { counter += 24576; return counter; }
void read_cpu_state(uint64_t out[10]) { memset(out, 0, 80); out[3] = 24576000ul; }

// The secure monitor either applies the protected write or refuses it, which
// is what the bring-up's MMIO fallback is for.
uint64_t el3_write_reg(uint64_t addr, uint32_t value) {
    if (smc_applies) probe_write32(addr, value);
    return smc_applies ? 0 : 0xdeadbeefull;
}

#include "loader/wifi_probe.c"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint32_t reg(uint64_t addr) {
    for (size_t i = 0; i < fake_count; i++) if (fake[i].addr == addr) return fake[i].value;
    return 0;
}

static void reset_device(uint32_t ltssm) {
    fake_count = 0;
    text_len = 0;
    text[0] = 0;
    smc_applies = 1;
    fault_all = 0;
    // The gph3 bank as the bootloader leaves it: every pin an input, low.
    fake[fake_count].addr = WIFI_PIN_BANK; fake[fake_count].value = 0; fake_count++;
    fake[fake_count].addr = WIFI_PIN_BANK + 4; fake[fake_count].value = 0; fake_count++;
    // The PMU with the PHY isolated, the sysreg with link 1 and its lane off,
    // the window not shareable, and the S2MPU closed.
    fake[fake_count].addr = WIFI_PMU_CH1; fake[fake_count].value = 0; fake_count++;
    fake[fake_count].addr = WIFI_SYSREG + WIFI_SYSREG_PHY; fake[fake_count].value = 0; fake_count++;
    fake[fake_count].addr = WIFI_SYSREG + WIFI_SYSREG_SHAR; fake[fake_count].value = 0; fake_count++;
    fake[fake_count].addr = WIFI_S2MPU; fake[fake_count].value = 0x1234; fake_count++;
    fake[fake_count].addr = WIFI_S2MPU + WIFI_S2MPU_VID_CLR; fake[fake_count].value = 0; fake_count++;
    fake[fake_count].addr = WIFI_ELBI + WIFI_ELBI_RDLH_LINKUP; fake[fake_count].value = ltssm; fake_count++;
    fake[fake_count].addr = WIFI_ELBI + WIFI_ELBI_LTSSM_ENABLE; fake[fake_count].value = 0; fake_count++;
}

static int has(const char *needle) { return strstr(text, needle) != NULL; }

// The power tests give the fake root complex a link, so a stage-2 build gets
// the same "powered and linked" code a stage-1 build reports as "powered".
static int expected_power_outcome(void) {
#if TOKAY_WIFI_STAGE >= 2
    return 3;
#else
    return 1;
#endif
}

static void test_power_sequence(void) {
    reset_device(0x11);
    CHECK(tokay_wifi_bringup() == expected_power_outcome());
    // WLAN_EN and PERST are outputs at 1; DEV_WAKE is an input.
    CHECK(((reg(WIFI_PIN_BANK) >> (4 * WIFI_REG_ON_PIN)) & 0xf) == 1);
    CHECK((reg(WIFI_PIN_BANK + 4) >> WIFI_REG_ON_PIN) & 1);
    CHECK(((reg(WIFI_PIN_BANK) >> (4 * WIFI_PERST_PIN)) & 0xf) == 1);
    CHECK((reg(WIFI_PIN_BANK + 4) >> WIFI_PERST_PIN) & 1);
    CHECK(((reg(WIFI_PIN_BANK) >> (4 * WIFI_DEV_WAKE_PIN)) & 0xf) == 0);
    // The PHY isolation bit is open, link 1 and PCS lane 0 are enabled, the
    // window is shareable and the S2MPU's per-VID protection is cleared.
    CHECK(reg(WIFI_PMU_CH1) & WIFI_PMU_PHY_BYPASS);
    CHECK((reg(WIFI_SYSREG + WIFI_SYSREG_PHY) & (WIFI_SYSREG_LINK1 | WIFI_SYSREG_PCS_LANE0)) ==
          (WIFI_SYSREG_LINK1 | WIFI_SYSREG_PCS_LANE0));
    CHECK((reg(WIFI_SYSREG + WIFI_SYSREG_SHAR) & 3u) == 3u);
    CHECK(reg(WIFI_S2MPU + WIFI_S2MPU_VID_CLR) == 0xffu);
}

static void test_pmu_write_falls_back_to_mmio(void) {
    reset_device(0x11);
    smc_applies = 0;                       // the secure monitor refuses
    CHECK(tokay_wifi_bringup() == expected_power_outcome());
    CHECK(reg(WIFI_PMU_CH1) & WIFI_PMU_PHY_BYPASS);
    CHECK(has("wifi: EL3 write result"));
}

static void test_pmu_already_open(void) {
    reset_device(0x11);
    fake[2].value = WIFI_PMU_PHY_BYPASS;   // the bootloader left it open
    CHECK(tokay_wifi_bringup() == expected_power_outcome());
}

static void test_a_fault_is_reported(void) {
    reset_device(0);
    fault_all = 1;
    CHECK(tokay_wifi_bringup() == 0);
}

#if TOKAY_WIFI_STAGE >= 2
static void test_link_down(void) {
    reset_device(0);                       // DETECT QUIET for ever
    CHECK(tokay_wifi_bringup() == 2);
    CHECK(reg(WIFI_ELBI + WIFI_ELBI_LTSSM_ENABLE) == 1);
    CHECK(has("wifi: the link did not come up"));
}

static void test_link_up(void) {
    reset_device(0x11);                    // L0
    CHECK(tokay_wifi_bringup() == 3);
    CHECK(has("L0"));
}
#endif

#ifdef TOKAY_WIFI_FIELD
static void test_field(void) {
    reset_device(0x11);
    fake[2].value = 0x5;                   // the PMU word the field reads
    int value = tokay_wifi_field();
    CHECK(value == (int)((0x5u >> TOKAY_WIFI_FIELD_SHIFT) & ((1u << TOKAY_WIFI_FIELD_BITS) - 1u)));
    CHECK(has("wifi: field word"));
}
#endif

int main(void) {
    test_power_sequence();
    test_pmu_write_falls_back_to_mmio();
    test_pmu_already_open();
    test_a_fault_is_reported();
#if TOKAY_WIFI_STAGE >= 2
    test_link_down();
    test_link_up();
#endif
#ifdef TOKAY_WIFI_FIELD
    test_field();
#endif
    if (failures) {
        printf("%d wifi bring-up check(s) failed\n", failures);
        return 1;
    }
    printf("wifi bring-up checks passed\n");
    return 0;
}
