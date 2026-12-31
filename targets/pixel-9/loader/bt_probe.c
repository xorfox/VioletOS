// Bluetooth bring-up for the Pixel 9: the Broadcom controller on UART18.
//
// Google's `goog,nitrous` driver is power management only, so this file does
// what the stock stack does around it: drive REG_ON, the DBO flip-flop and
// DEV_WAKE in nitrous's order, select UART in the USI block and take it out of
// reset, configure UART18, and speak H4 to the controller. The first exchange
// is HCI Reset, then Read Local Version and the vendor chip-id command, which
// is how the stock driver identifies a Broadcom part before it downloads a
// patch.
//
// The controller comes up at 115200 baud and the clock behind UART18 is not in
// the published tables, so TOKAY_BT_SWEEP tries a list of plausible rates in
// one trial, power-cycling the controller between attempts, and reports which
// one answered. The divisors follow the Exynos UART driver, which for this
// part writes UBRDIV = rate / baud / 16 - 1 and UFRACVAL = (rate / baud) & 15.
//
// The outcome is a small code the caller turns into the length of the hold,
// because the probe's log cannot be read back from the Mac:
//   0  no reply at all
//   1  bytes arrived but not a Command Complete for Reset
//   2  Reset answered with status 0
//   3  Read Local Version (0x1001) answered
//   4  the vendor chip-id command (0xfc79) answered
//   5  Read BD_ADDR (0x1009) answered
// A sweep reports 1..12 for the rate that answered, or 0. With TOKAY_BT_FIELD
// the code is a nibble of the chip id, the local version or the BD_ADDR
// instead, read from a controller that has already answered.
//
// Nothing here writes storage or a partition, and no host input is accepted.
#include "radio_probe.h"

int probe_read32(uint64_t addr, uint32_t *out);
int probe_write32(uint64_t addr, uint32_t value);
uint64_t el3_write_reg(uint64_t addr, uint32_t value);
uint64_t read_counter(void);
void read_cpu_state(uint64_t out[10]);

// ---- pins, from the zuma pinctrl tables (radio_probe.h has the derivation) --
#define BT_REG_ON    0x15060100ul // gpn8-0, CON nibble 0, DAT bit 0
#define BT_DEV_WAKE  0x15060120ul // gpn9-0
#define BT_DBO       0x10c40060ul // gpp24-3, CON nibble 3, DAT bit 3
#define BT_HOST_WAKE 0x154e0000ul // gpa5-6, CON nibble 6, DAT bit 6
#define BT_DBO_PIN   3u
#define BT_HOST_WAKE_PIN 6u
// The timesync line, from the same zuma pinctrl tables: gpp11 is in the PERIC0
// block at +0x160, pin 1.
#define BT_TIMESYNC  0x10840160ul
#define BT_TIMESYNC_PIN 1u
// UART18's own pins. The stock tree defines a `uart18-bus` group on
// gpa3-0..3 at function 2 and `serial_18` references no pinctrl of its own, so
// the loader sets them: gpa3 is the ALIVE block's fourth bank, at +0x60.
#define BT_UART_PINS 0x154d0060ul
#define BT_UART_PINS_COUNT 4u
#define BT_UART_PIN_FUNCTION 2u

// ---- the USI block behind UART18 ------------------------------------------
// drivers/soc/samsung/exynos-usi.c: the protocol is a bitmask in the sysreg
// word the serial node points at (samsung,usi-offset 4 into syscon@154204E0),
// and the block's own registers sit 0xc0 above the serial base. The block
// starts in reset and its clock is gated until the reset is cleared.
#define BT_USI_SYSREG   0x154204e4ul
#define BT_USI_SW_CONF_MASK 0x7u
#define BT_USI_SW_CONF_UART 0x1u
#define BT_USI_CON      0x155d00c4ul
#define BT_USI_OPTION   0x155d00c8ul
#define BT_USI_CON_RESET (1u << 0)
#define BT_USI_OPTION_CLKREQ_ON (1u << 1)
#define BT_USI_OPTION_CLKSTOP_ON (1u << 2)

// ---- UART18's clocks, from Google's cmucal tables -------------------------
// The stock tree gives serial_18 two clocks: id 11 is MUX_APM_FUNC and id 16
// is DOUT_CLK_APM_USI1_UART, so UART18 is the APM USI1 block. Its path is
// MUX_CLKCMU_APM_FUNC -> GATE_CLKCMU_APM_FUNC -> DIV_CLK_APM_USI1_UART -> the
// block's ipclk and pclk gates, all in the APM CMU at 0x15400000.
#define BT_CMU_APM          0x15400000ul
#define BT_CLK_MUX_FUNC     (BT_CMU_APM + 0x1000ul)
#define BT_CLK_MUX_FUNCSRC  (BT_CMU_APM + 0x1004ul)
#define BT_CLK_DIV_USI1     (BT_CMU_APM + 0x1818ul)
#define BT_CLK_GAT_FUNC     (BT_CMU_APM + 0x20d4ul)
#define BT_CLK_GAT_IPCLK    (BT_CMU_APM + 0x20f4ul)
#define BT_CLK_GAT_PCLK     (BT_CMU_APM + 0x20f8ul)
#define BT_CLK_GAT_RSTNSYNC (BT_CMU_APM + 0x2148ul)
#define BT_CLK_CG_VAL       (1u << 21)
#define BT_CLK_MANUAL       (1u << 20)
#define BT_CLK_AUTO         (1u << 28)

// ---- UART18 ----------------------------------------------------------------
#define BT_UART      0x155d0000ul
#define BT_ULCON     0x00u
#define BT_UCON      0x04u
#define BT_UFCON     0x08u
#define BT_UMCON     0x0cu
#define BT_UFSTAT    0x18u
#define BT_UTXH      0x20u
#define BT_URXH      0x24u
#define BT_UBRDIV    0x28u
#define BT_UFRACVAL  0x2cu
#define BT_UFSTAT_RX_MASK 0xffu
#define BT_UFSTAT_TX_FULL (1u << 24)

// The speed the controller comes up at. It is 115200 on a cold start, but a
// controller left powered by an earlier trial keeps whatever speed it was
// switched to, so a trial can ask for another one.
#ifndef TOKAY_BT_BAUD
#define TOKAY_BT_BAUD 115200u
#endif
#define BT_BAUD TOKAY_BT_BAUD
#ifndef TOKAY_BT_BAUD_RATE
#define TOKAY_BT_BAUD_RATE 24576000ull
#endif
#ifndef TOKAY_BT_RTS
#define TOKAY_BT_RTS 0
#endif

// HCI opcodes, little endian on the wire.
#define HCI_OP_RESET             0x0c03u
#define HCI_OP_READ_LOCAL_VERSION 0x1001u
#define HCI_OP_READ_BD_ADDR      0x1009u
#define HCI_OP_BCM_CHIP_ID       0xfc79u

// The rates a sweep tries, in the order it reports them. The controller's
// power-on baud is 115200; the clock behind UART18 is not published.
static const uint64_t bt_sweep_rates[] = {
    24576000ull, 26000000ull, 40000000ull, 49152000ull, 52000000ull, 78125000ull,
    100000000ull, 156250000ull, 200000000ull, 250000000ull, 300000000ull, 400000000ull,
};
#define BT_SWEEP_COUNT (sizeof bt_sweep_rates / sizeof bt_sweep_rates[0])
// The fractional register is a plain four-bit value on the parts with a
// fracval register and a sixteen-bit pattern on the parts with a divslot
// register. Which one this UART has is not established, so the sweep tries
// both: attempt 2*rate + 0 is the plain value, 2*rate + 1 the table.
static const uint16_t bt_udivslot_table[16] = {
    0x0000, 0x0080, 0x0808, 0x0888, 0x2222, 0x4924, 0x4a52, 0x54aa,
    0x5555, 0xd555, 0xd5d5, 0xddd5, 0xdddd, 0xdfdd, 0xdfdf, 0xffdf,
};
#define BT_SWEEP_ATTEMPTS (2 * BT_SWEEP_COUNT)

static uint64_t bt_hz = 24576000ul;
static int bt_saw_bytes; // any byte at all arrived from the controller
static unsigned bt_tx_stuck; // bytes that never left the transmit FIFO
static uint8_t bt_chip_id[2], bt_version[8], bt_address[6];
static unsigned bt_chip_id_len, bt_version_len, bt_address_len;

static void bt_ticks(void) {
    uint64_t state[10];
    read_cpu_state(state);
    if (state[3]) bt_hz = state[3];
}

static void bt_delay_us(uint64_t us) {
    uint64_t start = read_counter();
    while (read_counter() - start < (us * bt_hz + 999999u) / 1000000u) {}
}

static int bt_read(uint64_t address, uint32_t *value) { return probe_read32(address, value); }
static int bt_write(uint64_t address, uint32_t value) { return probe_write32(address, value); }

// Make a pin an output at `level`. Function 1 is "output" in the CON nibble.
static int bt_pin_output(uint64_t bank, unsigned pin, int level) {
    uint32_t con = 0, dat = 0;
    if (bt_read(bank, &con) || bt_read(bank + 4, &dat)) return 0;
    con = (con & ~(0xfu << (4 * pin))) | (1u << (4 * pin));
    dat = level ? (dat | (1u << pin)) : (dat & ~(1u << pin));
    return !bt_write(bank, con) && !bt_write(bank + 4, dat);
}

