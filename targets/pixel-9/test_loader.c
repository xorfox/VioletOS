// Host test for the Pixel 9 probe loader's two hardware-free parts: the
// ramoops console writer (loader/plog.h) and the device tree report
// (loader/fdt.h). Run by `make test-unit`; alone:
//   cc -std=c11 -Wall -Wextra -Werror -O2 targets/pixel-9/test_loader.c -o /tmp/tokay-loader && /tmp/tokay-loader
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loader/plog.h"

static char text[1 << 16];
static size_t text_len;
static void out_char(char c) { if (text_len + 1 < sizeof text) text[text_len++] = c, text[text_len] = 0; }

#include "loader/fdt.h"
#include "loader/layout.h"
#include "loader/text.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// ---- plog ------------------------------------------------------------------

static void test_plog(void) {
    static struct plog l;
    static uint8_t zone[PLOG_HEADER + 8];
    memset(&l, 0, sizeof l);
    memset(zone, 0xee, sizeof zone);

    // Bytes logged before a zone exists are kept and copied in on attach.
    plog_char(&l, 'a'); plog_char(&l, 'b');
    CHECK(!plog_attach(&l, zone, PLOG_HEADER));            // no room for a byte
    CHECK(plog_attach(&l, zone, sizeof zone));
    CHECK(le32(zone) == PLOG_SIG);
    CHECK(le32(zone + 4) == 2 && le32(zone + 8) == 2);     // start == size while not wrapped
    CHECK(!memcmp(zone + PLOG_HEADER, "ab", 2));

    // Linux accepts a zone when size != 0, size <= capacity and start <= size.
    for (const char *p = "cdefgh"; *p; p++) plog_char(&l, *p);
    CHECK(le32(zone + 8) == 8 && le32(zone + 4) == 0);     // exactly full: oldest byte is at 0
    CHECK(!memcmp(zone + PLOG_HEADER, "abcdefgh", 8));

    // Wrapped: size stays at the capacity and start names the oldest byte.
    plog_char(&l, 'i'); plog_char(&l, 'j');
    CHECK(le32(zone + 8) == 8 && le32(zone + 4) == 2);
    CHECK(!memcmp(zone + PLOG_HEADER, "ijcdefgh", 8));
    CHECK(l.total == 10 && l.kept == 10);

    // Moving to another zone replays the kept bytes from the start.
    static uint8_t big[PLOG_HEADER + 64];
    CHECK(plog_attach(&l, big, sizeof big));
    CHECK(le32(big + 8) == 10 && !memcmp(big + PLOG_HEADER, "abcdefghij", 10));

    // The kept copy stops at its size; the zone and the count go on.
    for (uint32_t i = 0; i < PLOG_KEEP_BYTES + 5; i++) plog_char(&l, 'x');
    CHECK(l.kept == PLOG_KEEP_BYTES && l.total == 10 + PLOG_KEEP_BYTES + 5);
    plog_detach(&l);
    uint32_t before = le32(big + 4);
    plog_char(&l, 'y');
    CHECK(le32(big + 4) == before);
}

static void test_plog_continue(void) {
    static uint8_t zone[PLOG_HEADER + 8];
    static struct plog writer, reader;

    // A normal, unwrapped header resumes at its size and keeps the old bytes.
    memset(&writer, 0, sizeof writer);
    memset(zone, 0, sizeof zone);
    CHECK(plog_attach(&writer, zone, sizeof zone));
    for (const char *p = "abc"; *p; p++) plog_char(&writer, *p);
    memset(&reader, 0, sizeof reader);
    CHECK(plog_continue(&reader, zone, sizeof zone));
    CHECK(reader.pos == 3 && reader.filled == 3 && reader.total == 3 && reader.kept == 3);
    CHECK(!memcmp(reader.keep, "abc", 3));
    plog_char(&reader, 'd');
    CHECK(le32(zone + 4) == 4 && le32(zone + 8) == 4);
    CHECK(!memcmp(zone + PLOG_HEADER, "abcd", 4));

    // A wrapped header resumes at its oldest byte and replays chronologically.
    memset(&writer, 0, sizeof writer);
    CHECK(plog_attach(&writer, zone, PLOG_HEADER + 4));
    for (const char *p = "abcdef"; *p; p++) plog_char(&writer, *p);
    CHECK(!memcmp(zone + PLOG_HEADER, "efcd", 4));
    memset(&reader, 0, sizeof reader);
    CHECK(plog_continue(&reader, zone, PLOG_HEADER + 4));
    CHECK(reader.pos == 2 && reader.filled == 4 && reader.total == 4 && reader.kept == 4);
    CHECK(!memcmp(reader.keep, "cdef", 4));
    plog_char(&reader, 'g');
    CHECK(le32(zone + 4) == 3 && le32(zone + 8) == 4);
    CHECK(!memcmp(zone + PLOG_HEADER, "efgd", 4));

    // Invalid or empty headers start a new log instead of trusting stale RAM.
    for (uint32_t kind = 0; kind < 5; kind++) {
        memset(zone, 0xa5, sizeof zone);
        plog_put32(zone, PLOG_SIG);
        plog_put32(zone + 4, 0);
        plog_put32(zone + 8, 0);
        if (kind == 1) plog_put32(zone, 0);
        if (kind == 2) plog_put32(zone + 8, 9);              // beyond capacity
        if (kind == 3) { plog_put32(zone + 4, 3); plog_put32(zone + 8, 2); } // start > size
        if (kind == 4) { plog_put32(zone + 4, 1); plog_put32(zone + 8, 2); } // not wrapped but start != size
        memset(&reader, 0, sizeof reader);
        CHECK(plog_continue(&reader, zone, sizeof zone));
        CHECK(reader.pos == 0 && reader.filled == 0 && reader.total == 0 && reader.kept == 0);
        plog_char(&reader, 'Z');
        CHECK(le32(zone) == PLOG_SIG && le32(zone + 4) == 1 && le32(zone + 8) == 1);
        CHECK(zone[PLOG_HEADER] == 'Z');
    }
}

