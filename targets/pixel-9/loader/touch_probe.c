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
#define SLAVE_AUTO (1u << 1)
#define SLAVE_NSC_CNT_2 (2u << 4)
#define MODE_TRAILCNT_MAX (0x3ffu << 19)
#define PACKET_CNT_EN (1u << 16)
#define MODE_4BURST (1u << 0)
#define MODE_TXDMA_ON (1u << 1)
#define MODE_RXDMA_ON (1u << 2)
#define MODE_BUS_TSZ_MASK (3u << 17)
#define MODE_CH_TSZ_MASK (3u << 29)

#ifndef TOKAY_HANDOFF_ONLY
static int rd(u32 off, u32 *value) { return probe_read32(SPI20 + off, value); }
static int wr(u32 off, u32 value) { return probe_write32(SPI20 + off, value); }

static void spi_flush(void) {
    u32 ch;
    if (rd(CH_CFG, &ch)) return;
    ch &= ~(CH_TXCH_ON | CH_RXCH_ON);
    wr(CH_CFG, ch);
    wr(PACKET_CNT, 0);
    wr(CH_CFG, ch | CH_SW_RST);
    for (u32 i = 0; i < 64; i++) {
        u32 status, word;
        if (rd(STATUS, &status) || !(status & 0x7f)) break;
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
        if (((status >> 15) & 0x7f) >= count) return 0;
    }
    return -2;
}