__attribute__((unused)) static int bt_pin_input(uint64_t bank, unsigned pin) {
    uint32_t con = 0;
    if (bt_read(bank, &con)) return 0;
    return !bt_write(bank, con & ~(0xfu << (4 * pin)));
}

static int bt_pin_level(uint64_t bank, unsigned pin) {
    uint32_t dat = 0;
    if (bt_read(bank + 4, &dat)) return -1;
    return (int)((dat >> pin) & 1u);
}

// The stock tree's pinctrl state for a Bluetooth pin: a function and a pull,
// four bits each. The host-wake and timesync lines are external interrupts
// (function 0xf) with a pull, not plain GPIO inputs.
__attribute__((unused)) static int bt_pin_function(uint64_t con_address, unsigned pin, uint32_t function, uint32_t pull) {
    uint32_t con = 0, pud = 0;
    if (bt_read(con_address, &con) || bt_read(con_address + 8, &pud)) return 0;
    con = (con & ~(0xfu << (4 * pin))) | (function << (4 * pin));
    pud = (pud & ~(0xfu << (4 * pin))) | (pull << (4 * pin));
    return !bt_write(con_address, con) && !bt_write(con_address + 8, pud);
}

// The DBO pin is a flip-flop. nitrous drives it false, true, false with a
// microsecond between and leaves it low; a pulse that ends high leaves the
// flip-flop in the other state, and the chip then does not power down: after a
// failed baud switch it stayed at the new speed for the rest of the session.
static int bt_dbo_pulse(void) {
    uint32_t dat = 0;
    if (bt_read(BT_DBO + 4, &dat)) return 0;
    if (bt_write(BT_DBO + 4, dat & ~(1u << BT_DBO_PIN))) return 0;
    bt_delay_us(1);
    if (bt_write(BT_DBO + 4, dat | (1u << BT_DBO_PIN))) return 0;
#ifdef TOKAY_BT_DBO_OLD
    // The shape the probe used when the controller first answered: a low pulse
    // that ends high. nitrous leaves the pin low, and the two differ in the
    // state the flip-flop ends in, so both are worth a trial.
    return 1;
#endif
    bt_delay_us(1);
    return !bt_write(BT_DBO + 4, dat & ~(1u << BT_DBO_PIN));
}

// nitrous's power-on order: REG_ON low, a DBO pulse, 30 ms, REG_ON high, a
// second DBO pulse, DEV_WAKE high, then 10 to 20 ms.
static int bt_power_on(void) {
#ifdef TOKAY_BT_OLD_PINS
    // The pins exactly as the probe left them in the trials that answered:
    // host wake as a plain GPIO input and the timesync line untouched. The
    // stock tree's own state for both is an external interrupt with a pull,
    // which is what the other branch applies.
    if (!bt_pin_output(BT_REG_ON, 0, 0) || !bt_pin_output(BT_DEV_WAKE, 0, 0) ||
        !bt_pin_output(BT_DBO, BT_DBO_PIN, 1) ||
        !bt_pin_input(BT_HOST_WAKE, BT_HOST_WAKE_PIN)) {
        out_str("bt: pin setup failed\n");
        return 0;
    }
#else
    if (!bt_pin_output(BT_REG_ON, 0, 0) || !bt_pin_output(BT_DEV_WAKE, 0, 0) ||
        !bt_pin_output(BT_DBO, BT_DBO_PIN, 1) ||
        !bt_pin_function(BT_HOST_WAKE, BT_HOST_WAKE_PIN, 0xfu, 0x1u) ||
        !bt_pin_function(BT_TIMESYNC, BT_TIMESYNC_PIN, 0xfu, 0x1u)) {
        out_str("bt: pin setup failed\n");
        return 0;
    }
#endif
    bt_delay_us(10);
    if (!bt_dbo_pulse()) { out_str("bt: DBO pulse failed\n"); return 0; }
    bt_delay_us(30000);
    if (!bt_pin_output(BT_REG_ON, 0, 1)) { out_str("bt: REG_ON failed\n"); return 0; }
    if (!bt_dbo_pulse()) { out_str("bt: DBO pulse failed\n"); return 0; }
    if (!bt_pin_output(BT_DEV_WAKE, 0, 1)) { out_str("bt: DEV_WAKE failed\n"); return 0; }
    bt_delay_us(20000);
    return 1;
}

// nitrous's power-off order: DEV_WAKE low, REG_ON low, a DBO pulse, 10 to 20 ms.
__attribute__((unused)) static int bt_power_off(void) {
    if (!bt_pin_output(BT_DEV_WAKE, 0, 0) || !bt_pin_output(BT_REG_ON, 0, 0)) return 0;
    if (!bt_dbo_pulse()) return 0;
    bt_delay_us(20000);
    return 1;
}

static int bt_uart_put(uint8_t byte) {
    for (uint32_t spin = 0; spin < 100000u; spin++) {
        uint32_t status = 0;
        if (bt_read(BT_UART + BT_UFSTAT, &status)) return 0;
        if (!(status & BT_UFSTAT_TX_FULL)) {
            return !bt_write(BT_UART + BT_UTXH, byte);
        }
    }
    bt_tx_stuck++;
    return 0;
}

static int bt_uart_get(uint8_t *byte, uint64_t timeout_us) {
    uint64_t start = read_counter();
    while (read_counter() - start < (timeout_us * bt_hz + 999999u) / 1000000u) {
        uint32_t status = 0;
        if (bt_read(BT_UART + BT_UFSTAT, &status)) return 0;
        if (status & BT_UFSTAT_RX_MASK) {
            uint32_t word = 0;
            if (bt_read(BT_UART + BT_URXH, &word)) return 0;
            *byte = (uint8_t)word;
            bt_saw_bytes = 1;
            return 1;
        }
    }
    return 0;
}

// Drain what the controller emitted while it powered up, for at most a budget.
// The unbounded loop this replaces never ended when the controller was left at
// another speed: it kept feeding the receive FIFO, the report ran for twenty
// seconds and the trial clamped, so the outcome could not be read.
__attribute__((unused)) static void bt_uart_drain(uint64_t budget_us) {
    uint64_t start = read_counter();
    uint64_t budget = (budget_us * bt_hz + 999999u) / 1000000u;
    uint8_t discard;
    while (read_counter() - start < budget) {
        if (!bt_uart_get(&discard, 5000u)) return;   // five quiet milliseconds
    }
}

// Discard whatever a wrong-baud attempt left in the receive FIFO.
__attribute__((unused)) static void bt_uart_flush(void) {
    for (unsigned i = 0; i < 256; i++) {
        uint32_t status = 0;
        if (bt_read(BT_UART + BT_UFSTAT, &status) || !(status & BT_UFSTAT_RX_MASK)) return;
        uint32_t word = 0;
        if (bt_read(BT_UART + BT_URXH, &word)) return;
    }
}

static int bt_hci_command(uint16_t opcode, const uint8_t *params, uint8_t plen) {
    if (!bt_uart_put(0x01)) return 0;               // H4 command packet
    if (!bt_uart_put((uint8_t)(opcode & 0xff)) || !bt_uart_put((uint8_t)(opcode >> 8))) return 0;
    if (!bt_uart_put(plen)) return 0;
    for (uint8_t i = 0; i < plen; i++)
        if (!bt_uart_put(params[i])) return 0;
    return 1;
}



// One H4 event. The controller's reply can be preceded by bytes it emitted
// while it was starting, and a parser that assumes the first byte is the event
// type gives up on them: at 40 and 100 MHz the single-rate trials saw bytes and
// still reported no reply. This scans for an event header instead, and gives up
// after a bounded number of bytes.
static int bt_hci_event(uint8_t *payload, uint8_t max, uint8_t *length, uint64_t timeout_us) {
    // Sixteen bytes at two milliseconds each after the first: a controller left
    // at another speed feeds the scanner noise, and a wider scan turned one
    // exchange into more than a second, which is what made a sweep clamp.
    for (unsigned scanned = 0; scanned < 16; scanned++) {
        uint8_t type = 0;
        if (!bt_uart_get(&type, scanned ? 2000u : timeout_us)) return 0;
        if (type != 0x04) continue;
        uint8_t code = 0, plen = 0;
        if (!bt_uart_get(&code, 2000u) || !bt_uart_get(&plen, 2000u)) return 0;
        if (plen > max - 1u) continue; // not an event this buffer can hold
        payload[0] = code;
        for (uint8_t i = 0; i < plen; i++)
            if (!bt_uart_get(&payload[1 + i], 2000u)) return 0;
        *length = (uint8_t)(plen + 1);
        return 1;
    }
    return 0;
}

// Send a command and wait for its Command Complete. `reply` receives the
// bytes after the opcode echo; returns the status, or -1 with no reply.
static int bt_hci_call_ex(uint16_t opcode, const uint8_t *send, uint8_t send_len,
                          uint8_t *reply, uint8_t reply_max, uint8_t *reply_len,
                          uint64_t timeout_us) {
    uint8_t event[64];
    uint8_t plen = 0;
    if (!bt_hci_command(opcode, send, send_len)) return -1;
    if (!bt_hci_event(event, sizeof event, &plen, timeout_us)) return -1;
    // Command Complete: event code 0x0e, one status byte, the opcode, then
    // the command's own return parameters.
    if (plen < 4 || event[0] != 0x0e) return -1;
    if (((uint16_t)event[2] | ((uint16_t)event[3] << 8)) != opcode) return -1;
    uint8_t returned = (uint8_t)(plen - 4);
    if (returned > reply_max) returned = reply_max;
    for (uint8_t i = 0; i < returned; i++) reply[i] = event[4 + i];
    if (reply_len) *reply_len = returned;
    return event[1];
}