// ---- a device tree built in memory ----------------------------------------

static uint8_t blob[8192], strings[1024];
static uint32_t s_len, str_len;

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint8_t structure[4096];
static void s32(uint32_t v) { be32(structure + s_len, v); s_len += 4; }
static void sbytes(const void *d, uint32_t n) {
    memcpy(structure + s_len, d, n);
    s_len += n;
    while (s_len % 4) structure[s_len++] = 0;
}
static void begin(const char *name) { s32(FDT_BEGIN_NODE); sbytes(name, (uint32_t)strlen(name) + 1); }
static void end(void) { s32(FDT_END_NODE); }
static uint32_t string_off(const char *name) {
    for (uint32_t i = 0; i < str_len; i += (uint32_t)strlen((char *)strings + i) + 1)
        if (!strcmp((char *)strings + i, name)) return i;
    uint32_t at = str_len;
    memcpy(strings + str_len, name, strlen(name) + 1);
    str_len += (uint32_t)strlen(name) + 1;
    return at;
}
static void prop(const char *name, const void *d, uint32_t n) { s32(FDT_PROP); s32(n); s32(string_off(name)); sbytes(d, n); }
static void prop_cells(const char *name, int n, ...);
#include <stdarg.h>
static void prop_cells(const char *name, int n, ...) {
    uint8_t d[64];
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) be32(d + 4 * i, va_arg(ap, uint32_t));
    va_end(ap);
    prop(name, d, 4 * (uint32_t)n);
}
static void prop_str(const char *name, const char *v) { prop(name, v, (uint32_t)strlen(v) + 1); }

static uint32_t finish(void) {
    s32(FDT_END);
    uint32_t off_rsv = 40, off_struct = off_rsv + 32, off_strings = off_struct + s_len, total = off_strings + str_len;
    memset(blob, 0, sizeof blob);
    be32(blob, FDT_MAGIC); be32(blob + 4, total); be32(blob + 8, off_struct); be32(blob + 12, off_strings);
    be32(blob + 16, off_rsv); be32(blob + 20, 17); be32(blob + 24, 16);
    be32(blob + 32, str_len); be32(blob + 36, s_len);
    be32(blob + off_rsv + 4, 0x90000000u); be32(blob + off_rsv + 12, 0x60000u);  // one memreserve, then zeros
    memcpy(blob + off_struct, structure, s_len);
    memcpy(blob + off_strings, strings, str_len);
    return total;
}

