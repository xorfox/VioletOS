// Host model for the standalone Tokay TouchComm probe. No hardware access.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void out_char(char c) { (void)c; }
static void out_str(const char *s) { (void)s; }
static void out_kv(const char *k, uint64_t v) { (void)k; (void)v; }
static void out_kv2(const char *k, uint64_t v, const char *k2, uint64_t v2) {
    (void)k; (void)v; (void)k2; (void)v2;
}

#include "loader/touch_probe.c"

struct transfer {
    uint32_t count;
    uint8_t data[28];
};
static struct transfer transfers[2];
static uint32_t rx_offsets[2];
static uint32_t regs[0x30 / 4];
static int current, next_transfer, cs_asserts, cs_inactive = 1;
static uint32_t last_cs_assert, usi2_qch, usi2_mux, usi2_reset, usi2_conf;
static uint32_t touch_gpio_con, touch_gpio_dat;
static uint32_t tx_count, tx_values[8];
static uint64_t counter;
static int failures;

#define CHECK(cond) do { if (!(cond)) { \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; \
} } while (0)

static void check_identify_write(void) {
#ifdef TOKAY_TOUCH_PROBE_MARKER
    static const uint32_t expected[] = {0xa5, 0x02, 0, 0};
#else
    static const uint32_t expected[] = {0x02, 0, 0};
#endif
    CHECK(tx_count == sizeof expected / sizeof *expected);
    for (uint32_t i = 0; i < sizeof expected / sizeof *expected; i++) CHECK(tx_values[i] == expected[i]);
}

int probe_read32(u64 addr, u32 *out) {
    if (addr == 0x110030ccul) { *out = usi2_qch; return 0; }
    if (addr == 0x1100101cul) { *out = usi2_mux; return 0; }
    if (addr == 0x111d00c4ul) { *out = usi2_reset; return 0; }
    if (addr == 0x1102101cul) { *out = usi2_conf; return 0; }
    if (addr == 0x10840020ul) { *out = touch_gpio_con; return 0; }
    if (addr == 0x10840024ul) { *out = touch_gpio_dat; return 0; }
    u32 off = (u32)(addr - SPI20);
    if (off == STATUS) {
        int level = current < 0 ? 0 : (int)transfers[current].count;
        *out = (u32)level << 15;
        return 0;
    }
    if (off == RX_DATA) {
        struct transfer *t = &transfers[current];
        u32 offset = rx_offsets[current];
        *out = offset < 28 ? t->data[offset] : 0;
        rx_offsets[current]++;
        if (t->count) t->count--;
        return 0;
    }
    if (off > FB_CLK) return 1;
    *out = regs[off / 4];
    return 0;
}

int probe_write32(u64 addr, u32 value) {
    if (addr == 0x110030ccul) { usi2_qch = value; return 0; }
    if (addr == 0x1100101cul) { usi2_mux = value; return 0; }
    if (addr == 0x111d00c4ul) { usi2_reset = value; return 0; }
    if (addr == 0x1102101cul) { usi2_conf = value; return 0; }
    if (addr == 0x10840020ul) { touch_gpio_con = value; return 0; }
    if (addr == 0x10840024ul) { touch_gpio_dat = value; return 0; }
    u32 off = (u32)(addr - SPI20);
    if (off > FB_CLK) return 1;
    regs[off / 4] = value;
    if (off == SLAVE_SEL) {
        if ((value & SLAVE_AUTO) || !(value & SLAVE_SIG_INACT)) {
            cs_asserts++;
            cs_inactive = 0;
            last_cs_assert = value;
            current = next_transfer++;
        } else {
            cs_inactive = 1;
            current = -1;
        }
    } else if (off == PACKET_CNT && (value & PACKET_CNT_EN) && current >= 0) {
        transfers[current].count = value & 0xffffu;
    } else if (off == TX_DATA) {
        CHECK(!cs_inactive);
        if (tx_count < sizeof tx_values / sizeof *tx_values) tx_values[tx_count] = value;
        tx_count++;
    }
    return 0;
}

