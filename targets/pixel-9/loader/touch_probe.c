// One-off Synaptics TouchComm IDENTIFY probe. No reset, PMIC or clock-divider
// changes: only the normal polled SPI transactions needed for the command.
#include <stdint.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;

int probe_read32(u64 addr, u32 *out);
int probe_write32(u64 addr, u32 value);
u64 read_counter(void);
void read_cpu_state(u64 out[10]);

#define SPI20 0x111d0000ul
#define CH_CFG 0x00
#define CLK_CFG 0x04
#define MODE_CFG 0x08
#define SLAVE_SEL 0x0c
#define INT_EN 0x10
#define STATUS 0x14
#define TX_DATA 0x18
#define RX_DATA 0x1c
#define PACKET_CNT 0x20
#define PENDING_CLR 0x24
#define SWAP_CFG 0x28
#define FB_CLK 0x2c
#define CH_TXCH_ON (1u << 0)
#define CH_RXCH_ON (1u << 1)
#define CH_CPHA_B (1u << 2)
#define CH_CPOL_L (1u << 3)
#define CH_SW_RST (1u << 5)
#define ENCLK_ENABLE (1u << 8)
#define SLAVE_SIG_INACT (1u << 0)
#define PACKET_CNT_EN (1u << 16)
#define MODE_4BURST (1u << 0)
#define MODE_TXDMA_ON (1u << 1)
#define MODE_RXDMA_ON (1u << 2)
#define MODE_BUS_TSZ_MASK (3u << 17)
#define MODE_CH_TSZ_MASK (3u << 29)

static int rd(u32 off, u32 *value) { return probe_read32(SPI20 + off, value); }
static int wr(u32 off, u32 value) { return probe_write32(SPI20 + off, value); }

static void spi_flush(void) {
    u32 ch;
    if (rd(CH_CFG, &ch)) return;
    ch &= ~(CH_TXCH_ON | CH_RXCH_ON);
    wr(CH_CFG, ch);
    wr(PACKET_CNT, 0);
    wr(CH_CFG, ch | CH_SW_RST);
    for (u32 i = 0; i < 128; i++) {
        u32 status, word;
        if (rd(STATUS, &status) || !(status & 0xff)) break;
        if (rd(RX_DATA, &word)) break;
    }
    wr(CH_CFG, ch);
    u32 mode;
    if (!rd(MODE_CFG, &mode)) wr(MODE_CFG, mode & ~(MODE_TXDMA_ON | MODE_RXDMA_ON));
}

static int spi_wait_rx(u32 count) {
    for (u32 spin = 0; spin < 1000000; spin++) {
        u32 status;
        if (rd(STATUS, &status)) return -1;
        if (((status >> 15) & 0xff) >= count) return 0;
    }
    return -2;
}

static int spi_transfer(const u8 *tx, u32 tx_len, u8 *rx, u32 rx_len) {
    u32 count = tx_len > rx_len ? tx_len : rx_len;
    if (!count || (tx_len && rx_len && tx_len != rx_len) || count > 128) return -3;
    int result = 0;
    if (wr(SLAVE_SEL, 0)) return -13;
    u32 ch;
    if (rd(CH_CFG, &ch)) { result = -4; goto out; }
    ch &= ~(CH_TXCH_ON | CH_CPOL_L | CH_CPHA_B);
    ch |= CH_RXCH_ON;
    if (tx_len) ch |= CH_TXCH_ON;
    if (wr(CH_CFG, ch)) { result = -5; goto out; }
    u32 mode;
    if (rd(MODE_CFG, &mode)) { result = -6; goto out; }
    mode &= ~(MODE_4BURST | MODE_TXDMA_ON | MODE_RXDMA_ON | MODE_BUS_TSZ_MASK | MODE_CH_TSZ_MASK);
    if (wr(MODE_CFG, mode)) { result = -7; goto out; }
    if (wr(PACKET_CNT, 0) || wr(PACKET_CNT, count) || wr(PACKET_CNT, count | PACKET_CNT_EN)) {
        result = -8;
        goto out;
    }
    for (u32 i = 0; i < tx_len; i += 4) {
        u32 word = 0;
        for (u32 j = 0; j < 4 && i + j < tx_len; j++) word |= (u32)tx[i + j] << (8 * j);
        if (wr(TX_DATA, word)) { result = -9; goto out; }
    }
    if (wr(CH_CFG, ch)) { result = -10; goto out; }
    result = spi_wait_rx(count);
    if (result) goto out;
    for (u32 i = 0; i < rx_len; i += 4) {
        u32 word;
        if (rd(RX_DATA, &word)) { result = -11; goto out; }
        for (u32 j = 0; j < 4 && i + j < rx_len; j++) rx[i + j] = word >> (8 * j);
    }
    if (!rx_len) {
        u8 discard[128];
        for (u32 i = 0; i < count; i += 4) {
            u32 word;
            if (rd(RX_DATA, &word)) { result = -12; goto out; }
            for (u32 j = 0; j < 4 && i + j < count; j++) discard[i + j] = word >> (8 * j);
        }
    }
out:
    if (wr(SLAVE_SEL, SLAVE_SIG_INACT) && !result) result = -14;
    spi_flush();
    return result;
}