static int spi_transfer(const u8 *tx, u32 tx_len, u8 *rx, u32 rx_len) {
    u32 count = tx_len > rx_len ? tx_len : rx_len;
    if (!count || (tx_len && rx_len && tx_len != rx_len) || count > 64) return -3;
    int result = 0;
    if (wr(SLAVE_SEL, SLAVE_SIG_INACT | SLAVE_AUTO | SLAVE_NSC_CNT_2)) return -13;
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
    // Google's 8-bit writesb_32() path writes one byte per FIFO register.
    for (u32 i = 0; i < tx_len; i++) {
        if (wr(TX_DATA, tx[i])) { result = -9; goto out; }
    }
    if (wr(CH_CFG, ch)) { result = -10; goto out; }
    result = spi_wait_rx(count);
    if (result) goto out;
    // And its readsb_32() path reads one byte per FIFO register.
    for (u32 i = 0; i < rx_len; i++) {
        u32 word;
        if (rd(RX_DATA, &word)) { result = -11; goto out; }
        rx[i] = word;
    }
    if (!rx_len) {
        u8 discard[128];
        for (u32 i = 0; i < count; i++) {
            u32 word;
            if (rd(RX_DATA, &word)) { result = -12; goto out; }
            discard[i] = word;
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

#endif

#ifndef TOKAY_HANDOFF_ONLY
#ifndef TOKAY_TOUCH_PROBE_STAGE
#define TOKAY_TOUCH_PROBE_STAGE 5
#endif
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
#if TOKAY_TOUCH_PROBE_STAGE == 0
    out_str("touch: stage 0 clock register read complete\n");
    return 1;
#endif
    if (!(clock & ENCLK_ENABLE)) {
#ifdef TOKAY_TOUCH_ENABLE_CLOCK
        out_str("touch: enabling clock, preserving divider\n");
        if (wr(CLK_CFG, clock | ENCLK_ENABLE)) {
            out_str("touch: clock enable write faulted\n");
            return 0;
        }
#else
        out_str("touch: clock is off; IDENTIFY not attempted\n");
        return 0;
#endif
    }
#if TOKAY_TOUCH_PROBE_STAGE == 1
    out_str("touch: stage 1 clock read complete\n");
    return 1;
#endif
    if (wr(SLAVE_SEL, SLAVE_SIG_INACT) || wr(INT_EN, 0) || wr(MODE_CFG, MODE_TRAILCNT_MAX) ||
        wr(PACKET_CNT, 0) || wr(PENDING_CLR, 0x1f) || wr(PENDING_CLR, 0) ||
        wr(SWAP_CFG, 0) || wr(FB_CLK, 0)) {
        out_str("touch: controller initialization faulted\n");
        return 0;
    }
    spi_flush();
#if TOKAY_TOUCH_PROBE_STAGE == 2
    out_str("touch: stage 2 SPI configuration complete\n");
    return 1;
#endif
    // syna_tcm_write_message(): command, little-endian payload length, payload.
    // The 0xa5 marker belongs to reads, not command writes. Keep the alternate
    // form behind an explicit probe option to resolve this handset's behavior.
#ifdef TOKAY_TOUCH_PROBE_MARKER
    const u8 identify[4] = {0xa5, 0x02, 0, 0};
#else
    const u8 identify[3] = {0x02, 0, 0};
#endif
    int result = spi_transfer(identify, sizeof identify, 0, 0);
    if (result) {
        out_kv("touch: IDENTIFY write failed ", (u32)(-result));
#ifdef TOKAY_TOUCH_EXPECT_TIMEOUT
        if (result == -2) {
            out_str("touch: IDENTIFY write reached RX timeout\n");
            return 1;
        }
#endif
        return 0;
    }
#if TOKAY_TOUCH_PROBE_STAGE == 3
    out_str("touch: stage 3 IDENTIFY write complete\n");
    return 1;
#endif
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
#if TOKAY_TOUCH_PROBE_STAGE == 4
    out_str("touch: stage 4 reply read complete\n");
    return 1;
#endif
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
#elif !defined(TOKAY_TIMER_ONLY)
// Read-only GIC/timer handoff check. This uses the same result hold as the
// Touch probe, but never writes a device register.
int tokay_touch_probe(void) {
    u64 sre, ctlr, pmr, igrpen, cpacr, cntkctl, cntvctl;
    __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));      // ICC_SRE_EL1
    __asm__ volatile("mrs %0, S3_0_C12_C12_4" : "=r"(ctlr));     // ICC_CTLR_EL1
    __asm__ volatile("mrs %0, S3_0_C4_C6_0" : "=r"(pmr));        // ICC_PMR_EL1
    __asm__ volatile("mrs %0, S3_0_C12_C12_7" : "=r"(igrpen));   // ICC_IGRPEN1_EL1
    __asm__ volatile("mrs %0, S3_0_C1_C0_2" : "=r"(cpacr));      // CPACR_EL1
    __asm__ volatile("mrs %0, S3_0_C14_C1_0" : "=r"(cntkctl));   // CNTKCTL_EL1
    __asm__ volatile("mrs %0, S3_3_C14_C3_1" : "=r"(cntvctl));   // CNTV_CTL_EL0
    u32 gicd, waker, group, modifier, typer_lo, typer_hi;
    if (probe_read32(0x10400000ul, &gicd) ||
        probe_read32(0x10440014ul, &waker) ||
        probe_read32(0x10450080ul, &group) ||
        probe_read32(0x10450d00ul, &modifier) ||
        probe_read32(0x10440008ul, &typer_lo) ||
        probe_read32(0x1044000cul, &typer_hi)) {
        out_str("handoff: GIC register read faulted\n");
        return 0;
    }
    u64 mpidr;
    __asm__ volatile("mrs %0, S3_0_C0_C0_5" : "=r"(mpidr));       // MPIDR_EL1
    out_kv("handoff: ICC_SRE_EL1 ", sre);
    out_kv("handoff: ICC_CTLR_EL1 ", ctlr);
    out_kv("handoff: ICC_PMR_EL1 ", pmr);
    out_kv("handoff: ICC_IGRPEN1_EL1 ", igrpen);
    out_kv("handoff: CPACR_EL1 ", cpacr);
    out_kv("handoff: CNTKCTL_EL1 ", cntkctl);
    out_kv("handoff: CNTV_CTL_EL0 ", cntvctl);
    out_kv("handoff: GICD_CTLR ", gicd);
    out_kv("handoff: GICR_WAKER ", waker);
    out_kv("handoff: GICR_IGROUPR0 ", group);
    out_kv("handoff: GICR_IGRPMODR0 ", modifier);
    out_kv("handoff: MPIDR_EL1 ", mpidr);
    out_kv2("handoff: GICR_TYPER lo ", typer_lo, " hi ", typer_hi);
    u32 affinity = ((u32)((mpidr >> 32) & 0xff) << 24) |
                   ((u32)((mpidr >> 16) & 0xff) << 16) |
                   ((u32)((mpidr >> 8) & 0xff) << 8) | (u32)(mpidr & 0xff);
    int cpu_ok = (sre & 1) && (igrpen & 1) && (pmr & 0xff) && (ctlr & 2);
    int gic_ok = (gicd & 2) && (group & (1u << 27));
    int affinity_ok = typer_hi == affinity;
    int modifier_ok = !(modifier & ((1u << 27) | (1u << 30)));
    (void)cpu_ok;
    (void)gic_ok;
    (void)affinity_ok;
    (void)modifier_ok;
#if TOKAY_HANDOFF_CHECK == 1
    int ok = cpu_ok;
#elif TOKAY_HANDOFF_CHECK == 2
    int ok = gic_ok;
#elif TOKAY_HANDOFF_CHECK == 3
    int ok = affinity_ok;
#elif TOKAY_HANDOFF_CHECK == 4
    int ok = modifier_ok;
#else
    int ok = cpu_ok && gic_ok && affinity_ok && modifier_ok;
#endif
    out_str(ok ? "handoff: virtual timer delivery state compatible\n" :
                 "handoff: virtual timer delivery state incomplete\n");
    return ok;
}
#else
// Program the architectural virtual timer and observe pending delivery without
// relying on an IRQ handler, seL4 scheduling, or a console log.
int tokay_touch_probe(void) {
    u32 value, group, modifier;
    if (probe_write32(0x101f0054ul, 0xffu)) {
        out_str("timer: GIC S2MPU protection clear faulted\n");
        return 0;
    }
    if (probe_read32(0x10400000ul, &value) || probe_write32(0x10400000ul, value | 2u) ||
        probe_read32(0x10450080ul, &group) || probe_write32(0x10450080ul, group | (1u << 27)) ||
        probe_read32(0x10450d00ul, &modifier) || probe_write32(0x10450d00ul, modifier & ~(1u << 27)) ||
        probe_write32(0x10450180ul, 0xffff0000ul) ||
        probe_write32(0x10450280ul, 0xffff0000ul) ||
        probe_write32(0x10450418ul, 0x80808080ul) ||
        probe_write32(0x10450c04ul, 0) ||
        probe_write32(0x10450100ul, 1u << 27)) {
        out_str("timer: GIC setup faulted\n");
        return 0;
    }
    u32 enabled, gicd;
    if (probe_read32(0x10450100ul, &enabled) || !(enabled & (1u << 27)) ||
        probe_read32(0x10400000ul, &gicd) || !(gicd & 2)) {
        out_str("timer: GIC enable/group write did not stick\n");
        return 0;
    }
    u64 ctlr, pmr = 0xff, one = 1, hppir, sre;
    __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));
    if (!(sre & 1)) {
        sre = 7;
        __asm__ volatile("msr S3_0_C12_C12_5, %0" : : "r"(sre));
    }
    __asm__ volatile("mrs %0, S3_0_C12_C12_4" : "=r"(ctlr));
    ctlr |= 2;
    __asm__ volatile("msr S3_0_C12_C12_4, %0" : : "r"(ctlr));
    __asm__ volatile("msr S3_0_C4_C6_0, %0" : : "r"(pmr));
    __asm__ volatile("msr S3_0_C12_C12_7, %0" : : "r"(one));
    u64 wide = 0;
    __asm__ volatile("msr S3_0_C12_C12_3, %0" : : "r"(wide)); // ICC_BPR1_EL1
    __asm__ volatile("isb" ::: "memory");

    u64 state[10];
    read_cpu_state(state);
    u64 hz = state[3] ? state[3] : 24576000ul;
    u64 started = read_counter();
    wide = hz / 100;
    __asm__ volatile("msr S3_3_C14_C2_0, %0" : : "r"(wide)); // CNTV_TVAL_EL0, 10 ms
    wide = 1;
    __asm__ volatile("msr S3_3_C14_C3_1, %0" : : "r"(wide)); // CNTV_CTL_EL0, enable
    while (read_counter() - started < hz / 50) {}              // 20 ms
    u32 pending;
    int read_ok = probe_read32(0x10450200ul, &pending);
    __asm__ volatile("mrs %0, S3_0_C12_C12_2" : "=r"(hppir));   // ICC_HPPIR1_EL1
    wide = 0;
    __asm__ volatile("msr S3_3_C14_C3_1, %0" : : "r"(wide)); // disable timer
    (void)probe_write32(0x10450180ul, 1u << 27);
    (void)probe_write32(0x10450280ul, 1u << 27);
    if (read_ok) {
        out_str("timer: pending register read faulted\n");
        return 0;
    }
    out_kv("timer: GICR_ISPENDR0 ", pending);
    out_kv("timer: ICC_HPPIR1_EL1 ", hppir);
#if TOKAY_HANDOFF_CHECK == 5
    int ok = !!(pending & (1u << 27));
#else
    int ok = (pending & (1u << 27)) && (hppir & 0x3ff) == 27;
#endif
    out_str(ok ? "timer: virtual timer pending delivery works\n" :
                 "timer: virtual timer pending delivery missing\n");
    return ok;
}
#endif
