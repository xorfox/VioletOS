// Host test for the Pixel 9 Bluetooth bring-up: loader/bt_probe.c run against
// a fake UART18 and fake GPIO banks. It checks the power sequence, the H4 bytes
// on the wire, every outcome code, the sweep and the pair sweep, the diagnostic
// read-backs and the field nibbles. The fake controller answers on the command
// write, so the drain the bring-up does before its first command does not
// swallow the reply. Alone:
//   cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt && /tmp/tokay-bt
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_BT_SWEEP targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt-sweep && /tmp/tokay-bt-sweep
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_BT_SWEEP_PAIR=1 targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt-pair && /tmp/tokay-bt-pair
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_BT_DIAG targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt-diag && /tmp/tokay-bt-diag
//   cc -std=c11 -Wall -Wextra -Werror -O2 -DTOKAY_BT_FIELD=1 -DTOKAY_BT_NIBBLE=0 targets/pixel-9/test_bt_probe.c -o /tmp/tokay-bt-field && /tmp/tokay-bt-field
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
#define FAKE_UART 0x155d0000ul
#define FAKE_WORDS 96

static struct { uint64_t addr; uint32_t value; } fake[FAKE_WORDS];
static size_t fake_count;
static uint8_t tx[512], rx[512];
static size_t tx_len, rx_len, rx_pos;
static uint8_t pending[600];      // the H4 command being assembled
static size_t pending_len;
static uint64_t counter;
static int uart_faults;
static long uart_answer_divisor = -1; // the UBRDIV the fake controller understands, -1 for any

struct fake_reply { uint16_t opcode; int status; const uint8_t *params; size_t count; };
static struct fake_reply fake_replies[16];
static size_t fake_reply_count;
static int fake_noise;                 // answer the first command with noise instead
static int fake_wrong_opcode;          // answer every command for a different opcode
static int fake_skip_commands;         // answer nothing for this many commands first
static int fake_commands;              // how many whole commands have gone out

static void queue(const uint8_t *bytes, size_t n) {
    for (size_t i = 0; i < n && rx_len < sizeof rx; i++) rx[rx_len++] = bytes[i];
}

static uint32_t fake_ubrdiv(void) {
    for (size_t i = 0; i < fake_count; i++)
        if (fake[i].addr == FAKE_UART + 0x28) return fake[i].value;
    return 0;
}

static void fake_answer(uint16_t opcode) {
    if (fake_noise) {
        static const uint8_t noise[] = {0xaa, 0x55, 0x00};
        queue(noise, sizeof noise);
        return;
    }
    if (fake_wrong_opcode) {
        // A Command Complete whose opcode echo is not the command's.
        uint16_t wrong = (uint16_t)(opcode ^ 0x1000u);
        uint8_t event[8];
        size_t n = 0;
        event[n++] = 0x04; event[n++] = 0x0e; event[n++] = 0x03;
        event[n++] = 0x00; event[n++] = (uint8_t)(wrong & 0xff); event[n++] = (uint8_t)(wrong >> 8);
        queue(event, n);
        return;
    }
    for (size_t i = 0; i < fake_reply_count; i++) {
        const struct fake_reply *r = &fake_replies[i];
        if (r->opcode != opcode) continue;
        uint8_t event[64];
        size_t n = 0;
        event[n++] = 0x04;                        // H4 event
        event[n++] = 0x0e;                        // Command Complete
        event[n++] = (uint8_t)(r->count + 3);     // status, opcode, parameters
        event[n++] = (uint8_t)r->status;
        event[n++] = (uint8_t)(opcode & 0xff);
        event[n++] = (uint8_t)(opcode >> 8);
        for (size_t k = 0; k < r->count; k++) event[n++] = r->params[k];
        queue(event, n);
        return;
    }
}