// The same with no command parameters.
static int bt_hci_call(uint16_t opcode, uint8_t *reply, uint8_t reply_max, uint8_t *reply_len,
                       uint64_t timeout_us) {
    return bt_hci_call_ex(opcode, 0, 0, reply, reply_max, reply_len, timeout_us);
}

// The Exynos UART's divisors for a clock rate and a baud rate: the driver
// divides rate by baud, puts the sixteenths in UBRDIV (less one) and the
// remainder in UFRACVAL.
static void bt_uart_divisors(uint64_t rate, uint32_t *ubrdiv, uint32_t *fracval, int table,
                             uint32_t baud) {
    uint64_t div = rate / baud;
    *ubrdiv = (uint32_t)(div / 16) - 1u;
    *fracval = table ? bt_udivslot_table[div & 15u] : (uint32_t)(div & 15u);
}

// Select UART in the USI block and take it out of reset, in the driver's order:
// the sysreg protocol word first, then the reset bit, then the clock request.
static int bt_usi_enable(void) {
    uint32_t word = 0;
    if (bt_read(BT_USI_SYSREG, &word)) return 0;
    out_str("bt: usi protocol "); out_hex(word & BT_USI_SW_CONF_MASK);
    out_str(" (1 uart, 2 spi, 4 i2c)\n");
    if ((word & BT_USI_SW_CONF_MASK) != BT_USI_SW_CONF_UART &&
        bt_write(BT_USI_SYSREG, (word & ~BT_USI_SW_CONF_MASK) | BT_USI_SW_CONF_UART)) return 0;
    uint32_t con = 0;
    if (bt_read(BT_USI_CON, &con)) return 0;
    if (bt_write(BT_USI_CON, con & ~BT_USI_CON_RESET)) return 0;
    bt_delay_us(1);
    uint32_t option = 0;
    if (bt_read(BT_USI_OPTION, &option)) return 0;
    if (bt_write(BT_USI_OPTION, (option & ~BT_USI_OPTION_CLKSTOP_ON) | BT_USI_OPTION_CLKREQ_ON)) return 0;
    out_str("bt: usi enabled, CON "); out_hex(con & ~BT_USI_CON_RESET);
    out_str(" OPTION "); out_hex((option & ~BT_USI_OPTION_CLKSTOP_ON) | BT_USI_OPTION_CLKREQ_ON);
    out_char('\n');
    return 1;
}

// Mux gpa3-0..3 to the UART function with no pull, which is what the stock
// tree's uart18-bus group asks for.
static int bt_uart_pins(void) {
    uint32_t con = 0, pud = 0;
    if (bt_read(BT_UART_PINS, &con) || bt_read(BT_UART_PINS + 8, &pud)) return 0;
    out_str("bt: uart18 pins CON "); out_hex(con); out_str(" PUD "); out_hex(pud); out_char('\n');
    uint32_t want_con = con, want_pud = pud;
    for (unsigned pin = 0; pin < BT_UART_PINS_COUNT; pin++) {
        want_con = (want_con & ~(0xfu << (4 * pin))) | (BT_UART_PIN_FUNCTION << (4 * pin));
        want_pud = want_pud & ~(0xfu << (4 * pin));
    }
    if (want_con != con && bt_write(BT_UART_PINS, want_con)) return 0;
    if (want_pud != pud && bt_write(BT_UART_PINS + 8, want_pud)) return 0;
    return 1;
}

// 8 data bits, one stop bit, no parity; transmit and receive in polling
// mode; the FIFOs on; RTS only when asked for, since a controller that never
// asserts CTS would block the first command.
static int bt_uart_configure_baud(uint64_t rate, uint32_t baud, int table) {
    uint32_t ubrdiv = 0, fracval = 0;
    bt_uart_divisors(rate, &ubrdiv, &fracval, table, baud);
    out_str("bt: uart18 rate "); out_dec(rate);
    out_str(" baud "); out_dec(baud);
    out_str(" ubrdiv "); out_dec(ubrdiv);
    out_str(" fracval "); out_dec(fracval); out_char('\n');
    // The driver writes the divisors before UCON, so they take effect when the
    // line is enabled.
    if (bt_write(BT_UART + BT_UBRDIV, ubrdiv)) return 0;
    if (bt_write(BT_UART + BT_UFRACVAL, fracval)) return 0;
    if (bt_write(BT_UART + BT_ULCON, 0x3u)) return 0;
    if (bt_write(BT_UART + BT_UFCON, 0x1u)) return 0;
#ifdef TOKAY_BT_AFC
    // The stock host driver refuses to open this port without flow control
    // (bcm_open returns -EOPNOTSUPP), and the serial driver then sets UMCON's
    // auto-flow-control bit and clears the FIFO trigger field. Without it the
    // host never raises RTS the way the hardware would, and the controller has
    // no reason to transmit.
    if (bt_write(BT_UART + BT_UMCON, 0x1u | (1u << 4))) return 0;
#else
    if (bt_write(BT_UART + BT_UMCON, TOKAY_BT_RTS ? 0x1u : 0x0u)) return 0;
#endif
    if (bt_write(BT_UART + BT_UCON, (1u << 2) | (1u << 0))) return 0;
    return 1;
}

// Select one parent of a two-bit clock mux and wait for it to settle. The
// bootloader does not always leave the path the controller answered on: after
// some boots MUX_CLKCMU_APM_FUNC reads 3, which is OSCCLK_APM, and UART18 then
// runs far below the rate the divisors assume.
static int bt_clock_mux(uint64_t address, uint32_t select) {
    uint32_t word = 0;
    if (bt_read(address, &word)) return 0;
    if ((word & 3u) != select && bt_write(address, (word & ~3u) | select)) return 0;
    for (unsigned spin = 0; spin < 1000; spin++) {
        if (bt_read(address, &word)) return 0;
        if (!((word >> 16) & 1u)) return (word & 3u) == select;   // BUSY clear
        bt_delay_us(1);
    }
    return 0;
}

// Set the divider on UART18's clock path and wait for it to settle. The
// bootloader and the stock driver both leave it wherever they liked: it read 9
// on one boot (400 MHz over ten, the 40 MHz the controller first answered at)
// and 14 on another (about 26 MHz), and a trial that assumes the wrong rate is
// silent at every speed. PLL_ALV_DIV2 is 400 MHz in Google's cmucal tables, so
// the rate is 400 MHz over the ratio plus one.
#ifdef TOKAY_BT_DIVIDER
static int bt_clock_divider(uint32_t ratio) {
    uint32_t word = 0;
    if (bt_read(BT_CLK_DIV_USI1, &word)) return 0;
    if ((word & 0x7fu) != ratio && bt_write(BT_CLK_DIV_USI1, (word & ~0x7fu) | ratio)) return 0;
    for (unsigned spin = 0; spin < 1000; spin++) {
        if (bt_read(BT_CLK_DIV_USI1, &word)) return 0;
        if (!((word >> 16) & 1u)) return (word & 0x7fu) == ratio;   // BUSY clear
        bt_delay_us(1);
    }
    return 0;
}
#endif

#ifdef TOKAY_BT_AOC_OFF
// The controller's HCI runs through the always-on coprocessor: the stock HAL
// holds /dev/acd-chre_bt_offload_* and only the debug port on UART18. Its power
// domain is pd-aoc at 0x15462280, which the device tree marks status=disabled
// because the coprocessor is always on; its control register reads 1 (on).
// Clearing it takes the coprocessor out of the path so the probe can drive the
// controller's own UART. The write goes through the secure monitor first, as
// the device tree's need_smc asks, and falls back to plain MMIO.
#define BT_AOC_PD_CONTROL 0x15462280ul
static int bt_aoc_off(void) {
    uint32_t before = 0, after = 0;
    if (bt_read(BT_AOC_PD_CONTROL, &before)) { out_str("bt: pd-aoc read failed\n"); return 0; }
    out_str("bt: pd-aoc control "); out_hex(before); out_char('\n');
    el3_write_reg(BT_AOC_PD_CONTROL, 0u);
    if (bt_read(BT_AOC_PD_CONTROL, &after) && bt_write(BT_AOC_PD_CONTROL, 0u)) {
        out_str("bt: pd-aoc write failed\n");
        return 0;
    }
    bt_read(BT_AOC_PD_CONTROL, &after);
    out_str("bt: pd-aoc now "); out_hex(after); out_char('\n');
    bt_delay_us(100000);
    return 1;
}
#endif

// Force one clock gate on: manual, clock running, no automatic gating. The
// touch probe does the same for USI2's gates.
static int bt_clock_gate_on(uint64_t address) {
    uint32_t word = 0;
    if (bt_read(address, &word)) return 0;
    word = (word | BT_CLK_MANUAL | BT_CLK_CG_VAL) & ~BT_CLK_AUTO;
    if (bt_write(address, word)) return 0;
    if (bt_read(address, &word)) return 0;
    return (word & BT_CLK_CG_VAL) && (word & BT_CLK_MANUAL);
}

