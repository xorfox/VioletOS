// seL4 console in the Pixel 9's Linux ramoops zone. Continue after the probe
// loader's log instead of replacing it, using the same code as the host test.
#include <config.h>
#include <stdint.h>
#include <util.h>
#include <machine/io.h>
#include <plat/machine/devices_gen.h>
#include <tokay-plog.h>
#include <tokay-text.h>
#include <tokay-display.h>
#include <tokay-diagnostic.h>
#include <machine.h>

#ifdef CONFIG_PRINTING
static struct plog kernel_log;
static int log_ready;

#ifdef TOKAY_FB_CONSOLE
static volatile uint32_t *fb;
static uint32_t fb_x, fb_y;

static void fb_trigger(void) {
    if (!fb) return;
    volatile uint32_t *pixels = fb;
    for (uint32_t at = 0; at < 4320ul * 2424ul / 4; at += 16)
        __asm__ volatile("dc cvac, %0" ::"r"(pixels + at) : "memory");
    *(volatile uint32_t *)(DECON_PPTR + 0x30) = DECON0_TRIG_UNMASK;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void fb_init(void) {
    if (fb) return;
    uint32_t pa = *(volatile uint32_t *)(DPP_PPTR + 0x40);
    if (pa < 0x80000000u) return;
    fb = (volatile uint32_t *)paddr_to_pptr(pa);
    uint32_t dark = dpp_pixel(0, 0x1e1828);
    for (uint32_t y = 0; y < 2424; y++)
        for (uint32_t x = 0; x < 1080; x++) fb[y * 1080 + x] = dark;
    fb_x = fb_y = 0;
    fb_trigger();
}

static void fb_char(unsigned char c) {
    if (!fb) return;
    if (c == '\r') { fb_x = 0; return; }
    if (c == '\n' || fb_x > 1060) {
        fb_x = 0;
        fb_y += 18;
        if (fb_y > 2380) fb_y = 0;
        if (c == '\n') { fb_trigger(); return; }
    }
    uint8_t glyph[7];
    tokay_text_glyph(c, glyph);
    uint32_t pixel = dpp_pixel(0, 0xf5eedc);
    for (uint32_t gy = 0; gy < 7; gy++) {
        for (uint32_t gx = 0; gx < 5; gx++) {
            if (!(glyph[gy] & (1u << gx))) continue;
            for (uint32_t dy = 0; dy < 2; dy++)
                for (uint32_t dx = 0; dx < 2; dx++)
                    fb[(fb_y + gy * 2 + dy) * 1080 + fb_x + gx * 2 + dx] = pixel;
        }
    }
    fb_x += 12;
#ifdef TOKAY_FB_CONSOLE_SLOW
    /* Diagnostic boots must leave even a partial first line visible. The
     * normal console presents at newlines; this variant presents every glyph. */
    fb_trigger();
#endif
}
#endif /* TOKAY_FB_CONSOLE */

#ifdef TOKAY_HOLD_MARKER
static void diagnostic_char(unsigned char c)
{
    static const char marker[] = TOKAY_HOLD_MARKER;
    static uint32_t at;
    if (c == (unsigned char)marker[at]) {
        at++;
    } else {
        at = c == (unsigned char)marker[0] ? 1 : 0;
    }
    if (!marker[at]) {
        at = 0;
        uint64_t hz, started, now;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
        if (!hz) hz = 24576000;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(started));
        do {
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        } while (now - started < 10 * hz);
    }
}
#endif

void uart_drv_putchar(unsigned char c)
{
#ifdef TOKAY_QEMU
    *(volatile uint32_t *)QEMU_UART_PPTR = c;
#endif
#ifdef TOKAY_HOLD_MARKER
    diagnostic_char(c);
#endif
    if (!log_ready) {
        log_ready = 1;
        (void)plog_continue(&kernel_log, (volatile uint8_t *)UART_PPTR, 0x10000u);
#ifdef TOKAY_FB_CONSOLE
        fb_init();
#endif
    }
    plog_char(&kernel_log, (char)c);
#ifdef TOKAY_FB_CONSOLE
    fb_char(c);
#endif
    __asm__ volatile("dmb ishst" ::: "memory");
}
#endif

#ifdef CONFIG_DEBUG_BUILD
unsigned char uart_drv_getchar(void)
{
    return 0;
}
#endif
