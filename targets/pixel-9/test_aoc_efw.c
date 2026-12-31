// The loader's EFW client against a model of the coprocessor built from the
// published protocol: the control block, the service table, the queue and ring
// geometry from google-modules/aoc_ipc, the mailbox doorbell from
// google-modules/aoc, and the EFW framing the stock HAL speaks.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define AOC_DRAM_BASE 0x94000000ul
#define AOC_DRAM_WORDS (256u * 1024u)   // one megabyte is plenty for the model
static uint32_t dram[AOC_DRAM_WORDS];

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static char log_buf[4096];
static unsigned log_len;
static void out_char(char c) { if (log_len + 1 < sizeof log_buf) log_buf[log_len++] = c; }
static void out_str(const char *s) { while (*s) out_char(*s++); }
static void out_hex(uint64_t v) {
    out_str("0x");
    for (int i = 60; i >= 0; i -= 4) out_char("0123456789abcdef"[(v >> i) & 0xf]);
}
static void out_dec(uint64_t v) {
    char tmp[24];
    unsigned n = 0;
    if (!v) { out_char('0'); return; }
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) out_char(tmp[--n]);
}

// ---- the model -------------------------------------------------------------
#define CTRL_OFF   0x1000u
#define SVC_OFF    0x2000u
#define SVC_SIZE   0x5cu
#define REGION     0x1cu
#define CTL_UP_OFF   0x10000u
#define CTL_DOWN_OFF 0x11000u
#define TX_UP_OFF    0x12000u
#define TX_DOWN_OFF  0x14000u
#define RX_UP_OFF    0x16000u
#define RX_DOWN_OFF  0x18000u
#define QUEUE_SIZE 64u
#define QUEUE_SLOTS 16u
#define RING_SIZE 2048u

#define MBOX_BASE 0x15200000ul

static uint64_t ctrl = AOC_DRAM_BASE + CTRL_OFF;
static uint64_t svc_ctl, svc_tx, svc_rx;

static uint32_t *word_at(uint64_t addr) {
    if (addr < AOC_DRAM_BASE) return 0;
    uint64_t off = (addr - AOC_DRAM_BASE) / 4;
    if (off >= AOC_DRAM_WORDS) return 0;
    return &dram[off];
}

static void set32(uint64_t addr, uint32_t v) { uint32_t *w = word_at(addr); if (w) *w = v; }
static uint32_t get32(uint64_t addr) { uint32_t *w = word_at(addr); return w ? *w : 0; }

// The coprocessor side: it consumes what the loader wrote and answers.
static int coprocessor_answers = 1;
static int coprocessor_replies_hci = 1;
static uint32_t ctl_up_tx, ctl_up_wp, rx_up_tx, rx_up_wp;
static uint32_t ctl_down_rx, tx_down_rx;

static void queue_append(uint64_t svc, uint32_t region_off, const uint8_t *msg, uint32_t len) {
    uint64_t region = svc + 0x24 + region_off;
    uint32_t offset = get32(region + 0x00), size = get32(region + 0x04), slots = get32(region + 0x08);
    uint32_t tx = get32(region + 0x0c);
    uint64_t slot = ctrl + offset + (uint64_t)size * (tx % slots);
    set32(slot, len);
    set32(slot + 4, 0);
    for (uint32_t i = 0; i < len; i += 4) {
        uint32_t w = 0;
        for (unsigned b = 0; b < 4 && i + b < len; b++) w |= (uint32_t)msg[i + b] << (8 * b);
        set32(slot + 8 + i, w);
    }
    set32(region + 0x0c, tx + 1);                      // tx
    set32(region + 0x14, (get32(region + 0x14) + 1) % size);   // wp
}

static void ring_append(uint64_t svc, uint32_t region_off, const uint8_t *data, uint32_t len) {
    uint64_t region = svc + 0x24 + region_off;
    uint32_t offset = get32(region + 0x00), size = get32(region + 0x04);
    uint32_t tx = get32(region + 0x0c), wp = get32(region + 0x14);
    for (uint32_t i = 0; i < len; i++) {
        uint64_t at = ctrl + offset + ((wp + i) % size);
        uint32_t w = get32(at);
        unsigned shift = 8 * ((wp + i) % 4);
        w = (w & ~(0xffu << shift)) | ((uint32_t)data[i] << shift);
        set32(at, w);
    }
    set32(region + 0x0c, tx + len);                  // a ring counts bytes
    set32(region + 0x14, (wp + len) % size);
}