// The path UART18's baud clock takes, from Google's cmucal tables:
//   MUX_CLKCMU_APM_FUNCSRC (select 0 = PLL_ALV_DIV2)
//     -> MUX_CLKCMU_APM_FUNC (select 1 = FUNCSRC)
//       -> GATE_CLKCMU_APM_FUNC -> DIV_CLK_APM_USI1_UART
//         -> the block's ipclk, pclk and reset-sync gates.
// The muxes are selected here rather than left as the bootloader had them: on
// the handset it sometimes leaves the outer mux on OSCCLK_APM (select 3), and
// the controller is then silent at every rate. The divider keeps what the
// bootloader left, which is the ratio that gave 40 MHz with this path.
static int bt_clocks_enable(void) {
    int ok = bt_clock_mux(BT_CLK_MUX_FUNCSRC, 0u);      // PLL_ALV_DIV2
    ok &= bt_clock_mux(BT_CLK_MUX_FUNC, 1u);            // the FUNCSRC mux
#ifdef TOKAY_BT_DIVIDER
    ok &= bt_clock_divider(TOKAY_BT_DIVIDER);
#endif
    ok &= bt_clock_gate_on(BT_CLK_GAT_FUNC);
    ok &= bt_clock_gate_on(BT_CLK_GAT_IPCLK);
    ok &= bt_clock_gate_on(BT_CLK_GAT_PCLK);
    ok &= bt_clock_gate_on(BT_CLK_GAT_RSTNSYNC);
    uint32_t word = 0;
    if (!bt_read(BT_CLK_MUX_FUNC, &word)) { out_str("bt: mux func "); out_hex(word & 3u); out_char('\n'); }
    if (!bt_read(BT_CLK_MUX_FUNCSRC, &word)) { out_str("bt: mux funcsrc "); out_hex(word & 3u); out_char('\n'); }
    if (!bt_read(BT_CLK_DIV_USI1, &word)) {
        out_str("bt: divider "); out_hex(word & 0x7fu);
        out_str(" busy "); out_dec((word >> 16) & 1u); out_char('\n');
    }
    out_str("bt: clocks "); out_str(ok ? "on\n" : "not all on\n");
    return ok;
}

static int bt_uart_configure(uint64_t rate, int table) {
    return bt_uart_configure_baud(rate, BT_BAUD, table);
}

// The bus side of the bring-up, once: the USI block and the pins do not
// change between attempts.
static int bt_bus_setup(void) {
    if (!bt_usi_enable()) { out_str("bt: USI enable failed\n"); return 0; }
    if (!bt_uart_pins()) { out_str("bt: UART18 pin mux failed\n"); return 0; }
    return 1;
}

static int bt_hci_reset(uint64_t timeout_us) {
    uint8_t params[16];
    uint8_t length = 0;
    return bt_hci_call(HCI_OP_RESET, params, sizeof params, &length, timeout_us);
}

#ifdef TOKAY_BT_PATCH
// The image builder links the .hcd in and writes its length after it.
extern const uint8_t bt_patch_start[];
extern const unsigned bt_patch_size;

// The driver's baud switch: 0xfc18 with a zero halfword and the speed as a
// little-endian word, then the host's own divisors for the new speed. 0xfc45
// (the controller clock) is only sent above 3 Mbit/s and is not used here.
static int bt_set_baudrate(uint32_t speed) {
    uint8_t param[6] = {0, 0, (uint8_t)speed, (uint8_t)(speed >> 8),
                        (uint8_t)(speed >> 16), (uint8_t)(speed >> 24)};
    // The controller switches as soon as it has the command, so its Command
    // Complete goes out at the new speed and a host still listening at the old
    // one sees nothing. The stock HAL's setup command sends 0xfc18 and moves
    // on; waiting for a reply here is what stopped the one patch trial that
    // reached the download.
    if (!bt_hci_command(0xfc18, param, sizeof param)) {
        out_str("bt: baud switch did not go out\n");
        return 0;
    }
    if (!bt_uart_configure_baud(TOKAY_BT_BAUD_RATE, speed, 0)) return 0;
    bt_uart_flush();
    bt_delay_us(10000);
    out_str("bt: asked for "); out_dec(speed); out_char('\n');
    return 1;
}

// The .hcd patch: a sequence of HCI commands, each a two-byte opcode, a length
// and that many bytes. The stock HAL's order, from
// /vendor/etc/bluetooth/firmware_config.json, is 0xfe72 with {0, 1} (fast
// download), 0xfc2e (the minidriver) and a 50 ms wait, every record as its own
// command, and a 250 ms wait for the launch the last record asks for.
// `records_out` says how many records went down, so a trial that stops can say
// where.
#ifdef TOKAY_BT_PATCH_PROBE
// How many of the download's first commands does the controller answer at the
// speed it woke at? The stock configuration switches to 4 Mbit/s first, but a
// chip in its boot ROM may only be listening at the speed it came up at, so
// this sends the commands without switching. The value says what answered:
//   0  neither the fast-download nor the minidriver command
//   1  only 0xfe72
//   2  only 0xfc2e
//   3  both, and no patch record
//   4..20  both, and that many fewer three patch records
static int bt_patch_probe(void) {
    const uint8_t *p = bt_patch_start, *end = bt_patch_start + bt_patch_size;
    uint8_t reply[64];
    uint8_t length = 0;
    static const uint8_t fast_download[2] = {0x00, 0x01};
    int fast = bt_hci_call_ex(0xfe72, fast_download, sizeof fast_download, reply, sizeof reply,
                              &length, 200000u) >= 0;
    int mini = bt_hci_call(0xfc2e, reply, sizeof reply, &length, 200000u) >= 0;
    out_str("bt: fast download "); out_dec(fast ? 1 : 0);
    out_str(" minidriver "); out_dec(mini ? 1 : 0); out_char('\n');
    if (!fast && !mini) return 0;
    if (fast && !mini) return 1;
    if (!fast && mini) return 2;
    bt_delay_us(50000);
    unsigned records = 0;
    for (unsigned i = 0; i < TOKAY_BT_PATCH_PROBE && p + 3 <= end; i++) {
        uint16_t opcode = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
        uint8_t plen = p[2];
        if (p + 3 + plen > end) break;
        if (bt_hci_call_ex(opcode, p + 3, plen, reply, sizeof reply, &length, 200000u) < 0) break;
        records++;
        p += 3 + plen;
    }
    out_str("bt: patch records answered "); out_dec(records); out_char('\n');
    unsigned value = 3u + records;
    return (int)(value > 20u ? 20u : value);
}
#endif

static int bt_patch_download(unsigned *records_out) {
    const uint8_t *p = bt_patch_start, *end = bt_patch_start + bt_patch_size;
    uint8_t reply[64]; // an H4 event carries at most 60 bytes after its header
    uint8_t length = 0;
    unsigned records = 0;
    static const uint8_t fast_download[2] = {0x00, 0x01};
    if (records_out) *records_out = 0;
    if (bt_hci_call_ex(0xfe72, fast_download, sizeof fast_download, reply, sizeof reply,
                       &length, 200000u) < 0) {
        out_str("bt: fast download command failed\n");
        return 0;
    }
    if (bt_hci_call(0xfc2e, reply, sizeof reply, &length, 200000u) < 0) {
        out_str("bt: minidriver command failed\n");
        return 0;
    }
    bt_delay_us(50000);
    while (p + 3 <= end) {
        uint16_t opcode = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
        uint8_t plen = p[2];
        if (p + 3 + plen > end) {
            out_str("bt: patch is truncated\n");
            if (records_out) *records_out = records;
            return 0;
        }
        if (bt_hci_call_ex(opcode, p + 3, plen, reply, sizeof reply, &length, 200000u) < 0) {
            out_str("bt: patch record "); out_dec(records);
            out_str(" opcode "); out_hex(opcode); out_str(" failed\n");
            if (records_out) *records_out = records;
            return 0;
        }
        records++;
        p += 3 + plen;
    }
    out_str("bt: sent "); out_dec(records); out_str(" patch records\n");
    bt_delay_us(250000);
    if (records_out) *records_out = records;
    return 1;
}
#endif

// The clock path would not take the writes the trial asked for. Without a code
// of its own a sweep reports it as "no speed answered", which is a different
// thing: the controller was never given a clock.
#ifndef TOKAY_BT_RESETS
#define TOKAY_BT_RESETS 4
#endif
#define BT_CLOCK_FAILED 9
// The bus setup or a power pin would not take a write. Without codes of their
// own these read as a silent controller, which is a different thing.
#define BT_BUS_FAILED 10
#define BT_PIN_FAILED 11
// The command could not be put on the wire at all: with flow control on, the
// controller holding CTS low is a different thing from a controller that
// receives the command and does not answer.
#define BT_TX_FAILED 12