static void delay_ms(u32 ms) {
    u64 state[10], hz, until;
    read_cpu_state(state);
    hz = state[3] ? state[3] : 24576000ul;
    until = read_counter() + (u64)ms * hz / 1000;
    while (read_counter() < until) {}
}

// Return one only for a complete IDENTIFY report. The caller uses a longer
// failure hold so an automated handset trial can distinguish the result by time.
int tokay_touch_probe(void) {
    out_str("touch: SPI20 IDENTIFY probe, no reset or clock changes\n");
    u32 clock;
    if (rd(CLK_CFG, &clock)) {
        out_str("touch: clock register read faulted\n");
        return 0;
    }
    out_kv("touch: CLK_CFG ", clock);
    if (!(clock & ENCLK_ENABLE)) {
        out_str("touch: clock is off; IDENTIFY not attempted\n");
        return 0;
    }
    if (wr(SLAVE_SEL, SLAVE_SIG_INACT) || wr(INT_EN, 0) || wr(MODE_CFG, 0) ||
        wr(PACKET_CNT, 0) || wr(PENDING_CLR, 0x1f) || wr(PENDING_CLR, 0) ||
        wr(SWAP_CFG, 0) || wr(FB_CLK, 0)) {
        out_str("touch: controller initialization faulted\n");
        return 0;
    }
    spi_flush();
    // syna_tcm_write_message(): command, little-endian payload length, payload.
    // The 0xa5 marker belongs to reads, not command writes.
    const u8 identify[3] = {0x02, 0, 0};
    int result = spi_transfer(identify, sizeof identify, 0, 0);
    if (result) {
        out_kv("touch: IDENTIFY write failed ", (u32)(-result));
        return 0;
    }
    delay_ms(2);
    u8 reply[28];
    result = spi_transfer(0, 0, reply, sizeof reply);
    if (result) {
        out_kv("touch: IDENTIFY read failed ", (u32)(-result));
        return 0;
    }
    out_str("touch: reply ");
    for (u32 i = 0; i < sizeof reply; i++) {
        static const char hex[] = "0123456789abcdef";
        out_char(hex[reply[i] >> 4]);
        out_char(hex[reply[i] & 15]);
    }
    out_char('\n');
    if (reply[0] != 0xa5 || reply[1] != 0x10) {
        out_str("touch: no IDENTIFY report (bad marker/code)\n");
        return 0;
    }
    u32 length = reply[2] | (u32)reply[3] << 8, build = 0;
    if (length != 24) {
        out_kv("touch: unexpected IDENTIFY length ", length);
        return 0;
    }
    for (u32 i = 0; i < 4; i++) build |= (u32)reply[22 + i] << (8 * i);
    out_kv2("touch: version ", reply[4], " mode ", reply[5]);
    out_kv("touch: build id ", build);
    out_str("touch: part number ");
    for (u32 i = 6; i < 22 && reply[i]; i++) out_char((char)reply[i]);
    out_char('\n');
    out_str("touch: IDENTIFY valid\n");
    return 1;
}
