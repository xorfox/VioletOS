// The probe loader's log: a copy kept in the image's own memory, and a copy
// written as a Linux persistent-RAM console zone so that the next Android boot
// shows it as the previous kernel's console (pstore, console-ramoops).
//
// Zone layout (Linux fs/pstore/ram_core.c, no ECC): u32 signature "DBGC",
// u32 start, u32 size, then the bytes. Linux keeps the old contents only when
// the signature matches, size is non-zero and at most the capacity, and
// start is at most size. The header is rewritten after every byte, so a hang
// loses nothing already logged.
//
// No hardware access here: the zone is plain memory, so the host test runs
// this file as it is.
#ifndef TOKAY_PLOG_H
#define TOKAY_PLOG_H

#include <stdint.h>

#define PLOG_SIG        0x43474244u
#define PLOG_HEADER     12u
#define PLOG_KEEP_BYTES 0x8000u

struct plog {
    char keep[PLOG_KEEP_BYTES];  // first bytes of the log, for replay
    uint32_t kept;
    uint32_t total;              // bytes logged since entry
    volatile uint8_t *zone;      // 0 until plog_attach succeeds
    uint32_t cap;                // zone data capacity in bytes
    uint32_t pos;                // next write offset in the zone's data
    uint32_t filled;             // valid bytes in the zone, at most cap
};

static inline void plog_put32(volatile uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t plog_get32(const volatile uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void plog_zone_byte(struct plog *l, char c) {
    l->zone[PLOG_HEADER + l->pos] = (uint8_t)c;
    l->pos = l->pos + 1 == l->cap ? 0 : l->pos + 1;
    if (l->filled < l->cap) l->filled++;
    // Not wrapped: start == size. Wrapped: start is the oldest byte, size the capacity.
    plog_put32(l->zone + 4, l->filled < l->cap ? l->filled : l->pos);
    plog_put32(l->zone + 8, l->filled);
}

// Use `bytes` at `zone` as the console zone and copy in what was logged so far.
// Returns 0 if the zone is too small to hold a header and one byte.
static inline int plog_attach(struct plog *l, volatile uint8_t *zone, uint32_t bytes) {
    if (!zone || bytes <= PLOG_HEADER) return 0;
    l->zone = zone;
    l->cap = bytes - PLOG_HEADER;
    l->pos = 0;
    l->filled = 0;
    plog_put32(zone + 4, 0);
    plog_put32(zone + 8, 0);
    plog_put32(zone, PLOG_SIG);
    for (uint32_t i = 0; i < l->kept; i++) plog_zone_byte(l, l->keep[i]);
    return 1;
}

// Continue after a previous writer (the probe loader, then seL4), preserving
// its valid log. A missing, empty or malformed Linux pstore header starts a new
// log. `l` is reset first and should normally be zero-initialized by the caller.
static inline int plog_continue(struct plog *l, volatile uint8_t *zone, uint32_t bytes) {
    if (!zone || bytes <= PLOG_HEADER) return 0;
    uint32_t cap = bytes - PLOG_HEADER;
    uint32_t start = plog_get32(zone + 4), size = plog_get32(zone + 8);
    l->kept = 0;
    l->total = 0;
    if (plog_get32(zone) != PLOG_SIG || !size || size > cap || start > size ||
        (size < cap && start != size)) {
        return plog_attach(l, zone, bytes);
    }
    l->zone = zone;
    l->cap = cap;
    l->filled = size;
    l->pos = size < cap ? size : start == cap ? 0 : start;
    l->total = size;
    // Replay the valid bytes in chronological order, oldest first.
    uint32_t at = size < cap ? 0 : l->pos;
    for (uint32_t i = 0; i < size && l->kept < PLOG_KEEP_BYTES; i++) {
        l->keep[l->kept++] = (char)zone[PLOG_HEADER + at];
        at = at + 1 == cap ? 0 : at + 1;
    }
    return 1;
}

static inline void plog_detach(struct plog *l) { l->zone = 0; }

static inline void plog_char(struct plog *l, char c) {
    if (l->kept < PLOG_KEEP_BYTES) l->keep[l->kept++] = c;
    l->total++;
    if (l->zone) plog_zone_byte(l, c);
}

#endif