#ifndef TOKAY_BT_ATTEMPTS
#define TOKAY_BT_ATTEMPTS 3
#endif
#ifndef TOKAY_BT_DEEP_PULSE_US
#define TOKAY_BT_DEEP_PULSE_US 50000
#endif
#ifndef TOKAY_BT_DEEP_WAIT_US
#define TOKAY_BT_DEEP_WAIT_US 2000000
#endif
// The stock stack retries the whole power cycle several times, seconds apart:
// the Pixel 6 Pro notes record one boot in five where the controller stays
// silent, and a boot-time retry that power-cycles up to about ten times.
#ifndef TOKAY_BT_ATTEMPT_GAP_US
#define TOKAY_BT_ATTEMPT_GAP_US 0
#endif
#define BT_ATTEMPT_HARD (-2)

// One attempt at waking the controller: power it the way nitrous does, set the
// UART up, drain whatever it emitted while booting and ask for an HCI Reset.
// Returns the Reset status, -1 when nothing answered at all, or
// BT_ATTEMPT_HARD when a pin or the UART would not take a write.
#ifdef TOKAY_BT_DEEP_OFF
// The controller's rail sits behind the flip-flop, and a one-microsecond pulse
// does not discharge it: a chip an earlier trial left running keeps its state
// through the power cycles the probe does. This holds REG_ON and DEV_WAKE low,
// holds the flip-flop pulsed for milliseconds, and waits, so the rail really
// goes away before the next power-on.
static int bt_deep_off(void) {
    uint32_t dat = 0;
    if (!bt_pin_output(BT_DEV_WAKE, 0, 0) || !bt_pin_output(BT_REG_ON, 0, 0) ||
        !bt_pin_output(BT_DBO, BT_DBO_PIN, 1)) return 0;
    bt_delay_us(1000);
    if (bt_read(BT_DBO + 4, &dat)) return 0;
    if (bt_write(BT_DBO + 4, dat & ~(1u << BT_DBO_PIN))) return 0;
    bt_delay_us(TOKAY_BT_DEEP_PULSE_US);
    if (bt_write(BT_DBO + 4, dat | (1u << BT_DBO_PIN))) return 0;
    bt_delay_us(10000);
    if (bt_write(BT_DBO + 4, dat & ~(1u << BT_DBO_PIN))) return 0;
    bt_delay_us(TOKAY_BT_DEEP_WAIT_US);
    return 1;
}
#endif

__attribute__((unused)) static int bt_power_and_reset(unsigned attempt) {
#ifdef TOKAY_BT_NO_POWER_CYCLE
    // The controller exactly as the bootloader left it: the pins are not
    // touched at all, so whatever speed the bootloader and the chip already
    // agree on is the one the trial speaks.
    (void)attempt;
    out_str("bt: the controller as the bootloader left it\n");
    if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) { out_str("bt: UART18 setup failed\n"); return BT_ATTEMPT_HARD; }
    bt_uart_flush();
    bt_uart_drain(200000);
    bt_saw_bytes = 0;
    bt_delay_us(1000);
    return bt_hci_reset(500000u);
#endif
#ifdef TOKAY_BT_POWER_CYCLE
    // The sweep power-cycles before every attempt, and its winning attempt had
    // one in front of it; a single power-on after the bootloader left REG_ON
    // floating did not answer.
    int cycle = 1;
#else
    int cycle = attempt > 0;
#endif
#ifdef TOKAY_BT_DEEP_OFF
    if (!bt_deep_off()) return BT_ATTEMPT_HARD;
#endif
    if (cycle) {
        if (!bt_power_off()) return BT_ATTEMPT_HARD;
        // A controller that stayed silent on the first attempt gets a long off
        // time: the rails have to discharge before REG_ON means anything, and
        // a chip a half-finished download left running needs that most.
        bt_delay_us(attempt ? 500000u : 20000u);
    }
    if (!bt_power_on()) return BT_ATTEMPT_HARD;
    out_str("bt: powered; host wake is ");
    out_dec(bt_pin_level(BT_HOST_WAKE, BT_HOST_WAKE_PIN)); out_char('\n');
    bt_delay_us(100000); // the controller needs to boot before the first command
    if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) { out_str("bt: UART18 setup failed\n"); return BT_ATTEMPT_HARD; }
    // Whatever the controller emitted while it powered up is not the reply to
    // the first command: the sweep drains it for every attempt, and without
    // that the bring-up read it as the answer and reported no reply.
    bt_uart_flush();
    bt_uart_drain(200000);
    bt_saw_bytes = 0;
    bt_delay_us(1000);
    // A Broadcom controller can lose the first command after it powers on: the
    // Pixel 6 Pro notes record exactly that, with hci_bcm only retrying after
    // the patch. So Reset goes out several times inside one power cycle before
    // the attempt is given up, and each attempt still power-cycles behind it.
    int status = -1;
    for (unsigned i = 0; i < TOKAY_BT_RESETS; i++) {
        status = bt_hci_reset(200000u);
        if (status >= 0) break;
        bt_uart_drain(20000);
        bt_delay_us(10000);
    }
    return status;
}

int tokay_bt_bringup(void) {
    bt_ticks();
    bt_saw_bytes = 0;
#ifdef TOKAY_BT_AOC_OFF
    if (!bt_aoc_off()) return BT_PIN_FAILED;
#endif
    if (!bt_clocks_enable()) { out_str("bt: clock path did not take\n"); return BT_CLOCK_FAILED; }
    out_str("bt: Broadcom controller on UART18, rate ");
    out_dec(TOKAY_BT_BAUD_RATE); out_str(" rts "); out_dec(TOKAY_BT_RTS); out_char('\n');
    if (!bt_bus_setup()) { out_str("bt: bus setup failed\n"); return BT_BUS_FAILED; }

#ifdef TOKAY_BT_PATCH_PROBE
    // Ask the download's first commands at the speed the controller woke at,
    // without switching: a trial that fits in a short hold, and one that says
    // exactly which command stopped answering.
    {
        if (!bt_power_on()) { out_str("bt: a power pin failed\n"); return BT_PIN_FAILED; }
        bt_delay_us(100000); // the controller needs to boot before the first command
        if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) { out_str("bt: UART18 setup failed\n"); return BT_PIN_FAILED; }
        bt_uart_flush();
        bt_uart_drain(200000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        return bt_patch_probe();
    }
#endif

    uint8_t params[16];
    uint8_t length = 0;
    // A controller that does not answer at all is retried with a long power-off
    // behind it: on the handset the first power cycle after a half-finished
    // download left the chip silent for the rest of the session.
    int status = -1;
#ifdef TOKAY_BT_PATCH_FIRST
    // The chip may be sitting in its boot ROM, which answers the download
    // commands and nothing else: power it, switch to the download speed and run
    // the patch before asking it anything. A download that stops says how far
    // it got, and the exchange afterwards runs at the download speed without
    // touching the power again.
    {
        if (!bt_power_on()) { out_str("bt: a power pin failed\n"); return BT_PIN_FAILED; }
        bt_delay_us(100000); // the controller needs to boot before the first command
        if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) { out_str("bt: UART18 setup failed\n"); return BT_PIN_FAILED; }
        bt_uart_flush();
        bt_uart_drain(200000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        unsigned records = 0;
        if (!bt_set_baudrate(TOKAY_BT_PATCH_BAUD)) return 4;
        if (!bt_patch_download(&records)) {
            unsigned blocks = records / 256u;
            if (blocks > 12u) blocks = 12u;
            return (int)(8u + blocks);
        }
        for (unsigned i = 0; i < TOKAY_BT_RESETS; i++) {
            status = bt_hci_reset(200000u);
            if (status >= 0) break;
            bt_uart_drain(20000);
            bt_delay_us(10000);
        }
        out_str("bt: after the patch, HCI Reset status ");
        out_dec(status < 0 ? 999 : (uint64_t)status); out_char('\n');
    }
#else
    for (unsigned attempt = 0; attempt < TOKAY_BT_ATTEMPTS; attempt++) {
        if (attempt) bt_delay_us(TOKAY_BT_ATTEMPT_GAP_US);
        status = bt_power_and_reset(attempt);
        if (status == BT_ATTEMPT_HARD) { out_str("bt: a power pin or the UART failed\n"); return BT_PIN_FAILED; }
        out_str("bt: attempt "); out_dec(attempt + 1);
        out_str(" HCI Reset status "); out_dec(status < 0 ? 999 : (uint64_t)status); out_char('\n');
        if (status >= 0) break;          // it answered, or refused outright
        if (bt_saw_bytes) break;         // bytes came back: a retry will not help
    }
#endif
    if (status < 0) {
        // Distinguish "nothing arrived" from "something that was not a Command
        // Complete for Reset", and from a command that never left the FIFO.
        out_str("bt: bytes on the wire "); out_dec(bt_saw_bytes ? 1 : 0);
        out_str(" stuck "); out_dec(bt_tx_stuck); out_char('\n');
        if (bt_tx_stuck) return BT_TX_FAILED;
        return bt_saw_bytes ? 1 : 0;
    }
    if (status != 0) return 1;

    status = bt_hci_call(HCI_OP_READ_LOCAL_VERSION, params, sizeof params, &length, 500000u);
    out_str("bt: Read Local Version status "); out_dec(status < 0 ? 999 : (uint64_t)status);
    out_str(" bytes "); out_dec(length); out_char('\n');
    if (status != 0) return 2;
    bt_version_len = length < sizeof bt_version ? length : sizeof bt_version;
    for (unsigned i = 0; i < bt_version_len; i++) bt_version[i] = params[i];

    status = bt_hci_call(HCI_OP_BCM_CHIP_ID, params, sizeof params, &length, 500000u);
    out_str("bt: chip id status "); out_dec(status < 0 ? 999 : (uint64_t)status);
    out_str(" bytes "); out_dec(length); out_char('\n');
    if (status != 0) return 3;
    bt_chip_id_len = length < sizeof bt_chip_id ? length : sizeof bt_chip_id;
    for (unsigned i = 0; i < bt_chip_id_len; i++) bt_chip_id[i] = params[i];
    out_str("bt: chip id");
    for (unsigned i = 0; i < bt_chip_id_len; i++) { out_char(' '); out_hex(bt_chip_id[i]); }
    out_char('\n');

#if defined(TOKAY_BT_PATCH) && !defined(TOKAY_BT_PATCH_FIRST)
    // The controller answers the address only after its patch: switch the
    // baud, download, then ask again. The codes continue the ones above, so a
    // single trial at one second per unit says where the download stopped:
    //   4  the host could not follow the baud switch
    //   6  every record went down, and the address still did not answer
    //   7  the patch went down and the controller read back its address
    //   8  the fast-download or minidriver command did not answer
    //   9..20  a patch record did not answer: 8 plus its block of 256 records
    unsigned records = 0;
    if (!bt_set_baudrate(TOKAY_BT_PATCH_BAUD)) return 4;
    if (!bt_patch_download(&records)) {
        unsigned blocks = records / 256u;
        if (blocks > 12u) blocks = 12u;
        return (int)(8u + blocks);
    }
    status = bt_hci_call(HCI_OP_READ_BD_ADDR, params, sizeof params, &length, 500000u);
    out_str("bt: Read BD_ADDR after the patch "); out_dec(status < 0 ? 999 : (uint64_t)status);
    out_str(" bytes "); out_dec(length); out_char('\n');
    if (status != 0) return 6;
    bt_address_len = length < sizeof bt_address ? length : sizeof bt_address;
    for (unsigned i = 0; i < bt_address_len; i++) bt_address[i] = params[i];
    out_str("bt: address");
    for (unsigned i = 0; i < bt_address_len; i++) { out_char(' '); out_hex(bt_address[i]); }
    out_char('\n');
    return 7;
#else
    status = bt_hci_call(HCI_OP_READ_BD_ADDR, params, sizeof params, &length, 500000u);
    out_str("bt: Read BD_ADDR status "); out_dec(status < 0 ? 999 : (uint64_t)status);
    out_str(" bytes "); out_dec(length); out_char('\n');
    if (status != 0) return 4;
    bt_address_len = length < sizeof bt_address ? length : sizeof bt_address;
    for (unsigned i = 0; i < bt_address_len; i++) bt_address[i] = params[i];
    out_str("bt: address");
    for (unsigned i = 0; i < bt_address_len; i++) { out_char(' '); out_hex(bt_address[i]); }
    out_char('\n');
    return 5;
#endif
}

