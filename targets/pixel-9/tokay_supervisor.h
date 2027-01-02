#pragma once
/* Pixel 9 Supervisor backend. RAM pools are provisional until the live FDT is
 * retrieved. Display uses the proven DPP0 live framebuffer and DECON trigger.
 * Physical layout:
 *   0xa0000000  128 MiB kernel/root/service RAM, then 16 MiB initfs at 0xa8000000
 *   0xa9000000  two 8 MiB Open Runtime surfaces
 *   0xaa000000  fallback RAM scanout (not a claimed panel framebuffer)
 *   0xb0000000  64 MiB app pool, then 32 MiB at 0xb4000000
 *   0xb6200000  secure DRAM (0x9e00000): never assigned to applications
 *   0xc0000000  32 MiB app pool, then 16 MiB at 0xc2000000
 *   0xc3000000  seclog (0x90000): never assigned to applications
 *   0xc8000000  128 MiB app pool (272 MiB total)
 *   0xd0000000  4 MiB camera fixture
 */
#include "loader/display.h"
#ifdef TOKAY_QEMU
#define TOKAY_PA_INITFS   0x4a000000u
#define TOKAY_PA_SURFACE0 0x58000000u
#define TOKAY_PA_SURFACE1 0x58800000u
#define TOKAY_PA_SCANOUT  0x79450000u
#define TOKAY_PA_NATIVE   0x79c00000u
#define TOKAY_PA_POOL0    0x50000000u
#define TOKAY_PA_POOL1    0x60000000u
#define TOKAY_PA_POOL2    0x62000000u
#define TOKAY_PA_POOL3    0x64000000u
#define TOKAY_PA_POOL4    0x68000000u
#define TOKAY_PA_CAMERA   0x59000000u
#define TOKAY_PA_DPP      0x48000000u
#define TOKAY_PA_DECON    0x48010000u
#define TOKAY_PA_WDT0     0x48020000u
#define TOKAY_PA_WDT1     0x48030000u
#else
#define TOKAY_PA_INITFS   0xa8000000u
#define TOKAY_PA_SURFACE0 0xa9000000u
#define TOKAY_PA_SURFACE1 0xa9800000u
#define TOKAY_PA_SCANOUT  0xaa000000u
#define TOKAY_PA_NATIVE   0xd1000000u /* fallback only; live DPP0 base is preferred */
#define TOKAY_PA_POOL0    0xb0000000u
#define TOKAY_PA_POOL1    0xb4000000u
#define TOKAY_PA_POOL2    0xc0000000u
#define TOKAY_PA_POOL3    0xc2000000u
#define TOKAY_PA_POOL4    0xc8000000u
#define TOKAY_PA_CAMERA   0xd0000000u
#define TOKAY_PA_DPP      0x19900000u
#define TOKAY_PA_DECON    0x19470000u
#define TOKAY_PA_WDT0     0x10060000u
#define TOKAY_PA_WDT1     0x10070000u
#endif

_Static_assert(!(TOKAY_PA_INITFS & 0x00ffffffu), "initfs must be 16 MiB aligned");
_Static_assert(!(TOKAY_PA_SURFACE0 & 0x007fffffu), "surface 0 must be 8 MiB aligned");
_Static_assert(!(TOKAY_PA_SURFACE1 & 0x007fffffu), "surface 1 must be 8 MiB aligned");
_Static_assert(!(TOKAY_PA_SCANOUT & 0x0000ffffu), "scanout must be 64 KiB aligned");
_Static_assert(!(TOKAY_PA_NATIVE & 0x0000ffffu), "native scanout must be 64 KiB aligned");
_Static_assert(1080u * 2424u * 4u <= 0x00a00000u, "native scanout fits its mapping");
_Static_assert(1080u * 2424u * 4u > 0x009f0000u, "native scanout needs 160 frames");
_Static_assert(!(TOKAY_PA_POOL0 & 0x03ffffffu), "pool 0 must be 64 MiB aligned");
_Static_assert(!(TOKAY_PA_POOL1 & 0x01ffffffu), "pool 1 must be 32 MiB aligned");
_Static_assert(!(TOKAY_PA_POOL2 & 0x01ffffffu), "pool 2 must be 32 MiB aligned");
_Static_assert(!(TOKAY_PA_POOL3 & 0x00ffffffu), "pool 3 must be 16 MiB aligned");
_Static_assert(!(TOKAY_PA_POOL4 & 0x07ffffffu), "pool 4 must be 128 MiB aligned");
#ifndef TOKAY_QEMU
_Static_assert(TOKAY_PA_POOL0 + (1ul << 26) <= 0xb6200000u, "pool 0 enters secure DRAM");
_Static_assert(TOKAY_PA_POOL1 + (1ul << 25) <= 0xb6200000u, "pool 1 enters secure DRAM");
_Static_assert(TOKAY_PA_POOL2 + (1ul << 25) <= 0xc3000000u, "pool 2 enters seclog");
_Static_assert(TOKAY_PA_POOL3 + (1ul << 24) <= 0xc3000000u, "pool 3 enters seclog");
_Static_assert(TOKAY_PA_POOL4 >= 0xc3090000u, "pool 4 enters seclog");
#endif

