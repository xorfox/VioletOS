// Host tests for the Pixel 9 read-only UFS probe's request builder, GPT and A/B
// record parser.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "loader/ufs_gpt.h"
#include "loader/ufs_req.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[i] = v >> (8 * i);
}
static void put64(uint8_t *p, uint64_t v) { put32(p, v); put32(p + 4, v >> 32); }
static void putbe32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[i] = v >> (24 - 8 * i);
}
static void name(uint8_t *entry, const char *s) {
    for (unsigned i = 0; s[i]; i++) put16(entry + 56 + 2 * i, (uint8_t)s[i]);
}
static void entry(uint8_t *raw, uint64_t first, uint64_t last, const char *s) {
    memset(raw, 0, 128);
    raw[0] = 0x55;
    put64(raw + 32, first);
    put64(raw + 40, last);
    name(raw, s);
}
static uint32_t header(uint8_t *block, uint64_t capacity, uint32_t count, uint32_t entries_crc) {
    memset(block, 0, 4096);
    memcpy(block, "EFI PART", 8);
    put32(block + 8, 0x10000);
    put32(block + 12, 92);
    put64(block + 24, 1);
    put64(block + 32, capacity - 1);
    put64(block + 40, 34);
    put64(block + 48, capacity - 34);
    put64(block + 72, 2);
    put32(block + 80, count);
    put32(block + 84, 128);
    put32(block + 88, entries_crc);
    uint32_t crc = ufs_crc32(block, 92);
    put32(block + 16, crc);
    return count;
}

static void test_gpt(void) {
    uint8_t block[4096], entries[4 * 128];
    entry(entries, 40, 99, "misc");
    entry(entries + 128, 100, 199, "boot_a");
    entry(entries + 256, 200, 299, "boot_b");
    entry(entries + 384, 300, 399, "userdata");
    uint32_t count = header(block, 1000, 4, ufs_crc32(entries, sizeof entries));
    CHECK(count == 4);
    uint32_t entries_crc;
    CHECK(ufs_gpt_header(block, 1000, &entries_crc) == 4);
    CHECK(entries_crc == ufs_crc32(entries, sizeof entries));
    CHECK(ufs_gpt_entries_valid(entries, 4, entries_crc, 34, 966));

    struct ufs_partition p;
    CHECK(ufs_gpt_entry(entries + 128, 34, 966, &p) == 1);
    CHECK(p.first_lba == 100 && p.last_lba == 199 && !ufs_strcmp(p.name, "boot_a"));
    uint8_t unused[128] = {0};
    CHECK(ufs_gpt_entry(unused, 34, 966, &p) == 0);
    entry(entries + 384, 90, 399, "userdata");
    CHECK(!ufs_gpt_entries_valid(entries, 4, entries_crc, 34, 966));
    entry(entries + 384, 300, 399, "userdata");
    block[20] ^= 1;
    CHECK(!ufs_gpt_header(block, 1000, &entries_crc));
}

static void test_control(void) {
    uint8_t raw[32] = {0};
    raw[0] = '_'; raw[1] = 'a';
    memcpy(raw + 4, "BCAB", 4);
    raw[8] = 1;
    raw[9] = 2;
    put16(raw + 12, 0x1000); // A: priority 1, no tries, not successful
    put16(raw + 14, 0x1e02); // B: priority 15, 6 tries left after one spent
    put32(raw + 28, ufs_crc32(raw, 28));
    CHECK(ufs_control_valid(raw));
    CHECK(ufs_control_slot(raw, 0) == 0x1000);
    CHECK(ufs_control_slot(raw, 1) == 0x1e02);
    raw[30] ^= 1;
    CHECK(!ufs_control_valid(raw));
}

