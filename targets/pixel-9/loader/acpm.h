// Minimal polled ACPM MFD client for the standalone Touch probe. The queue
// layout and commands follow Google's acpm_ipc.c and acpm_mfd.c. Every access
// is guarded so a bad handoff is reported instead of crashing the loader.
#if defined(TOKAY_TOUCH_READ_RAILS) || defined(TOKAY_TOUCH_ENABLE_RAILS)

#define ACPM_SRAM 0x15700000ul
#define ACPM_SRAM_SIZE 0x58000ul
#define ACPM_INITDATA 0xa000ul
#define ACPM_MAILBOX 0x15110000ul
#define ACPM_AP_INTCR 0x24ul
#define ACPM_APM_INTGR 0x40ul
#define ACPM_MFD_CHANNEL 2u
#define ACPM_IPC_DESC_BYTES 72u
#define ACPM_MFD_TYPE_PMIC 1u
#define ACPM_FUNC_READ 0u
#define ACPM_FUNC_UPDATE 2u

struct acpm_queue {
    u64 tx_rear, tx_front, tx_base;
    u64 rx_rear, rx_front, rx_base;
    u32 len, size;
};

static int acpm_word(u64 address, u32 *value) {
    return probe_read32(address, value);
}

static int acpm_channel(struct acpm_queue *q) {
    u32 channels, count, desc, id, type;
    u32 tx_rear, tx_front, tx_base, rx_rear, rx_front, rx_base;
    if (acpm_word(ACPM_SRAM + ACPM_INITDATA + 8, &channels) ||
        acpm_word(ACPM_SRAM + ACPM_INITDATA + 24, &count) ||
        count <= ACPM_MFD_CHANNEL || count > 32 || channels > ACPM_SRAM_SIZE - 3 * ACPM_IPC_DESC_BYTES)
        return 1;
    desc = channels + ACPM_MFD_CHANNEL * ACPM_IPC_DESC_BYTES;
    if (acpm_word(ACPM_SRAM + desc, &id) || id != ACPM_MFD_CHANNEL ||
        acpm_word(ACPM_SRAM + desc + 12, &type) || type != 1 ||
        acpm_word(ACPM_SRAM + desc + 16, &tx_rear) ||
        acpm_word(ACPM_SRAM + desc + 20, &tx_front) ||
        acpm_word(ACPM_SRAM + desc + 24, &tx_base) ||
        acpm_word(ACPM_SRAM + desc + 40, &rx_rear) ||
        acpm_word(ACPM_SRAM + desc + 44, &rx_front) ||
        acpm_word(ACPM_SRAM + desc + 48, &rx_base) ||
        acpm_word(ACPM_SRAM + desc + 52, &q->len) ||
        acpm_word(ACPM_SRAM + desc + 56, &q->size))
        return 2;
    if (q->len < 3 || q->len > 1024 || q->size < 16 || q->size > 64 || (q->size & 3) ||
        tx_base > ACPM_SRAM_SIZE || rx_base > ACPM_SRAM_SIZE ||
        q->len * q->size > ACPM_SRAM_SIZE - tx_base ||
        q->len * q->size > ACPM_SRAM_SIZE - rx_base ||
        tx_rear >= ACPM_SRAM_SIZE || tx_front >= ACPM_SRAM_SIZE ||
        rx_rear >= ACPM_SRAM_SIZE || rx_front >= ACPM_SRAM_SIZE)
        return 3;
    q->tx_rear = ACPM_SRAM + tx_rear;
    q->tx_front = ACPM_SRAM + tx_front;
    q->tx_base = ACPM_SRAM + tx_base;
    q->rx_rear = ACPM_SRAM + rx_rear;
    q->rx_front = ACPM_SRAM + rx_front;
    q->rx_base = ACPM_SRAM + rx_base;
    return 0;
}

static int acpm_response(const struct acpm_queue *q, u32 sequence, u32 response[4]) {
    u64 state[10], hz, until;
    read_cpu_state(state);
    hz = state[3] ? state[3] : 24576000ul;
    until = read_counter() + hz / 5; // 200 ms, bounded without interrupts.
    for (;;) {
        u32 front, rear;
        if (acpm_word(q->rx_front, &front) || acpm_word(q->rx_rear, &rear) ||
            front >= q->len || rear >= q->len)
            return 10;
        while (rear != front) {
            u32 first;
            u64 at = q->rx_base + (u64)q->size * rear;
            if (acpm_word(at, &first)) return 11;
            if (((first >> 16) & 0x3f) == sequence) {
                for (u32 i = 0; i < 4; i++)
                    if (acpm_word(at + i * 4, &response[i])) return 12;
                if (probe_write32(q->rx_rear, front) ||
                    probe_write32(ACPM_MAILBOX + ACPM_AP_INTCR, 1u << ACPM_MFD_CHANNEL))
                    return 13;
                return 0;
            }
            rear = (rear + 1) % q->len;
        }
        if (probe_write32(q->rx_rear, front)) return 14;
        if (read_counter() >= until) return 15;
        delay_ms(1);
    }
}

