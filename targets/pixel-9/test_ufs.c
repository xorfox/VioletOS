// Host tests for the Pixel 9 read-only UFS probe's GPT and A/B record parser.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "loader/ufs_gpt.h"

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

int main(void) {
    test_gpt();
    test_control();
    test_avb_ab();
    if (failures) return 1;
    puts("tokay UFS parser: GPT, CRCs, partition names and Android A/B record: ok");
    return 0;
}