// The shape the published zumapro tree has: two address cells and one size
// cell at the root, ramoops under /reserved-memory, plus a framebuffer under
// /chosen as mainline device trees for earlier Pixels describe one.
static uint32_t build_tree(void) {
    s_len = str_len = 0;
    begin("");
    prop_cells("#address-cells", 1, 2u);
    prop_cells("#size-cells", 1, 1u);
    prop_str("model", "Test Tokay");
    prop("compatible", "google,tokay\0google,zumapro", 28);
    begin("chosen");
    prop_cells("#address-cells", 1, 2u);
    prop_cells("#size-cells", 1, 1u);
    prop_str("bootargs", "console=null androidboot.slot_suffix=_b");
    prop("kaslr-seed", "\1\2\3\4\5\6\7\10", 8);
    prop_cells("linux,initrd-start", 1, 0x88000000u);
    begin("framebuffer@fac00000");
    prop_str("compatible", "simple-framebuffer");
    prop_cells("reg", 3, 0u, 0xfac00000u, 1080u * 2424u * 4u);
    prop_cells("width", 1, 1080u);
    prop_cells("height", 1, 2424u);
    prop_cells("stride", 1, 4320u);
    prop_str("format", "a8r8g8b8");
    end();
    end();
    begin("memory@80000000");
    prop_str("device_type", "memory");
    prop_cells("reg", 6, 0u, 0x80000000u, 0x80000000u, 8u, 0x80000000u, 0x80000000u);
    end();
    begin("reserved-memory");
    prop_cells("#address-cells", 1, 2u);
    prop_cells("#size-cells", 1, 1u);
    begin("aoc@94000000");
    prop_cells("reg", 3, 0u, 0x94000000u, 0x03000000u);
    prop("no-map", "", 0);
    end();
    begin("ramoops_mem@fd3ff000");
    prop_str("compatible", "ramoops");
    prop_cells("reg", 3, 0u, 0xfd3ff000u, 0x400000u);
    prop_cells("console-size", 1, 0x200000u);
    prop_cells("pmsg-size", 1, 0x200000u);
    end();
    end();
    begin("soc");
    begin("uart@10870000");
    prop_cells("reg", 3, 0u, 0x10870000u, 0x100u);
    end();
    end();
    end();
    return finish();
}

static void test_fdt_report(void) {
    uint32_t total = build_tree();
    text_len = 0;
    struct fdt_found f = fdt_report(blob, sizeof blob);
    CHECK(f.ok);
    CHECK(f.nodes == 9);
    CHECK(f.memory_ranges == 2);
    CHECK(f.reserved_nodes == 2);
    CHECK(f.reserved_ranges == 3);                  // one memreserve plus two fixed reg nodes
    CHECK(f.memory[0].addr == 0x80000000u && f.memory[0].size == 0x80000000u);
    CHECK(f.reserved[0].addr == 0x90000000u && f.reserved[0].size == 0x60000u);
    CHECK(f.reserved[1].addr == 0x94000000u && f.reserved[1].size == 0x3000000u);
    CHECK(f.reserved[2].addr == 0xfd3ff000u && f.reserved[2].size == 0x400000u);
    CHECK(f.fb && f.fb_addr == 0xfac00000u && f.fb_size == 1080u * 2424u * 4u);
    CHECK(f.fb_width == 1080 && f.fb_height == 2424 && f.fb_stride == 4320);
    CHECK(!strcmp(f.fb_format, "a8r8g8b8"));
    CHECK(f.ramoops && f.ramoops_addr == 0xfd3ff000u && f.ramoops_size == 0x400000u);
    CHECK(f.ramoops_console == 0x200000u && f.ramoops_pmsg == 0x200000u);
    CHECK(f.ramoops_record == 0 && f.ramoops_ecc == 0);
#ifndef TOKAY_QUIET_FDT
    CHECK(strstr(text, "fdt: /model \"Test Tokay\""));
    CHECK(strstr(text, "fdt: /compatible \"google,tokay\", \"google,zumapro\""));
    CHECK(strstr(text, "fdt: memreserve [0x90000000 +0x60000]"));
    CHECK(strstr(text, "fdt: chosen bootargs \"console=null androidboot.slot_suffix=_b\""));
    CHECK(strstr(text, "fdt: chosen kaslr-seed <8 bytes withheld>"));
    CHECK(!strstr(text, "0x1020304"));                       // the seed's bytes are not printed
    CHECK(strstr(text, "fdt: chosen linux,initrd-start <0x88000000>"));
    CHECK(strstr(text, "fdt: memory memory@80000000 [0x80000000 +0x80000000] [0x880000000 +0x80000000]"));
    CHECK(strstr(text, "fdt: reserved aoc@94000000 [0x94000000 +0x3000000] no-map"));
    CHECK(strstr(text, "fdt: ramoops ramoops_mem@fd3ff000 [0xfd3ff000 +0x400000] console-size 0x200000"));
    CHECK(strstr(text, "fdt: framebuffer framebuffer@fac00000 [0xfac00000 +0x9fc900] width 1080 height 2424"));
    CHECK(!strstr(text, "uart@10870000"));                   // ordinary nodes are not reported
    CHECK(!strstr(text, "no framebuffer node") && !strstr(text, "no ramoops node"));
#else
    CHECK(text_len == 0);
    out_str("stage: quiet mode preserves later logs\n");
    CHECK(!strcmp(text, "stage: quiet mode preserves later logs\n"));
#endif

    // A size limit below the tree's own size refuses it.
    text_len = 0;
    f = fdt_report(blob, total - 1);
#ifdef TOKAY_QUIET_FDT
    CHECK(!f.ok && text_len == 0);
#else
    CHECK(!f.ok && strstr(text, "not a device tree"));
#endif
}