#define board_wire_devices tokay_wire_devices
#define board_map_devices tokay_map_devices
#define board_open_memory tokay_open_memory
#define board_camera_frame tokay_camera_frame
#define board_display_map tokay_display_map
#define board_usb_start tokay_usb_start
#define board_wire_probe tokay_wire_checkpoint
#define board_usb_stop tokay_usb_stop
#define board_fp_attach tokay_fp_attach
#define board_watchdog_tick tokay_watchdog_tick

static void tokay_watchdog_tick(void);
static void tokay_watchdog_one(unsigned long va);
static void tokay_log_puts(const char *s);
static void tokay_log_hex(unsigned v);
enum { DPP0_VA = 0x0e100000, DECON0_VA = 0x0e101000 };
/* The Supervisor's own windows for the USB path, beside the display's. */
// The DWC3's own registers all live in one 4 KiB page at 0x1121c000 - GCTL at
// 0xc110, the PHY interface at 0xc200 and 0xc2c0, the event ring at 0xc400 and
// the device registers from 0xc700 - so the window is one page, like the
// display's, and not the 64 KiB the whole controller would be.
enum { USB_S2MPU_VA = 0x0e104000, USB_PHY_VA = 0x0e105000, USB_CORE_VA = 0x0e106000 };
static unsigned tokay_report[6];
#if defined(VIOLET_TOKAY_RESET_ROOT_ENTRY) || defined(VIOLET_TOKAY_RESET_WIRE_DEVICES) || defined(VIOLET_TOKAY_RESET_AFTER_WIRE) || defined(VIOLET_TOKAY_RESET_SERVICES_STARTED) || defined(VIOLET_TOKAY_RESET_HEALTH_TICK) || defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN) || defined(VIOLET_TOKAY_RESET_ON_STOP)
static void tokay_diagnostic_reset(void);
#endif

// Which of the three USB windows this port adds have been handed to the
// Supervisor: 1 the S2MPU, 2 the eUSB2 PHY, 4 the DWC3, 8 the display windows
// after them.

// How far the startup got: the last checkpoint reached, kept in the Supervisor's
// own RAM so it survives the trial's reset. A probe image reads it back through
// --radio-report and the length of its hold. It must not reset here: an
// unconditional reset makes everything after it dead code, and the linker
// strips the Supervisor to a stub - which is exactly what happened.
volatile unsigned tokay_startup_value;

static void tokay_wire_checkpoint(unsigned v) {
  static const char hex[] = "0123456789abcdef";
  tokay_startup_value = v;
  /* The kernel console parses this marker and halts at a length that carries
   * the value, which is the only channel a trial has: DRAM does not survive a
   * boot image download, and the bootloader rewrites the ramoops zone. */
  tokay_log_puts("TOKAY-STARTUP-");
  for (int shift = 28; shift >= 0; shift -= 4) seL4_DebugPutChar(hex[(v >> shift) & 15]);
  tokay_log_puts(";\n");
}

/* Touch's device windows. A device untyped's cursor only moves forward, so
 * they are carved in tokay_wire_devices() in physical address order - between
 * the watchdogs and the USB path's windows - and mapped into Touch's VSpace
 * later, in tokay_map_devices(). Mapping the S2MPU at 0x11070000 first left the
 * cursor past Touch's 0x11001000 window and the request for it stopped the
 * boot. */
enum { TOKAY_TOUCH_WINDOWS = 96 };
static struct { unsigned pa, va, bits; seL4_CPtr cap; } tokay_touch[TOKAY_TOUCH_WINDOWS];
static unsigned tokay_touch_count;

static void tokay_touch_carve(unsigned pa, unsigned va, unsigned bits) {
  if (tokay_touch_count >= TOKAY_TOUCH_WINDOWS) stop();
  tokay_touch[tokay_touch_count].pa = pa;
  tokay_touch[tokay_touch_count].va = va;
  tokay_touch[tokay_touch_count].bits = bits;
  tokay_touch[tokay_touch_count].cap = device_untyped(pa, bits);
  tokay_touch_count++;
}

