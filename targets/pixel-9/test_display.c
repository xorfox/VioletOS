#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "loader/display.h"

static void descriptor(uint32_t *r) {
    memset(r, 0, DPP_REGISTERS * sizeof(*r));
    r[DPP_REG_ENABLE] = 1;
    r[DPP_REG_IN_CTRL_0] = 0; // BGRA8888, no compression
    r[DPP_REG_WIDTH] = 1080;
    r[DPP_REG_HEIGHT] = 2424;
    r[DPP_REG_BASEADDR] = 0x90000000;
    r[DPP_REG_STRIDE] = 1080 * 4;
}

int main(void) {
    uint32_t windows[7 * DPP_REGISTERS];
    memset(windows, 0, sizeof windows);
    struct dpp_window out = {0};
    for (unsigned i = 0; i < 7; i++) {
        descriptor(windows + i * DPP_REGISTERS);
        windows[i * DPP_REGISTERS + DPP_REG_WIDTH] = 720;
    }
    descriptor(windows + 5 * DPP_REGISTERS);
    assert(dpp_find(windows, 7, 1080, 2424, &out) == 5);
    assert(out.base == 0x90000000 && out.stride == 4320 && out.format == 0);
    windows[5 * DPP_REGISTERS + DPP_REG_IN_CTRL_0] = 1; // cropping is still linear RGB
    assert(dpp_parse(windows + 5 * DPP_REGISTERS, 1080, 2424, &out) == 1);
    assert(dpp_pixel(out.format, 0x7b4bc4) == 0xff7b4bc4);
    assert(dpp_pixel(1, 0x7b4bc4) == 0xffc44b7b);
    assert(dpp_pixel(2, 0x7b4bc4) == 0x7b4bc4ff);
    assert(dpp_pixel(3, 0x7b4bc4) == 0xc44b7bff);

    uint32_t *bad = windows + 5 * DPP_REGISTERS;
    descriptor(bad);
    assert(dpp_native_window(bad, &out) == 1 && out.bytes == 0x00a00000u);
    bad[DPP_REG_STRIDE] = 1088 * 4;
    assert(dpp_native_window(bad, &out) == 1 && out.bytes == 0x00a10000u);
    bad[DPP_REG_STRIDE] = 4320 | (0xfu << 20); // selector bits are not byte count
    assert(dpp_native_window(bad, &out) == 1 && out.stride == 4320);
    descriptor(bad);
    bad[DPP_REG_IN_CTRL_0] = 1u << 4; // X flip is not the full-panel layout
    assert(dpp_native_window(bad, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_IN_CTRL_0] = 1u; // block/crop mode is not accepted here
    assert(dpp_native_window(bad, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_IN_CTRL_0] = 1u << 8; // RGBA would swizzle the logical words
    assert(dpp_native_window(bad, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_SRC_OFFSET] = 1;
    assert(dpp_native_window(bad, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_BASEADDR] = 0x90000040;
    assert(dpp_native_window(bad, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_STRIDE] = 0xffff;
    bad[DPP_REG_BASEADDR] = 0xfff00000u;
    assert(dpp_native_window(bad, &out) == 0);

    descriptor(bad);
    bad[DPP_REG_IN_CTRL_0] = 1u << 3; // AFBC cannot be painted as RGBA
    assert(dpp_find(windows, 7, 1080, 2424, &out) == -1);
    descriptor(bad);
    bad[DPP_REG_STRIDE] = 100;
    assert(dpp_parse(bad, 1080, 2424, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_BASEADDR] = 0x90000003;
    assert(dpp_parse(bad, 1080, 2424, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_IN_CTRL_0] = 63u << 8;
    assert(dpp_parse(bad, 1080, 2424, &out) == 0);
    descriptor(bad);
    bad[DPP_REG_HEIGHT] = 0;
    assert(dpp_parse(bad, 1080, 0, &out) == 0);

    assert(DPP0_LIVE_FB == 0x19900040u);
    assert(DECON0_TRIG_CON == 0x19470030u);
    assert(DECON0_TRIG_UNMASK == 0x3061u);
    assert(dpp_live_base_valid(0x90000000));
    assert(!dpp_live_base_valid(0));
    assert(!dpp_live_base_valid(0x1000));
    assert(!dpp_live_base_valid(0x90000003));
    puts("tokay display descriptor tests: all passed");
    return 0;
}
