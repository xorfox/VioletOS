// VioletOS probe loader for the Pixel 9 (tokay). It answers the bring-up plan's
// Phase 0 questions from inside a `fastboot boot` trial and then resets:
// the exception level and registers at entry, the live device tree's memory
// map and reservations, whether the bootloader left a framebuffer, and the
// state of the watchdogs, UART, USB and display controllers at handoff.
//
// It only reads hardware, with two exceptions: the log (the ramoops console
// zone and, if the bootloader left it enabled, the UART transmitter) and a
// banner painted into a framebuffer the device tree itself describes.
//
// Every device read goes through probe_read32, which survives a bus error,
// and is announced in the log first, so a hang names the read that caused it.
#include <stdint.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;

#include "plog.h"
#include "display.h"
#include "text.h"

int probe_read32(u64 addr, u32 *out);
int probe_write32(u64 addr, u32 value);
void read_cpu_state(u64 out[10]);
u64 read_counter(void);
void cache_flush(u64 addr, u64 bytes);
void cache_sync(u64 addr, u64 bytes);
u64 el3_write_reg(u64 addr, u32 value);
void psci_reset(void);

// Written by head.S: x0..x3 and the counter at entry; the probe guard.
volatile u64 boot_regs[5];
volatile u64 probe_resume, probe_esr;

#ifndef TOKAY_HOLD_SEC
#define TOKAY_HOLD_SEC 5
#endif

// Addresses from Google's published zumapro device trees; the ones marked
// (seen) were also present on a retail handset's /sys/devices/platform.
#ifdef TOKAY_QEMU
#define UART_PL011      0x09000000ul           // QEMU virt, for the smoke test
#define RAMOOPS_DEFAULT 0ul
#else
#define UART_EXYNOS     0x10870000ul           // (seen)
#define RAMOOPS_DEFAULT 0xfd3ff000ul           // (seen)
#endif
#define RAMOOPS_CONSOLE 0x00200000ul
#define GICD            0x10400000ul
#define WDT_CL0         0x10060000ul           // (seen)
#define WDT_CL1         0x10070000ul           // (seen)
#define S2MPU_HSI0      0x11070000ul           // (seen) in front of USB
#define USB_DWC3        0x11210000ul           // (seen)
#define DSIM0           0x19440000ul           // (seen)
#define DECON0          0x19470000ul           // (seen)
#define S2MPU_DPUF0     0x19870000ul           // (seen) in front of the display

static struct plog plog;
static int uart_on;

// The banner is a cost in a report: drawing a line can take longer than the
// exchange it reports on, and a trial's length is the only channel back. A
// build can drop it and keep the ring buffer and the console.
#if (defined(TOKAY_DISPLAY_PROBE) || defined(TOKAY_STAGE) || defined(TOKAY_UFS_PROBE) || defined(TOKAY_RADIO_PROBE)) && !defined(TOKAY_NO_DISPLAY)
static void display_log_char(char c);
#else
static void display_log_char(char c) { (void)c; }
#endif

// clang may emit calls to these for struct copies and zeroing.
void *memset(void *d, int c, unsigned long n) {
    u8 *p = d;
    while (n--) *p++ = (u8)c;
    return d;
}
void *memcpy(void *d, const void *s, unsigned long n) {
    u8 *p = d; const u8 *q = s;
    while (n--) *p++ = *q++;
    return d;
}

static void uart_char(char c) {
#ifdef TOKAY_QEMU
    *(volatile u32 *)UART_PL011 = (u8)c;
#else
    // Exynos UART: UFSTAT bit 24 is "transmit FIFO full", UTXH is at 0x20.
    // Give up on the UART for good if the FIFO never drains.
    for (u32 spin = 0; *(volatile u32 *)(UART_EXYNOS + 0x18) & (1u << 24); spin++)
        if (spin > 2000000) { uart_on = 0; return; }
    *(volatile u32 *)(UART_EXYNOS + 0x20) = (u8)c;
#endif
}

__attribute__((unused)) static void out_char(char c) {
    plog_char(&plog, c);
    display_log_char(c);
    if (uart_on) {
        if (c == '\n') uart_char('\r');
        uart_char(c);
    }
}

#include "fdt.h"

static void out_kv2(const char *k, u64 a, const char *k2, u64 b) {
    out_str(k); out_hex(a); out_str(k2); out_hex(b); out_char('\n');
}

#ifdef TOKAY_TOUCH_PROBE
#include "touch_probe.c"
#endif
#ifdef TOKAY_UFS_PROBE
#include "ufs_probe.c"
#endif
#ifdef TOKAY_RADIO_PROBE
#include "radio_probe.c"
#endif
#ifdef TOKAY_BT_BRINGUP
#include "bt_probe.c"
#endif
#ifdef TOKAY_WIFI_BRINGUP
#include "wifi_probe.c"
#endif
#ifdef TOKAY_AOC_EFW
#include "aoc_efw.c"
#endif

