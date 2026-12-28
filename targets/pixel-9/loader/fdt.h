// A bounds-checked reader for the flattened device tree the bootloader passes,
// and the report the probe loader makes from it: memory, reservations, /chosen,
// and any framebuffer or ramoops node.
//
// No hardware access. The includer provides `static void out_char(char)`
// before including this file; the host test collects the text, the loader
// logs it. Every read is byte-wise and checked against the blob's size, since
// the blob comes from outside and the loader runs with alignment checks unknown.
#ifndef TOKAY_FDT_H
#define TOKAY_FDT_H

#include <stdint.h>

// ---- text output -----------------------------------------------------------

// Suppress only fdt_report(), not the stage logs that share these helpers.
// Keep this as a real function: a macro that discards its argument would also
// discard the *s++ side effect in out_str() and loop forever on every string.
static int fdt_report_quiet;
static void fdt_char(char c) {
    if (!fdt_report_quiet) out_char(c);
}

static void out_str(const char *s) { while (*s) fdt_char(*s++); }

static void out_hex(uint64_t v) {
    out_str("0x");
    int started = 0;
    for (int i = 60; i >= 0; i -= 4) {
        unsigned d = (unsigned)(v >> i) & 15;
        if (d || started || i == 0) { fdt_char((char)(d < 10 ? '0' + d : 'a' + d - 10)); started = 1; }
    }
}

static void out_dec(uint64_t v) {
    char b[20]; int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) fdt_char(b[--n]);
}

__attribute__((unused)) static void out_kv(const char *k, uint64_t v) { out_str(k); out_hex(v); fdt_char('\n'); }

// ---- strings ---------------------------------------------------------------

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static int str_starts(const char *s, const char *prefix) {
    while (*prefix) if (*s++ != *prefix++) return 0;
    return 1;
}

static int mem_has(const uint8_t *hay, uint32_t n, const char *needle) {
    uint32_t m = 0;
    while (needle[m]) m++;
    for (uint32_t i = 0; m && i + m <= n; i++) {
        uint32_t j = 0;
        while (j < m && hay[i + j] == (uint8_t)needle[j]) j++;
        if (j == m) return 1;
    }
    return 0;
}

static int str_has(const char *s, const char *needle) {
    uint32_t n = 0;
    while (s[n]) n++;
    return mem_has((const uint8_t *)s, n, needle);
}

// ---- the blob --------------------------------------------------------------

#define FDT_MAGIC      0xd00dfeedu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_NOP        4u
#define FDT_END        9u
#define FDT_MAX_DEPTH  16

struct fdt {
    const uint8_t *blob;
    uint32_t total, off_struct, size_struct, off_strings, size_strings, off_rsvmap, version;
};

struct fdt_event {
    uint32_t kind;        // FDT_BEGIN_NODE, FDT_END_NODE or FDT_PROP
    int depth;            // of the node the event belongs to; the root is 0
    const char *name;     // node or property name
    const uint8_t *data;  // property value
    uint32_t len;
};

struct fdt_cursor { uint32_t off; int depth; };

static uint32_t fdt_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// `cells` big-endian 32-bit words as one number (the low 64 bits if more than two).
static uint64_t fdt_cells(const uint8_t *p, unsigned cells) {
    uint64_t v = 0;
    for (unsigned i = 0; i < cells; i++) v = v << 32 | fdt_be32(p + 4 * i);
    return v;
}

