// One-off Synaptics TouchComm IDENTIFY probe. No touch-controller reset, PMIC
// or clock-divider changes: only the normal USI/SPI setup and transactions.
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
    // Touch's controller-data selects MANUAL_CS_MODE: nSS low, not AUTO.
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

#include "acpm.h"

#endif

#ifndef TOKAY_HANDOFF_ONLY
#ifndef TOKAY_TOUCH_PROBE_STAGE
#define TOKAY_TOUCH_PROBE_STAGE 5
#endif
#ifdef TOKAY_TOUCH_ENABLE_GATES
static int usi2_force_gate(u64 addr) {
    u32 value;
    if (probe_read32(addr, &value)) return 1;
    value |= (1u << 20) | (1u << 21); // MANUAL=1, CG_VAL=1: force clock on
    if (probe_write32(addr, value) || probe_read32(addr, &value)) return 1;
    return !(value & (1u << 21));
}
#endif

// Return one only for a complete IDENTIFY report. The caller uses a longer
// failure hold so an automated handset trial can distinguish the result by time.
int tokay_touch_probe(void) {
    out_str("touch: SPI20 IDENTIFY probe\n");
#if defined(TOKAY_TOUCH_READ_RAILS) || defined(TOKAY_TOUCH_ENABLE_RAILS)
    if (!tokay_touch_rails()) return 0;
#endif
#ifdef TOKAY_TOUCH_RESET_GPIO
    // gpp1-1, bank offset 0x20: CON pin 1 output, then the active-low pulse
    // from synaptics,reset-active-ms/reset-delay-ms in the stock Touch node.
    u32 gpio_con, gpio_dat;
    if (probe_read32(0x10840020ul, &gpio_con) ||
        probe_write32(0x10840020ul, (gpio_con & ~(0xfu << 4)) | (1u << 4)) ||
        probe_read32(0x10840024ul, &gpio_dat) ||
        probe_write32(0x10840024ul, gpio_dat & ~(1u << 1))) {
        out_str("touch: reset GPIO assert failed\n");
        return 0;
    }
    delay_ms(2);
    if (probe_write32(0x10840024ul, gpio_dat | (1u << 1))) {
        out_str("touch: reset GPIO release failed\n");
        return 0;
    }
    delay_ms(50);
    if (probe_read32(0x10840020ul, &gpio_con) || probe_read32(0x10840024ul, &gpio_dat) ||
        (gpio_con & (0xfu << 4)) != (1u << 4) || !(gpio_dat & (1u << 1))) {
        out_str("touch: reset GPIO did not stay released\n");
        return 0;
    }
    out_kv2("touch: reset CON ", gpio_con, " DAT ", gpio_dat);
#endif
#ifdef TOKAY_TOUCH_CONFIG_SPI
    u32 reset, conf;
    // Google's exynos_usi_init() writes zero to this active-high USI reset.
    if (probe_read32(0x111d00c4ul, &reset) ||
        probe_write32(0x111d00c4ul, 0) ||
        probe_read32(0x111d00c4ul, &reset) || (reset & 1)) {
        out_str("touch: USI reset release failed\n");
        return 0;
    }
    out_str("touch: USI reset released\n");
    if (probe_read32(0x1102101cul, &conf) ||
        ((conf & 7) != 2 && (probe_write32(0x1102101cul, (conf & ~7u) | 2u) ||
         probe_read32(0x1102101cul, &conf) || (conf & 7) != 2))) {
        out_str("touch: USI SPI config failed\n");
        return 0;
    }
    out_str("touch: USI SPI config selected\n");
#endif
#ifdef TOKAY_TOUCH_ENABLE_QCH
    u32 qch;
    if (probe_read32(0x110030ccul, &qch) || (!(qch & 1) && probe_write32(0x110030ccul, qch | 1u)) ||
        probe_read32(0x110030ccul, &qch) || !(qch & 1)) {
        out_str("touch: USI2 QCH enable failed\n");
        return 0;
    }
    out_str("touch: USI2 QCH enabled\n");
#endif
#ifdef TOKAY_TOUCH_ENABLE_GATES
    if (usi2_force_gate(0x11002120ul) || usi2_force_gate(0x110020fcul) ||
        usi2_force_gate(0x11002100ul) || usi2_force_gate(0x110020bcul)) {
        out_str("touch: USI2 clock gate enable failed\n");
        return 0;
    }
    out_str("touch: USI2 clock gates enabled\n");
#endif
#ifdef TOKAY_TOUCH_MUX_OSC
    u32 mux;
    if (probe_read32(0x1100101cul, &mux)) {
        out_str("touch: USI2 mux read failed\n");
        return 0;
    }
    if (probe_write32(0x1100101cul, mux | 1u)) {
        out_str("touch: USI2 mux select failed\n");
        return 0;
    }
    for (u32 spin = 0; spin < 100000; spin++) {
        if (probe_read32(0x1100101cul, &mux) || !(mux & (1u << 16))) break;
        if (spin == 99999) {
            out_str("touch: USI2 mux busy timeout\n");
            return 0;
        }
    }
    out_str("touch: USI2 OSC selected\n");
#endif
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
    u32 gicd, waker, group, modifier, typer_lo, typer_hi, pd_status, usi2_qch;
    u32 usi2_gate, usi2_ipclk, usi2_pclk, usi2_reset_clk, usi2_mux, usi2_div;
    u32 usi2_conf, usi2_reset, usi2_option;
    u32 touch_reset_con, touch_reset_dat, touch_irq_con, touch_irq_dat;
    int read_fault = 0;
#define READ_HANDOFF(field, address) do { \
        field = 0; \
        if (probe_read32(address, &field)) { \
            out_str("handoff: read fault " #field "\n"); \
            read_fault = 1; \
        } \
    } while (0)
    READ_HANDOFF(gicd, 0x10400000ul);
    READ_HANDOFF(waker, 0x10440014ul);
    READ_HANDOFF(group, 0x10450080ul);
    READ_HANDOFF(modifier, 0x10450d00ul);
    READ_HANDOFF(typer_lo, 0x10440008ul);
    READ_HANDOFF(typer_hi, 0x1044000cul);
    READ_HANDOFF(pd_status, 0x15462a84ul);
    READ_HANDOFF(usi2_qch, 0x110030ccul);
    READ_HANDOFF(usi2_gate, 0x11002120ul);
    READ_HANDOFF(usi2_ipclk, 0x110020fcul);
    READ_HANDOFF(usi2_pclk, 0x11002100ul);
    READ_HANDOFF(usi2_reset_clk, 0x110020bcul);
    READ_HANDOFF(usi2_mux, 0x1100101cul);
    READ_HANDOFF(usi2_div, 0x1100181cul);
    READ_HANDOFF(usi2_conf, 0x1102101cul);
    READ_HANDOFF(usi2_reset, 0x111d00c4ul);
    READ_HANDOFF(usi2_option, 0x111d00c8ul);
    READ_HANDOFF(touch_reset_con, 0x10840020ul);
    READ_HANDOFF(touch_reset_dat, 0x10840024ul);
    READ_HANDOFF(touch_irq_con, 0x15060000ul);
    READ_HANDOFF(touch_irq_dat, 0x15060004ul);
#undef READ_HANDOFF
    if (read_fault) return 0;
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
    out_kv("handoff: HSI0 power status ", pd_status);
    out_kv("handoff: USI2 QCH ", usi2_qch);
    out_kv("handoff: USI2 gate ", usi2_gate);
    out_kv("handoff: USI2 IPCLK ", usi2_ipclk);
    out_kv("handoff: USI2 PCLK ", usi2_pclk);
    out_kv("handoff: USI2 reset clock ", usi2_reset_clk);
    out_kv("handoff: USI2 mux ", usi2_mux);
    out_kv("handoff: USI2 div ", usi2_div);
    out_kv("handoff: USI2 config ", usi2_conf);
    out_kv("handoff: USI2 reset ", usi2_reset);
    out_kv("handoff: USI2 option ", usi2_option);
    out_kv("handoff: Touch reset CON ", touch_reset_con);
    out_kv("handoff: Touch reset DAT ", touch_reset_dat);
    out_kv("handoff: Touch IRQ CON ", touch_irq_con);
    out_kv("handoff: Touch IRQ DAT ", touch_irq_dat);
    out_kv("handoff: MPIDR_EL1 ", mpidr);
    out_kv2("handoff: GICR_TYPER lo ", typer_lo, " hi ", typer_hi);
    u32 affinity = ((u32)((mpidr >> 32) & 0xff) << 24) |
                   ((u32)((mpidr >> 16) & 0xff) << 16) |
                   ((u32)((mpidr >> 8) & 0xff) << 8) | (u32)(mpidr & 0xff);
#define USI2_GATE_ON(v) ((v) & (1u << 20) ? !!((v) & (1u << 21)) : !((v) & (1u << 28)))
    int usi2_gates_ok = USI2_GATE_ON(usi2_gate) && USI2_GATE_ON(usi2_ipclk) &&
                        USI2_GATE_ON(usi2_pclk) && USI2_GATE_ON(usi2_reset_clk);
    (void)usi2_gates_ok;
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
#elif TOKAY_HANDOFF_CHECK == 13
    int ok = !!(pd_status & 1);
#elif TOKAY_HANDOFF_CHECK == 19
    int ok = !!(usi2_qch & 1);
#elif TOKAY_HANDOFF_CHECK == 22
    int ok = usi2_gates_ok;
#elif TOKAY_HANDOFF_CHECK == 23
    int ok = (usi2_mux & 1) && !(usi2_div & (1u << 16));
#elif TOKAY_HANDOFF_CHECK == 24
    int ok = (usi2_conf & 7) == 2 && !(usi2_reset & 1) && !(usi2_option & 6);
#elif TOKAY_HANDOFF_CHECK == 25
    int ok = !(usi2_reset & 1);
#elif TOKAY_HANDOFF_CHECK == 26
    int ok = (usi2_conf & 7) == 2 && !(usi2_option & 6);
#else
    int ok = cpu_ok && gic_ok && affinity_ok && modifier_ok;
#endif
    out_str(ok ? "handoff: virtual timer delivery state compatible\n" :
                 "handoff: virtual timer delivery state incomplete\n");
    return ok;
}
#else
// Program an architectural timer and observe pending delivery without relying
// on an IRQ handler, seL4 scheduling, or a console log.
#if TOKAY_HANDOFF_CHECK >= 20
#define TIMER_BIT (1u << 29)
#define TIMER_PRIORITY_OFF 0x41cul
#define TIMER_GICD_ENABLE 1u
#define TIMER_GROUP_VALUE(v) ((v) & ~TIMER_BIT)
#elif TOKAY_HANDOFF_CHECK >= 15
#define TIMER_BIT (1u << 30)
#define TIMER_PRIORITY_OFF 0x418ul
#define TIMER_GICD_ENABLE 2u
#define TIMER_GROUP_VALUE(v) ((v) | TIMER_BIT)
#else
#define TIMER_BIT (1u << 27)
#define TIMER_PRIORITY_OFF 0x418ul
#define TIMER_GICD_ENABLE 2u
#define TIMER_GROUP_VALUE(v) ((v) | TIMER_BIT)
#endif
int tokay_touch_probe(void) {
    u32 value, group, modifier;
    u64 mpidr, sgi = 0;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    u32 affinity = ((u32)((mpidr >> 32) & 0xff) << 24) |
                   ((u32)((mpidr >> 16) & 0xff) << 16) |
                   ((u32)((mpidr >> 8) & 0xff) << 8) | (u32)(mpidr & 0xff);
    out_kv("timer: MPIDR ", mpidr);
    out_kv("timer: affinity ", affinity);
    u32 bank = 0;
    for (u64 off = 0; off < 0x120000ul; off += 0x20000ul, bank++) {
        u32 typer_hi;
        if (probe_read32(0x1044000cul + off, &typer_hi)) return 0;
        if (typer_hi == affinity) {
            out_kv2("timer: matched bank ", bank, " TYPER hi ", typer_hi);
            sgi = 0x10450000ul + off;
            break;
        }
    }
    if (!sgi) {
        out_str("timer: no redistributor matches the boot CPU\n");
        return 2;
    }
    out_kv("timer: boot CPU SGI/PPI base ", sgi);
    if (probe_write32(0x101f0054ul, 0xffu)) {
        out_str("timer: GIC S2MPU protection clear faulted\n");
        return 0;
    }
    if (probe_read32(0x10400000ul, &value) || probe_write32(0x10400000ul, value | TIMER_GICD_ENABLE) ||
        probe_read32(sgi + 0x80ul, &group) || probe_write32(sgi + 0x80ul, TIMER_GROUP_VALUE(group)) ||
        probe_read32(sgi + 0xd00ul, &modifier) || probe_write32(sgi + 0xd00ul, modifier & ~TIMER_BIT) ||
        probe_write32(sgi + 0x180ul, 0xffff0000ul) ||
        probe_write32(sgi + 0x280ul, 0xffff0000ul) ||
        probe_write32(sgi + TIMER_PRIORITY_OFF, 0x80808080ul) ||
        probe_write32(sgi + 0xc04ul, 0) ||
        probe_write32(sgi + 0x100ul, TIMER_BIT)) {
        out_str("timer: GIC setup faulted\n");
        return 0;
    }
    u32 enabled, gicd;
    if (probe_read32(sgi + 0x100ul, &enabled) || !(enabled & TIMER_BIT) ||
        probe_read32(0x10400000ul, &gicd) || !(gicd & TIMER_GICD_ENABLE)) {
        out_str("timer: GIC enable/group write did not stick\n");
        return 0;
    }
#if TOKAY_HANDOFF_CHECK == 14
    out_str("timer: GIC enable/group setup complete\n");
    return 1;
#endif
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
#if TOKAY_HANDOFF_CHECK >= 20
    __asm__ volatile("msr S3_0_C12_C12_6, %0" : : "r"(one)); // ICC_IGRPEN0_EL1
#endif
    u64 wide = 0;
    __asm__ volatile("msr S3_0_C12_C12_3, %0" : : "r"(wide)); // ICC_BPR1_EL1
    __asm__ volatile("isb" ::: "memory");

    u64 state[10];
    read_cpu_state(state);
    u64 hz = state[3] ? state[3] : 24576000ul;
    u64 started = read_counter(), counter_started = started;
#if TOKAY_HANDOFF_CHECK != 15
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(counter_started));
#endif
    u64 reload = hz / 100;
    wide = reload;