void loader_fault(u64 el, u64 esr, u64 elr, u64 far) {
    static int faulted;
    if (faulted++) for (;;) __asm__ volatile("wfe");  // a fault while reporting one: stop
    out_str("\nFATAL exception: EL "); out_dec(el);
    out_str(" ESR "); out_hex(esr); out_str(" ELR "); out_hex(elr); out_str(" FAR "); out_hex(far);
    out_str("\nresetting\n");
    psci_reset();
    for (;;) __asm__ volatile("wfe");
}

// Read `words` registers at `base + from`, announced first. Rows that are all
// zero are left out. Returns 0 if the first read faulted (block unreachable).
__attribute__((unused)) static int dump(const char *what, u64 base, u32 from, u32 words) {
    out_str("probe: "); out_str(what); out_str(" at "); out_hex(base + from); out_str(" ...\n");
    u32 v;
    if (probe_read32(base + from, &v)) {
        out_str("probe: "); out_str(what); out_str(" FAULT, ESR "); out_hex(probe_esr); out_char('\n');
        return 0;
    }
    for (u32 row = 0; row < words; row += 8) {
        u32 vals[8], any = 0, faults = 0, n = words - row < 8 ? words - row : 8;
        for (u32 i = 0; i < n; i++) {
            vals[i] = 0;
            if (probe_read32(base + from + 4 * (row + i), &vals[i])) faults |= 1u << i;
            any |= vals[i];
        }
        if (!any && !faults) continue;
        out_str("  +"); out_hex(from + 4 * row); out_char(':');
        for (u32 i = 0; i < n; i++) {
            out_char(' ');
            if (faults >> i & 1) out_str("FAULT"); else out_hex(vals[i]);
        }
        out_char('\n');
    }
    return 1;
}

static void cpu_report(void) {
    u64 s[10];
    read_cpu_state(s);
    out_kv("cpu: CurrentEL ", s[0]);
    out_kv2("cpu: MIDR ", s[1], " MPIDR ", s[2]);
    out_kv2("cpu: CNTFRQ ", s[3], " CNTPCT at entry ", boot_regs[4]);
    out_kv("cpu: SCTLR at this EL ", s[4]);
    out_str((s[4] & 1) ? "cpu: MMU on" : "cpu: MMU off");
    out_str((s[4] & 4) ? ", data cache on" : ", data cache off");
    out_str((s[4] & 0x1000) ? ", instruction cache on\n" : ", instruction cache off\n");
    out_kv2("cpu: ID_AA64PFR0 ", s[5], " ID_AA64MMFR0 ", s[6]);
    out_str((s[5] & 0xf) == 2 ? "cpu: EL0 runs AArch32 too\n" : "cpu: EL0 is AArch64 only\n");
    out_kv2("cpu: DAIF ", s[7], " ID_AA64ISAR0 ", s[9]);
    out_kv2("entry: x0 ", boot_regs[0], " x1 ", boot_regs[1]);
    out_kv2("entry: x2 ", boot_regs[2], " x3 ", boot_regs[3]);
}

// Use the ramoops console zone at `addr` if it is writable memory.
static void log_to_ramoops(u64 addr, u64 bytes, const char *why) {
    if (!addr || bytes <= PLOG_HEADER || bytes > 0x10000000ul) return;
    u32 old;
    if (probe_read32(addr, &old) || probe_write32(addr, old)) {
        out_str("log: ramoops zone at "); out_hex(addr); out_str(" faulted, ESR "); out_hex(probe_esr); out_char('\n');
        return;
    }
    plog_attach(&plog, (volatile u8 *)addr, (u32)bytes);
    out_str("log: ramoops console zone at "); out_hex(addr); out_str(" +"); out_hex(bytes);
    out_str(" ("); out_str(why); out_str(")\n");
}

static void flush_logs(void) {
    if (plog.zone) cache_flush((u64)plog.zone, (u64)plog.cap + PLOG_HEADER);
}

#ifndef TOKAY_QEMU
// Turn the UART on only if the bootloader left its transmitter configured:
// UCON bits 3:2 are the transmit mode, 0 meaning disabled.
__attribute__((unused)) static void uart_probe(void) {
    if (!dump("UART", UART_EXYNOS, 0, 4)) return;   // ULCON UCON UFCON UMCON; no read of the receive register
    u32 ucon, stat, brdiv;
    if (probe_read32(UART_EXYNOS + 0x04, &ucon) || probe_read32(UART_EXYNOS + 0x18, &stat) ||
        probe_read32(UART_EXYNOS + 0x28, &brdiv)) return;
    out_kv2("uart: UFSTAT ", stat, " UBRDIV ", brdiv);
    if (!(ucon >> 2 & 3)) { out_str("uart: transmitter disabled at handoff; staying off it\n"); return; }
    out_str("uart: transmitter enabled at handoff; replaying the log on it\n");
    uart_on = 1;
    for (u32 i = 0; i < plog.kept && uart_on; i++) {
        if (plog.keep[i] == '\n') uart_char('\r');
        uart_char(plog.keep[i]);
    }
}
#endif