int probe_read32(uint64_t addr, uint32_t *out) {
    if (addr == FAKE_UART + 0x18) { // UFSTAT: the receive count, never transmit-full
        *out = (uint32_t)((rx_len - rx_pos) & 0xff);
        return 0;
    }
    if (addr == FAKE_UART + 0x24) { // URXH: pop the next received byte
        *out = rx_pos < rx_len ? rx[rx_pos++] : 0;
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
        // Assemble the H4 command and answer it once its parameters have all
        // arrived, when the fake controller understands the divisor in force.
        if (pending_len < sizeof pending) pending[pending_len++] = (uint8_t)value;
        if (pending_len >= 1 && pending[0] != 0x01) {
            pending_len = 0;                       // not a command packet
        } else if (pending_len >= 4 && pending_len == 4u + pending[3]) {
            uint16_t opcode = (uint16_t)pending[1] | ((uint16_t)pending[2] << 8);
            if (fake_skip_commands > 0) fake_skip_commands--;
            else if (uart_answer_divisor < 0 || (uint32_t)uart_answer_divisor == fake_ubrdiv())
                fake_answer(opcode);
            fake_commands++;
            pending_len = 0;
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
// bring-up's waits and receive timeouts run instantly.
uint64_t read_counter(void) { counter += 24576; return counter; }
// The secure monitor's register write: the fake records it as an ordinary write
// so the AoC power-domain step reads back what it asked for.
uint64_t el3_write_reg(uint64_t addr, uint32_t value) { probe_write32(addr, value); return 0; }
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
    tx_len = rx_len = rx_pos = pending_len = 0;
    text_len = 0;
    text[0] = 0;
    uart_faults = 0;
    uart_answer_divisor = -1;
    fake_reply_count = 0;
    fake_noise = 0;
    fake_wrong_opcode = 0;
    fake_skip_commands = 0;
    fake_commands = 0;
    // The four banks the bring-up touches, with their pins as inputs, UART18's
    // own pin group, and the USI block's registers.
    const uint64_t banks[] = {BT_REG_ON, BT_DEV_WAKE, BT_DBO, BT_HOST_WAKE, BT_UART_PINS,
                              BT_USI_SYSREG, BT_USI_CON, BT_USI_OPTION};
    for (unsigned i = 0; i < 8; i++) {
        fake[fake_count].addr = banks[i]; fake[fake_count].value = 0; fake_count++;
        fake[fake_count].addr = banks[i] + 4; fake[fake_count].value = 0; fake_count++;
        fake[fake_count].addr = banks[i] + 8; fake[fake_count].value = 0; fake_count++;
    }
}

static void reply(uint16_t opcode, int status, const uint8_t *params, size_t count) {
    fake_replies[fake_reply_count].opcode = opcode;
    fake_replies[fake_reply_count].status = status;
    fake_replies[fake_reply_count].params = params;
    fake_replies[fake_reply_count].count = count;
    fake_reply_count++;
}

static int has(const char *needle) { return strstr(text, needle) != NULL; }

#if !defined(TOKAY_BT_PATCH) && !defined(TOKAY_BT_NO_POWER_CYCLE)
// The plain bring-up's outcome codes. With a patch linked in the bring-up takes
// the download path instead, and test_patch covers the same ground.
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
    // nitrous's flip-flop pulse leaves the pin low; the older shape the probe
    // used when the controller first answered leaves it high.
#ifdef TOKAY_BT_DBO_OLD
    CHECK(((reg(BT_DBO + 4) >> BT_DBO_PIN) & 1) == 1);
#else
    CHECK(((reg(BT_DBO + 4) >> BT_DBO_PIN) & 1) == 0);
#endif
    // The host-wake line is the stock tree's external interrupt (function 0xf),
    // not a plain GPIO input - unless the probe is asked for the pin state it
    // had in the trials that answered.
#ifdef TOKAY_BT_OLD_PINS
    CHECK(((reg(BT_HOST_WAKE) >> 24) & 0xf) == 0x0);
#else
    CHECK(((reg(BT_HOST_WAKE) >> 24) & 0xf) == 0xf);
    CHECK(((reg(BT_HOST_WAKE + 8) >> 24) & 0xf) == 0x1);
#endif
    // The USI block is switched to UART, taken out of reset and asked for a
    // continuous clock.
    CHECK((reg(BT_USI_SYSREG) & BT_USI_SW_CONF_MASK) == BT_USI_SW_CONF_UART);
    CHECK((reg(BT_USI_CON) & BT_USI_CON_RESET) == 0);
    CHECK((reg(BT_USI_OPTION) & BT_USI_OPTION_CLKREQ_ON) != 0);
    CHECK((reg(BT_USI_OPTION) & BT_USI_OPTION_CLKSTOP_ON) == 0);
    // UART18's four pins are muxed to function 2 with no pull.
    CHECK((reg(BT_UART_PINS) & 0xffffu) == 0x2222u);
    CHECK((reg(BT_UART_PINS + 8) & 0xffffu) == 0u);
    // The first thing on the wire is HCI Reset: type 1, opcode 0x0c03, no
    // parameters. A controller that answers nothing is retried, so the same
    // command goes out once per attempt.
    // One power cycle per attempt, and several Resets inside each.
    CHECK(tx_len == 4u * TOKAY_BT_ATTEMPTS * TOKAY_BT_RESETS);
    for (unsigned i = 0; i < TOKAY_BT_ATTEMPTS * TOKAY_BT_RESETS; i++) {
        CHECK(tx[4 * i] == 0x01 && tx[4 * i + 1] == 0x03 &&
              tx[4 * i + 2] == 0x0c && tx[4 * i + 3] == 0x00);
    }
    CHECK(has("bt: attempt 3 HCI Reset status 999"));
    // 8N1, transmit and receive in polling mode, FIFOs on, no RTS by default,
    // and the divisors the clock rate asks for.
    uint32_t div = (uint32_t)(TOKAY_BT_BAUD_RATE / BT_BAUD);
    CHECK(reg(FAKE_UART + BT_ULCON) == 0x3);
    CHECK(reg(FAKE_UART + BT_UCON) == 0x5);
    CHECK(reg(FAKE_UART + BT_UFCON) == 0x1);
#ifdef TOKAY_BT_AFC
    // Auto flow control, which the stock host driver requires of this port.
    CHECK(reg(FAKE_UART + BT_UMCON) == 0x11);
#else
    CHECK(reg(FAKE_UART + BT_UMCON) == 0x0);
#endif
    CHECK(reg(FAKE_UART + BT_UBRDIV) == div / 16 - 1);
    CHECK(reg(FAKE_UART + BT_UFRACVAL) == (div & 15));
}

static void test_reset_answered(void) {
    reset_device();
    reply(HCI_OP_RESET, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 2);                       // Reset answered, version did not
    CHECK(tx_len == 8);                                   // Reset, then Read Local Version
    CHECK(tx[4] == 0x01 && tx[5] == 0x01 && tx[6] == 0x10 && tx[7] == 0x00);
}

static void test_reset_rejected(void) {
    reset_device();
    reply(HCI_OP_RESET, 0x01, 0, 0);                      // a status the controller refuses
    CHECK(tokay_bt_bringup() == 1);
}

static void test_noise_instead_of_a_reply(void) {
    reset_device();
    fake_noise = 1;                                       // bytes that are not an H4 event
    CHECK(tokay_bt_bringup() == 1);
}

static void test_wrong_opcode_reply(void) {
    reset_device();
    fake_wrong_opcode = 1;                                // a Command Complete for something else
    CHECK(tokay_bt_bringup() == 1);
}

static void test_full_chain(void) {
    reset_device();
    static const uint8_t version[] = {0x00, 0x0c, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t chip[] = {0xbc, 0x00};           // 188, as the vendor image's names suggest
    static const uint8_t address[] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    reply(HCI_OP_RESET, 0, 0, 0);
    reply(HCI_OP_READ_LOCAL_VERSION, 0, version, sizeof version);
    reply(HCI_OP_BCM_CHIP_ID, 0, chip, sizeof chip);
    reply(HCI_OP_READ_BD_ADDR, 0, address, sizeof address);
    CHECK(tokay_bt_bringup() == 5);
    CHECK(has("bt: chip id 0xbc 0x0"));
    CHECK(has("bt: address 0x11 0x22 0x33 0x44 0x55 0x66"));
    // Four commands went out, in the documented order.
    CHECK(tx_len == 16);
    CHECK(tx[4] == 0x01 && tx[5] == 0x01 && tx[6] == 0x10);   // Read Local Version
    CHECK(tx[8] == 0x01 && tx[9] == 0x79 && tx[10] == 0xfc);  // the vendor chip-id command
    CHECK(tx[12] == 0x01 && tx[13] == 0x09 && tx[14] == 0x10); // Read BD_ADDR
}

static void test_retry_after_silence(void) {
    reset_device();
    fake_skip_commands = 1;                                 // the first Reset goes unanswered
    reply(HCI_OP_RESET, 0, 0, 0);
    // Several Resets go out inside one power cycle, so the second one answers
    // and the attempt succeeds without a second power cycle.
    CHECK(tokay_bt_bringup() == 2);
    CHECK(has("bt: attempt 1 HCI Reset status 0"));
    CHECK(fake_commands == 3);                              // Reset twice, then Read Local Version
}

static void test_uart_fault_is_reported(void) {
    reset_device();
    uart_faults = 1;
    // A pin or the UART that will not take a write has a code of its own, so a
    // silent controller (0) is not confused with a bus that would not take.
    CHECK(tokay_bt_bringup() == BT_PIN_FAILED || tokay_bt_bringup() == BT_BUS_FAILED);
    // The USI block's registers share the serial base, so a faulting UART
    // stops the bring-up there or at the UART setup; both are reported.
    CHECK(has("bt: UART18 setup failed") || has("bt: USI enable failed"));
}
#endif

#ifdef TOKAY_BT_SWEEP
static void test_sweep(void) {
    reset_device();
    // The fake controller understands only the third rate in the list, which
    // the sweep reaches as attempt five (two attempts per rate: the plain
    // fraction first, then the divslot table).
    uint32_t div = (uint32_t)(bt_sweep_rates[2] / BT_BAUD);
    uart_answer_divisor = (long)(div / 16 - 1);
    reply(HCI_OP_RESET, 0, 0, 0);
    CHECK(tokay_bt_sweep() == 5);
    CHECK(has("bt: the controller answered at attempt 5"));

    reset_device();
    CHECK(tokay_bt_sweep() == 0);                         // nothing understands any rate
    CHECK(has("bt: no rate answered"));
}
#endif

#ifdef TOKAY_BT_SWEEP_PAIR
static void test_sweep_pair(void) {
    reset_device();
    // The fake understands the second rate of the pair, which the pair reaches
    // as its third attempt (first rate with both encodings, then the second).
    unsigned second = 2 * TOKAY_BT_SWEEP_PAIR + 1;
    uint32_t div = (uint32_t)(bt_sweep_rates[second] / BT_BAUD);
    uart_answer_divisor = (long)(div / 16 - 1);
    reply(HCI_OP_RESET, 0, 0, 0);
    CHECK(tokay_bt_sweep_pair() == 2);

    reset_device();
    CHECK(tokay_bt_sweep_pair() == 0);
    CHECK(has("bt: neither rate of the pair answered"));
}
#endif

#ifdef TOKAY_BT_DIAG
static void test_diag(void) {
    reset_device();
    // Every register reads back as written, so every bit is set.
    CHECK(tokay_bt_diag() == 0xff);
    CHECK(has("bt: diagnostic bits 0xff"));

    reset_device();
    uart_faults = 1;                                      // the UART's registers fault
    CHECK(tokay_bt_diag() == 0);
}
#endif

#ifdef TOKAY_BT_FIELD
static void test_field(void) {
    reset_device();
    static const uint8_t chip[] = {0xbc, 0x00};
    reply(HCI_OP_RESET, 0, 0, 0);
    reply(HCI_OP_READ_LOCAL_VERSION, 0, (const uint8_t[]){0x00, 0x0c}, 2);
    reply(HCI_OP_BCM_CHIP_ID, 0, chip, sizeof chip);
    reply(HCI_OP_READ_BD_ADDR, 0, (const uint8_t[]){0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 6);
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

#ifdef TOKAY_BT_PINS
// The pin diagnostic reports what the probe's own power sequence left on the
// pins, and that nothing answered.
static void test_pins(void) {
    reset_device();
    int bits = tokay_bt_pins();
    CHECK((bits & 0x3) == 0x3);                     // REG_ON and DEV_WAKE read high after the power-on
    CHECK((bits & 0x30) == 0x30);                   // and they are still high after the exchange
    CHECK((bits & (1 << 7)) == 0);                  // and HCI Reset answered nothing
    CHECK(has("bt: pins"));
}
#endif

#ifdef TOKAY_BT_PATCH
// A three-record .hcd: two Write RAM records and the Launch RAM record.
const uint8_t bt_patch_start[] = {
    0x4c, 0xfc, 0x03, 0x01, 0x02, 0x03,
    0x4c, 0xfc, 0x01, 0xaa,
    0x4e, 0xfc, 0x00,
};
const unsigned bt_patch_size = sizeof bt_patch_start;

static void patch_replies(int with_launch, int with_fast_download) {
    static const uint8_t version[] = {0x00, 0x0c, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t chip[] = {0xbc, 0x00};
    reply(HCI_OP_RESET, 0, 0, 0);
    reply(HCI_OP_READ_LOCAL_VERSION, 0, version, sizeof version);
    reply(HCI_OP_BCM_CHIP_ID, 0, chip, sizeof chip);
    // The baud switch is deliberately not answered: the controller changes
    // speed as soon as it has the command, so its completion goes out at the
    // new speed and the host is already listening there.
    if (with_fast_download) reply(0xfe72, 0, 0, 0);  // Set fast download
    reply(0xfc2e, 0, 0, 0);                          // Download Minidriver
    reply(0xfc4c, 0, 0, 0);                          // Write RAM
    if (with_launch) reply(0xfc4e, 0, 0, 0);         // Launch RAM
}

__attribute__((unused)) static void test_patch(void) {
    reset_device();
    CHECK(tokay_bt_bringup() == 0);                  // nothing answers at all
    CHECK(has("bt: bytes on the wire 0"));

    reset_device();
    patch_replies(1, 1);
    reply(HCI_OP_READ_BD_ADDR, 0, (const uint8_t[]){0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 6);
    CHECK(tokay_bt_bringup() == 7);                  // patched, and the address answered
    CHECK(has("bt: sent 3 patch records"));
    CHECK(has("bt: asked for 2000000"));
    CHECK(has("bt: address 0x11 0x22 0x33 0x44 0x55 0x66"));
    // The host's divisors follow the switch: the clock rate over the new speed.
    uint32_t div = (uint32_t)(TOKAY_BT_BAUD_RATE / TOKAY_BT_PATCH_BAUD);
    CHECK(reg(FAKE_UART + BT_UBRDIV) == div / 16 - 1);
    CHECK(reg(FAKE_UART + BT_UFRACVAL) == (div & 15));

    // A record that never answers stops the download and says which one; the
    // code is 8 plus the record's block of 256.
    reset_device();
    patch_replies(0, 1);
    CHECK(tokay_bt_bringup() == 8);
    CHECK(has("bt: patch record 2 opcode 0xfc4e failed"));

    // The fast-download command has to answer before anything goes down.
    reset_device();
    patch_replies(1, 0);
    CHECK(tokay_bt_bringup() == 8);
    CHECK(has("bt: fast download command failed"));

    // Every record down, and the address still silent.
    reset_device();
    patch_replies(1, 1);
    CHECK(tokay_bt_bringup() == 6);
    CHECK(has("bt: Read BD_ADDR after the patch 999"));
}
#endif

#if defined(TOKAY_BT_PATCH) && defined(TOKAY_BT_PATCH_PROBE)
// The download's first commands at the speed the controller woke at: the value
// says which of them answered.
static void test_patch_probe(void) {
    reset_device();
    CHECK(tokay_bt_bringup() == 0);                  // neither command answers
    CHECK(has("bt: fast download 0 minidriver 0"));

    reset_device();
    reply(0xfe72, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 1);                  // only the fast-download command

    reset_device();
    reply(0xfc2e, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 2);                  // only the minidriver command

    reset_device();
    reply(0xfe72, 0, 0, 0);
    reply(0xfc2e, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 3);                  // both, and no record

    reset_device();
    reply(0xfe72, 0, 0, 0);
    reply(0xfc2e, 0, 0, 0);
    reply(0xfc4c, 0, 0, 0);
    CHECK(tokay_bt_bringup() == 5);                  // both, and the patch's two records
    CHECK(has("bt: patch records answered 2"));
}
#endif

#if defined(TOKAY_BT_PATCH) && defined(TOKAY_BT_PATCH_FIRST)
// The download goes first: a chip left in its boot ROM answers the download
// commands and nothing else, so nothing is asked of it beforehand.
static void test_patch_first(void) {
    reset_device();
    CHECK(tokay_bt_bringup() == 8);                  // the fast-download command answered nothing
    CHECK(has("bt: fast download command failed"));

    reset_device();
    patch_replies(1, 1);
    reply(HCI_OP_READ_BD_ADDR, 0, (const uint8_t[]){0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 6);
    CHECK(tokay_bt_bringup() == 5);                  // patched, and the address answered
    CHECK(has("bt: sent 3 patch records"));
    CHECK(has("bt: after the patch, HCI Reset status 0"));
    CHECK(has("bt: address 0x11 0x22 0x33 0x44 0x55 0x66"));
}
#endif

int main(void) {
#if !defined(TOKAY_BT_PATCH) && !defined(TOKAY_BT_NO_POWER_CYCLE)
    test_power_sequence_and_reset_bytes();
    test_reset_answered();
    test_reset_rejected();
    test_noise_instead_of_a_reply();
    test_wrong_opcode_reply();
    test_full_chain();
    test_retry_after_silence();
    test_uart_fault_is_reported();
#endif
#ifdef TOKAY_BT_SWEEP
    test_sweep();
#endif
#ifdef TOKAY_BT_SWEEP_PAIR
    test_sweep_pair();
#endif
#ifdef TOKAY_BT_DIAG
    test_diag();
#endif
#ifdef TOKAY_BT_FIELD
    test_field();
#endif
#if defined(TOKAY_BT_PATCH) && !defined(TOKAY_BT_PATCH_FIRST) && !defined(TOKAY_BT_PATCH_PROBE)
    test_patch();
#endif
#if defined(TOKAY_BT_PATCH) && defined(TOKAY_BT_PATCH_FIRST)
    test_patch_first();
#endif
#if defined(TOKAY_BT_PATCH) && defined(TOKAY_BT_PATCH_PROBE)
    test_patch_probe();
#endif
#ifdef TOKAY_BT_PINS
    test_pins();
#endif
    if (failures) {
        printf("%d bluetooth bring-up check(s) failed\n", failures);
        return 1;
    }
    printf("bluetooth bring-up checks passed\n");
    return 0;
}