#if TOKAY_HANDOFF_CHECK >= 15
    __asm__ volatile("msr cntp_tval_el0, %0" : : "r"(wide));
#else
    __asm__ volatile("msr S3_3_C14_C2_0, %0" : : "r"(wide)); // CNTV_TVAL_EL0, 10 ms
#endif
    wide = 1;
#if TOKAY_HANDOFF_CHECK >= 15
    __asm__ volatile("msr cntp_ctl_el0, %0" : : "r"(wide));
#else
    __asm__ volatile("msr S3_3_C14_C3_1, %0" : : "r"(wide)); // CNTV_CTL_EL0, enable
#endif
    u64 program_cval, program_tval, program_ctl;
#if TOKAY_HANDOFF_CHECK >= 15
    __asm__ volatile("mrs %0, cntp_cval_el0" : "=r"(program_cval));
    __asm__ volatile("mrs %0, cntp_tval_el0" : "=r"(program_tval));
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(program_ctl));
#else
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(program_cval));
    __asm__ volatile("mrs %0, cntv_tval_el0" : "=r"(program_tval));
    __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(program_ctl));
#endif
    int program_ok = program_tval == reload && program_cval >= counter_started + reload &&
                     program_cval - (counter_started + reload) < 4096 && program_ctl == 1;
    (void)program_ok;
    while (read_counter() - started < hz / 50) {}              // 20 ms
    u32 pending;
    u64 timer_ctl, counter_ended;