#ifdef TOKAY_BT_DIAG
// Which parts of the path take a write. The clock behind UART18 and its gates
// are not in the published tables, so a sweep that finds no rate cannot say
// whether the rate is wrong or the block has no clock at all. This reads each
// register back after writing it and returns one bit per item:
//   bit 0  the USI sysreg word holds the UART protocol
//   bit 1  the USI block's reset bit is clear
//   bit 2  the USI block's clock request is set
//   bit 3  UART18 ULCON reads back as written
//   bit 4  UART18 UCON reads back as written
//   bit 5  UART18 UBRDIV reads back as written
//   bit 6  UART18 UFRACVAL reads back as written
//   bit 7  the four UART pins are muxed to function 2
int tokay_bt_diag(void) {
    uint32_t ubrdiv = 0, fracval = 0, word = 0;
    unsigned bits = 0;
    bt_ticks();
    bt_uart_divisors(TOKAY_BT_BAUD_RATE, &ubrdiv, &fracval, 0, BT_BAUD);
    if (!bt_usi_enable() || !bt_uart_pins() || !bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) {
        out_str("bt: diagnostic setup failed\n");
        return 0;
    }
    if (!bt_read(BT_USI_SYSREG, &word) && (word & BT_USI_SW_CONF_MASK) == BT_USI_SW_CONF_UART) bits |= 1u << 0;
    if (!bt_read(BT_USI_CON, &word) && !(word & BT_USI_CON_RESET)) bits |= 1u << 1;
    if (!bt_read(BT_USI_OPTION, &word) && (word & BT_USI_OPTION_CLKREQ_ON)) bits |= 1u << 2;
    if (!bt_read(BT_UART + BT_ULCON, &word) && word == 0x3u) bits |= 1u << 3;
    if (!bt_read(BT_UART + BT_UCON, &word) && word == 0x5u) bits |= 1u << 4;
    if (!bt_read(BT_UART + BT_UBRDIV, &word) && word == ubrdiv) bits |= 1u << 5;
    if (!bt_read(BT_UART + BT_UFRACVAL, &word) && word == fracval) bits |= 1u << 6;
    if (!bt_read(BT_UART_PINS, &word) && (word & 0xffffu) == 0x2222u) bits |= 1u << 7;
    out_str("bt: diagnostic bits "); out_hex(bits); out_char('\n');
    return (int)bits;
}
#endif

#ifdef TOKAY_BT_STRAP_SWEEP
// The controller's transport is chosen by a strap it latches at power-up: the
// Switch's CYW4356 latches it from BT_HOST_WAKE a few milliseconds after POR,
// and the stock stack here drives the controller through the AoC, which is why
// the AP-facing UART18 is only a debug port. Each variant parks a strap at a
// level across the power-on and then tries HCI Reset; the report is the variant
// that answered, or 0.
#define BT_STRAP_COUNT 5

static int bt_strap_variant(unsigned which) {
    switch (which) {
    case 0: break;                                                  // as the stock pinctrl leaves it
    case 1: if (!bt_pin_output(BT_HOST_WAKE, BT_HOST_WAKE_PIN, 0)) return 0; break;   // host wake low
    case 2: if (!bt_pin_output(BT_HOST_WAKE, BT_HOST_WAKE_PIN, 1)) return 0; break;   // host wake high
    case 3: if (!bt_pin_output(BT_DBO, BT_DBO_PIN, 0)) return 0; break;             // flip-flop low
    case 4: if (!bt_pin_output(BT_DEV_WAKE, 0, 0)) return 0; break;                 // device wake low
    default: break;
    }
    return 1;
}

static void bt_strap_release(unsigned which) {
    switch (which) {
    case 1: case 2: bt_pin_input(BT_HOST_WAKE, BT_HOST_WAKE_PIN); break;
    case 3: bt_pin_output(BT_DBO, BT_DBO_PIN, 1); break;
    case 4: bt_pin_output(BT_DEV_WAKE, 0, 1); break;
    default: break;
    }
}

int tokay_bt_strap_sweep(void) {
    bt_ticks();
    out_str("bt: sweeping "); out_dec(BT_STRAP_COUNT); out_str(" transport straps\n");
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return BT_BUS_FAILED;
    for (unsigned i = 0; i < BT_STRAP_COUNT; i++) {
        if (!bt_power_off()) return BT_PIN_FAILED;
        bt_delay_us(300000);
        if (!bt_strap_variant(i)) return BT_PIN_FAILED;
        if (!bt_power_on()) return BT_PIN_FAILED;
        bt_delay_us(100000);
        bt_strap_release(i);
        if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) return BT_PIN_FAILED;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        int status = -1;
        for (unsigned k = 0; k < TOKAY_BT_RESETS; k++) {
            status = bt_hci_reset(200000u);
            if (status >= 0) break;
            bt_uart_drain(20000);
            bt_delay_us(10000);
        }
        out_str("bt: strap "); out_dec(i + 1);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        if (status == 0) {
            out_str("bt: the controller answered with strap "); out_dec(i + 1); out_char('\n');
            return (int)(i + 1);
        }
    }
    out_str("bt: no strap answered\n");
    return 0;
}
#endif

#ifdef TOKAY_BT_PULSE_SWEEP
// The flip-flop behind the DBO pin. nitrous pulses it once on power-down and
// twice on power-up; if the latch is what keeps the controller silent, the
// number of pulses is the thing to sweep. Eight variants, and the report is the
// position of the one that answered HCI Reset, or 0.
#define BT_PULSE_COUNT 8

static int bt_power_variant(unsigned which) {
    // Variants 0-4 power the controller off first, 5-7 leave it as it is.
    int power_off = which < 5;
    unsigned before = 0, after = 0;
    switch (which % 5) {
    case 0: before = 1; after = 1; break;   // nitrous: one pulse either side
    case 1: before = 1; after = 0; break;
    case 2: before = 0; after = 1; break;
    case 3: before = 0; after = 0; break;
    case 4: before = 2; after = 1; break;   // three pulses
    default: break;
    }
    if (power_off) {
        if (!bt_pin_output(BT_DEV_WAKE, 0, 0) || !bt_pin_output(BT_REG_ON, 0, 0)) return 0;
        if (!bt_dbo_pulse()) return 0;
        bt_delay_us(300000);
    }
    if (!bt_pin_output(BT_REG_ON, 0, 0) || !bt_pin_output(BT_DEV_WAKE, 0, 0) ||
        !bt_pin_output(BT_DBO, BT_DBO_PIN, 1) ||
        !bt_pin_function(BT_HOST_WAKE, BT_HOST_WAKE_PIN, 0xfu, 0x1u) ||
        !bt_pin_function(BT_TIMESYNC, BT_TIMESYNC_PIN, 0xfu, 0x1u)) return 0;
    bt_delay_us(10);
    for (unsigned i = 0; i < before; i++) if (!bt_dbo_pulse()) return 0;
    bt_delay_us(30000);
    if (!bt_pin_output(BT_REG_ON, 0, 1)) return 0;
    for (unsigned i = 0; i < after; i++) if (!bt_dbo_pulse()) return 0;
    if (!bt_pin_output(BT_DEV_WAKE, 0, 1)) return 0;
    bt_delay_us(100000);
    return 1;
}