static u32 fb_pixel(const char *format, u32 rgb) {
    u32 r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
    if (str_starts(format, "a8b8g8r8") || str_starts(format, "x8b8g8r8")) return 0xff000000u | b << 16 | g << 8 | r;
    return 0xff000000u | r << 16 | g << 8 | b;
}

// Paint the Violet boot band into a framebuffer the device tree described.
__attribute__((unused)) static void fb_banner(const struct fdt_found *f) {
    u32 stride = f->fb_stride ? f->fb_stride : f->fb_width * 4;
    int four = str_starts(f->fb_format, "a8r8g8b8") || str_starts(f->fb_format, "x8r8g8b8") ||
               str_starts(f->fb_format, "a8b8g8r8") || str_starts(f->fb_format, "x8b8g8r8");
    if (!f->fb_addr || !f->fb_width || !f->fb_height || !four || stride < f->fb_width * 4 ||
        (u64)stride * f->fb_height > f->fb_size) {
        out_str("fb: described but not a 32-bit format this loader paints; left alone\n");
        return;
    }
    u32 old;
    if (probe_read32(f->fb_addr, &old) || probe_write32(f->fb_addr, old)) {
        out_str("fb: first pixel faulted, ESR "); out_hex(probe_esr); out_char('\n');
        return;
    }
    out_kv("fb: first pixel was ", old);
    u32 band = f->fb_height / 25, rule = band + f->fb_height / 200;
    for (u32 y = 0; y < f->fb_height; y++) {
        volatile u32 *row = (volatile u32 *)(f->fb_addr + (u64)y * stride);
        u32 px = fb_pixel(f->fb_format, y < band ? 0x7b4bc4 : y < rule ? 0xf5eedc : 0x1e1828);
        for (u32 x = 0; x < f->fb_width; x++) row[x] = px;
    }
    out_str("fb: banner painted\n");
}

#if (defined(TOKAY_DISPLAY_PROBE) || defined(TOKAY_STAGE) || defined(TOKAY_UFS_PROBE) || defined(TOKAY_RADIO_PROBE)) && !defined(TOKAY_NO_DISPLAY)
static u32 display_base __attribute__((unused));
static u32 display_x, display_y, display_live __attribute__((unused));