static void coprocessor_ctl(void) {
    uint64_t region = svc_ctl + 0x24 + REGION;            // the down region
    uint32_t offset = get32(region + 0x00), size = get32(region + 0x04), slots = get32(region + 0x08);
    uint32_t tx = get32(region + 0x0c);
    while (ctl_down_rx != tx) {
        uint64_t slot = ctrl + offset + (uint64_t)size * (ctl_down_rx % slots);
        uint32_t len = get32(slot) & 0xffffu;
        uint8_t msg[64];
        for (uint32_t i = 0; i < len && i < sizeof msg; i += 4) {
            uint32_t w = get32(slot + 8 + i);
            for (unsigned b = 0; b < 4 && i + b < len; b++) msg[i + b] = (uint8_t)(w >> (8 * b));
        }
        ctl_down_rx++;
        set32(region + 0x10, ctl_down_rx);
        set32(region + 0x18, (get32(region + 0x18) + 1) % size);
        if (!coprocessor_answers) continue;
        if (msg[0] == 0) {                                 // MsgSync
            uint8_t paused[48];
            memset(paused, 0, sizeof paused);
            paused[0] = 1;
            queue_append(svc_ctl, 0, paused, sizeof paused);
            uint8_t synced[48];
            memset(synced, 0, sizeof synced);
            synced[0] = 3;
            uint32_t tx_ring = RING_SIZE, rx_ring = RING_SIZE, hdr = 30;
            memcpy(synced + 1, &tx_ring, 4);
            memcpy(synced + 5, &rx_ring, 4);
            memcpy(synced + 9, &hdr, 4);
            synced[13] = 1;                                 // the AP header version the HAL uses
            synced[14] = 1;                                 // the coprocessor's header version
            queue_append(svc_ctl, 0, synced, sizeof synced);
        }
    }
}

static void coprocessor_data(void) {
    uint64_t region = svc_tx + 0x24 + REGION;             // the down ring the loader writes
    uint32_t offset = get32(region + 0x00), size = get32(region + 0x04);
    uint32_t tx = get32(region + 0x0c), rx = get32(region + 0x10);
    uint32_t wp = get32(region + 0x14), rp = get32(region + 0x18);
    uint32_t available = (wp > rp) ? wp - rp : (wp < rp ? wp + size - rp : ((tx == rx) ? 0 : size));
    if (!available) return;
    uint8_t buf[512];
    uint32_t n = available < sizeof buf ? available : (uint32_t)sizeof buf;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t at = ctrl + offset + ((rp + i) % size);
        buf[i] = (uint8_t)(get32(at) >> (8 * ((rp + i) % 4)));
    }
    if (n < 23) return;
    // The 17-byte header, then the selector-8 payload: the flag, the H4 type,
    // the command. The whole message is rounded up to a multiple of 32.
    uint32_t payload = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) | ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
    if (payload < 6 || 17 + payload > n) return;
    uint32_t total = (17 + payload + 31u) & ~31u;
    set32(region + 0x10, rx + total);
    set32(region + 0x18, (rp + total) % size);
    if (!coprocessor_replies_hci) return;
    uint32_t selector = (uint32_t)buf[17] | ((uint32_t)buf[18] << 8) | ((uint32_t)buf[19] << 16) | ((uint32_t)buf[20] << 24);
    if (selector != 8) return;
    uint16_t opcode = (uint16_t)buf[23] | ((uint16_t)buf[24] << 8);
    uint8_t event[32];
    unsigned e = 0;
    event[e++] = 0x0e;                                     // Command Complete
    event[e++] = 4;                                        // length
    event[e++] = 1;                                        // commands the controller can take
    event[e++] = (uint8_t)(opcode & 0xff);
    event[e++] = (uint8_t)(opcode >> 8);
    event[e++] = 0x00;                                     // status
    if (opcode == 0x1001) { event[1] = 9; for (unsigned i = 0; i < 4; i++) event[e++] = 0x11; }
    if (opcode == 0xfc79) { event[1] = 6; event[e++] = 0x55; event[e++] = 0x00; }

    uint8_t out[256];
    unsigned o = 0;
    memset(out, 0, sizeof out);
    // The coprocessor's thirty-byte header: the payload size at 16, the
    // sequence at 20, the kind at 28, and the payload at the header's size.
    uint32_t pl = 4 + 2 + e;
    memcpy(out + 16, &pl, 4);
    uint32_t seq = 1;
    memcpy(out + 20, &seq, 4);
    out[28] = 1;
    o = 30;
    uint32_t sel = 8;
    memcpy(out + o, &sel, 4); o += 4;
    out[o++] = 0;                                          // flag
    out[o++] = 0x04;                                       // H4 event
    memcpy(out + o, event, e); o += e;
    ring_append(svc_rx, 0, out, (o + 31u) & ~31u);
}

// ---- the loader's edges ----------------------------------------------------
int probe_read32(uint64_t addr, uint32_t *out) {
    uint32_t *w = word_at(addr);
    if (!w) return 1;
    *out = *w;
    return 0;
}

