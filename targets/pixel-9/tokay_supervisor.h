#pragma once
/* Minimal Pixel 9 Supervisor backend. Only RAM is mapped; no MMIO is touched.
 * Physical layout (all provisional until the live FDT is retrieved):
 *   0xa0000000  kernel + root (loader)
 *   0xa0800000  96 MiB initfs window
 *   0xa6800000  two 8 MiB Open Runtime surfaces
 *   0xa7800000  4.5 MiB RAM scanout for Display (no panel is claimed)
 *   0xa8000000  128 MiB app pool, then 256 MiB at 0xb0000000 (384 MiB total)
 *   0xc0000000  4 MiB camera fixture
 */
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

static void tokay_display_map(void) {
  /* RAM scanout only. It is not a bootloader framebuffer and reaches no panel. */
  device_attrs = seL4_ARM_PageCacheable;
  for (unsigned off = 0; off < 720u * 1600u * 4u; off += 65536u)
    device(DISPLAY, TOKAY_PA_SCANOUT + off, 0x08000000u + off, 16);
  device_attrs = 0;
}

static void tokay_usb_start(void) {}
static void tokay_usb_stop(void) {}
void tokay_on_stop(void) {}
static void tokay_fp_attach(seL4_CPtr state_frame, seL4_CPtr cmd_frame) {
  (void)state_frame;
  (void)cmd_frame;
}
static void tokay_watchdog_tick(void) {}