#if TOKAY_HANDOFF_CHECK >= 15
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(timer_ctl));
    counter_ended = read_counter();
#else
    __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(timer_ctl));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(counter_ended));
#endif
    int read_ok = probe_read32(sgi + 0x200ul, &pending);
#if TOKAY_HANDOFF_CHECK >= 20
    __asm__ volatile("mrs %0, icc_hppir0_el1" : "=r"(hppir));
#else
    __asm__ volatile("mrs %0, S3_0_C12_C12_2" : "=r"(hppir));   // ICC_HPPIR1_EL1
#endif
    wide = 0;
#if TOKAY_HANDOFF_CHECK >= 15
    __asm__ volatile("msr cntp_ctl_el0, %0" : : "r"(wide));
#else
    __asm__ volatile("msr S3_3_C14_C3_1, %0" : : "r"(wide)); // disable timer
#endif
    (void)probe_write32(sgi + 0x180ul, TIMER_BIT);
    (void)probe_write32(sgi + 0x280ul, TIMER_BIT);
    if (read_ok) {
        out_str("timer: pending register read faulted\n");
        return 0;
    }
    out_kv("timer: programmed TVAL ", program_tval);
    out_kv("timer: programmed CVAL ", program_cval);
    out_kv("timer: programmed CTL ", program_ctl);
    out_kv("timer: CTL after wait ", timer_ctl);
    out_kv("timer: counter delta ", counter_ended - counter_started);
    out_kv("timer: GICR_ISPENDR0 ", pending);
    out_kv("timer: ICC_HPPIR1_EL1 ", hppir);
