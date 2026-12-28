// CRC-checked GPT and Android bootloader_control parsing for the Tokay UFS
// read-only probe. No hardware access; the host test includes this file.
#ifndef TOKAY_UFS_GPT_H
#define TOKAY_UFS_GPT_H

#include <stdint.h>
#include <stddef.h>

#define UFS_GPT_BLOCK 4096u
#define UFS_GPT_ENTRY_SIZE 128u
#define UFS_GPT_MAX_ENTRIES 128u
#define UFS_CONTROL_LEN 32u

struct ufs_partition {
    uint64_t first_lba, last_lba;
    char name[37];
};

static uint16_t ufs_le16(const uint8_t *p) {
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}
static uint32_t ufs_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint32_t ufs_be32(const uint8_t *p) {
    return (uint32_t)p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24;
}
static uint64_t ufs_le64(const uint8_t *p) {
    return (uint64_t)ufs_le32(p) | (uint64_t)ufs_le32(p + 4) << 32;
}
static int ufs_memcmp(const void *a, const void *b, size_t len) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < len; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
static int ufs_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}
static uint32_t ufs_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0u - (crc & 1) & 0xedb88320u);
    }
    return ~crc;
}

// Return the number of entries, or 0 for an invalid header. The entry array's
// CRC is checked separately once exactly count * 128 bytes have been read.
static uint32_t ufs_gpt_header(const uint8_t *block, uint64_t capacity_lbas,
                               uint32_t *entries_crc) {
    uint8_t copy[512];
    if (capacity_lbas < 4 || ufs_memcmp(block, "EFI PART", 8) || ufs_le32(block + 8) != 0x10000)
        return 0;
    uint32_t header_size = ufs_le32(block + 12);
    if (header_size < 92 || header_size > sizeof(copy) || ufs_le64(block + 24) != 1 ||
        ufs_le64(block + 32) != capacity_lbas - 1 || ufs_le64(block + 72) != 2 ||
        ufs_le32(block + 84) != UFS_GPT_ENTRY_SIZE)
        return 0;
    uint32_t count = ufs_le32(block + 80);
    if (!count || count > UFS_GPT_MAX_ENTRIES || ufs_le64(block + 40) < 2 + (count + 31) / 32 ||
        ufs_le64(block + 48) >= capacity_lbas - 1)
        return 0;
    memcpy(copy, block, header_size);
    uint32_t expected = ufs_le32(copy + 16);
    memset(copy + 16, 0, 4);
    if (ufs_crc32(copy, header_size) != expected)
        return 0;
    *entries_crc = ufs_le32(block + 88);
    return count;
}

// Return 1 for a populated entry, 0 for an unused one, and -1 for an entry
// outside the GPT's usable range or one that wraps around.
static int ufs_gpt_entry(const uint8_t *raw, uint64_t first_usable, uint64_t last_usable,
                         struct ufs_partition *out) {
    static const uint8_t zero[16];
    if (!ufs_memcmp(raw, zero, sizeof zero))
        return 0;
    uint64_t first = ufs_le64(raw + 32), last = ufs_le64(raw + 40);
    if (first < first_usable || last < first || last > last_usable)
        return -1;
    out->first_lba = first;
    out->last_lba = last;
    for (unsigned i = 0; i < 36; i++) {
        uint16_t c = ufs_le16(raw + 56 + 2 * i);
        out->name[i] = !c ? '\0' : c < 0x80 ? (char)c : '?';
        if (!c) {
            for (unsigned j = i + 1; j < 36; j++)
                if (ufs_le16(raw + 56 + 2 * j)) return -1;
            break;
        }
    }
    out->name[36] = '\0';
    return 1;
}

static int ufs_gpt_entries_valid(const uint8_t *entries, uint32_t count, uint32_t expected_crc,
                                 uint64_t first_usable, uint64_t last_usable) {
    if (ufs_crc32(entries, count * UFS_GPT_ENTRY_SIZE) != expected_crc)
        return 0;
    uint64_t previous_last = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct ufs_partition p;
        int present = ufs_gpt_entry(entries + i * UFS_GPT_ENTRY_SIZE, first_usable, last_usable, &p);
        if (present < 0 || (present > 0 && p.first_lba <= previous_last))
            return 0;
        if (present > 0)
            previous_last = p.last_lba;
    }
    return 1;
}

static int ufs_control_valid(const uint8_t *raw) {
    static const uint8_t magic[4] = {0x42, 0x43, 0x41, 0x42}; // BCAB little endian
    return !ufs_memcmp(raw + 4, magic, 4) && raw[8] == 1 && (raw[9] & 7) == 2 &&
           ufs_crc32(raw, 28) == ufs_le32(raw + 28);
}

static uint16_t ufs_control_slot(const uint8_t *raw, unsigned slot) {
    return slot < 2 ? ufs_le16(raw + 12 + 2 * slot) : 0;
}

// AVB's 32-byte A/B metadata (libavb_ab/avb_ab_flow.h), stored in network
// byte order. Unlike BCAB, each slot has independent priority/tries/success
// bytes and the CRC is big endian.
static int ufs_avb_ab_valid(const uint8_t *raw) {
    static const uint8_t magic[4] = {0, 'A', 'B', '0'};
    return !ufs_memcmp(raw, magic, 4) && raw[4] == 1 && raw[5] == 0 &&
           ufs_be32(raw + 28) == ufs_crc32(raw, 28);
}
static uint8_t ufs_avb_priority(const uint8_t *raw, unsigned slot) { return raw[8 + 4 * slot]; }
static uint8_t ufs_avb_tries(const uint8_t *raw, unsigned slot) { return raw[9 + 4 * slot]; }
static uint8_t ufs_avb_successful(const uint8_t *raw, unsigned slot) { return raw[10 + 4 * slot]; }

#endif
