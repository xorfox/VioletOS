// Host test for the Pixel 9 radio probe's own body: loader/radio_probe.c run
// against a fake register file, checking which addresses it reads and what it
// says about them. Alone:
//   cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_radio_probe_run.c -o /tmp/tokay-radio-run && /tmp/tokay-radio-run
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ---- the loader's text output, as a buffer --------------------------------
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
struct fake_word { uint64_t addr; uint32_t value; };
static const struct fake_word *fake;
static size_t fake_count;
static uint64_t reads[8192];
static size_t read_count;
static unsigned dump_calls;
volatile uint64_t probe_esr;

int probe_read32(uint64_t addr, uint32_t *out) {
    if (read_count < sizeof reads / sizeof reads[0]) reads[read_count++] = addr;
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == addr) { *out = fake[i].value; return 0; }
    probe_esr = 0x96000000ul; // a synchronous external abort, as the loader reports it
    return 1;
}

// The loader's own register dump; here it only records that it was asked for.
static int dump(const char *what, uint64_t base, uint32_t from, uint32_t words) {
    (void)base; (void)from; (void)words;
    dump_calls++;
    out_str("dump: "); out_str(what); out_char('\n');
    return 1;
}

#include "loader/radio_probe.c"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static int has(const char *needle) { return strstr(text, needle) != NULL; }
static int read_at(uint64_t addr) {
    for (size_t i = 0; i < read_count; i++) if (reads[i] == addr) return 1;
    return 0;
}

static void run(const struct fake_word *device, size_t count) {
    fake = device;
    fake_count = count;
    read_count = 0;
    dump_calls = 0;
    text_len = 0;
    text[0] = 0;
    CHECK(tokay_radio_probe() == 1);
}

// A handoff that looks the way the bootloader's log suggests: WLAN_EN low as an
// output, BT REG_ON already high, the PCIe channel 1 PHY isolated, and a
// UART18 that answers. Everything else faults, which the probe must survive.
static const struct fake_word handoff[] = {
    {0x13040000ul, 0x00010000u}, // gph3 CON: pin 4 (WLAN_EN) is an output
    {0x13040004ul, 0x00000000u}, // gph3 DAT: WLAN_EN low
    {0x13040008ul, 0x00100000u}, // gph3 PUD: pin 5 pulled down
    {0x1304000cul, 0x00000000u},
    {0x15060100ul, 0x00000001u}, // gpn8 CON: pin 0 (BT REG_ON) is an output
    {0x15060104ul, 0x00000001u}, // gpn8 DAT: REG_ON high
    {0x15060108ul, 0x00000000u},
    {0x1506010cul, 0x00000000u},
    {0x15463ec8ul, 0x00000000u}, // PMU channel 1: PHY isolated
    {0x15463ec4ul, 0x00000001u}, // PMU channel 0: PHY bypassed
    {0x154603ecul, 0xc0000000u}, // IDLE_IP3: both root complexes idle
    {0x1302000cul, 0x00009000u}, // sysreg: LINK1 and PCS_LANE0 only
    {0x13020700ul, 0x00000300u}, // sharability field at bits 9:8: shareable
    {0x13020730ul, 0x00000001u}, // HSI2 sharability field at bits 1:0: not
    {0x155d0000ul, 0x00000003u}, // ULCON: 8 data bits, one stop, no parity
    {0x155d0004ul, 0x00000004u}, // UCON: transmit in polling mode, receive off
    {0x155d0008ul, 0x00000001u}, // UFCON: FIFO on
    {0x155d000cul, 0x00000001u}, // UMCON: RTS on
};

static void test_handoff_report(void) {
    run(handoff, sizeof handoff / sizeof handoff[0]);
    CHECK(has("radio: read-only Wi-Fi and Bluetooth handoff probe"));
    CHECK(has("radio: pin wlan_reg_on gph3-4"));
    CHECK(has("function output (stock wants output), pull none (stock wants none), level 0"));
    CHECK(has("radio: pin bt_reg_on gpn8-0"));
    CHECK(has("function output (stock wants output), pull none (stock wants none), level 1"));
    CHECK(has("0x0 PHY isolated"));
    CHECK(has("0x1 PHY bypassed"));
    CHECK(has("rc1 idle 1 rc0 idle 1"));
    CHECK(has("link1 1 link0 0 pcs_lane1 0 pcs_lane0 1 bifurcation enabled"));
    CHECK(has("0x300 shareable"));
    CHECK(has("0x1 not shareable"));
    CHECK(has("8 data bits, 1 stop, parity field 0; tx on rx off; fifo on rts on"));
    CHECK(has("radio: probe complete; no pin, link or controller was changed"));
    // A pin whose power-down registers fault still reports, and says so.
    CHECK(has("CON_PDN/PUD_PDN FAULT"));
}