#if TOKAY_HANDOFF_CHECK == 5
    int ok = !!(pending & TIMER_BIT);
#elif TOKAY_HANDOFF_CHECK == 6
    int ok = (pending & TIMER_BIT) && (hppir & 0x3ff) == 27;
#elif TOKAY_HANDOFF_CHECK == 7
    int ok = !!(timer_ctl & 2);
#elif TOKAY_HANDOFF_CHECK == 8
    int ok = counter_ended > counter_started;
#elif TOKAY_HANDOFF_CHECK == 9
    int ok = program_ok;
#elif TOKAY_HANDOFF_CHECK == 10
    int ok = program_tval == reload;
#elif TOKAY_HANDOFF_CHECK == 11
    int ok = program_cval >= counter_started + reload && program_cval - (counter_started + reload) < 4096;
#elif TOKAY_HANDOFF_CHECK == 15
    int ok = program_ok && !!(timer_ctl & 2) && !!(pending & TIMER_BIT) && (hppir & 0x3ff) == 30;
#elif TOKAY_HANDOFF_CHECK == 20
    int ok = !!(pending & TIMER_BIT) && (hppir & 0x3ff) == 29;
#elif TOKAY_HANDOFF_CHECK == 21
    int ok = !!(pending & TIMER_BIT);
#elif TOKAY_HANDOFF_CHECK == 16
    int ok = program_ok;
#elif TOKAY_HANDOFF_CHECK == 17
    int ok = !!(timer_ctl & 2);
#elif TOKAY_HANDOFF_CHECK == 12
    int ok = program_ctl == 1;
#else
    int ok = !!(pending & TIMER_BIT);
#endif
    out_str(ok ? "timer: pending delivery works\n" : "timer: pending delivery missing\n");
    return 3 + bank;
}
#endif