// 1 if `blob` is a device tree no larger than `max_total` whose blocks lie inside it.
static int fdt_open(struct fdt *f, const void *blob, uint32_t max_total) {
    const uint8_t *b = (const uint8_t *)blob;
    if (!b) { out_str("fdt: OPEN null pointer\n"); return 0; }
    if (fdt_be32(b) != FDT_MAGIC) {
        out_str("fdt: OPEN bad magic "); out_hex(fdt_be32(b)); fdt_char('\n');
        return 0;
    }
    f->blob = b;
    f->total = fdt_be32(b + 4);
    f->off_struct = fdt_be32(b + 8);
    f->off_strings = fdt_be32(b + 12);
    f->off_rsvmap = fdt_be32(b + 16);
    f->version = fdt_be32(b + 20);
    f->size_strings = fdt_be32(b + 32);
    f->size_struct = fdt_be32(b + 36);
    if (f->version < 17 || f->total < 40 || f->total > max_total) {
        out_str("fdt: OPEN bad total/version "); out_hex(f->total);
        out_str(" limit "); out_hex(max_total); out_str(" version "); out_dec(f->version); fdt_char('\n');
        return 0;
    }
    if (f->off_struct > f->total || f->size_struct > f->total - f->off_struct ||
        f->off_strings > f->total || f->size_strings > f->total - f->off_strings ||
        f->off_rsvmap > f->total - 16) {
        out_str("fdt: OPEN bad blocks struct "); out_hex(f->off_struct); out_str(" +"); out_hex(f->size_struct);
        out_str(" strings "); out_hex(f->off_strings); out_str(" +"); out_hex(f->size_strings);
        out_str(" rsv "); out_hex(f->off_rsvmap); out_str(" total "); out_hex(f->total); fdt_char('\n');
        return 0;
    }
    return 1;
}

// The length of the NUL-terminated string at p, or -1 if it runs past `limit` bytes.
static int fdt_strnlen(const uint8_t *p, uint32_t limit) {
    for (uint32_t i = 0; i < limit; i++) if (!p[i]) return (int)i;
    return -1;
}

static int fdt_walk_error(const struct fdt *f, const struct fdt_cursor *c, const char *why) {
    out_str("fdt: WALK "); out_str(why); out_str(" at "); out_hex(c->off);
    out_str(" depth "); out_dec((uint64_t)c->depth);
    out_str(" struct-size "); out_hex(f->size_struct); fdt_char('\n');
    return -1;
}

// The next node start, node end or property. 1 with *ev filled, 0 at the end
// of the tree, -1 if the structure block is malformed.
static int fdt_next(const struct fdt *f, struct fdt_cursor *c, struct fdt_event *ev) {
    const uint8_t *s = f->blob + f->off_struct;
    for (;;) {
        if (c->off > f->size_struct || f->size_struct - c->off < 4)
            return fdt_walk_error(f, c, "truncated tag");
        uint32_t tag = fdt_be32(s + c->off);
        c->off += 4;
        if (tag == FDT_NOP) continue;
        if (tag == FDT_END) return c->depth == 0 ? 0 : fdt_walk_error(f, c, "unclosed node");
        if (tag == FDT_BEGIN_NODE) {
            int n = fdt_strnlen(s + c->off, f->size_struct - c->off);
            if (n < 0) return fdt_walk_error(f, c, "unterminated node name");
            if (c->depth >= FDT_MAX_DEPTH) return fdt_walk_error(f, c, "depth limit");
            ev->kind = tag; ev->depth = c->depth; ev->name = (const char *)(s + c->off);
            ev->data = 0; ev->len = 0;
            c->off += ((uint32_t)n + 1 + 3) & ~3u;
            c->depth++;
            return 1;
        }
        if (tag == FDT_END_NODE) {
            if (c->depth == 0) return fdt_walk_error(f, c, "extra end node");
            c->depth--;
            ev->kind = tag; ev->depth = c->depth; ev->name = ""; ev->data = 0; ev->len = 0;
            return 1;
        }
        if (tag == FDT_PROP) {
            if (c->depth == 0) return fdt_walk_error(f, c, "property outside node");
            if (f->size_struct - c->off < 8) return fdt_walk_error(f, c, "truncated property");
            uint32_t len = fdt_be32(s + c->off), nameoff = fdt_be32(s + c->off + 4);
            c->off += 8;
            if (len > f->size_struct - c->off) return fdt_walk_error(f, c, "property beyond structure");
            if (nameoff >= f->size_strings) return fdt_walk_error(f, c, "property name offset");
            const uint8_t *name = f->blob + f->off_strings + nameoff;
            if (fdt_strnlen(name, f->size_strings - nameoff) < 0)
                return fdt_walk_error(f, c, "unterminated property name");
            ev->kind = tag; ev->depth = c->depth - 1; ev->name = (const char *)name;
            ev->data = s + c->off; ev->len = len;
            c->off += (len + 3) & ~3u;
            return 1;
        }
        out_str("fdt: WALK tag "); out_hex(tag); fdt_char('\n');
        return fdt_walk_error(f, c, "unknown tag");
    }
}