static void tokay_wire_devices(void) {
  device_attrs = 0;
  /* device_untyped cursors are address-ordered. Allocate every low MMIO page
   * before the Open Runtime log and /apps; display_map() reuses these VAs. */
#ifdef TOKAY_QEMU
  device(0, TOKAY_PA_DPP, DPP0_VA, 12);
  device(0, TOKAY_PA_DECON, DECON0_VA, 12);
  device(0, TOKAY_PA_WDT0, 0x0e102000, 12);
  device(0, TOKAY_PA_WDT1, 0x0e103000, 12);
#else
  device(0, TOKAY_PA_WDT0, 0x0e102000, 12);
  device(0, TOKAY_PA_WDT1, 0x0e103000, 12);
  tokay_wire_checkpoint(10);
  /* Every device window in ascending physical address order: Touch's are
   * carved as untypeds and mapped into its VSpace in tokay_map_devices(), the
   * USB path's three and the display's two are the Supervisor's and are mapped
   * here. */
  tokay_touch_count = 0;
#ifndef VIOLET_TOKAY_NO_TOUCH
  tokay_touch_carve(0x10840000u, 0x0900d000u, 12);
  tokay_touch_carve(0x11001000u, 0x0900b000u, 12);
  tokay_touch_carve(0x11002000u, 0x0900c000u, 12);
  tokay_touch_carve(0x11003000u, 0x0900a000u, 12);
  tokay_touch_carve(0x11021000u, 0x09009000u, 12);
#endif
  /* The USB path's three windows: the S2MPU in front of the controller's DMA,
   * the eUSB2 PHY, and the DWC3 itself. */
  device(0, 0x11070000ul, USB_S2MPU_VA, 12);
  tokay_wire_checkpoint(11);
  device(0, 0x11110000ul, USB_PHY_VA, 12);
  tokay_wire_checkpoint(12);
#ifndef VIOLET_TOKAY_NO_TOUCH
  tokay_touch_carve(0x111d0000u, 0x09006000u, 12);
#endif
  device(0, 0x1121c000ul, USB_CORE_VA, 12);
  tokay_wire_checkpoint(13);
#ifndef VIOLET_TOKAY_NO_TOUCH
  tokay_touch_carve(0x15060000u, 0x0900f000u, 12);
  tokay_touch_carve(0x15110000u, 0x0900e000u, 12);
  /* The event ring (88 pages) is left out of this build: carving it took the
   * trial to a halt the report did not ask for, and this narrows that to the
   * ring rather than to Touch's eight single windows. */
  if (0) for (unsigned off = 0; off < 0x58000u; off += 0x1000u)
    tokay_touch_carve(0x15700000u + off, 0x08c00000u + off, 12);
#endif
  device(0, TOKAY_PA_DECON, DECON0_VA, 12);
  device(0, TOKAY_PA_DPP, DPP0_VA, 12);
#endif
#ifdef TOKAY_QEMU
  /* Use the shipped QEMU service fixtures and their proven ascending order.
   * Frames stay in the bootstrap VSpace until map_devices() grants them. */
  for (unsigned i = 0; i < sizeof(devices) / sizeof(*devices); i++) {
    unsigned bits = devices[i].bits ? devices[i].bits : 12;
    device_attrs = devices[i].pa >= 0x40000000 ? seL4_ARM_PageCacheable : 0;
    device(0, devices[i].pa,
           bits == 16 ? 0x0c0f0000 : devices[i].id ? 0x0c000000 + i * PAGE : devices[i].va, bits);
    devices[i].frame = WINDOW_FIRST;
    devices[i].pieces = WINDOW_COUNT;
    devices[i].piece_bits = window_bits;
    if (bits == 16)
      for (unsigned k = 0; k < devices[i].pieces; k++)
        check(seL4_ARM_Page_Unmap(devices[i].frame + k));
  }
  device_attrs = seL4_ARM_PageCacheable;
  report = device(0, 0x49300000u, 0x09100000u, 12);
  const struct archive *staged = device(0, 0x49400000u, 0x09400000u, 21);
  const struct archive *previous = device(0, 0x49600000u, 0x09600000u, 21);
  inbox = device(0, 0x49800000u, 0x09800000u, 20);
  local_catalog = device(0, 0x49a00000u, 0x09a00000u, 21);
  new_catalog = device(0, 0x49c00000u, 0x09c00000u, 21);
  device_attrs = 0;
  if (!generation || source == 3) source = staged->magic ? 1 : 0;
  if (source == 1 && !parse(staged, CATALOG_LIMIT)) source = 2;
  if (source == 2 && !parse(previous, CATALOG_LIMIT)) source = 0;
  /* The package-volume block fixture is not a Pixel persistent store. */
  volume_bank = 0;
#else
  report = tokay_report;
  source = 0;
  volume_bank = 0;
#endif
  tokay_wire_checkpoint(14);
  tokay_watchdog_tick();
  tokay_wire_checkpoint(15);   // every device window is mapped
#ifdef VIOLET_TOKAY_RESET_WIRE_DEVICES
  tokay_diagnostic_reset();
#endif
}
static void tokay_map_devices(void) {
#ifdef TOKAY_QEMU
  for (unsigned i = 0; i < sizeof(devices) / sizeof(*devices); i++) {
    struct device_page d = devices[i];
    struct task *t = &procs[d.id].task;
    if (d.id == OPEN_RT && net_page(d.va)) t = net_task(t);
    if (d.id == OPEN_RT && bt_page(d.va)) t = bt_task(t);
    if (!t || !t->pd) continue;
    bool ro = d.pa == 0x49003000 || d.pa == 0x49005000 || d.pa == 0x49120000 ||
              d.pa == 0x49121000 || d.pa == 0x49124000 ||
              (d.pa >= 0x49140000 && d.pa <= 0x49180000) || d.pa == 0x491a0000;
    seL4_CapRights_t rights = ro ? seL4_CanRead : seL4_AllRights;
    seL4_ARM_VMAttributes attrs = seL4_ARM_ExecuteNever;
    if (d.pa >= 0x40000000) attrs |= seL4_ARM_PageCacheable;
    for (unsigned k = 0; k < d.pieces; k++) {
      check(seL4_ARM_Page_Unmap(d.frame + k));
      check(seL4_ARM_Page_Map(d.frame + k, t->pd, d.va + ((seL4_Word)k << d.piece_bits), rights, attrs));
    }
  }
  /* The Sentinel gets the root-key blob read-only, never through Open Runtime. */
  for (unsigned i = 0; i < sizeof(devices) / sizeof(*devices); i++)
    if (devices[i].pa == 0x49003000 && procs[SENTINEL].task.pd) {
      unsigned copy = next_slot++;
      check(seL4_CNode_Copy(seL4_CapInitThreadCNode, copy, SEL4_DEPTH, seL4_CapInitThreadCNode,
                            devices[i].frame, SEL4_DEPTH, seL4_CanRead));
      check(seL4_ARM_Page_Map(copy, procs[SENTINEL].task.pd, SENTINEL_ROOT_KEY, seL4_CanRead,
                              seL4_ARM_PageCacheable | seL4_ARM_ExecuteNever));
    }
#else
  /* Touch alone owns its reset GPIO, USI2 clocks/configuration, SPI20 and the
   * ACPM channel used only for its two rails. Its windows were carved in
   * tokay_wire_devices(), in physical address order; each untyped becomes a
   * frame here and is mapped into Touch's VSpace. */
#ifndef VIOLET_TOKAY_NO_TOUCH
  if (procs[TOUCH].task.pd) {
    device_attrs = 0;
    for (unsigned i = 0; i < tokay_touch_count; i++) {
      /* AArch64 has no 64 KiB frame: a 64 KiB window is sixteen 4 KiB pages,
       * which is what map_device_rights() made of it before. */
      /* The allocator's own free-slot check, which this loop did not have: a
       * slot past boot->empty.end is not a capability address the root CNode
       * resolves, and the syscall that names it takes a cap fault. */
      if (next_slot >= boot->empty.end) stop();
      seL4_CPtr frame = next_slot++;
      check(seL4_Untyped_Retype(tokay_touch[i].cap, seL4_ARM_SmallPageObject, 0,
                                seL4_CapInitThreadCNode, 0, 0, frame, 1));
      check(seL4_ARM_Page_Map(frame, procs[TOUCH].task.pd, tokay_touch[i].va, seL4_AllRights,
                              device_attrs | seL4_ARM_ExecuteNever));
    }
    tokay_log_puts("tokay touch: MMIO mapped\n");
  }
#endif
  /* Required offline services get ordinary RAM fixtures, not QEMU MMIO. */
  if (procs[STORAGE].task.pd) {
    /* Zero means "no virtio block device": Storage answers offline normally. */
    map_shared(create(ram, seL4_ARM_SmallPageObject), &procs[STORAGE].task, 0x0a000000u, seL4_AllRights);
  }
  for (unsigned off = 0; off < NET_EXTENT; off += PAGE) {
    unsigned va = NET_PAGES + off;
    struct task *t = bt_page(va) ? bt_task(&procs[OPEN_RT].task) : net_task(&procs[OPEN_RT].task);
    if (t && t->pd) map_shared(create(ram, seL4_ARM_SmallPageObject), t, va, seL4_AllRights);
  }
  if (procs[SENTINEL].task.pd) {
    seL4_CPtr root_key = create(ram, seL4_ARM_SmallPageObject);
    if (procs[STORAGE].task.pd)
      map_shared(root_key, &procs[STORAGE].task, 0x0b004000u, seL4_CanRead);
    map_shared(root_key, &procs[SENTINEL].task, SENTINEL_ROOT_KEY, seL4_CanRead);
  }
#endif
}