int tokay_bt_pulse_sweep(void) {
    bt_ticks();
    out_str("bt: sweeping "); out_dec(BT_PULSE_COUNT); out_str(" flip-flop pulse counts\n");
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    for (unsigned i = 0; i < BT_PULSE_COUNT; i++) {
        if (!bt_power_variant(i)) return 0;
        if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) return 0;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        int status = bt_hci_reset(200000u);
        out_str("bt: variant "); out_dec(i + 1);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        if (status == 0) {
            out_str("bt: the controller answered after variant "); out_dec(i + 1); out_char('\n');
            return (int)(i + 1);
        }
    }
    out_str("bt: no pulse count answered\n");
    return 0;
}
#endif

#ifdef TOKAY_AOC_SCAN
// Is the coprocessor still running at handoff? Its IPC service table lives in
// the reserved DRAM at 0x94000000, and one of its services is named
// chre_bt_offload_ctl. This looks for that name in the region:
//   0   the region does not read at all
//   1   the region reads, and the name is not in it
//   2..20  the name was found that many megabytes into the region
int tokay_aoc_scan(void) {
    static const char needle[] = "chre_bt_offload_ctl";
    const unsigned n = (unsigned)sizeof needle - 1;
    const uint64_t base = 0x94000000ul;
    const uint64_t size = 8ul << 20;   // the service table sits near the front; a wider scan outlives the hold
    uint32_t word = 0;
    if (probe_read32(base, &word)) { out_str("aoc: the reserved DRAM does not read\n"); return 0; }
    for (uint64_t off = 0; off + n <= size; off += 4) {
        if (probe_read32(base + off, &word) || word != 0x65726863u) continue;   // "chre"
        unsigned i = 4;
        int match = 1;
        while (i < n && match) {
            if (probe_read32(base + off + i, &word)) { match = 0; break; }
            for (unsigned b = 0; b < 4 && i < n; b++, i++)
                if ((uint8_t)(word >> (8 * b)) != (uint8_t)needle[i]) { match = 0; break; }
        }
        if (match) {
            uint64_t mb = off >> 20;
            out_str("aoc: chre_bt_offload_ctl is at +"); out_dec(mb); out_str(" MiB\n");
            return (int)(2 + (mb > 18 ? 18 : mb));
        }
    }
    out_str("aoc: no chre_bt_offload_ctl service in the reserved DRAM\n");
    return 1;
}
#endif

#ifdef TOKAY_BT_PINS
// What the Bluetooth pins read, and whether they stay the probe's: one bit
// each, so a trial says whether the power sequence took, whether the controller
// drives anything back, and whether something else reclaims the pads.
//   bit 0  REG_ON reads high after the power-on
//   bit 1  DEV_WAKE reads high after it
//   bit 2  the DBO flip-flop reads high after it
//   bit 3  host wake reads high after it (read as a GPIO input)
//   bit 4  REG_ON still reads high after the exchange
//   bit 5  DEV_WAKE still reads high after the exchange
//   bit 6  the receive FIFO held a byte after the power-on
//   bit 7  the controller answered HCI Reset
int tokay_bt_pins(void) {
    bt_ticks();
    unsigned bits = 0;
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    if (!bt_power_on()) return 0;
    bt_delay_us(200000);
    if (bt_pin_level(BT_REG_ON, 0) > 0) bits |= 1u << 0;
    if (bt_pin_level(BT_DEV_WAKE, 0) > 0) bits |= 1u << 1;
    if (bt_pin_level(BT_DBO, BT_DBO_PIN) > 0) bits |= 1u << 2;
    if (bt_pin_input(BT_HOST_WAKE, BT_HOST_WAKE_PIN) && bt_pin_level(BT_HOST_WAKE, BT_HOST_WAKE_PIN) > 0)
        bits |= 1u << 3;
    uint32_t status = 0;
    if (!bt_read(BT_UART + BT_UFSTAT, &status) && (status & BT_UFSTAT_RX_MASK)) bits |= 1u << 6;
    if (bt_hci_reset(200000u) == 0) bits |= 1u << 7;
    // A pad the coprocessor owns reads back here and still does not move, so the
    // second read says whether the probe's writes are still in force once the
    // exchange has run.
    if (bt_pin_level(BT_REG_ON, 0) > 0) bits |= 1u << 4;
    if (bt_pin_level(BT_DEV_WAKE, 0) > 0) bits |= 1u << 5;
    out_str("bt: pins "); out_hex(bits); out_char('\n');
    return (int)bits;
}
#endif

#ifdef TOKAY_BT_LINE
// Which of UART18's four pins does the controller drive? A powered controller
// holds its transmit line at the idle level, which is high; an unpowered one
// leaves the line low. The pins are muxed back to GPIO inputs after the power
// sequence and read: one bit per pin, so a high bit is a line something drives.
// UART18's four pins as GPIO inputs, one bit each.
static unsigned bt_line_read(void) {
    unsigned bits = 0;
    for (unsigned pin = 0; pin < BT_UART_PINS_COUNT; pin++) {
        uint32_t con = 0, dat = 0;
        if (bt_read(BT_UART_PINS, &con) || bt_read(BT_UART_PINS + 4, &dat)) return 0;
        if (bt_write(BT_UART_PINS, con & ~(0xfu << (4 * pin)))) return 0;   // function 0, input
        bt_delay_us(10);
        if (bt_read(BT_UART_PINS + 4, &dat)) return 0;
        if ((dat >> pin) & 1u) bits |= 1u << pin;
    }
    return bits;
}

int tokay_bt_line(void) {
    bt_ticks();
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    unsigned before = bt_line_read();
    if (!bt_bus_setup()) return 0;
    if (!bt_power_off() || !bt_power_on()) return 0;
    bt_delay_us(200000);
    unsigned after = bt_line_read();
    out_str("bt: line before "); out_hex(before);
    out_str(" after "); out_hex(after); out_char('\n');
    // The low nibble is what the pins read after the power sequence, the high
    // nibble what they read at handoff: a pin that went high is one the
    // controller drives.
    return (int)(after | (before << 4));
}
#endif

#ifdef TOKAY_BT_POWER_SWEEP
// Six ways to wake the controller, in case the one the bring-up uses is not what
// this chip wants after the stock driver has had it. The report is the position
// of the sequence that answered HCI Reset, or 0.
#define BT_POWER_COUNT 6

static int bt_power_sequence(unsigned which) {
    // Every sequence starts from a clean off, except the last, which does not
    // power the chip off at all.
    if (which != 5) {
        if (!bt_power_off()) return 0;
        bt_delay_us(which == 2 ? 1000000u : 300000u);
    }
    if (!bt_pin_output(BT_REG_ON, 0, 0) || !bt_pin_output(BT_DEV_WAKE, 0, 0) ||
        !bt_pin_output(BT_DBO, BT_DBO_PIN, 1) ||
        !bt_pin_function(BT_HOST_WAKE, BT_HOST_WAKE_PIN, 0xfu, 0x1u) ||
        !bt_pin_function(BT_TIMESYNC, BT_TIMESYNC_PIN, 0xfu, 0x1u)) return 0;
    bt_delay_us(10);
    if (which != 3 && !bt_dbo_pulse()) return 0;      // sequence 3 leaves the flip-flop alone
    bt_delay_us(30000);
    if (which == 4 && !bt_pin_output(BT_DEV_WAKE, 0, 1)) return 0;   // device wake first
    if (!bt_pin_output(BT_REG_ON, 0, 1)) return 0;
    if (which != 3 && !bt_dbo_pulse()) return 0;
    if (!bt_pin_output(BT_DEV_WAKE, 0, 1)) return 0;
    // The chip's own boot time is what the settle is for: 100 ms is what the
    // bring-up uses, and 500 ms and a second are the two longer tries.
    bt_delay_us(which == 1 ? 500000u : (which == 2 ? 1000000u : 100000u));
    return 1;
}

int tokay_bt_power_sweep(void) {
    bt_ticks();
    out_str("bt: sweeping "); out_dec(BT_POWER_COUNT); out_str(" power sequences\n");
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    for (unsigned i = 0; i < BT_POWER_COUNT; i++) {
        if (!bt_power_sequence(i)) return 0;
        if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) return 0;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        int status = bt_hci_reset(200000u);
        out_str("bt: power "); out_dec(i + 1);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        if (status == 0) {
            out_str("bt: the controller answered after sequence "); out_dec(i + 1); out_char('\n');
            return (int)(i + 1);
        }
    }
    out_str("bt: no power sequence answered\n");
    return 0;
}
#endif