// Damage of every kind must end the walk, never read outside the blob. The
// copy sits at the end of an exact-size heap block so a sanitizer build
// (-fsanitize=address) catches an overrun; without one the checks still hold.
static void test_fdt_damage(void) {
    uint32_t total = build_tree();
    CHECK(!fdt_report("\0\0\0\0", 4).ok);
    CHECK(!fdt_report(0, 0).ok);
    unsigned walked = 0, refused = 0;
    for (uint32_t cut = 40; cut < total; cut += 3) {
        uint8_t *copy = malloc(cut);
        memcpy(copy, blob, cut);
        be32(copy + 4, cut);                                // claims to be only `cut` bytes
        text_len = 0;
        struct fdt_found f = fdt_report(copy, cut);
        if (f.ok) walked++; else refused++;
        free(copy);
    }
    CHECK(walked == 0 && refused > 100);
    // One flipped byte anywhere in the structure block: walked or refused, never a crash.
    for (uint32_t at = 72; at < 72 + s_len; at++) {
        uint8_t *copy = malloc(total);
        memcpy(copy, blob, total);
        copy[at] ^= 0xff;
        text_len = 0;
        (void)fdt_report(copy, total);
        free(copy);
    }
    // A property whose name offset is outside the strings block.
    s_len = str_len = 0;
    begin(""); s32(FDT_PROP); s32(0); s32(0x7fffffffu); end();
    finish();
    CHECK(!fdt_report(blob, sizeof blob).ok);
    // Nesting deeper than the walker tracks.
    s_len = str_len = 0;
    for (int i = 0; i < FDT_MAX_DEPTH + 2; i++) begin("n");
    for (int i = 0; i < FDT_MAX_DEPTH + 2; i++) end();
    finish();
    CHECK(!fdt_report(blob, sizeof blob).ok);
}

static void test_fdt_many_ranges(void) {
    s_len = str_len = 0;
    begin("");
    prop_cells("#address-cells", 1, 2u);
    prop_cells("#size-cells", 1, 2u);
#ifdef TOKAY_QEMU
    uint32_t memory_base = 0x40000000u;
#else
    uint32_t memory_base = 0x80000000u;
#endif
    begin("memory@80000000");
    prop_str("device_type", "memory");
    prop_cells("reg", 4, 0u, memory_base, 0u, 0x80000000u);
    end();
    begin("reserved-memory");
    prop_cells("#address-cells", 1, 2u);
    prop_cells("#size-cells", 1, 2u);
    for (uint32_t i = 0; i < 80; i++) {
        char name[16];
        snprintf(name, sizeof name, "r%u", i);
        begin(name);
        prop_cells("reg", 4, 0u, 0x90000000u + i * 0x100000u, 0u, 0x100000u);
        end();
    }
    end();
    end();
    finish();
    struct fdt_found found = fdt_report(blob, sizeof blob);
    CHECK(found.ok);
    CHECK(found.memory_ranges == 1);
    CHECK(found.reserved_ranges == 81);
    struct tokay_layout layout;
    CHECK(tokay_layout_compute(&found, 0x1000, &layout) == TOKAY_LAYOUT_OK);
}

static void test_text(void) {
    uint8_t upper[7], lower[7], digit[7], punctuation[7];
    tokay_text_glyph('A', upper);
    tokay_text_glyph('a', lower);
    tokay_text_glyph('0', digit);
    tokay_text_glyph(':', punctuation);
    CHECK(!memcmp(upper, lower, sizeof upper));
    CHECK(!memcmp(digit, tokay_text_alnum[0], sizeof digit));
    CHECK(!memcmp(upper, tokay_text_alnum[10], sizeof upper));
    CHECK(punctuation[1] && punctuation[4]);
    tokay_text_glyph(' ', punctuation);
    for (int i = 0; i < 7; i++) CHECK(!punctuation[i]);
}

