// Host test for the Pixel 9 Bluetooth bring-up: loader/bt_probe.c run against
// a fake UART18 and fake GPIO banks. It checks the power sequence nitrous
// documents, the H4 bytes on the wire, the outcome codes the trial reports,
// and the field nibbles a second trial reads back. Alone:
//   cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt && /tmp/tokay-bt
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_BT_FIELD=1 -DTOKAY_BT_NIBBLE=0 \
//      targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt-field && /tmp/tokay-bt-field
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
#define FAKE_GPIO 0x15060100ul // gpn8-0 REG_ON; the others are offsets from it
#define FAKE_UART 0x155d0000ul
#define FAKE_WORDS 64

static struct { uint64_t addr; uint32_t value; } fake[FAKE_WORDS];
static size_t fake_count;
static uint8_t tx[512], rx[512];
static size_t tx_len, rx_len, rx_pos;
static uint64_t counter;
static int uart_faults;
static long uart_answer_divisor = -1; // the UBRDIV the fake controller understands

static void fake_queue_reset_reply(void) {
    static const uint8_t reply[] = {0x04, 0x0e, 0x03, 0x00, 0x03, 0x0c};
    for (unsigned i = 0; i < sizeof reply && rx_len < sizeof rx; i++) rx[rx_len++] = reply[i];
}

static uint32_t fake_ubrdiv(void) {
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == FAKE_UART + 0x28) return fake[i].value;
    return 0;
}

int probe_read32(uint64_t addr, uint32_t *out) {
    if (addr == FAKE_UART + 0x18) { // UFSTAT: the receive count, never transmit-full
        *out = (uint32_t)((rx_len - rx_pos) & 0xff);
        return 0;
    }
    if (addr == FAKE_UART + 0x24) { // URXH: pop the next received byte
        if (rx_pos < rx_len) { *out = rx[rx_pos++]; return 0; }
        *out = 0;
        return 0;
    }
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == addr) { *out = fake[i].value; return 0; }
    *out = 0;
    return 0;
}

int probe_write32(uint64_t addr, uint32_t value) {
    if (addr == FAKE_UART + 0x20) { // UTXH: the host's byte
        if (tx_len < sizeof tx) tx[tx_len++] = (uint8_t)value;
        // A controller that understands the current divisor answers Reset.
        if (uart_answer_divisor >= 0 && tx_len >= 4 &&
            (uint32_t)uart_answer_divisor == fake_ubrdiv() &&
            tx[tx_len - 4] == 0x01 && tx[tx_len - 3] == 0x03 &&
            tx[tx_len - 2] == 0x0c && tx[tx_len - 1] == 0x00) {
            fake_queue_reset_reply();
        }
        return 0;
    }
    if (uart_faults && (addr & ~0xfful) == FAKE_UART) return 1;
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == addr) { fake[i].value = value; return 0; }
    if (fake_count < FAKE_WORDS) { fake[fake_count].addr = addr; fake[fake_count].value = value; fake_count++; }
    return 0;
}

// The loader's timer: one millisecond of the counter per call, so the
// bring-up's 30 ms waits and 500 ms receive timeouts run instantly.
uint64_t read_counter(void) { counter += 24576; return counter; }
void read_cpu_state(uint64_t out[10]) { memset(out, 0, 80); out[3] = 24576000ul; }

#include "loader/bt_probe.c"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint32_t reg(uint64_t addr) {
    for (size_t i = 0; i < fake_count; i++) if (fake[i].addr == addr) return fake[i].value;
    return 0;
}

static void reset_device(void) {
    fake_count = 0;
    tx_len = rx_len = rx_pos = 0;
    text_len = 0;
    text[0] = 0;
    uart_faults = 0;
    uart_answer_divisor = -1;
    // The four banks the bring-up touches, with their pins as inputs, plus
    // UART18's own pin group, and the USI block's registers.
    const uint64_t banks[] = {BT_REG_ON, BT_DEV_WAKE, BT_DBO, BT_HOST_WAKE, BT_UART_PINS,
                              BT_USI_SYSREG, BT_USI_CON, BT_USI_OPTION};
    for (unsigned i = 0; i < 8; i++) {
        fake[fake_count].addr = banks[i]; fake[fake_count].value = 0; fake_count++;
        fake[fake_count].addr = banks[i] + 4; fake[fake_count].value = 0; fake_count++;
        fake[fake_count].addr = banks[i] + 8; fake[fake_count].value = 0; fake_count++;
    }
}