static void tokay_open_memory(struct task *t) {
  mapping = t;
  device_attrs = 0;
  /* The build checks initfs <= 16 MiB. Mapping only that real window keeps
   * the following surfaces/pools in ascending device-untyped order. */
  device_attrs = seL4_ARM_PageCacheable;
  map_device_rights(TOKAY_PA_INITFS, 0x10000000u, 24, seL4_CanRead);
  device_attrs = 0;
#ifndef TOKAY_QEMU
  /* The hardware log is ordinary RAM; no fixed device-untyped is needed. */
  seL4_CPtr open_log = create(ram, seL4_ARM_SmallPageObject);
  map_shared(open_log, &procs[OPEN_RT].task, 0x09000000u, seL4_AllRights);
#if defined(VIOLET_TOKAY_OPEN_CONSOLE) || defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN)
  map_shared(open_log, &bootstrap, 0x09750000u, seL4_CanRead);
#endif
#endif
  /* Pool 0 precedes the QEMU surfaces; the other four follow them. All five
   * untypeds avoid secure DRAM and seclog and match BOARD_POOL_BITS_TOKAY. */
  tokay_log_puts("tokay pool 0 ");
  tokay_log_hex(TOKAY_PA_POOL0);
  tokay_log_puts("\n");
  give_pm(PM_SLOT_POOL, device_untyped(TOKAY_PA_POOL0, 26));
  open_surface(TOKAY_PA_SURFACE0, 0);
  open_surface(TOKAY_PA_SURFACE1, 1);
  static const unsigned pool_pas[4] = {TOKAY_PA_POOL1, TOKAY_PA_POOL2, TOKAY_PA_POOL3, TOKAY_PA_POOL4};
  static const unsigned char pool_bits[4] = {25, 25, 24, 27};
  for (unsigned i = 0; i < 4; i++) {
    tokay_log_puts("tokay pool ");
    tokay_log_hex(i + 1);
    tokay_log_puts(" ");
    tokay_log_hex(pool_pas[i]);
    tokay_log_puts("\n");
    give_pm(PM_SLOT_POOL + 1 + i, device_untyped(pool_pas[i], pool_bits[i]));
  }
  tokay_watchdog_tick();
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
  device_attrs = 0;
  /* DPP0/DECON0 were allocated before the RAM windows in wire_devices(). */
  unsigned native = *(volatile unsigned *)(DPP0_VA + 0x40u);
  if (!dpp_live_base_valid(native)) native = TOKAY_PA_NATIVE;
  tokay_log_puts("tokay display: native scanout ");
  tokay_log_hex(native);
  tokay_log_puts("\n");
  device_attrs = seL4_ARM_PageCacheable;
  /* The compositor owns a packed 720 x 1600 logical buffer. The panel reads a
   * separate native 1080 x 2424 buffer; Display scales and cleans between them. */
  for (unsigned off = 0; off < 720u * 1600u * 4u; off += 65536u)
    device(DISPLAY, TOKAY_PA_SCANOUT + off, 0x08000000u + off, 16);
  for (unsigned off = 0; off < 0x00a00000u; off += 65536u)
    device(DISPLAY, native + off, 0x0b200000u + off, 16);
  device_attrs = 0;
  *(volatile unsigned *)(DECON0_VA + 0x30u) = DECON0_TRIG_UNMASK;
  __asm__ volatile("dsb sy" ::: "memory");
}