// ---- the report ------------------------------------------------------------

#define FDT_MAX_MEMORY_RANGES 16
#define FDT_MAX_RESERVED_RANGES 128

struct fdt_range {
    uint64_t addr, size;
};

struct fdt_found {
    int ok;                       // the whole tree was walked and every range captured
    int ranges_overflow;
    uint32_t nodes, memory_ranges, reserved_nodes, reserved_ranges;
    struct fdt_range memory[FDT_MAX_MEMORY_RANGES];
    struct fdt_range reserved[FDT_MAX_RESERVED_RANGES];
    // A node named or compatible "simple-framebuffer" (the last one seen).
    int fb;
    uint64_t fb_addr, fb_size;
    uint32_t fb_width, fb_height, fb_stride;
    char fb_format[16];
    // A node compatible "ramoops".
    int ramoops;
    uint64_t ramoops_addr, ramoops_size;
    uint32_t ramoops_console, ramoops_pmsg, ramoops_record, ramoops_ecc;
};

// One node's properties, gathered until its first child or its end.
struct fdt_node_note {
    int live, depth, is_fb, is_ramoops, no_map, reusable;
    const char *name;
    const uint8_t *reg, *compatible, *format;
    uint32_t reg_len, compatible_len, format_len, width, height, stride, console, pmsg, record, ecc;
    int has_width, has_height, has_stride;
};

// A property value that is one or more printable NUL-terminated strings.
static int fdt_is_text(const uint8_t *d, uint32_t n) {
    if (!n || d[n - 1]) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!d[i]) { if (i == 0 || !d[i - 1]) return 0; continue; }
        if (d[i] < 0x20 || d[i] > 0x7e) return 0;
    }
    return 1;
}

static void fdt_out_value(const char *name, const uint8_t *d, uint32_t n) {
    if (str_has(name, "seed")) { out_str("<"); out_dec(n); out_str(" bytes withheld>"); return; }
    if (fdt_is_text(d, n)) {
        fdt_char('"');
        for (uint32_t i = 0; i + 1 < n; i++) { if (d[i]) fdt_char((char)d[i]); else out_str("\", \""); }
        fdt_char('"');
        return;
    }
    if (!n) { out_str("<empty>"); return; }
    fdt_char('<');
    uint32_t shown = n < 32 ? n : 32;
    if (n % 4 == 0) {
        for (uint32_t i = 0; i < shown; i += 4) { if (i) fdt_char(' '); out_hex(fdt_be32(d + i)); }
    } else {
        for (uint32_t i = 0; i < shown; i++) { if (i) fdt_char(' '); out_hex(d[i]); }
    }
    if (shown < n) { out_str(" ... "); out_dec(n); out_str(" bytes"); }
    fdt_char('>');
}

// reg as (address, size) pairs with the parent's cell counts.
static void fdt_out_reg(const uint8_t *reg, uint32_t len, unsigned ac, unsigned sc) {
    uint32_t step = 4 * (ac + sc);
    if (!reg || !step || len < step) { out_str(" reg <none>"); return; }
    for (uint32_t i = 0; i + step <= len; i += step) {
        out_str(" ["); out_hex(fdt_cells(reg + i, ac));
        out_str(" +"); out_hex(fdt_cells(reg + i + 4 * ac, sc)); fdt_char(']');
    }
}

static void fdt_store_ranges(struct fdt_found *found, int in_reserved, int in_memory,
                             const uint8_t *reg, uint32_t reg_len, unsigned ac, unsigned sc) {
    uint32_t step = 4 * (ac + sc);
    for (uint32_t i = 0; i + step <= reg_len; i += step) {
        struct fdt_range range = {
            fdt_cells(reg + i, ac),
            fdt_cells(reg + i + 4 * ac, sc),
        };
        if (in_memory) {
            uint32_t at = found->memory_ranges++;
            if (at < FDT_MAX_MEMORY_RANGES) found->memory[at] = range;
            else found->ranges_overflow = 1;
        }
        if (in_reserved) {
            uint32_t at = found->reserved_ranges++;
            if (at < FDT_MAX_RESERVED_RANGES) found->reserved[at] = range;
            else found->ranges_overflow = 1;
        }
    }
}

