#pragma once
/* Pixel 9 Supervisor backend. RAM pools are provisional until the live FDT is
 * retrieved. Display uses the proven DPP0 live framebuffer and DECON trigger.
 * Physical layout:
 *   0xa0000000  kernel + root (loader)
 *   0xa0800000  96 MiB initfs window
 *   0xa6800000  two 8 MiB Open Runtime surfaces
 *   0xa7800000  fallback RAM scanout (not a claimed panel framebuffer)
 *   0xa8000000  128 MiB app pool, then 256 MiB at 0xb0000000 (384 MiB total)
 *   0xc0000000  4 MiB camera fixture
 */
#include "loader/display.h"
#define TOKAY_PA_INITFS   0xa0800000u
#define TOKAY_PA_SURFACE0 0xa6800000u
#define TOKAY_PA_SURFACE1 0xa7000000u
#define TOKAY_PA_SCANOUT  0xa7800000u
#define TOKAY_PA_POOL0    0xa8000000u
#define TOKAY_PA_POOL1    0xb0000000u
#define TOKAY_PA_CAMERA   0xc0000000u

#define board_wire_devices tokay_wire_devices
#define board_map_devices tokay_map_devices
#define board_open_memory tokay_open_memory
#define board_camera_frame tokay_camera_frame
#define board_display_map tokay_display_map
#define board_usb_start tokay_usb_start
#define board_usb_stop tokay_usb_stop
#define board_fp_attach tokay_fp_attach
#define board_watchdog_tick tokay_watchdog_tick

static void tokay_wire_devices(void) {}
static void tokay_map_devices(void) {}

static void tokay_open_memory(struct task *t) {
  mapping = t;
  /* Read-only /apps, mapped cacheable as on QEMU. */
  device_attrs = seL4_ARM_PageCacheable;
  for (unsigned off = 0; off < 0x06000000u; off += 0x01000000u)
    map_device_rights(TOKAY_PA_INITFS + off, 0x10000000u + off, 24, seL4_CanRead);
  device_attrs = 0;
  open_surface(TOKAY_PA_SURFACE0, 0);
  open_surface(TOKAY_PA_SURFACE1, 1);
  /* 384 MiB in two untypeds matches PROCMGR_BITS=18 on this board. */
  give_pm(PM_SLOT_POOL, device_untyped(TOKAY_PA_POOL0, 27));
  give_pm(PM_SLOT_POOL + 1, device_untyped(TOKAY_PA_POOL1, 28));
}

static void tokay_camera_frame(unsigned off, seL4_Word frame_va, unsigned frame_bits, seL4_CPtr *frame_out) {
  device_attrs = seL4_ARM_PageCacheable;
  device(CAMERA, TOKAY_PA_CAMERA + off, frame_va, frame_bits);
  device_attrs = 0;
  *frame_out = WINDOW_FIRST;
}

static void tokay_log_puts(const char *s) {
  while (*s) seL4_DebugPutChar(*s++);
}
static void tokay_log_hex(unsigned v) {
  static const char hex[] = "0123456789abcdef";
  tokay_log_puts("0x");
  for (int shift = 28; shift >= 0; shift -= 4) seL4_DebugPutChar(hex[(v >> shift) & 15]);
}

static void tokay_display_map(void) {
  enum { DPP0_VA = 0x0e100000, DECON0_VA = 0x0e101000 };
  device_attrs = 0;
  device(DISPLAY, 0x19900000u, DPP0_VA, 12);
  device(DISPLAY, 0x19470000u, DECON0_VA, 12);
  unsigned scanout = *(volatile unsigned *)(DPP0_LIVE_FB - 0x19900000u + DPP0_VA);
  if (!dpp_live_base_valid(scanout)) scanout = TOKAY_PA_SCANOUT;
  tokay_log_puts("tokay display: scanout ");
  tokay_log_hex(scanout);
  tokay_log_puts("\n");
  device_attrs = seL4_ARM_PageCacheable;
  for (unsigned off = 0; off < 720u * 1600u * 4u; off += 65536u)
    device(DISPLAY, scanout + off, 0x08000000u + off, 16);
  device_attrs = 0;
  *(volatile unsigned *)(DECON0_TRIG_CON - 0x19470000u + DECON0_VA) = DECON0_TRIG_UNMASK;
  __asm__ volatile("dsb sy" ::: "memory");
}

static void tokay_usb_start(void) {}
static void tokay_usb_stop(void) {}
void tokay_on_stop(void) {}
static void tokay_fp_attach(seL4_CPtr state_frame, seL4_CPtr cmd_frame) {
  (void)state_frame;
  (void)cmd_frame;
}
static void tokay_watchdog_tick(void) {}