#if defined(VIOLET_TOKAY_RESET_ROOT_ENTRY) || defined(VIOLET_TOKAY_RESET_WIRE_DEVICES) || defined(VIOLET_TOKAY_RESET_AFTER_WIRE) || defined(VIOLET_TOKAY_RESET_SERVICES_STARTED) || defined(VIOLET_TOKAY_RESET_HEALTH_TICK) || defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN) || defined(VIOLET_TOKAY_RESET_ON_STOP)
static void tokay_diagnostic_reset(void) {
#if defined(VIOLET_TOKAY_RESET_AFTER_WIRE) || defined(VIOLET_TOKAY_RESET_ROOT_ENTRY) || defined(VIOLET_TOKAY_RESET_SERVICES_STARTED) || defined(VIOLET_TOKAY_RESET_HEALTH_TICK) || defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN)
  /* Exit before the early APC watchdog: an Android return in roughly a normal
   * boot window proves this milestone, while a watchdog return proves it was
   * not reached. This is diagnostic-only and never enabled in the Home build. */
  register unsigned long x0 __asm__("x0") = 0x84000009ul;
  register unsigned long x1 __asm__("x1") = 0;
  register unsigned long x2 __asm__("x2") = 0;
  register unsigned long x3 __asm__("x3") = 0;
  __asm__ volatile("dsb sy; smc #0" :: "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
#else
  *(volatile unsigned *)0x0e102008u = 1;
  *(volatile unsigned *)0x0e103008u = 1;
  __asm__ volatile("dsb sy" ::: "memory");
#endif
  for (;;) seL4_Yield();
}
#endif

#if defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN)
static int tokay_open_log_contains(const char *marker) {
  volatile unsigned char *page = (volatile unsigned char *)0x09750000u;
  if (page[0] != 'O' || page[1] != 'L' || page[2] != 'O' || page[3] != 'G') return 0;
  const unsigned size = 4096 - 8;
  unsigned total = *(volatile unsigned *)(page + 4);
  unsigned valid = total < size ? total : size;
  for (unsigned at = 0; at < valid; at++) {
    unsigned i = 0;
    while (marker[i] && page[8 + (at + i) % size] == (unsigned char)marker[i]) i++;
    if (i && !marker[i]) return 1;
  }
  return 0;
}

#if defined(VIOLET_TOKAY_RESET_OPEN_READY) || defined(VIOLET_TOKAY_RESET_HOME_SHOWN)
static void tokay_diagnostic_log_check(void) {
#ifdef VIOLET_TOKAY_RESET_OPEN_READY
  static const char marker[] = "[open] ready: ";
#else
  static const char marker[] = "home: shown";
#endif
  if (tokay_open_log_contains(marker)) tokay_diagnostic_reset();
}
#endif
#endif

#ifdef VIOLET_TOKAY_RESET_HEALTH_TICK
static void tokay_diagnostic_health_tick(void) {
  static unsigned passes;
  if (++passes == 10) tokay_diagnostic_reset();
}
#endif

#ifdef VIOLET_TOKAY_OPEN_CONSOLE
static void tokay_open_console_poll(void) {
  volatile unsigned char *page = (volatile unsigned char *)0x09750000u;
  if (page[0] != 'O' || page[1] != 'L' || page[2] != 'O' || page[3] != 'G') return;
  const unsigned size = 4096 - 8;
  static unsigned seen;
  unsigned total = *(volatile unsigned *)(page + 4);
  if (seen > total || total - seen > size) seen = total < size ? 0 : total - size;
  while (seen < total) {
    seL4_DebugPutChar(page[8 + seen % size]);
    seen++;
  }
}
#endif

// ---- the USB diagnostics endpoint -----------------------------------------
// The loader's DWC3 driver, run from the Supervisor: the same register work
// that enumerates 1209:0002 in a RAM trial, with the three windows mapped
// through seL4 instead of identity and the DMA buffers in the Supervisor's own
// RAM, which is below 4 GiB. A failure leaves the system exactly as it was.
#include <stdint.h>
#include "loader/plog.h"
// The loader's short type names, which usb.c is written in.
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define EUSB2_BASE USB_PHY_VA
// The root task is linked at 0x100000 and loaded at 0xa0400000, and the loader
// hands the kernel stage_pv_off = root_pa - 0x100000 = 0xa0300000. A buffer's
// physical address is therefore its virtual one plus 0xa0300000. (0xa03f0000,
// which this carried for a while, is 0xf0000 out.)
#define USB_DMA_OF(ptr) ((u64)(uintptr_t)(ptr) + 0xa0300000ul)
static struct plog tokay_usb_log;
static int probe_read32(uint64_t addr, uint32_t *out) {
  *out = *(volatile uint32_t *)(uintptr_t)addr;
  return 0;
}
static int probe_write32(uint64_t addr, uint32_t value) {
  *(volatile uint32_t *)(uintptr_t)addr = value;
  return 0;
}
// The loader drops the cache line before reading what the controller wrote and
// cleans it after writing. `dc civac` is allowed at EL0 on this system - the
// Supervisor's own clean_to_memory and Storage's transfers both use it - so the
// Supervisor does the same, by virtual address.
static void cache_sync(uint64_t addr, uint64_t bytes) {
  uint64_t end = addr + bytes;
  for (addr &= ~63ul; addr < end; addr += 64) __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t read_counter(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}
static void read_cpu_state(uint64_t out[10]) {
  for (unsigned i = 0; i < 10; i++) out[i] = 0;
  uint64_t hz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  out[3] = hz;
}
#include "loader/usb.c"

static int tokay_usb_up;
static void tokay_usb_start(void) {
#ifdef VIOLET_TOKAY_RESET_AFTER_WIRE
  /* A prompt PSCI reset here proves root_main completed wire(). */
  tokay_diagnostic_reset();
#endif
#ifdef VIOLET_TOKAY_USB_REPORT_CAL
  // A calibration build: reset after exactly forty seconds whatever the
  // bring-up found, so a trial's length says whether this hook is reached at
  // all and what the channel's overhead is.
  {
    unsigned long long hz0 = vm_counter_frequency();
    unsigned long long until0 = vm_counter() + hz0 * 40ull;
    while (vm_counter() < until0) { }
    *(volatile unsigned *)0x0e102008u = 1;
    *(volatile unsigned *)0x0e103008u = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfe");
  }
#endif
  tokay_wire_checkpoint(20);   // the USB endpoint's hook is reached
#ifdef VIOLET_TOKAY_SKIP_USB_INIT
  /* A diagnostic build: the hook returns without touching the controller, to
   * see whether the bring-up is what halts the kernel right after this hook. */
  tokay_usb_up = 0;
  tokay_wire_checkpoint(21);
  return;
#endif
  // usb.c addresses the core as base + 0xc000 + offset, so the base handed to
  // it is the core page's address less that constant. It is never dereferenced.
  int result = tokay_usb_init(USB_CORE_VA - 0xc000u, USB_S2MPU_VA, &tokay_usb_log);
  tokay_wire_checkpoint(21);   // the controller is brought up (or failed)
  tokay_log_puts("tokay usb: init ");
  tokay_log_hex(result < 0 ? (unsigned)-result : 0u);
  tokay_log_puts(result ? " failed\n" : " ok, 1209:0002\n");
  tokay_usb_up = result == 0;
#ifdef VIOLET_TOKAY_USB_REPORT
  // A diagnostic build: after a successful bring-up, report the controller's
  // own state through the length of the trial and reset, so it can be compared
  // with the loader's, which is known to enumerate. The same five bits the
  // loader's --usb-report-value uses, waited out as 60 + bits seconds so a
  // bring-up failure (20 + its step) cannot be mistaken for one.
  //   1  GCTL PrtCapDir is 2, device mode
  //   2  DSTS bit 22 is clear, not halted
  //   4  DSTS bits 0-2 are not zero, a speed is negotiated
  //   8  DALEPENA is not zero, an endpoint is enabled
  //   16 DSTS bit 21 is clear, no device-controller error
  if (!result) {
    u32 gctl = 0, dsts = 0, dalepena = 0;
    unsigned bits = 0;
    if (!probe_read32(usb_base + USB_GCTL, &gctl) &&
        !probe_read32(usb_base + USB_DSTS, &dsts) &&
        !probe_read32(usb_base + USB_DALEPENA, &dalepena)) {
      if (((gctl >> 12) & 3) == 2) bits |= 1;
      if (!(dsts & (1u << 22))) bits |= 2;
      if ((dsts & 7) != 0) bits |= 4;
      if (dalepena != 0) bits |= 8;
      if (!(dsts & (1u << 21))) bits |= 16;
    } else {
      bits = 31;                     // a register read failed: not a state
    }
    tokay_log_puts("tokay usb state: ");
    tokay_log_hex(bits);
    tokay_log_puts("\n");
    unsigned long long hz2 = vm_counter_frequency();
    unsigned long long until2 = vm_counter() + hz2 * (60ull + bits);
    while (vm_counter() < until2) { }
    *(volatile unsigned *)0x0e102008u = 1;
    *(volatile unsigned *)0x0e103008u = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfe");
  }
#endif
  if (result) {
    // When the endpoint is not up there is no channel back but the length of
    // the trial: wait twenty seconds plus the step that stopped it, then
    // reset. A trial that runs its whole window is a bring-up that succeeded.
    unsigned long long hz = vm_counter_frequency();
    unsigned long long until = vm_counter() + hz * (20ull + (unsigned long long)(-result));
    while (vm_counter() < until) { }
    // the same watchdog reset tokay_diagnostic_reset uses when no checkpoint
    // macro is set: both mapped watchdogs, which the Supervisor owns
    *(volatile unsigned *)0x0e102008u = 1;
    *(volatile unsigned *)0x0e103008u = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfe");
  }
}
static void tokay_usb_stop(void) { tokay_usb_up = 0; }
void tokay_on_stop(void) {
  /* The stop path reports through the same marker the startup checkpoints use:
   * the kernel halts at a length that carries the value. 50 + the failed
   * check's error code, or 70 when stop() was reached with no check failing;
   * +12 when the stop came from a device request. */
  {
    /* What stopped the Supervisor, in a range that keeps the kernel's halt
     * before the bootloader's watchdog (a halt at 4 + v seconds resets 38
     * seconds later, and the watchdog fires at about 98):
     *   40-47  the failed check is at supervisor.c 2528-2535 (the GPU block)
     *   48     a check failed inside memory.h (the allocator's retype)
     *   49     a bare stop() - no check failed
     *   50     a check failed anywhere else */
    static const unsigned known[] = {
        0x10840000u, 0x11001000u, 0x11002000u, 0x11003000u, 0x11021000u,
        0x111d0000u, 0x15060000u, 0x15110000u, 0x15700000u,
    };
    unsigned line = (unsigned)check_failed[0];
    unsigned v;
    /* Every code has to halt before the bootloader's watchdog, which fires
     * about 38 seconds into a trial that never halts: 1000 + 72 * 200 ticks is
     * 30.8 seconds. The codes are four apart so a half-second of jitter cannot
     * move one onto another. */
#ifdef TOKAY_STOP_CALLER
    /* A bare stop() has no line, so its caller's address page is what names it:
     * v = (stop_caller >> 12) & 31. */
    v = (unsigned)(((unsigned long)stop_caller >> 12) & 31u);
#elif defined(TOKAY_STOP_LINE)
    /* The failing check's line, exactly, for the window the last trials named:
     * v = line - 256, which at 0.4 s per unit separates neighbouring lines
     * against the channel's jitter. 90 is a check outside the window, 91 a bare
     * stop. */
    if (!line) v = 91u;
    else if (line >= 256u && line <= 319u) v = line - 256u;
    else v = 90u;
#elif defined(TOKAY_STOP_ERR)
    /* The failed check's seL4 error code instead of its line bucket: 40 + the
     * code for a check in the 256-319 window (the Touch mapping), 60 + the code
     * for one anywhere else. The codes are 0 NoError, 1 InvalidArgument,
     * 2 InvalidCapability, 3 IllegalOperation, 4 RangeError, 5 AlignmentError,
     * 6 FailedLookup, 7 TruncatedMessage, 8 DeleteFirst, 9 RevokeFirst,
     * 10 NotEnoughMemory. */
    {
      unsigned code = (unsigned)check_failed[1] & 15u;
      if (!line) v = 68u;
      else if (line >= 256u && line <= 319u) v = 40u + code;
      else v = 60u + code;
    }
#else
    if (!line) {
      v = 68u;                                  /* a bare stop() */
    } else if (line >= 256u && line <= 319u) {
      v = 40u + 4u * ((line - 256u) >> 4);       /* the window the last trials named, in 16-line buckets */
    } else if (line < 1024u) {
      v = 56u;
    } else if (line < 4096u) {
      v = 60u;
    } else {
      v = 64u;
    }
#endif
    tokay_wire_checkpoint(v);
  }
#ifdef VIOLET_TOKAY_STOP_REPORT
  // A diagnostic build: report where the Supervisor stopped through the length
  // of the trial, and reset. A trial that runs its whole window never came
  // here, which is itself the answer.
  //   1, 2, 3  the device request that failed was the S2MPU, the eUSB2 PHY or
  //             the DWC3 window this port maps
  //   4        a device request failed at all
  //   8        a check failed
  //   bits 4-5 the device request's stage
  {
    unsigned v = 0;
    unsigned pa = (unsigned)device_request_pa;
    if (pa == 0x11070000u) v |= 1;
    else if (pa == 0x11110000u) v |= 2;
    else if (pa == 0x11210000u) v |= 3;
    if (device_request_stage) v |= 4;
    if (check_failed[1]) v |= 8;
    v |= (device_request_stage & 3u) << 4;
    // One second plus the value, so a stop is always at least a second and
    // never more than 65: a trial that runs its 120-second window cannot be
    // mistaken for one that stopped here, whatever the return costs.
    unsigned long long hz = vm_counter_frequency();
    unsigned long long until = vm_counter() + hz * (1ull + v);
    while (vm_counter() < until) { }
    *(volatile unsigned *)0x0e102008u = 1;
    *(volatile unsigned *)0x0e103008u = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfe");
  }
#endif
  tokay_log_puts("tokay supervisor stop: line ");
  tokay_log_hex(check_failed[0]);
  tokay_log_puts(" error ");
  tokay_log_hex(check_failed[1]);
  tokay_log_puts(" caller ");
  tokay_log_hex((unsigned)stop_caller);
  tokay_log_puts(" device ");
  tokay_log_hex((unsigned)device_request_pa);
  tokay_log_puts(" bits ");
  tokay_log_hex(device_request_bits);
  tokay_log_puts(" stage ");
  tokay_log_hex(device_request_stage);
  tokay_log_puts(" map-error ");
  tokay_log_hex(device_request_error);
  tokay_log_puts(" index ");
  tokay_log_hex(device_request_index);
  tokay_log_puts(" start ");
  tokay_log_hex((unsigned)device_request_start);
  tokay_log_puts(" size ");
  tokay_log_hex(device_request_size);
  tokay_log_puts(" next ");
  tokay_log_hex(next_slot);
  tokay_log_puts("\n");
#ifndef TOKAY_QEMU
  for (unsigned i = 0; i < boot->untyped.end - boot->untyped.start; i++) {
    seL4_UntypedDesc d = boot->untypedList[i];
    if (!d.isDevice || d.paddr < 0xa0000000u || d.paddr >= 0xd0000000u) continue;
    tokay_log_puts("U ");
    tokay_log_hex(i);
    tokay_log_puts(" ");
    tokay_log_hex((unsigned)d.paddr);
    tokay_log_puts(" size ");
    tokay_log_hex(d.sizeBits);
    tokay_log_puts(" cursor ");
    tokay_log_hex((unsigned)cursor[i]);
    tokay_log_puts("\n");
  }
#endif
  tokay_log_puts("tokay open fault:");
  for (unsigned i = 0; i < 6; i++) {
    tokay_log_puts(" ");
    tokay_log_hex(open_fault[i]);
  }
  tokay_log_puts("\ntokay last fault:");
  for (unsigned i = 0; i < 6; i++) {
    tokay_log_puts(" ");
    tokay_log_hex(last_fault[i]);
  }
  tokay_log_puts("\n");
#ifdef VIOLET_TOKAY_RESET_ON_STOP
  tokay_diagnostic_reset();
#endif
}
static void tokay_fp_attach(seL4_CPtr state_frame, seL4_CPtr cmd_frame) {
  (void)state_frame;
  (void)cmd_frame;
}
static void tokay_watchdog_one(unsigned long va) {
  // Exynos WDT: WTCON bit 5 enables the timer, WTDAT holds the reload value
  // and WTCNT0 is the live counter. Preserve a disabled watchdog; reload an
  // enabled one without changing its clock, interrupt or reset configuration.
  volatile unsigned *wdt = (volatile unsigned *)va;
  if (!(wdt[0] & (1u << 5))) return;
  wdt[2] = wdt[1];
  __asm__ volatile("dsb sy" ::: "memory");
}

static void tokay_watchdog_tick(void) {
  // The USB endpoint's events, serviced from the health tick: the controller
  // is configured once in tokay_usb_start and needs polling to answer.
  tokay_wire_checkpoint(76);   // about to poll the USB endpoint
  if (tokay_usb_up) tokay_usb_poll();
  tokay_wire_checkpoint(77);   // the poll returned
#ifdef VIOLET_TOKAY_WDT_MAINTENANCE
  // Keep a running system alive. RAM-trial deadlines use the physical timer's
  // explicit PSCI reset, so there is no maintenance cutoff to force a reset.
  tokay_watchdog_one(0x0e102000);
  tokay_watchdog_one(0x0e103000);
#ifdef VIOLET_TOKAY_WDT_DEBUG
  // A low-rate handset-only check that this loop runs and both enabled
  // watchdogs accept their reload. It is independent of Open Runtime logging.
  static unsigned long long next_report;
  unsigned long long now = vm_counter();
  if (now >= next_report) {
    unsigned long long hz = vm_counter_frequency();
    next_report = now + (hz ? hz : 24576000) * 30;
    volatile unsigned *wdt0 = (volatile unsigned *)0x0e102000;
    volatile unsigned *wdt1 = (volatile unsigned *)0x0e103000;
    tokay_log_puts("tokay wdt: ");
    tokay_log_hex(wdt0[0]);
    tokay_log_puts(" ");
    tokay_log_hex(wdt0[1]);
    tokay_log_puts(" ");
    tokay_log_hex(wdt0[2]);
    tokay_log_puts(" / ");
    tokay_log_hex(wdt1[0]);
    tokay_log_puts(" ");
    tokay_log_hex(wdt1[1]);
    tokay_log_puts(" ");
    tokay_log_hex(wdt1[2]);
    tokay_log_puts("\n");
  }
#endif
#endif
}