static void queue(const uint8_t *bytes, size_t n) {
    for (size_t i = 0; i < n && rx_len < sizeof rx; i++) rx[rx_len++] = bytes[i];
}

// A Command Complete event for `opcode`, with `params` after the status.
static void queue_complete(uint16_t opcode, uint8_t status, const uint8_t *params, size_t n) {
    uint8_t event[64];
    size_t i = 0;
    event[i++] = 0x04;                                   // H4 event
    event[i++] = 0x0e;                                   // Command Complete
    event[i++] = (uint8_t)(n + 3);                       // status, opcode, parameters
    event[i++] = status;
    event[i++] = (uint8_t)(opcode & 0xff);
    event[i++] = (uint8_t)(opcode >> 8);
    for (size_t k = 0; k < n; k++) event[i++] = params[k];
    queue(event, i);
}

static int has(const char *needle) { return strstr(text, needle) != NULL; }

static void test_power_sequence_and_reset_bytes(void) {
    reset_device();
    int outcome = tokay_bt_bringup();
    CHECK(outcome == 0);                                  // nothing answered
    CHECK(has("bt: powered"));
    // REG_ON and DEV_WAKE are outputs at 1; the DBO and host-wake pins are set
    // up too (host wake as an input).
    CHECK((reg(BT_REG_ON) & 0xf) == 1);
    CHECK((reg(BT_REG_ON + 4) & 1) == 1);
    CHECK((reg(BT_DEV_WAKE) & 0xf) == 1);
    CHECK((reg(BT_DEV_WAKE + 4) & 1) == 1);
    CHECK(((reg(BT_DBO) >> 12) & 0xf) == 1);
    CHECK(((reg(BT_HOST_WAKE) >> 24) & 0xf) == 0);
    // The first thing on the wire is HCI Reset: type 1, opcode 0x0c03, no
    // parameters.
    CHECK(tx_len == 4);
    CHECK(tx[0] == 0x01 && tx[1] == 0x03 && tx[2] == 0x0c && tx[3] == 0x00);
    // The USI block is switched to UART, taken out of reset and asked for a
    // continuous clock.
    CHECK((reg(BT_USI_SYSREG) & BT_USI_SW_CONF_MASK) == BT_USI_SW_CONF_UART);
    CHECK((reg(BT_USI_CON) & BT_USI_CON_RESET) == 0);
    CHECK((reg(BT_USI_OPTION) & BT_USI_OPTION_CLKREQ_ON) != 0);
    CHECK((reg(BT_USI_OPTION) & BT_USI_OPTION_CLKSTOP_ON) == 0);
    // UART18's four pins are muxed to function 2 with no pull.
    CHECK((reg(BT_UART_PINS) & 0xffffu) == 0x2222u);
    CHECK((reg(BT_UART_PINS + 8) & 0xffffu) == 0u);
    // 8N1, transmit and receive in polling mode, FIFOs on, no RTS by default,
    // and the baud divisor the build asked for.
    CHECK(reg(FAKE_UART + BT_ULCON) == 0x3);
    CHECK(reg(FAKE_UART + BT_UCON) == 0x5);
    CHECK(reg(FAKE_UART + BT_UFCON) == 0x1);
    CHECK(reg(FAKE_UART + BT_UMCON) == 0x0);
    uint32_t div = (uint32_t)(TOKAY_BT_BAUD_RATE / BT_BAUD);
    CHECK(reg(FAKE_UART + BT_UBRDIV) == div / 16 - 1);
    CHECK(reg(FAKE_UART + BT_UFRACVAL) == (div & 15));
}

static void test_reset_answered(void) {
    reset_device();
    queue_complete(HCI_OP_RESET, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 2);                       // Reset answered, version did not
    CHECK(tx_len == 8);                                   // Reset, then Read Local Version
    CHECK(tx[4] == 0x01 && tx[5] == 0x01 && tx[6] == 0x10 && tx[7] == 0x00);
}

static void test_reset_rejected(void) {
    reset_device();
    queue_complete(HCI_OP_RESET, 0x01, 0, 0);             // a status the controller refuses
    CHECK(tokay_bt_bringup() == 1);
}

static void test_garbage_reply(void) {
    reset_device();
    const uint8_t noise[] = {0xaa, 0x55, 0x00};           // not an H4 event
    queue(noise, sizeof noise);
    CHECK(tokay_bt_bringup() == 1);
}