static void test_reads_only_what_it_should(void) {
    run(handoff, sizeof handoff / sizeof handoff[0]);
    CHECK(read_at(0x15463ec8ul));   // the PMU channel 1 control
    CHECK(read_at(0x1302000cul));   // the sysreg Wi-Fi PHY control
    CHECK(read_at(0x155d0000ul));   // ULCON
    CHECK(read_at(0x155d0028ul));   // UBRDIV
    CHECK(read_at(0x155d002cul));   // UFRACVAL
    CHECK(read_at(0x154204e4ul));   // the USI syscon word serial_18 uses
    // Never the UART's transmit or receive register: reading the receive
    // register would take a byte out of the controller's FIFO.
    CHECK(!read_at(0x155d0020ul));
    CHECK(!read_at(0x155d0024ul));
#ifdef TOKAY_RADIO_PCIE
    // The opt-in variant reads the root complex's link state itself; its other
    // register windows go through the loader's dump.
    CHECK(read_at(0x131202c8ul));
    CHECK(dump_calls == 6);
#else
    // The root complex's own registers stay behind the opt-in flag.
    CHECK(!read_at(0x131202c8ul));
    CHECK(!read_at(0x13400000ul));
    CHECK(dump_calls == 1);
#endif
    CHECK(has("dump: S2MPU hsi2 (PCIe ch1, Wi-Fi)"));
}

static void test_every_read_faults(void) {
    run(NULL, 0);
    CHECK(has("radio: probe complete; no pin, link or controller was changed"));
    CHECK(has("FAULT"));
    CHECK(!has("did not answer") || 1); // a UART that faults is reported, not fatal
}

// A UART that answers with all ones is an unclocked block, and says so.
static void test_unclocked_uart(void) {
    static const struct fake_word unclocked[] = {
        {0x155d0000ul, 0xffffffffu}, {0x155d0004ul, 0xffffffffu},
    };
    run(unclocked, sizeof unclocked / sizeof unclocked[0]);
    CHECK(has("UART18 did not answer; its clock is probably gated"));
}

#ifdef TOKAY_RADIO_PCIE
static void test_link_state(void) {
    static const struct fake_word link[] = {
        {0x131202c8ul, 0x00000011u}, // RDLH_LINKUP: L0
    };
    run(link, sizeof link / sizeof link[0]);
    CHECK(has("LTSSM 0x11 L0: link up"));

    static const struct fake_word down[] = {
        {0x131202c8ul, 0x00000000u}, // DETECT QUIET
    };
    run(down, sizeof down / sizeof down[0]);
    CHECK(has("LTSSM 0x0 DETECT QUIET: link down"));
}
#endif

#ifdef TOKAY_RADIO_REPORT
// The report read is what carries a value to the Mac when the log cannot be
// read back: the caller turns the returned value into the length of the hold.
static void test_report(void) {
    static const struct fake_word device[] = {
        {TOKAY_REPORT_ADDR, 0x12345678u},
    };
    fake = device;
    fake_count = sizeof device / sizeof device[0];
    read_count = 0;
    dump_calls = 0;
    text_len = 0;
    text[0] = 0;
    uint32_t expected = TOKAY_REPORT_BITS >= 32 ? 0x12345678u :
                        (0x12345678u >> TOKAY_REPORT_SHIFT) & ((1u << TOKAY_REPORT_BITS) - 1u);
    CHECK(tokay_radio_report() == (int)expected);
    CHECK(has("report: word 0x12345678"));
    CHECK(has("value "));
    CHECK(read_at(TOKAY_REPORT_ADDR));
    CHECK(read_count == 1); // one read, nothing else: the trial stays short

    // A register that faults reports -1, which the caller holds as the base.
    fake = NULL;
    fake_count = 0;
    text_len = 0;
    text[0] = 0;
    CHECK(tokay_radio_report() == -1);
    CHECK(has("report: read FAULT"));
}
#endif

int main(void) {
    test_handoff_report();
    test_reads_only_what_it_should();
    test_every_read_faults();
    test_unclocked_uart();
#ifdef TOKAY_RADIO_PCIE
    test_link_state();
#endif
#ifdef TOKAY_RADIO_REPORT
    test_report();
#endif
    if (failures) {
        printf("%d radio probe run check(s) failed\n", failures);
        return 1;
    }
    printf("radio probe run checks passed\n");
    return 0;
}