__attribute__((unused)) static void display_present(void) {
#ifndef TOKAY_QEMU
    if (!display_live) return;
    cache_flush(display_base, 4320ul * 2424);
    (void)probe_write32(DECON0_TRIG_CON, DECON0_TRIG_UNMASK);
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

__attribute__((unused)) static void display_clear_text(void) {
#ifndef TOKAY_QEMU
    u32 pixel = dpp_pixel(0, 0x1e1828);
    for (u32 y = 336; y < 2424; y++) {
        volatile u32 *row = (volatile u32 *)(display_base + (u64)y * 4320u);
        for (u32 x = 0; x < 1080; x++) row[x] = pixel;
    }
#endif
    display_x = 24;
    display_y = 360;
}

static void display_log_char(char c) {
#ifndef TOKAY_QEMU
    if (!display_live) return;
    if (c == '\r') { display_x = 24; return; }
    if (c == '\n' || display_x > 1080 - 36) {
        display_x = 24;
        display_y += 18;
        if (display_y > 2424 - 42) display_clear_text();
        if (c == '\n') { display_present(); return; }
    }
    u8 glyph[7];
    tokay_text_glyph((u8)c, glyph);
    u32 pixel = dpp_pixel(0, 0xf5eedc);
    for (u32 gy = 0; gy < 7; gy++) {
        for (u32 gx = 0; gx < 5; gx++) {
            if (!(glyph[gy] & (1u << gx))) continue;
            for (u32 dy = 0; dy < 2; dy++) {
                volatile u32 *row = (volatile u32 *)(display_base + (u64)(display_y + gy * 2 + dy) * 4320u);
                for (u32 dx = 0; dx < 2; dx++) row[display_x + gx * 2 + dx] = pixel;
            }
        }
    }
    display_x += 12;
#else
    (void)c;
#endif
}

__attribute__((unused)) static void display_stage(u32 rgb) {
#ifdef TOKAY_QEMU
    (void)rgb;
#else
    display_live = 0;
    u32 base;
    if (probe_read32(DPP0_LIVE_FB, &base) || !dpp_live_base_valid(base)) return;
    display_base = base;
    for (u32 y = 0; y < 2424; y++) {
        volatile u32 *row = (volatile u32 *)(base + (u64)y * 4320u);
        u32 pixel = dpp_pixel(0, y < 300 ? rgb : y < 324 ? 0xf5eedc : 0x1e1828);
        for (u32 x = 0; x < 1080; x++) row[x] = pixel;
    }
    display_live = 1;
    display_clear_text();
    for (u32 i = 0; i < plog.kept; i++) display_log_char(plog.keep[i]);
    display_present();
#endif
}
#endif
#ifdef TOKAY_NO_DISPLAY
__attribute__((unused)) static void display_stage(u32 rgb) { (void)rgb; }
#endif

#ifdef TOKAY_DISPLAY_PROBE
// Follow caiman-xnu's freestanding framebuffer handoff: DPP0's live base
// register supplies the actual CMA framebuffer, then DECON0's trigger is
// unmasked. The panel, clocks, DSIM and DSC stay exactly as the bootloader set
// them. This is not the earlier, incorrect DPP5 replacement-window attempt.
static void display_probe(void) {
    u32 base;
    if (probe_read32(DPP0_LIVE_FB, &base) || base < 0x80000000ul) {
        out_str("display: no live DPP0 framebuffer\n");
        return;
    }
    out_str("display: live DPP0 framebuffer "); out_hex(base); out_char('\n');
    // Keep the proven handoff, and enable the text console for combined
    // display/hardware probes. display_stage() replays the log before new lines.
    display_stage(0x7b4bc4);
    out_str("display: Violet banner programmed\n");
}
#endif

#ifdef TOKAY_USB
static void tokay_usb_poll(void);
#endif

static void hold(u64 seconds) {
    u64 s[10];
    read_cpu_state(s);
    u64 hz = s[3] ? s[3] : 24576000ul, until = read_counter() + seconds * hz;
    while (read_counter() < until) {
#ifdef TOKAY_USB
        tokay_usb_poll();
#endif
    }
}

// Hold until an absolute counter value. A report that ran for a while has to be
// made up for exactly: rounding the remainder down to whole seconds made a
// one-second step read up to a second low, which is a whole outcome code.
__attribute__((unused)) static void hold_until(u64 until) {
    while (read_counter() < until) {
#ifdef TOKAY_USB
        tokay_usb_poll();
#endif
    }
}

#ifdef TOKAY_FASTBOOT_RESET
#ifndef TOKAY_REBOOT_MODE
#define TOKAY_REBOOT_MODE 0xfc
#endif
#ifdef TOKAY_TOUCH_PROBE
static u64 tokay_reboot_mode;
#else
static u64 tokay_reboot_mode = TOKAY_REBOOT_MODE;
#endif
#endif

static void reset_now(void) {
#ifdef TOKAY_FASTBOOT_LOG
    static const char marker[] = "VIOLET ramoops-fallback marker\n";
    volatile u8 *log = (volatile u8 *)0xfd800000ul;
    for (u32 i = 0; marker[i]; i++) log[i] = (u8)marker[i];
    log[sizeof marker - 1] = 0;
    cache_flush((u64)log, 4096);
#endif
#ifdef TOKAY_FASTBOOT_RESET
    // pixel-zuma-reboot.c uses SMC_CMD_PRIV_REG for this protected PMU register.
    if (tokay_reboot_mode) {
        u64 result = el3_write_reg(0x15460810ul, tokay_reboot_mode);
        out_kv("reboot: EL3 mode write result ", result);
    }
#endif
    flush_logs();
    psci_reset();
}

#ifndef TOKAY_QEMU
// A watchdog reset preserves ramoops for the following stock Android boot,
// which a PSCI reset does not. Only reload an enabled watchdog; never change
// its clock or reset mode. The standalone UFS and radio probes end with it.
// Stop the watchdogs the bootloader left armed. A report that runs for twenty
// seconds (a patch download) is cut short by them otherwise: a twenty-six second
// hold came back at twenty-four. The trial still ends through watchdog_reset(),
// which arms a watchdog again, so nothing is left running without one for long.
__attribute__((unused)) static void watchdog_disarm(void) {
    for (unsigned i = 0; i < 2; i++) {
        volatile u32 *wdt = (volatile u32 *)(i ? WDT_CL1 : WDT_CL0);
        wdt[0] &= ~(1u << 5);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

__attribute__((unused)) static void watchdog_reset(void) {
    unsigned armed = 0;
    for (unsigned i = 0; i < 2; i++) {
        volatile u32 *wdt = (volatile u32 *)(i ? WDT_CL1 : WDT_CL0);
        if (wdt[0] & (1u << 5)) {
            wdt[2] = 1;
        } else {
            // Diagnostic-only: force a log-preserving reset when ABL left the
            // watchdog disabled.
            wdt[2] = 1;
            wdt[0] |= 1u << 5;
        }
        armed++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (!armed) psci_reset();
    for (;;) __asm__ volatile("wfe");
}

// Hold for `seconds`, reloading both watchdogs four times a second. The
// bootloader leaves a watchdog armed, and without this it fires at its own
// deadline and ends a timed trial early: a 20-second and a 40-second hold
// both came back after about 110 seconds (December 28). Reloading is all this
// does; the clock and reset mode stay as the bootloader set them.
__attribute__((unused)) static void hold_servicing_watchdog(u64 seconds) {
    u64 state[10];
    read_cpu_state(state);
    u64 hz = state[3] ? state[3] : 24576000ul;
    u64 until = read_counter() + seconds * hz, next = read_counter();
    while (read_counter() < until) {
        if (read_counter() < next) continue;
        *(volatile u32 *)(WDT_CL0 + 8) = 1;
        *(volatile u32 *)(WDT_CL1 + 8) = 1;
        next = read_counter() + hz / 4;
    }
}
#endif

// Bisecting a trial that resets early, by timing alone: built with
// -DTOKAY_STOP_AFTER=n, the loader holds for ten seconds and resets when it
// reaches checkpoint n. A reset that comes sooner means it died before n.
#ifdef TOKAY_STOP_AFTER
static int checkpoints;
#endif
static void checkpoint(const char *reached) {
#ifdef TOKAY_USB
    tokay_usb_poll();
#endif
#ifdef TOKAY_STOP_AFTER
    if (checkpoints++ != TOKAY_STOP_AFTER) return;
    out_str("checkpoint: stopping after "); out_str(reached); out_char('\n');
    hold(10);
    reset_now();
    for (;;) __asm__ volatile("wfe");
#else
    (void)reached;
#endif
}

#ifdef TOKAY_STAGE
#include "stage.c"
#endif
#ifdef TOKAY_USB
#include "usb.c"
#endif

#ifdef TOKAY_STARTUP_CAL
// A calibration build: write a known value at a chosen physical address as the
// very first thing the loader does, so a probe build that also reports that
// address proves in one boot both that this block runs and that the address is
// writable and readable. No startup checkpoint uses 15.
static void tokay_startup_cal(void) {
    volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)TOKAY_STARTUP_CAL_PA;
    *slot = 15u;
    out_str("loader: startup calibration written\n");
}
#endif

void loader_main(u64 image, u64 image_end) {
#ifdef TOKAY_STARTUP_CAL
    tokay_startup_cal();
#endif
#ifdef TOKAY_REBOOT_CAL
    // A calibration build: write the bootloader reboot mode the way the
    // hand-off does, so a probe that reports the same register proves in one
    // boot that the EL3 write lands. 0xfc means bootloader.
    {
        u64 result = el3_write_reg(0x15460810ul, 0xfcu);
        out_str("loader: reboot mode write "); out_hex(result); out_char('\n');
    }
#endif
#if defined(TOKAY_DISPLAY_PROBE) || defined(TOKAY_TOUCH_PROBE)
#ifdef TOKAY_TOUCH_PROBE
    // This branch returns before the ordinary probe's console setup. Attach
    // the same persistent console here so a guarded Touch read is observable
    // after the RAM trial instead of only as a different reset time.
    log_to_ramoops(RAMOOPS_DEFAULT, RAMOOPS_CONSOLE, "Touch probe console");
    out_str("\n=== VioletOS probe loader (tokay) ===\n");
#endif
#ifdef TOKAY_DISPLAY_PROBE
    display_probe();
#endif
    u32 probe_hold = TOKAY_HOLD_SEC;
#ifdef TOKAY_TOUCH_PROBE
    // Isolate Touch from unrelated FDT and MMIO dumps. Twenty extra seconds on
    // failure remain visible to a person; with --fastboot-reset, a valid reply
    // also returns to Fastboot instead of Android for an unattended trial.
    int touch_ok = tokay_touch_probe();
#ifdef TOKAY_FASTBOOT_RESET
    tokay_reboot_mode = touch_ok == 1 ? TOKAY_REBOOT_MODE : 0;
#endif
    if (touch_ok >= 3) probe_hold += touch_ok * 20;
    else if (touch_ok == 2) probe_hold += 200;
    else if (!touch_ok) probe_hold += 20;
#endif
    out_str("log: "); out_dec(plog.total); out_str(" bytes; holding "); out_dec(probe_hold);
    out_str(" s, then PSCI SYSTEM_RESET\n=== end ===\n");
    hold(probe_hold);
    reset_now();
    for (;;) __asm__ volatile("wfe");
#endif
    checkpoint("entry");                                   // 0
    log_to_ramoops(RAMOOPS_DEFAULT, RAMOOPS_CONSOLE, "published console address");
    checkpoint("ramoops attach");                          // 1
#ifdef TOKAY_QEMU
    uart_on = 1;
#endif
    out_str("\n=== VioletOS probe loader (tokay) ===\n");
    out_kv2("image: ", image, " to ", image_end);
    cpu_report();
    checkpoint("cpu report");                              // 2

    // The device tree: x0 if it carries the magic, since nothing guarantees x0.
    struct fdt_found found = {0};
    u32 magic;
    if (boot_regs[0] && !(boot_regs[0] & 3) && !probe_read32(boot_regs[0], &magic)) {
        out_kv("fdt: first word at x0 ", magic);
        found = fdt_report((const void *)boot_regs[0], 0x01000000u);
    } else {
        out_str("fdt: x0 is not a readable, aligned address\n");
#ifdef TOKAY_QEMU
        // QEMU's generic loader sets the PC but not x0. Its virt machine places
        // the generated FDT at the start of RAM in this configuration.
        if (!probe_read32(0x40000000ul, &magic)) {
            out_kv("fdt: QEMU start-of-RAM word ", magic);
            found = fdt_report((const void *)0x40000000ul, 0x01000000u);
        }
#endif
    }
    if (found.ramoops && found.ramoops_addr && found.ramoops_addr != RAMOOPS_DEFAULT) {
        u64 bytes = found.ramoops_console ? found.ramoops_console : found.ramoops_size;
        if (found.ramoops_record) out_str("log: ramoops has dump records; not moving the console\n");
        else log_to_ramoops(found.ramoops_addr, bytes, "console from the device tree");
    }
    if (found.ramoops && found.ramoops_ecc) out_str("log: ramoops uses ECC; Linux may reject this log\n");
    checkpoint("device tree");                             // 3

#ifdef TOKAY_STAGE
    stage_boot(image, (u64)initfs_cpio_end - (u64)initfs_cpio, &found);
    return;
#else
#ifdef TOKAY_UFS_PROBE
    display_stage(0x7b4bc4);
    int ufs_ok = ufs_probe();
    out_str("ufs: probe result "); out_dec(ufs_ok);
    out_str("\n=== end ===\n");
    flush_logs();
    hold(TOKAY_HOLD_SEC);
    watchdog_reset();
#endif
#ifdef TOKAY_RADIO_PROBE
    display_stage(0x7b4bc4);
#ifdef TOKAY_RADIO_REPORT
    // The bootloader leaves interrupts as it found them, and a peripheral the
    // report wakes up (the Bluetooth UART, for one) can raise one during the
    // exchange or the hold. The loader's vector table turns any exception into
    // a reset, which ended trials at a random point and read as a silent
    // controller. Nothing in the report path takes an interrupt.
#ifndef TOKAY_RADIO_UNMASKED
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
#endif
#ifdef TOKAY_RADIO_DISARM_WATCHDOG
    // Before anything long runs: the bootloader arms a watchdog of about
    // twenty-five seconds, and a patch download takes most of that.
    watchdog_disarm();
#endif


    // The report function's own running time is subtracted from the hold, so
    // every image has the same measured length: a sweep of twelve rates takes
    // seconds, and without this its trial read several units long.
    u64 report_state[10];
    read_cpu_state(report_state);
    u64 report_hz = report_state[3] ? report_state[3] : 24576000ul;
    u64 report_started = read_counter();
#ifdef TOKAY_REPORT_DELAY
    // A calibration aid: spend this many seconds inside the report, so a trial's
    // length says whether the report's own running time is made up for.
    {
        u64 delay_until = read_counter() + (u64)TOKAY_REPORT_DELAY * report_hz;
        while (read_counter() < delay_until) { }
    }
#endif
#if defined(TOKAY_AOC_EFW)
    int radio_report = tokay_aoc_efw();
#elif defined(TOKAY_AOC_SCAN)
    int radio_report = tokay_aoc_scan();
#elif defined(TOKAY_USB_REPORT_MODE)
    int radio_report = tokay_usb_mode_report();
#elif defined(TOKAY_USB_REPORT)
    int radio_report = tokay_usb_report();
#elif defined(TOKAY_BT_BRINGUP) && defined(TOKAY_BT_AFTER_WIFI)
    // The controller shares a die with the Wi-Fi endpoint, and the Wi-Fi path
    // owns the chip's main enable: the stock driver turns WLAN on before it
    // brings Bluetooth up. Power the endpoint first, then speak to the
    // controller, and report what the controller said.
    (void)tokay_wifi_bringup();
    int radio_report = tokay_bt_bringup();
#elif defined(TOKAY_BT_BRINGUP)
    // The Bluetooth bring-up's outcome code, or a nibble of a field it read,
    // reported through the same length of hold.
#ifdef TOKAY_BT_STRAP_SWEEP
    int radio_report = tokay_bt_strap_sweep();
#elif defined(TOKAY_BT_PULSE_SWEEP)
    int radio_report = tokay_bt_pulse_sweep();
#elif defined(TOKAY_BT_PINS)
    int radio_report = tokay_bt_pins();
#elif defined(TOKAY_BT_LINE)
    int radio_report = tokay_bt_line();
#elif defined(TOKAY_BT_POWER_SWEEP)
    int radio_report = tokay_bt_power_sweep();
#elif defined(TOKAY_BT_BAUD_SWEEP)
    int radio_report = tokay_bt_baud_sweep();
#elif defined(TOKAY_BT_CLOCKS)
    int radio_report = tokay_bt_clocks();
#elif defined(TOKAY_BT_RAW)
    int radio_report = tokay_bt_raw();
#elif defined(TOKAY_BT_DIAG)
    int radio_report = tokay_bt_diag();
#elif defined(TOKAY_BT_SWEEP_PAIR)
    int radio_report = tokay_bt_sweep_pair();
#elif defined(TOKAY_BT_SWEEP)
    int radio_report = tokay_bt_sweep();
#elif defined(TOKAY_BT_FIELD)
    int radio_report = tokay_bt_field();
#else
    int radio_report = tokay_bt_bringup();
#endif
#elif defined(TOKAY_WIFI_BRINGUP)
    // The same for the Wi-Fi endpoint's power-up and link.
#ifdef TOKAY_WIFI_RC
    int radio_report = tokay_wifi_rc();
#elif defined(TOKAY_WIFI_CLOCKS)
    int radio_report = tokay_wifi_clocks();
#elif defined(TOKAY_WIFI_FIELD)
    int radio_report = tokay_wifi_field();
#else
    int radio_report = tokay_wifi_bringup();
#endif
#else
    // A single register, reported through the length of the hold.
    int radio_report = tokay_radio_report();
#endif
#ifdef TOKAY_REPORT_CONST
    // A calibration build: the report function runs, so the trial takes as long
    // as the real one, but the value is known. The difference between a real
    // trial and this one is the value, whatever the boot and return overhead is.
    radio_report = TOKAY_REPORT_CONST;
#endif
#ifdef TOKAY_REPORT_TIME
    // The report function's own running time, in seconds, capped at fifteen.
    // With a base of one the trial then lasts that plus a second, so the length
    // of the trial says how long the path took rather than what it found.
    {
        u64 elapsed = (read_counter() - report_started) / report_hz;
        radio_report = elapsed > 15 ? 15 : (int)elapsed;
    }
#endif
#ifndef TOKAY_REPORT_SCALE
#define TOKAY_REPORT_SCALE 1
#endif
#ifdef TOKAY_REPORT_CHUNK
    // Two bits of the value per trial. A scale of eight absorbs the occasional
    // four-second early return, and the hold then has to stay under the thirty
    // seconds the watchdog the bootloader leaves armed allows.
    if (radio_report > 0) radio_report = (radio_report >> (2 * TOKAY_REPORT_CHUNK)) & 3;
#endif
    // The value is scaled so that a coarse trial absorbs the occasional short
    // return: a four-second early trial is under one unit at scale eight.
    u64 report_ticks = (u64)(TOKAY_REPORT_BASE +
                             (radio_report > 0 ? TOKAY_REPORT_SCALE * radio_report : 0)) * report_hz;
    u64 report_elapsed = read_counter() - report_started;
    // The trial lasts BASE + value seconds from the report's start. A report
    // whose own running time already passed that gets the one-second floor, so
    // every value reads the same and the trial says nothing.
    u64 report_until = report_started + report_ticks;
    if (report_until < read_counter() + report_hz) report_until = read_counter() + report_hz;
    u32 radio_hold = (u32)((report_until - read_counter()) / report_hz);
    out_str("report: ran "); out_dec(report_elapsed / report_hz);
    out_str(" s, holding "); out_dec(radio_hold); out_str(" s for value ");
    out_dec(radio_report < 0 ? 0 : (u64)radio_report); out_char('\n');
    out_str("\n=== end ===\n");
    flush_logs();
#ifdef TOKAY_RADIO_NO_WATCHDOG_SERVICE
    // The plain hold. Reloading the watchdogs during it (the default) ended the
    // trial at once on the handset: a hold of 1, 6 and 16 seconds all came back
    // after 88 seconds, so the reload register write resets the SoC here.
    hold_until(report_until);
#else
    hold_servicing_watchdog(radio_hold);
#endif
#ifdef TOKAY_RADIO_USB_LOG
    // The text channel. The value's hold has just ended, so bring the read-only
    // gadget up and serve this log over vendor request 0x52 for a fixed window:
    // a host then reads every register the report printed instead of one byte
    // per trial. The trial's length grows by the window, so an image built with
    // this define is read with targets/pixel-9/log_trial.py, which takes the
    // value from the log itself.
    {
        int usb_result = tokay_usb_init(USB_DWC3, S2MPU_HSI0, &plog);
        if (usb_result) {
            out_str("usb: initialization stopped at step "); out_dec((u64)-usb_result);
            out_str("; command error "); out_hex(usb_command_error); out_char('\n');
        } else {
            out_str("usb: 1209:0002, request 0x52 returns this log\n");
        }
        out_str("usb: holding "); out_dec(TOKAY_RADIO_USB_LOG_SEC);
        out_str(" s for the log\n");
        flush_logs();
        hold(TOKAY_RADIO_USB_LOG_SEC);
        out_str("usb: log window over\n");
        flush_logs();
    }
#endif
#ifdef TOKAY_RADIO_USB_ATTACH
    // Re-attach the USB gadget the bootloader left configured: open the S2MPU
    // for the controller's DMA, clear the soft-disconnect and start the core,
    // without resetting the core or touching the PHY and the glue. The Mac
    // then sees the phone return at the end of the hold instead of after the
    // next boot, which is both a precise end-of-trial mark and, if the gadget
    // answers, a way to read the log.
    {
        u32 dctl = 0;
        out_str("usb: DCTL at handoff ");
        if (probe_read32(USB_DWC3 + 0xc704, &dctl)) {
            out_str("FAULT\n");
        } else {
            out_hex(dctl); out_char('\n');
            if (probe_write32(S2MPU_HSI0 + 0x54, 0xff)) out_str("usb: S2MPU write FAULT\n");
            if (probe_write32(USB_DWC3 + 0xc704, (dctl | (1u << 31)) & ~(1u << 16)))
                out_str("usb: DCTL write FAULT\n");
            else
                out_str("usb: re-attached; holding 20 s\n");
        }
        hold_servicing_watchdog(20);
    }
#endif
#else
    int radio_ok = tokay_radio_probe();
    out_str("radio: probe result "); out_dec(radio_ok);
    out_str("\n=== end ===\n");
    flush_logs();
    hold(TOKAY_HOLD_SEC);
#endif
#ifdef TOKAY_FASTBOOT_RESET
    // Back to Fastboot, so the Mac sees the phone return within seconds and
    // the next trial can start at once. A PSCI reset after the reboot-mode
    // write came back as Android (December 28), so TOKAY_RADIO_WATCHDOG
    // writes the mode and then lets the watchdog reset the SoC instead.
#ifdef TOKAY_RADIO_WATCHDOG
    if (tokay_reboot_mode) {
        u64 result = el3_write_reg(0x15460810ul, tokay_reboot_mode);
        out_kv("reboot: EL3 mode write result ", result);
    }
    flush_logs();
    watchdog_reset();
#else
    reset_now();
#endif
#else
    watchdog_reset();
#endif
#endif
    // Devices, least risky first. Each line is logged before its read.
#ifdef TOKAY_QEMU
    // Nothing is mapped above QEMU's RAM: this read must come back as a FAULT.
    dump("unmapped address (self-test)", 0x200000000ul, 0, 1);
#endif
    dump("GIC distributor", GICD, 0, 3);
    dump("GIC distributor ID", GICD, 0xffe8, 1);
    checkpoint("GIC");                                     // 4
    dump("watchdog cl0", WDT_CL0, 0, 4);
    dump("watchdog cl1", WDT_CL1, 0, 4);
    checkpoint("watchdogs");                               // 5
#ifndef TOKAY_QEMU
    uart_probe();
#endif
    checkpoint("UART");                                    // 6
    dump("S2MPU hsi0 (USB)", S2MPU_HSI0, 0, 16);
    checkpoint("S2MPU hsi0");                              // 7
    dump("S2MPU dpuf0 (display)", S2MPU_DPUF0, 0, 16);
    checkpoint("S2MPU dpuf0");                             // 8
    dump("USB DWC3 global", USB_DWC3, 0xc100, 16);
    dump("USB DWC3 device", USB_DWC3, 0xc700, 4);
    checkpoint("USB");                                     // 9
    dump("DSIM", DSIM0, 0, 64);
    checkpoint("DSIM");                                    // 10
    dump("DECON", DECON0, 0, 256);
    checkpoint("DECON");                                   // 11

    if (found.fb) fb_banner(&found);
    checkpoint("framebuffer");                             // 12

#ifdef TOKAY_USB
    out_str("usb: starting read-only DWC3 diagnostics\n");
    int usb_result = tokay_usb_init(USB_DWC3, S2MPU_HSI0, &plog);
    if (usb_result) {
        out_str("usb: initialization stopped at step "); out_dec((u64)-usb_result);
        out_str("; command error "); out_hex(usb_command_error); out_char('\n');
    } else {
        out_str("usb: 1209:0002, request 0x52 returns this log\n");
    }
    checkpoint("USB diagnostics");                         // 13
#endif

    out_str("log: "); out_dec(plog.total); out_str(" bytes; holding "); out_dec(TOKAY_HOLD_SEC);
    out_str(" s, then PSCI SYSTEM_RESET\n=== end ===\n");
#ifdef TOKAY_USB_REPORT_VALUE
    // The USB path's own report channel: the step the bring-up stopped at, or
    // 32 plus the controller's mode once it is up.
    //   below 32  the bring-up stopped at that step
    //   32 + 1    GCTL PrtCapDir is 2, device mode
    //   32 + 2    DSTS bit 22 is clear, not halted
    //   32 + 4    DSTS bits 0-2 are not zero, a speed is negotiated
    //   32 + 8    DALEPENA is not zero, an endpoint is enabled
    //   32 + 16   DSTS bit 21 is clear, no device-controller error
    {
        int value = usb_result ? -usb_result : 32;
        if (!usb_result) {
            u32 gctl = 0, dsts = 0, dalepena = 0;
            if (!probe_read32(USB_DWC3 + 0xc110, &gctl) &&
                !probe_read32(USB_DWC3 + 0xc70c, &dsts) &&
                !probe_read32(USB_DWC3 + 0xc720, &dalepena)) {
                if (((gctl >> 12) & 3) == 2) value |= 1;
                if (!(dsts & (1u << 22))) value |= 2;
                if ((dsts & 7) != 0) value |= 4;
                if (dalepena != 0) value |= 8;
                if (!(dsts & (1u << 21))) value |= 16;
            }
        }
        out_str("usb report: "); out_dec((u64)value); out_char('\n');
        u64 rs[10];
        read_cpu_state(rs);
        u64 rhz = rs[3] ? rs[3] : 24576000ul;
        hold_until(read_counter() + (u64)(TOKAY_USB_REPORT_BASE + value) * rhz);
        reset_now();
        for (;;) __asm__ volatile("wfe");
    }
#endif
    hold(TOKAY_HOLD_SEC);
    reset_now();
    out_str("reset: PSCI SYSTEM_RESET returned; waiting for the watchdog or a long power press\n");
    for (;;) __asm__ volatile("wfe");
#endif
}