int probe_write32(uint64_t addr, uint32_t value) {
    if (addr >= MBOX_BASE && addr < MBOX_BASE + 0x20000 && (addr & 0xfff) == 0x20) {
        uint32_t bit = value;
        if (bit & 1u) coprocessor_ctl();
        if (bit & 2u) coprocessor_data();
        return 0;
    }
    uint32_t *w = word_at(addr);
    if (!w) return 1;
    *w = value;
    return 0;
}

uint64_t stage_translate(uint64_t va) { (void)va; return 0; }   // mapped
uint64_t read_counter(void) { static uint64_t c; return c += 24576; }
void cache_flush(uint64_t addr, uint64_t bytes) { (void)addr; (void)bytes; }
void read_cpu_state(uint64_t out[10]) { for (unsigned i = 0; i < 10; i++) out[i] = 0; out[3] = 24576000ul; }
void cache_sync(uint64_t addr, uint64_t bytes) { (void)addr; (void)bytes; }

#include "loader/aoc_efw.c"

// ---- the fixture -----------------------------------------------------------
static void region(uint64_t svc, unsigned dir, uint32_t offset, uint32_t size, uint32_t slots) {
    uint64_t r = svc + 0x24 + dir * REGION;
    set32(r + 0x00, offset);
    set32(r + 0x04, size);
    set32(r + 0x08, slots);
    set32(r + 0x0c, 0);
    set32(r + 0x10, 0);
    set32(r + 0x14, 0);
    set32(r + 0x18, 0);
}

static uint64_t service(unsigned index, const char *name, uint32_t flags) {
    uint64_t svc = ctrl + SVC_OFF + (uint64_t)SVC_SIZE * index;
    for (unsigned i = 0; i < 8; i++) {
        uint32_t w = 0;
        for (unsigned b = 0; b < 4; b++) w |= (uint32_t)(unsigned char)name[i * 4 + b] << (8 * b);
        set32(svc + i * 4, w);
    }
    set32(svc + 0x20, flags);
    return svc;
}

static void build_model(int with_control_block) {
    memset(dram, 0, sizeof dram);
    ctl_up_tx = ctl_up_wp = rx_up_tx = rx_up_wp = 0;
    ctl_down_rx = tx_down_rx = 0;
    if (!with_control_block) return;
    set32(ctrl + 0x00, 0xA0C00A0Cu);      // magic
    set32(ctrl + 0x18, 3);                // services
    set32(ctrl + 0x1c, SVC_SIZE);
    set32(ctrl + 0x20, SVC_OFF);
    // The control service is a queue; the two data services are rings.
    svc_ctl = service(0, "chre_bt_offload_ctl", (0u << 16) | (0u << 19));
    svc_tx = service(1, "chre_bt_offload_data_tx", (1u << 16) | (1u << 19));
    svc_rx = service(2, "chre_bt_offload_data_rx", (1u << 16) | (2u << 19));
    region(svc_ctl, 0, CTL_UP_OFF, QUEUE_SIZE, QUEUE_SLOTS);
    region(svc_ctl, 1, CTL_DOWN_OFF, QUEUE_SIZE, QUEUE_SLOTS);
    // A ring reports one slot and a size in bytes; a queue reports a slot size
    // and a slot count.
    region(svc_tx, 0, TX_UP_OFF, RING_SIZE, 1);
    region(svc_tx, 1, TX_DOWN_OFF, RING_SIZE, 1);
    region(svc_rx, 0, RX_UP_OFF, RING_SIZE, 1);
    region(svc_rx, 1, RX_DOWN_OFF, RING_SIZE, 1);
}

static int has(const char *needle) { return strstr(log_buf, needle) != 0; }

int main(void) {
    build_model(0);
    log_len = 0;
    CHECK(tokay_aoc_efw() == 1);          // no control block in the region
    CHECK(has("no control block"));

    build_model(1);
    log_len = 0;
    coprocessor_answers = 0;
    CHECK(tokay_aoc_efw() == 5);          // MsgSync went out and nothing came back
    coprocessor_answers = 1;

    build_model(1);
    log_len = 0;
    coprocessor_replies_hci = 0;
    int quiet = tokay_aoc_efw();
    CHECK(quiet == 7);                    // the handshake completed, and HCI was not answered
    coprocessor_replies_hci = 1;

    build_model(1);
    log_len = 0;
    int full = tokay_aoc_efw();
    CHECK(full == 8);                     // HCI Reset was answered
    CHECK(has("the controller answered through the coprocessor"));
    if (full != 8) { printf("--- the loader's log ---\n%s\n--- end ---\n", log_buf); }

    if (failures) {
        printf("%d EFW check(s) failed\n", failures);
        return 1;
    }
    printf("EFW client checks passed\n");
    return 0;
}