u64 read_counter(void) { return counter += 1000; }
void read_cpu_state(u64 out[10]) {
    for (int i = 0; i < 10; i++) out[i] = 0;
    out[3] = 1000000;
}

static void reset_model(uint32_t clock) {
    memset(transfers, 0, sizeof transfers);
    memset(rx_offsets, 0, sizeof rx_offsets);
    memset(regs, 0, sizeof regs);
    regs[CLK_CFG / 4] = clock;
    current = -1;
    next_transfer = cs_asserts = tx_count = 0;
    cs_inactive = 1;
    last_cs_assert = usi2_qch = usi2_mux = usi2_reset = usi2_conf = 0;
    touch_gpio_con = 0x2200;
    touch_gpio_dat = 0x4;
    memset(tx_values, 0, sizeof tx_values);
    counter = 0;
}

static void valid_identify(uint8_t marker) {
    transfers[0].count = 3;
    transfers[1].count = 28;
    uint8_t *r = transfers[1].data;
    r[0] = marker; r[1] = 0x10; r[2] = 24; r[3] = 0;
    r[4] = 1; r[5] = 1;
    memcpy(&r[6], "S3908", 5);
    r[22] = 0x78; r[23] = 0x56; r[24] = 0x34; r[25] = 0x12;
    r[26] = 128; r[27] = 0;
}

static void test_valid_identify(void) {
    reset_model(ENCLK_ENABLE);
#ifdef TOKAY_TOUCH_CONFIG_SPI
    usi2_reset = 1;
#endif
    valid_identify(0xa5);
    CHECK(tokay_touch_probe() == 1);
#ifdef TOKAY_TOUCH_CONFIG_SPI
    CHECK(usi2_reset == 0);
#endif
    CHECK(cs_asserts == 2 && cs_inactive);
    CHECK(last_cs_assert == 0);
    CHECK(regs[MODE_CFG / 4] == MODE_TRAILCNT_MAX);
#ifdef TOKAY_TOUCH_MUX_OSC
    CHECK(usi2_mux & 1);
#endif
#ifdef TOKAY_TOUCH_CONFIG_SPI
    CHECK((usi2_conf & 7) == 2);
#endif
#ifdef TOKAY_TOUCH_RESET_GPIO
    CHECK((touch_gpio_con & (0xfu << 4)) == (1u << 4));
    CHECK((touch_gpio_dat & (1u << 1)) != 0);
#endif
    check_identify_write();
}

static void test_bad_marker_releases_chip_select(void) {
    reset_model(ENCLK_ENABLE);
    valid_identify(0);
    CHECK(tokay_touch_probe() == 0);
    CHECK(cs_asserts == 2 && cs_inactive);
    check_identify_write();
}

#ifdef TOKAY_TOUCH_ENABLE_QCH
static void test_qch_disabled_is_enabled(void) {
    reset_model(ENCLK_ENABLE);
    valid_identify(0xa5);
    CHECK(tokay_touch_probe() == 1);
    CHECK(usi2_qch == 1);
}
#endif

static void test_clock_off_does_no_transfer(void) {
    reset_model(0);
#ifdef TOKAY_TOUCH_ENABLE_CLOCK
    valid_identify(0xa5);
    CHECK(tokay_touch_probe() == 1);
    CHECK(regs[CLK_CFG / 4] == ENCLK_ENABLE);
    CHECK(cs_asserts == 2 && cs_inactive);
    check_identify_write();
#else
    CHECK(tokay_touch_probe() == 0);
    CHECK(cs_asserts == 0 && tx_count == 0 && cs_inactive);
#endif
}

int main(void) {
    test_valid_identify();
    test_bad_marker_releases_chip_select();
    test_clock_off_does_no_transfer();
#ifdef TOKAY_TOUCH_ENABLE_QCH
    test_qch_disabled_is_enabled();
    puts("tokay touch probe: 4 tests passed");
#else
    puts("tokay touch probe: 3 tests passed");
#endif
    if (failures) return 1;
    return 0;
}
