// Host model for the tokay probe's generic DWC3 endpoint-0 path.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;

#include "loader/plog.h"

#define FAKE_BASE 0x11210000ul
#define FAKE_S2MPU 0x11070000ul
#define REG_BYTES 0x10000u
static u32 regs[REG_BYTES / 4];
static u32 s2mpu_regs[0x100 / 4];
static u32 command_result[2], taken[2];
static u32 event_count;

static int fake_register(u64 address, u32 *offset) {
    if (address < FAKE_BASE || address + 4 > FAKE_BASE + REG_BYTES || (address & 3)) return -1;
    *offset = (u32)(address - FAKE_BASE);
    return 0;
}

static int fake_command(u32 offset) {
    return offset >= 0xc80cu && offset < 0xc80cu + 0x20u && !((offset - 0xc80cu) & 0xfu);
}

int probe_write32(u64 address, u32 value) {
    u32 offset;
    if (address >= FAKE_S2MPU && address + 4 <= FAKE_S2MPU + sizeof(s2mpu_regs) && !(address & 3)) {
        s2mpu_regs[(address - FAKE_S2MPU) / 4] = value;
        return 0;
    }
    if (fake_register(address, &offset)) return 1;
    regs[offset / 4] = value;
    if (offset == 0xc40cu) {
        u32 ack = value & 0xffffu;
        event_count = ack > event_count ? 0 : event_count - ack;
    }
    if (fake_command(offset)) {
        u32 ep = (offset - 0xc80cu) >> 4, command = value & 0xfu;
        if (command == 6) {
            if (taken[ep]) command_result[ep] = 1u << 12;
            else {
                taken[ep] = 1;
                command_result[ep] = ep << 16;
            }
        } else {
            if (command == 8) taken[ep] = 0;
            command_result[ep] = 0;
        }
    }
    return 0;
}

int probe_read32(u64 address, u32 *out) {
    u32 offset;
    if (address >= FAKE_S2MPU && address + 4 <= FAKE_S2MPU + sizeof(s2mpu_regs) && !(address & 3)) {
        *out = s2mpu_regs[(address - FAKE_S2MPU) / 4];
        return 0;
    }
    if (fake_register(address, &offset)) return 1;
    if (fake_command(offset)) *out = command_result[(offset - 0xc80cu) >> 4];
    else if (offset == 0xc40cu) *out = event_count;
    else if (offset == 0xc70cu) *out = 1u << 22; // controller halted
    else if (offset == 0xc704u) *out = regs[offset / 4] & ~(1u << 30); // reset completes
    else *out = regs[offset / 4];
    return 0;
}

void read_cpu_state(u64 out[10]) {
    for (u32 i = 0; i < 10; i++) out[i] = 0;
    out[3] = 1; // one counter tick is enough for the fake 100 us delay
}

u64 read_counter(void) {
    static u64 now;
    return now++;
}

void cache_sync(u64 address, u64 bytes) { (void)address; (void)bytes; }

#define TOKAY_USB_HOST_TEST 1
#include "loader/usb.c"

static void init(void) {
    memset(regs, 0, sizeof(regs));
    memset(s2mpu_regs, 0, sizeof(s2mpu_regs));
    memset(command_result, 0, sizeof(command_result));
    memset(taken, 0, sizeof(taken));
    event_count = 0;
    static struct plog log;
    memset(&log, 0, sizeof(log));
    for (u32 i = 0; i < 600; i++) log.keep[i] = (char)('a' + i % 26);
    log.kept = 600;
    int rc = tokay_usb_init(FAKE_BASE, FAKE_S2MPU, &log);
    if (rc) fprintf(stderr, "usb init rc=%d command_error=%#x active=%u,%u\n", rc,
                    usb_command_error, usb_active[0], usb_active[1]);
    assert(rc == 0);
    assert(usb_ready == 1);
    assert(s2mpu_regs[0x54 / 4] == 0xff);
    assert(usb_active[0] == 1 && taken[0] == 1);
    assert((regs[USB_DCTL / 4] & (1u << 31)) != 0);
    assert(regs[USB_GEVNTSIZ / 4] == sizeof(usb_events));
}