static void test_layout(void) {
    // Every fixed reg range in the extracted stock tree (the 14 reg <none>
    // shared pools are deliberately not fixed reservations).
    static const struct fdt_range stock[] = {
        {0x90000000ul, 0x60000ul}, {0x90200000ul, 0x3ff000ul}, {0x905ff000ul, 0x1000ul},
        {0x91300000ul, 0x60000ul}, {0x91360000ul, 0x20000ul}, {0x91380000ul, 0x20000ul},
        {0x91400000ul, 0x900000ul}, {0x91d00000ul, 0x300000ul}, {0x92000000ul, 0x400000ul},
        {0x93000000ul, 0x1000000ul}, {0x94000000ul, 0x3000000ul}, {0xf8800000ul, 0x2000000ul},
        {0xfd3f0000ul, 0xe000ul}, {0xfd3fe000ul, 0x1000ul}, {0xfd3ff000ul, 0x400000ul},
        {0xfd800000ul, 0x100000ul}, {0xea400000ul, 0xc00000ul}, {0xf6200000ul, 0x1000ul},
        {0xe8000000ul, 0x2000000ul}, {0x197fd000ul, 0x3000ul}, {0xd8100000ul, 0x10000ul},
        {0xd8110000ul, 0x700000ul}, {0xdd610000ul, 0x400000ul}, {0xd8810000ul, 0x1800000ul},
        {0xda010000ul, 0xa00000ul}, {0xdaa10000ul, 0xa00000ul}, {0xdb410000ul, 0x1100000ul},
        {0xdc510000ul, 0x1100000ul}, {0xdda10000ul, 0x10000ul}, {0xdda20000ul, 0x600000ul},
        {0xc3000000ul, 0x90000ul}, {0x17bb5000ul, 0xb000ul}, {0x17bc0000ul, 0x40000ul},
        {0x97000000ul, 0x400000ul},
    };
    struct fdt_found found = {0};
    found.ok = 1;
    found.memory_ranges = 1;
#ifdef TOKAY_QEMU
    found.memory[0].addr = 0x40000000ul;
    found.memory[0].size = 0x40000000ul;
#else
    found.memory[0].addr = 0x80000000ul;
    found.memory[0].size = 0x80000000ul;
#endif
    found.reserved_ranges = sizeof stock / sizeof stock[0];
    for (uint32_t i = 0; i < found.reserved_ranges; i++) found.reserved[i] = stock[i];

    struct tokay_layout layout;
    CHECK(tokay_layout_compute(&found, 0x100000ul, &layout) == TOKAY_LAYOUT_OK);
#ifdef TOKAY_QEMU
    CHECK(layout.kernel_base == 0x40000000ul && layout.kernel_end == 0x50000000ul);
    CHECK(layout.root_pa == 0x40400000ul && layout.initfs_pa == 0x4a000000ul);
#else
    CHECK(layout.kernel_base == 0xa0000000ul && layout.kernel_end == 0xb0000000ul);
    CHECK(layout.root_pa == 0xa0400000ul && layout.initfs_pa == 0xa8000000ul);
#endif

    // Every stock range, when moved into the provisional window, is refused.
    for (uint32_t i = 0; i < sizeof stock / sizeof stock[0]; i++) {
        struct fdt_found bad = found;
        bad.reserved[0].addr = TOKAY_KERNEL_RAM_BASE + (uint64_t)i * 0x100000ul;
        bad.reserved[0].size = stock[i].size;
        CHECK(tokay_layout_compute(&bad, 0x1000ul, &layout) == TOKAY_LAYOUT_RESERVED);
    }
    struct fdt_found bad = found;
    bad.memory[0].size = 0x1000ul;
    CHECK(tokay_layout_compute(&bad, 0x1000ul, &layout) == TOKAY_LAYOUT_NO_RAM);
    CHECK(tokay_layout_compute(&found, TOKAY_KERNEL_RAM_SIZE, &layout) == TOKAY_LAYOUT_TOO_BIG);
    bad = found; bad.ok = 0;
    CHECK(tokay_layout_compute(&bad, 0x1000ul, &layout) == TOKAY_LAYOUT_BAD_FDT);
    bad = found; bad.ranges_overflow = 1;
    CHECK(tokay_layout_compute(&bad, 0x1000ul, &layout) == TOKAY_LAYOUT_BAD_FDT);
    CHECK(!tokay_ranges_overlap(0x1000, 0x1000, 0x2000, 0x1000));
    CHECK(tokay_ranges_overlap(0x1000, 0x1001, 0x2000, 0x1000));
    CHECK(tokay_ranges_overlap(0, 1, UINT64_MAX - 1, 4)); // overflow is never "safe"
}

int main(void) {
    test_plog();
    test_plog_continue();
    test_fdt_report();
    test_fdt_damage();
    test_fdt_many_ranges();
    test_text();
    test_layout();
    if (failures) { printf("tokay loader: %d failure(s)\n", failures); return 1; }
    printf("tokay loader: ok\n");
    return 0;
}