static void fdt_note_finish(struct fdt_node_note *n, struct fdt_found *found,
                            unsigned ac, unsigned sc, int in_reserved, int in_memory) {
    if (!n->live) return;
    n->live = 0;
    uint32_t step = 4 * (ac + sc);
    int has_reg = n->reg && step && n->reg_len >= step;
    if (in_memory) {
        out_str("fdt: memory "); out_str(n->name); fdt_out_reg(n->reg, n->reg_len, ac, sc); fdt_char('\n');
    }
    if (in_reserved) {
        found->reserved_nodes++;
        out_str("fdt: reserved "); out_str(n->name); fdt_out_reg(n->reg, n->reg_len, ac, sc);
        if (n->no_map) out_str(" no-map");
        if (n->reusable) out_str(" reusable");
        if (n->compatible) { fdt_char(' '); fdt_out_value("compatible", n->compatible, n->compatible_len); }
        fdt_char('\n');
    }
    if (has_reg) fdt_store_ranges(found, in_reserved, in_memory, n->reg, n->reg_len, ac, sc);
    if (n->is_ramoops) {
        found->ramoops = 1;
        found->ramoops_addr = has_reg ? fdt_cells(n->reg, ac) : 0;
        found->ramoops_size = has_reg ? fdt_cells(n->reg + 4 * ac, sc) : 0;
        found->ramoops_console = n->console;
        found->ramoops_pmsg = n->pmsg;
        found->ramoops_record = n->record;
        found->ramoops_ecc = n->ecc;
        out_str("fdt: ramoops "); out_str(n->name); fdt_out_reg(n->reg, n->reg_len, ac, sc);
        out_str(" console-size "); out_hex(n->console);
        out_str(" pmsg-size "); out_hex(n->pmsg);
        out_str(" record-size "); out_hex(n->record);
        out_str(" ecc-size "); out_hex(n->ecc); fdt_char('\n');
    }
    if (n->is_fb) {
        found->fb = 1;
        found->fb_addr = has_reg ? fdt_cells(n->reg, ac) : 0;
        found->fb_size = has_reg ? fdt_cells(n->reg + 4 * ac, sc) : 0;
        found->fb_width = n->width; found->fb_height = n->height; found->fb_stride = n->stride;
        uint32_t k = 0;
        for (; n->format && k + 1 < sizeof found->fb_format && k < n->format_len && n->format[k]; k++)
            found->fb_format[k] = (char)n->format[k];
        found->fb_format[k] = 0;
        out_str("fdt: framebuffer "); out_str(n->name); fdt_out_reg(n->reg, n->reg_len, ac, sc);
        out_str(" width "); out_dec(n->width); out_str(" height "); out_dec(n->height);
        out_str(" stride "); out_dec(n->stride); out_str(" format \""); out_str(found->fb_format);
        out_str("\"\n");
    }
}

// Walk the tree at `blob` once, print the report, and return what was found.
static struct fdt_found fdt_report(const void *blob, uint32_t max_total) {
#ifdef TOKAY_QUIET_FDT
    fdt_report_quiet = 1;
#endif
    struct fdt_found found = {0};
    struct fdt f;
    if (!fdt_open(&f, blob, max_total)) {
        out_str("fdt: not a device tree\n");
#ifdef TOKAY_QUIET_FDT
        fdt_report_quiet = 0;
#endif
        return found;
    }
    out_str("fdt: totalsize "); out_hex(f.total); out_str(" version "); out_dec(f.version); fdt_char('\n');

    // The header's memory reservation block: (address, size) pairs until a zero pair.
    for (uint32_t off = f.off_rsvmap; off <= f.total - 16; off += 16) {
        uint64_t a = fdt_cells(f.blob + off, 2), s = fdt_cells(f.blob + off + 8, 2);
        if (!a && !s) break;
        out_str("fdt: memreserve ["); out_hex(a); out_str(" +"); out_hex(s); out_str("]\n");
        uint32_t at = found.reserved_ranges++;
        if (at < FDT_MAX_RESERVED_RANGES) {
            found.reserved[at].addr = a;
            found.reserved[at].size = s;
        } else found.ranges_overflow = 1;
    }