static void test_avb_ab(void) {
    uint8_t raw[32] = {0};
    raw[1] = 'A'; raw[2] = 'B'; raw[3] = '0';
    raw[4] = 1;
    raw[8] = 0;  // A unbootable
    raw[12] = 15; raw[13] = 2; raw[14] = 1; // B priority 15, two tries, proven
    putbe32(raw + 28, ufs_crc32(raw, 28));
    CHECK(ufs_avb_ab_valid(raw));
    CHECK(ufs_avb_priority(raw, 0) == 0 && ufs_avb_tries(raw, 0) == 0 && !ufs_avb_successful(raw, 0));
    CHECK(ufs_avb_priority(raw, 1) == 15 && ufs_avb_tries(raw, 1) == 2 && ufs_avb_successful(raw, 1) == 1);
    raw[13]--;
    CHECK(!ufs_avb_ab_valid(raw));
}

static void test_request(void) {
    // The register map the probe's findings depend on.
    CHECK(UFS_REG_UTRLDBR == 0x58 && UFS_REG_UTRLCLR == 0x5c && UFS_REG_UTRLRSR == 0x60);
    CHECK(UFS_REG_HCS == 0x30 && UFS_REG_IS == 0x20 && UFS_REG_UECPA == 0x38);
    CHECK(UFS_VENDOR_UTR_NEXUS_TYPE == 0x40 && UFS_VENDOR_UTM_NEXUS_TYPE == 0x44);
    CHECK(UFS_VENDOR_CLKSTOP_CTRL == 0xb0 && UFS_VENDOR_FORCE_HCS == 0xb4);
    CHECK(UFS_IS_TRANSFER_COMPL == 0x1 && UFS_IS_UIC_CMD_COMPL == 0x400 && UFS_IER_STOCK == 0x70a85);

    // Dword units, which the device tree's fixed-prdt-req_list-ocs selects: the
    // stock layout, and the compact one the bootloader left in its last
    // descriptor (32 bytes of response at offset 8 dwords, no PRDT).
    CHECK(ufs_trd_dw6(512, 512, 0) == 0x00800080);
    CHECK(ufs_trd_dw6(32, 32, 0) == 0x00080008);
    CHECK(ufs_trd_dw7(1024, 1, 0) == 0x01000001);
    CHECK(ufs_trd_dw7(64, 2, 0) == 0x00100002);
    CHECK(ufs_trd_dw7(1024, 0, 0) == 0);
    // The Exynos byte-granularity form, kept only for the comparison step.
    CHECK(ufs_trd_dw6(512, 512, 1) == 0x02000200);
    CHECK(ufs_trd_dw7(1024, 1, 1) == 0x04000010);

    struct ufs_request r = {.ucd = 0xf8d2d380ull, .scsi = 1, .direction = UFS_UTR_DIR_FROM_DEVICE,
                            .response_offset = 512, .response_length = 512, .prdt_offset = 1024,
                            .prdt_entries = 1};
    uint32_t dw[UFS_UTRD_DWORDS];
    ufs_trd_fill(dw, &r);
    CHECK(dw[0] == 0x15000000); // SCSI, device to host, interrupt; DW0 carries no status
    CHECK(dw[1] == 0 && dw[3] == 0);
    CHECK(ufs_trd_ocs(dw[2]) == UFS_OCS_INVALID);
    CHECK(dw[4] == 0xf8d2d380 && dw[5] == 0);
    CHECK(dw[6] == 0x00800080 && dw[7] == 0x01000001);

    // A SCSI command without data is the bootloader's own descriptor header.
    r.direction = UFS_UTR_DIR_NONE;
    r.response_offset = 32;
    r.response_length = 32;
    r.prdt_entries = 0;
    ufs_trd_fill(dw, &r);
    CHECK(dw[0] == 0x11000000 && dw[6] == 0x00080008 && dw[7] == 0);

    // A NOP OUT is device management: no command type, no data, no PRDT.
    r.scsi = 0;
    ufs_trd_fill(dw, &r);
    CHECK(dw[0] == 0x01000000 && dw[7] == 0);
    CHECK(ufs_trd_ocs(0x8) == 0x8 && ufs_trd_ocs(0xfffffff0) == 0);

    uint8_t upiu[UFS_UPIU_BYTES];
    static const uint8_t inquiry[16] = {0x12, 0, 0, 0, 36};
    ufs_upiu_scsi(upiu, 7, UFS_UPIU_FLAG_READ, 0, 36, inquiry);
    CHECK(upiu[0] == UFS_UPIU_COMMAND && upiu[1] == 0x20 && upiu[2] == 0 && upiu[3] == 7);
    CHECK(upiu[4] == 0 && upiu[11] == 0); // SCSI command set type, no EHS or data segment
    CHECK(upiu[12] == 0 && upiu[13] == 0 && upiu[14] == 0 && upiu[15] == 36);
    CHECK(upiu[16] == 0x12 && upiu[20] == 36 && upiu[31] == 0);
    ufs_upiu_nop(upiu, 3);
    for (unsigned i = 0; i < UFS_UPIU_BYTES; i++)
        CHECK(upiu[i] == (i == 3 ? 3 : 0));

    uint8_t rsp[UFS_UPIU_BYTES] = {0};
    uint32_t residual = 1;
    uint8_t status = 1;
    rsp[0] = UFS_UPIU_RESPONSE;
    rsp[3] = 5;
    CHECK(ufs_response_ok(rsp, UFS_UPIU_RESPONSE, 5, &residual, &status));
    CHECK(status == 0 && residual == 0);
    CHECK(!ufs_response_ok(rsp, UFS_UPIU_RESPONSE, 6, &residual, &status));
    rsp[7] = 0x02; // CHECK CONDITION
    CHECK(!ufs_response_ok(rsp, UFS_UPIU_RESPONSE, 5, &residual, &status) && status == 2);
    rsp[7] = 0;
    rsp[15] = 4; // four bytes the device did not transfer
    CHECK(!ufs_response_ok(rsp, UFS_UPIU_RESPONSE, 5, &residual, &status) && residual == 4);
    rsp[15] = 0;
    rsp[0] = UFS_UPIU_NOP_IN;
    CHECK(!ufs_response_ok(rsp, UFS_UPIU_RESPONSE, 5, &residual, &status));
    CHECK(ufs_response_ok(rsp, UFS_UPIU_NOP_IN, 5, &residual, &status));

    // The bootloader's handoff, 0xfffffffe: slot 0's bit clear, the rest set.
    CHECK(ufs_nexus_xfer(0xfffffffe, 0, 1) == 0xffffffff);
    CHECK(ufs_nexus_xfer(0xfffffffe, 0, 0) == 0xfffffffe);
    CHECK(ufs_nexus_xfer(0xffffffff, 5, 0) == 0xffffffdf);
    CHECK(ufs_nexus_xfer(0x00000000, 31, 1) == 0x80000000);
    CHECK(ufs_nexus_xfer(0xfffffffe, 32, 1) == 0xfffffffe);

    // Only a NOP or a no-data SCSI command that reads or flushes is replayed.
    CHECK(ufs_replay_safe(UFS_UPIU_NOP_OUT, 0, 0));
    CHECK(ufs_replay_safe(UFS_UPIU_COMMAND, 0x00, 0)); // TEST UNIT READY
    CHECK(ufs_replay_safe(UFS_UPIU_COMMAND, 0x28, 0)); // READ(10) without data
    CHECK(ufs_replay_safe(UFS_UPIU_COMMAND, 0x35, 0)); // SYNCHRONIZE CACHE(10)
    CHECK(!ufs_replay_safe(UFS_UPIU_COMMAND, 0x2a, 0)); // WRITE(10)
    CHECK(!ufs_replay_safe(UFS_UPIU_COMMAND, 0x04, 0)); // FORMAT UNIT
    CHECK(!ufs_replay_safe(UFS_UPIU_COMMAND, 0x1b, 0)); // START STOP UNIT
    CHECK(!ufs_replay_safe(UFS_UPIU_COMMAND, 0x42, 0)); // UNMAP
    CHECK(!ufs_replay_safe(UFS_UPIU_COMMAND, 0x28, 4096)); // a request that moves data
    CHECK(!ufs_replay_safe(UFS_UPIU_RESPONSE, 0x00, 0)); // not a request at all
}

int main(void) {
    test_request();
    test_gpt();
    test_control();
    test_avb_ab();
    if (failures) return 1;
    puts("tokay UFS probe: request descriptors, UPIUs, nexus mask, GPT and Android A/B record: ok");
    return 0;
}
