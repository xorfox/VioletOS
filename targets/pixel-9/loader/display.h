// Read-only parsing of a bootloader-configured Samsung DPP window.
// Pure arithmetic shared by the handset probe and the host test.
#ifndef TOKAY_DISPLAY_H
#define TOKAY_DISPLAY_H

#include <stdint.h>

#define DPP_REG_ENABLE     0
#define DPP_REG_IN_CTRL_0  2  // 0x08 / 4
#define DPP_REG_WIDTH      4  // 0x10 / 4: RDMA_SRC_SIZE
#define DPP_REG_SRC_OFFSET 5  // 0x14 / 4
#define DPP_REG_HEIGHT     6  // 0x18 / 4: RDMA_IMG_SIZE
#define DPP_REG_BASEADDR   16 // 0x40 / 4
#define DPP_REG_STRIDE     20 // 0x50 / 4
#define DPP_REGISTERS      21

struct dpp_window {
    uint32_t base, stride, format, bytes;
};

static inline int dpp_parse(const uint32_t *r, uint32_t width, uint32_t height,
                            struct dpp_window *out) {
    if (!r || !out || !width || !height) return 0;
    uint32_t format = (r[DPP_REG_IN_CTRL_0] >> 8) & 0x3fu;
    uint32_t stride = r[DPP_REG_STRIDE] & 0xffffu;
    uint32_t base = r[DPP_REG_BASEADDR];
    // The banner understands only uncompressed 32-bit formats. AFBC, SBWC and
    // SAJC must be off. IDMA_BLOCK_EN is only a cropping mode; RDMA_ENABLE has
    // no simple window-enable bit, so neither proves an invalid framebuffer.
    if (r[DPP_REG_IN_CTRL_0] & 0xeu || format > 7) return 0;
    if (r[DPP_REG_WIDTH] != width || r[DPP_REG_HEIGHT] != height) return 0;
    if (!base || (base & 63) || stride < width * 4u || stride > 65536u) return 0;
    if ((uint64_t)stride * height > 0x10000000ull) return 0;
    out->base = base;
    out->stride = stride;
    out->format = format;
    out->bytes = 0;
    return 1;
}

static inline int dpp_find(const uint32_t *windows, uint32_t count,
                           uint32_t width, uint32_t height, struct dpp_window *out) {
    if (!windows || count > 16) return -1;
    for (uint32_t i = 0; i < count; i++)
        if (dpp_parse(windows + i * DPP_REGISTERS, width, height, out)) return (int)i;
    return -1;
}

// Validate the full-panel framebuffer consumed by the production scaler. The
// general probe parser above also permits cropped windows; this path does not.
static inline int dpp_native_window(const uint32_t *r, struct dpp_window *out) {
    if (!dpp_parse(r, 1080, 2424, out)) return 0;
    if (r[DPP_REG_SRC_OFFSET] || (r[DPP_REG_IN_CTRL_0] & 0x71u)) return 0;
    if (out->format != 0 && out->format != 4) return 0;
    if (out->base & 0xffffu) return 0;
    uint64_t bytes = ((uint64_t)out->stride * 2424u + 65535u) & ~65535ull;
    if (bytes > 0x10000000u || (uint64_t)out->base + bytes > 0x100000000ull) return 0;
    out->bytes = (uint32_t)bytes;
    return 1;
}

// caiman-xnu's zumapro framebuffer handoff uses DPP0's live base and an
// unmasked DECON0 trigger. DPP0_BASEADDR is 0x19900000 + 0x40; trigger is
// DECON0 + 0x30. The masked value is 0x3070; 0x3061 enables TE-driven refresh.
#define DPP0_LIVE_FB       0x19900040u
#define DECON0_TRIG_CON    0x19470030u
#define DECON0_TRIG_UNMASK 0x3061u

static inline int dpp_live_base_valid(uint32_t base) {
    return base >= 0x80000000u && !(base & 63u);
}

static inline uint32_t dpp_pixel(uint32_t format, uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 255u, g = (rgb >> 8) & 255u, b = rgb & 255u;
    switch (format) {
    case 0: case 4: return 0xff000000u | (r << 16) | (g << 8) | b;       // BGRA/BGRX
    case 1: case 5: return 0xff000000u | (b << 16) | (g << 8) | r;       // RGBA/RGBX
    case 2: case 6: return (r << 24) | (g << 16) | (b << 8) | 0xffu;     // ABGR/XBGR
    default:        return (b << 24) | (g << 16) | (r << 8) | 0xffu;     // ARGB/XRGB
    }
}

#endif