static int acpm_mfd_command(u32 function, u32 reg, u32 value, u32 mask, u32 response[4]) {
    static u32 last_sequence;
    struct acpm_queue q;
    u32 command[4] = {0, 0, 0, 0};
    u32 tx_front, tx_rear, rx_front, next, sequence;
    int layout = acpm_channel(&q);
    if (layout) return 20 + layout;

    // Retire stale replies before matching the new sequence number.
    if (acpm_word(q.rx_front, &rx_front) || rx_front >= q.len ||
        probe_write32(q.rx_rear, rx_front)) return 30;
    if (acpm_word(q.tx_front, &tx_front) || acpm_word(q.tx_rear, &tx_rear) ||
        acpm_word(q.rx_front, &rx_front) || tx_front >= q.len || tx_rear >= q.len || rx_front >= q.len)
        return 31;
    if (((tx_front + 2) % q.len) == rx_front) return 32;
    next = (tx_front + 1) % q.len;
    if (next == tx_rear) return 33;

    last_sequence = last_sequence % 63 + 1;
    sequence = last_sequence;
    command[0] = (ACPM_MFD_TYPE_PMIC << 8) | reg | (sequence << 16);
    command[1] = function | (value << 8) | (mask << 16);
    for (u32 i = 0; i < q.size / 4; i++) {
        u32 word = i < 4 ? command[i] : 0;
        if (probe_write32(q.tx_base + (u64)q.size * tx_front + i * 4, word)) return 34;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (probe_write32(q.tx_front, next) ||
        probe_write32(ACPM_MAILBOX + ACPM_APM_INTGR, 1u << ACPM_MFD_CHANNEL))
        return 35;
    return acpm_response(&q, sequence, response);
}

static int acpm_pmic_read(u32 reg, u32 *value) {
    u32 response[4];
    int result = acpm_mfd_command(ACPM_FUNC_READ, reg, 0, 0, response);
    if (result) return result;
    if ((response[1] >> 24) & 0xff) return 40 + ((response[1] >> 24) & 0xff);
    *value = (response[1] >> 8) & 0xff;
    return 0;
}

#ifdef TOKAY_TOUCH_ENABLE_RAILS
static int acpm_pmic_update(u32 reg, u32 value, u32 mask) {
    u32 response[4];
    int result = acpm_mfd_command(ACPM_FUNC_UPDATE, reg, value, mask, response);
    if (result) return result;
    if ((response[1] >> 24) & 0xff) return 40 + ((response[1] >> 24) & 0xff);
    return 0;
}
#endif

static int tokay_touch_rails(void) {
    u32 ldo4, ldo25;
    int result = acpm_pmic_read(0x2e, &ldo4);
    if (!result) result = acpm_pmic_read(0x43, &ldo25);
    if (result) {
        out_kv("touch: ACPM rail read failed ", (u32)result);
        return 0;
    }
    out_kv2("touch: LDO4 before ", ldo4, " LDO25 ", ldo25);
#ifdef TOKAY_TOUCH_ENABLE_RAILS
    // Enable-mask bits 7:6 select SEC_OPMODE_ON (3). Keep the voltage selector
    // in bits 5:0 unchanged, exactly like s2m_enable()/FUNC_UPDATE.
    if ((ldo4 & 0xc0) != 0xc0 && (result = acpm_pmic_update(0x2e, 0xc0, 0xc0))) goto enable_failed;
    if ((ldo25 & 0xc0) != 0xc0 && (result = acpm_pmic_update(0x43, 0xc0, 0xc0))) goto enable_failed;
    result = acpm_pmic_read(0x2e, &ldo4);
    if (!result) result = acpm_pmic_read(0x43, &ldo25);
    if (result) {
enable_failed:
        out_kv("touch: ACPM rail enable failed ", (u32)result);
        return 0;
    }
    out_kv2("touch: LDO4 after ", ldo4, " LDO25 ", ldo25);
    if ((ldo4 & 0xc0) != 0xc0 || (ldo25 & 0xc0) != 0xc0) return 0;
    delay_ms(200); // synaptics,power-delay-ms
#endif
    return 1;
}

#endif