static void test_wrong_opcode_reply(void) {
    reset_device();
    queue_complete(0x1234, 0, 0, 0);                      // a Command Complete for something else
    CHECK(tokay_bt_bringup() == 1);
}

static void test_full_chain(void) {
    reset_device();
    const uint8_t version[] = {0x00, 0x0c, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00}; // a plausible reply
    const uint8_t chip[] = {0xbc, 0x00};                  // 188, as the vendor image's names suggest
    const uint8_t address[] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    queue_complete(HCI_OP_RESET, 0, 0, 0);
    queue_complete(HCI_OP_READ_LOCAL_VERSION, 0, version, sizeof version);
    queue_complete(HCI_OP_BCM_CHIP_ID, 0, chip, sizeof chip);
    queue_complete(HCI_OP_READ_BD_ADDR, 0, address, sizeof address);
    CHECK(tokay_bt_bringup() == 5);
    CHECK(has("bt: chip id 0xbc 0x0"));
    CHECK(has("bt: address 0x11 0x22 0x33 0x44 0x55 0x66"));
    // Four commands went out, in the documented order.
    CHECK(tx_len == 16);
    CHECK(tx[4] == 0x01 && tx[5] == 0x01 && tx[6] == 0x10);   // Read Local Version
    CHECK(tx[8] == 0x01 && tx[9] == 0x79 && tx[10] == 0xfc);  // the vendor chip-id command
    CHECK(tx[12] == 0x01 && tx[13] == 0x09 && tx[14] == 0x10); // Read BD_ADDR
}

static void test_uart_fault_is_reported(void) {
    reset_device();
    uart_faults = 1;
    CHECK(tokay_bt_bringup() == 0);
    // The USI block's registers share the serial base, so a faulting UART
    // stops the bring-up there or at the UART setup; both are reported.
    CHECK(has("bt: UART18 setup failed") || has("bt: USI enable failed"));
}

#ifdef TOKAY_BT_SWEEP
static void test_sweep(void) {
    reset_device();
    // The fake controller understands only the third rate in the list.
    uint32_t div = (uint32_t)(bt_sweep_rates[2] / BT_BAUD);
    uart_answer_divisor = (long)(div / 16 - 1);
    CHECK(tokay_bt_sweep() == 3);
    CHECK(has("bt: the controller answered at rate index 3"));
    // Each attempt power-cycles the controller and reconfigures the divisors.
    CHECK(has("bt: sweeping"));

    reset_device();
    uart_answer_divisor = -1;                 // nothing understands any rate
    CHECK(tokay_bt_sweep() == 0);
    CHECK(has("bt: no rate answered"));
}
#endif

#ifdef TOKAY_BT_FIELD
static void test_field(void) {
    reset_device();
    const uint8_t chip[] = {0xbc, 0x00};
    queue_complete(HCI_OP_RESET, 0, 0, 0);
    queue_complete(HCI_OP_READ_LOCAL_VERSION, 0, (const uint8_t[]){0x00, 0x0c}, 2);
    queue_complete(HCI_OP_BCM_CHIP_ID, 0, chip, sizeof chip);
    queue_complete(HCI_OP_READ_BD_ADDR, 0, (const uint8_t[]){0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 6);
    int value = tokay_bt_field();
#if TOKAY_BT_FIELD == 1 && TOKAY_BT_NIBBLE == 0
    CHECK(value == 0xc);                                  // the chip id's low nibble
#elif TOKAY_BT_FIELD == 1 && TOKAY_BT_NIBBLE == 1
    CHECK(value == 0xb);                                  // its high nibble
#elif TOKAY_BT_FIELD == 3 && TOKAY_BT_NIBBLE == 0
    CHECK(value == 0x1);                                  // the address's first byte, low nibble
#else
    (void)value;
#endif
    CHECK(has("bt: field"));
}
#endif

int main(void) {
    test_power_sequence_and_reset_bytes();
    test_reset_answered();
    test_reset_rejected();
    test_garbage_reply();
    test_wrong_opcode_reply();
    test_full_chain();
    test_uart_fault_is_reported();
#ifdef TOKAY_BT_SWEEP
    test_sweep();
#endif
#ifdef TOKAY_BT_FIELD
    test_field();
#endif
    if (failures) {
        printf("%d bluetooth bring-up check(s) failed\n", failures);
        return 1;
    }
    printf("bluetooth bring-up checks passed\n");
    return 0;
}