    unsigned ac[FDT_MAX_DEPTH + 1], sc[FDT_MAX_DEPTH + 1];
    for (int i = 0; i <= FDT_MAX_DEPTH; i++) ac[i] = 2, sc[i] = 1;
    struct fdt_node_note note = {0};
    struct fdt_cursor cur = {0, 0};
    struct fdt_event ev;
    int in_chosen = 0, in_reserved = 0, in_memory = 0, r;

    while ((r = fdt_next(&f, &cur, &ev)) == 1) {
        int d = ev.depth;
        // A node's own properties end at its first child or at its end.
        if (ev.kind != FDT_PROP && note.live) {
            unsigned pac = note.depth ? ac[note.depth - 1] : 2, psc = note.depth ? sc[note.depth - 1] : 1;
            fdt_note_finish(&note, &found, pac, psc, in_reserved && note.depth == 2, in_memory && note.depth == 1);
        }
        if (ev.kind == FDT_BEGIN_NODE) {
            found.nodes++;
            ac[d] = 2; sc[d] = 1;
            if (d == 1) {
                in_chosen = str_eq(ev.name, "chosen");
                in_reserved = str_eq(ev.name, "reserved-memory");
                in_memory = str_eq(ev.name, "memory") || str_starts(ev.name, "memory@");
            }
            struct fdt_node_note fresh = {0};
            note = fresh;
            note.live = 1; note.depth = d; note.name = d ? ev.name : "/";
            note.is_fb = str_has(ev.name, "framebuffer");
            note.is_ramoops = str_has(ev.name, "ramoops");
        } else if (ev.kind == FDT_END_NODE) {
            if (d == 1) in_chosen = in_reserved = in_memory = 0;
        } else {
            const char *p = ev.name;
            if (str_eq(p, "#address-cells") && ev.len == 4) ac[d] = fdt_be32(ev.data);
            if (str_eq(p, "#size-cells") && ev.len == 4) sc[d] = fdt_be32(ev.data);
            if (ac[d] > 2 || sc[d] > 2) ac[d] = 2, sc[d] = 2;  // nothing here uses wider cells
            if (d == 0 && (str_eq(p, "model") || str_eq(p, "compatible"))) {
                out_str("fdt: /"); out_str(p); fdt_char(' '); fdt_out_value(p, ev.data, ev.len); fdt_char('\n');
            }
            if (in_chosen && d == 1) {
                out_str("fdt: chosen "); out_str(p); fdt_char(' '); fdt_out_value(p, ev.data, ev.len); fdt_char('\n');
            }
            if (!note.live || note.depth != d) continue;
            if (str_eq(p, "reg")) note.reg = ev.data, note.reg_len = ev.len;
            if (str_eq(p, "compatible")) {
                note.compatible = ev.data; note.compatible_len = ev.len;
                if (mem_has(ev.data, ev.len, "framebuffer")) note.is_fb = 1;
                if (mem_has(ev.data, ev.len, "ramoops")) note.is_ramoops = 1;
            }
            if (str_eq(p, "no-map")) note.no_map = 1;
            if (str_eq(p, "reusable")) note.reusable = 1;
            if (str_eq(p, "format")) note.format = ev.data, note.format_len = ev.len;
            if (ev.len == 4) {
                uint32_t v = fdt_be32(ev.data);
                if (str_eq(p, "width")) note.width = v, note.has_width = 1;
                if (str_eq(p, "height")) note.height = v, note.has_height = 1;
                if (str_eq(p, "stride")) note.stride = v, note.has_stride = 1;
                if (str_eq(p, "console-size")) note.console = v;
                if (str_eq(p, "pmsg-size")) note.pmsg = v;
                if (str_eq(p, "record-size")) note.record = v;
                if (str_eq(p, "ecc-size")) note.ecc = v;
            }
        }
    }
    found.ok = r == 0 && !found.ranges_overflow;
    out_str(found.ok ? "fdt: walked " : "fdt: MALFORMED after "); out_dec(found.nodes); out_str(" nodes\n");
    if (!found.fb) out_str("fdt: no framebuffer node\n");
    if (!found.ramoops) out_str("fdt: no ramoops node\n");
#ifdef TOKAY_QUIET_FDT
    fdt_report_quiet = 0;
#endif
    return found;
}

#endif