static void setup(u8 bm, u8 request, uint16_t value, uint16_t length) {
    usb_ep0_state = 0;
    usb_active[0] = usb_active[1] = taken[0] = taken[1] = 0;
    memset(usb_ep0.setup, 0, sizeof(usb_ep0.setup));
    usb_ep0.setup[0] = bm;
    usb_ep0.setup[1] = request;
    usb_ep0.setup[2] = (u8)value;
    usb_ep0.setup[3] = (u8)(value >> 8);
    usb_ep0.setup[6] = (u8)length;
    usb_ep0.setup[7] = (u8)(length >> 8);
}

static void test_descriptors(void) {
    setup(0x80, 6, 0x0100, 18);
    usb_handle_setup();
    assert(usb_ep0_state == 1 && usb_tx_len == 18 && usb_active[1]);
    assert(!memcmp(usb_ep0.data, usb_device_descriptor, 18));
    assert(usb_ep0.data[8] == 0x09 && usb_ep0.data[9] == 0x12);
    assert(usb_ep0.data[10] == 0x02 && usb_ep0.data[11] == 0x00);

    setup(0x80, 6, 0x0200, 9);
    usb_handle_setup();
    assert(usb_tx_len == 9);
    assert(!memcmp(usb_ep0.data, usb_config_descriptor, 9));

    setup(0x80, 6, 0x0302, 64);
    usb_handle_setup();
    assert(usb_tx_len == 2 + 2 * strlen("VioletOS Tokay Probe"));
    assert(usb_ep0.data[2] == 'V' && usb_ep0.data[3] == 0);
}

static void test_log_pages(void) {
    setup(0xc0, 0x52, 0, 64);
    usb_handle_setup();
    assert(usb_tx_len == 64 && usb_active[1]);
    assert(!memcmp(usb_ep0.data, usb_log->keep, 64));
    assert(usb_needs_empty(usb_tx_len, 64) == 0); // a full request has no ZLP

    setup(0xc0, 0x52, 1, 64);
    usb_handle_setup();
    assert(usb_tx_len == 64);
    assert(!memcmp(usb_ep0.data, usb_log->keep + 256, 64));

    setup(0xc0, 0x52, 2, 3584);
    usb_handle_setup();
    assert(usb_tx_len == 88);
    assert(!memcmp(usb_ep0.data, usb_log->keep + 512, 88));
    assert(usb_needs_empty(64, 128) == 1); // short, packet-aligned answer needs a ZLP

    setup(0xc0, 0x52, 3, 64);
    usb_handle_setup();
    assert(usb_tx_len == 0 && usb_ep0_state == 1);
}

static void test_standard_control(void) {
    setup(0x00, 5, 7, 0);
    usb_handle_setup();
    assert(usb_ep0_state == 2 && usb_tx_len == 0);
    assert(((regs[USB_DCFG / 4] >> 3) & 0x7f) == 7);

    setup(0x00, 9, 1, 0);
    usb_handle_setup();
    assert(usb_ep0_state == 2 && usb_configured == 1);

    setup(0x80, 0, 0, 2);
    usb_handle_setup();
    assert(usb_tx_len == 2 && usb_ep0.data[0] == 1 && usb_ep0.data[1] == 0);

    setup(0xc0, 0x40, 0, 0); // host writes are not implemented
    usb_handle_setup();
    assert(usb_ep0_state == 0 && usb_active[0]);
}

static void test_setup_event(void) {
    setup(0xc0, 0x52, 2, 16);
    usb_active[0] = taken[0] = 1; // the SETUP TRB is active until its completion event
    usb_events[0] = 1u << 6; // EP0 OUT, XferComplete
    event_count = 4;
    tokay_usb_poll();
    assert(event_count == 0);
    assert(usb_ep0_state == 1 && usb_tx_len == 16 && usb_active[1]);
    assert(!memcmp(usb_ep0.data, usb_log->keep + 512, 16));
}

int main(void) {
    // Synopsys DWC3 absolute offsets; deliberately not derived from USB_REG.
    assert(USB_GCTL == 0xc110);
    assert(USB_GEVNTCOUNT == 0xc40c);
    assert(USB_DCFG == 0xc700);
    assert(USB_DCTL == 0xc704);
    assert(USB_DSTS == 0xc70c);
    assert(USB_DEPCMD(0) == 0xc80c);
    init();
    test_descriptors();
    init();
    test_log_pages();
    init();
    test_standard_control();
    init();
    test_setup_event();
    puts("tokay USB host model: all tests passed");
    return 0;
}