#ifdef TOKAY_BT_BAUD_SWEEP
// The speeds a controller may have been left at. A chip that a failed baud
// switch, or the stock driver, left running keeps that speed until its power is
// really cut, and the bring-up's own 115200 then reads nothing while the chip
// keeps transmitting: the drain ran for twenty seconds before it was bounded.
// Each attempt power-cycles with a long off time, and the report is the position
// of the speed that answered, or 0.
static const uint32_t bt_baud_list[] = {
    115200u, 230400u, 460800u, 921600u, 1000000u, 1500000u, 2000000u, 2500000u,
    3000000u, 4000000u, 6000000u, 8000000u, 10000000u, 12500000u,
};
#define BT_BAUD_COUNT (sizeof bt_baud_list / sizeof bt_baud_list[0])

int tokay_bt_baud_sweep(void) {
    bt_ticks();
    out_str("bt: sweeping "); out_dec(BT_BAUD_COUNT); out_str(" speeds\n");
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    for (unsigned i = 0; i < BT_BAUD_COUNT; i++) {
#ifndef TOKAY_BT_NO_POWER_CYCLE
        if (!bt_power_off()) return 0;
        bt_delay_us(500000);
        if (!bt_power_on()) return 0;
        bt_delay_us(100000);
#endif
        if (!bt_uart_configure_baud(TOKAY_BT_BAUD_RATE, bt_baud_list[i], 0)) return 0;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
#ifdef TOKAY_BT_SWEEP_MINIDRIVER
        uint8_t reply[16];
        uint8_t length = 0;
        int status = bt_hci_call(0xfc2e, reply, sizeof reply, &length, 200000u);
#else
        int status = bt_hci_reset(200000u);
#endif
        out_str("bt: baud "); out_dec(bt_baud_list[i]);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        if (status == 0) {
            out_str("bt: the controller answered at "); out_dec(bt_baud_list[i]); out_char('\n');
            return (int)(i + 1);
        }
    }
    out_str("bt: no speed answered\n");
    return 0;
}
#endif

#ifdef TOKAY_BT_CLOCKS
// What the clock path holds. Eight bits:
//   bit 0  the APM function gate took the forced-on write
//   bit 1  the UART18 ipclk gate
//   bit 2  the UART18 pclk gate
//   bit 3  the UART18 reset-sync gate
//   bits 4-5  MUX_CLKCMU_APM_FUNC's select
//   bits 6-7  MUX_CLKCMU_APM_FUNCSRC's select
int tokay_bt_clocks(void) {
    unsigned bits = 0;
    uint32_t word = 0;
    bt_ticks();
    bt_clock_mux(BT_CLK_MUX_FUNCSRC, 0u);
    bt_clock_mux(BT_CLK_MUX_FUNC, 1u);
    if (bt_clock_gate_on(BT_CLK_GAT_FUNC)) bits |= 1u << 0;
    if (bt_clock_gate_on(BT_CLK_GAT_IPCLK)) bits |= 1u << 1;
    if (bt_clock_gate_on(BT_CLK_GAT_PCLK)) bits |= 1u << 2;
    if (bt_clock_gate_on(BT_CLK_GAT_RSTNSYNC)) bits |= 1u << 3;
    if (!bt_read(BT_CLK_MUX_FUNC, &word)) bits |= (word & 3u) << 4;
    if (!bt_read(BT_CLK_MUX_FUNCSRC, &word)) bits |= (word & 3u) << 6;
    out_str("bt: clock bits "); out_hex(bits); out_char('\n');
    return (int)bits;
}
#endif

#ifdef TOKAY_BT_RAW
// What does the controller actually send? The pair sweep saw a reply that the
// single-rate bring-up did not, and the two differ only in how long they settle
// and drain, so this sends HCI Reset and reports the first byte that comes
// back: 0 when nothing arrives, and 16 plus the byte's low nibble otherwise,
// which tells an H4 event (0x04) from an echo of the command (0x01) or noise.
int tokay_bt_raw(void) {
    uint8_t first = 0, discard;
    bt_ticks();
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    if (!bt_power_off() || !bt_power_on()) return 0;
    bt_delay_us(30000);
    if (!bt_uart_configure(TOKAY_BT_BAUD_RATE, 0)) return 0;
    bt_uart_flush();
    bt_uart_drain(100000);
    bt_saw_bytes = 0;
    bt_delay_us(1000);
    if (!bt_hci_command(HCI_OP_RESET, 0, 0)) return 0;
    int got = bt_uart_get(&first, 200000u);
    out_str("bt: raw first byte "); out_dec(got ? (uint64_t)first : 999); out_char('\n');
    while (bt_uart_get(&discard, 20000u)) { }
    return got ? 16 + (int)(first & 0xfu) : 0;
}
#endif

#ifdef TOKAY_BT_SWEEP_PAIR
// Two rates per trial, both fraction encodings each, so a trial's own running
// time stays inside a one-second base and the hold is not clamped. Reports 1
// for the first rate, 2 for the second and 0 when neither answered.
int tokay_bt_sweep_pair(void) {
    bt_ticks();
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    for (unsigned k = 0; k < 4; k++) {
        unsigned rate_index = 2 * TOKAY_BT_SWEEP_PAIR + (k / 2), table = k & 1;
        if (rate_index >= BT_SWEEP_COUNT) break;
        if (!bt_power_off() || !bt_power_on()) return 0;
        bt_delay_us(20000);
        if (!bt_uart_configure(bt_sweep_rates[rate_index], table)) return 0;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        int status = bt_hci_reset(100000u);
        out_str("bt: pair "); out_dec(TOKAY_BT_SWEEP_PAIR);
        out_str(" rate "); out_dec(bt_sweep_rates[rate_index]);
        out_str(" table "); out_dec(table);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        bt_uart_drain(50000);
        if (status == 0) return (int)(k / 2) + 1;
    }
    out_str("bt: neither rate of the pair answered\n");
    return 0;
}
#endif

#ifdef TOKAY_BT_SWEEP
// Try each candidate clock rate, power-cycling the controller between
// attempts, and report the one that answered Reset as its position in the
// list. Zero means none of them did.
int tokay_bt_sweep(void) {
    bt_ticks();
    out_str("bt: sweeping "); out_dec(BT_SWEEP_COUNT); out_str(" clock rates\n");
    if (!bt_clocks_enable()) return BT_CLOCK_FAILED;
    if (!bt_bus_setup()) return 0;
    for (unsigned i = 0; i < BT_SWEEP_ATTEMPTS; i++) {
        unsigned rate_index = i / 2, table = i & 1;
        if (!bt_power_off() || !bt_power_on()) return 0;
        // Let the controller boot before the first command, and drain whatever
        // an earlier attempt left, so a late reply is not credited to this one.
        bt_delay_us(50000);
        if (!bt_uart_configure(bt_sweep_rates[rate_index], table)) return 0;
        bt_uart_flush();
        bt_uart_drain(100000);
        bt_saw_bytes = 0;
        bt_delay_us(1000);
        int status = bt_hci_reset(100000u);
        out_str("bt: attempt "); out_dec(i + 1);
        out_str(" rate "); out_dec(bt_sweep_rates[rate_index]);
        out_str(" table "); out_dec(table);
        out_str(" reset status "); out_dec(status < 0 ? 999 : (uint64_t)status);
        out_str(" bytes "); out_dec(bt_saw_bytes ? 1 : 0); out_char('\n');
        bt_uart_drain(50000);
        if (status == 0) {
            out_str("bt: the controller answered at attempt "); out_dec(i + 1); out_char('\n');
#ifdef TOKAY_BT_SWEEP_CONST
            // A calibration build: the sweep runs, so the trial takes as long,
            // but the value is known.
            return TOKAY_BT_SWEEP_CONST;
#endif
            return (int)(i + 1);
        }
    }
    out_str("bt: no rate answered\n");
#ifdef TOKAY_BT_SWEEP_CONST
    return TOKAY_BT_SWEEP_CONST;
#endif
    return 0;
}
#endif

#ifdef TOKAY_BT_FIELD
// A nibble of a field the controller has already answered: which field and
// which nibble come from the build. The bring-up runs first, and a controller
// that has not answered reports the same codes as above.
int tokay_bt_field(void) {
    int outcome = tokay_bt_bringup();
    if (outcome < 3) return outcome;
    const uint8_t *bytes = 0;
    unsigned length = 0;
#if TOKAY_BT_FIELD == 1
    bytes = bt_chip_id; length = bt_chip_id_len;
#elif TOKAY_BT_FIELD == 2
    bytes = bt_version; length = bt_version_len;
#else
    bytes = bt_address; length = bt_address_len;
#endif
    unsigned index = TOKAY_BT_NIBBLE / 2;
    if (index >= length) return 0;
    unsigned value = (bytes[index] >> (4 * (TOKAY_BT_NIBBLE & 1))) & 0xfu;
    out_str("bt: field "); out_dec(TOKAY_BT_FIELD);
    out_str(" nibble "); out_dec(TOKAY_BT_NIBBLE);
    out_str(" byte "); out_hex(bytes[index]);
    out_str(" value "); out_dec(value); out_char('\n');
    return (int)value;
}
#endif
