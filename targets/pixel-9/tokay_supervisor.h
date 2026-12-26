#pragma once
/* Pixel 9 Supervisor backend. RAM pools are provisional until the live FDT is
 * retrieved. Display uses the proven DPP0 live framebuffer and DECON trigger.
 * Physical layout:
 *   0xa0000000  128 MiB kernel/root/service RAM, then 16 MiB initfs at 0xa8000000
 *   0xa9000000  two 8 MiB Open Runtime surfaces
 *   0xaa000000  fallback RAM scanout (not a claimed panel framebuffer)
 *   0xb0000000  128 MiB app pool, then 256 MiB at 0xc0000000 (384 MiB total)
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
#define TOKAY_PA_POOL1    0xc0000000u
#define TOKAY_PA_CAMERA   0xd0000000u
#define TOKAY_PA_DPP      0x19900000u
#define TOKAY_PA_DECON    0x19470000u
#define TOKAY_PA_WDT0     0x10060000u
#define TOKAY_PA_WDT1     0x10070000u
#define TOKAY_PA_USI2_CMU 0x11000000u
#define TOKAY_PA_USI2_CFG 0x11020000u
#define TOKAY_PA_SPI20    0x111d0000u
_Static_assert(TOKAY_PA_WDT1 < TOKAY_PA_USI2_CMU && TOKAY_PA_USI2_CMU < TOKAY_PA_USI2_CFG &&
               TOKAY_PA_USI2_CFG < TOKAY_PA_SPI20 && TOKAY_PA_SPI20 < TOKAY_PA_DECON &&
               TOKAY_PA_DECON < TOKAY_PA_DPP, "Touch and display MMIO allocation order");
_Static_assert(TOKAY_PA_SURFACE1 < TOKAY_PA_SCANOUT && TOKAY_PA_SCANOUT < TOKAY_PA_POOL0,
               "logical scanout must be allocated before the app pools");
#endif

_Static_assert(!(TOKAY_PA_INITFS & 0x00ffffffu), "initfs must be 16 MiB aligned");
_Static_assert(!(TOKAY_PA_SURFACE0 & 0x007fffffu), "surface 0 must be 8 MiB aligned");
_Static_assert(!(TOKAY_PA_SURFACE1 & 0x007fffffu), "surface 1 must be 8 MiB aligned");
_Static_assert(!(TOKAY_PA_SCANOUT & 0x0000ffffu), "scanout must be 64 KiB aligned");
_Static_assert(!(TOKAY_PA_NATIVE & 0x0000ffffu), "native scanout must be 64 KiB aligned");
_Static_assert(1080u * 2424u * 4u <= 0x00a00000u, "native scanout fits its mapping");
_Static_assert(1080u * 2424u * 4u > 0x009f0000u, "native scanout needs 160 frames");
_Static_assert(!(TOKAY_PA_POOL0 & 0x07ffffffu), "pool 0 must be 128 MiB aligned");
_Static_assert(!(TOKAY_PA_POOL1 & 0x0fffffffu), "pool 1 must be 256 MiB aligned");

#define board_wire_devices tokay_wire_devices
#define board_map_devices tokay_map_devices
#define board_open_memory tokay_open_memory
#define board_camera_frame tokay_camera_frame
#define board_display_map tokay_display_map
#define board_usb_start tokay_usb_start
#define board_usb_stop tokay_usb_stop
#define board_fp_attach tokay_fp_attach
#define board_watchdog_tick tokay_watchdog_tick

static void tokay_watchdog_tick(void);
static void tokay_watchdog_one(unsigned long va);
static void tokay_log_puts(const char *s);
static void tokay_log_hex(unsigned v);
enum { DPP0_VA = 0x0e100000, DECON0_VA = 0x0e101000 };
static unsigned tokay_report[6];
static seL4_CPtr tokay_dpp_frame, tokay_touch_frames[3];
#if defined(VIOLET_TOKAY_RESET_WIRE_DEVICES) || defined(VIOLET_TOKAY_RESET_AFTER_WIRE) || defined(VIOLET_TOKAY_RESET_ON_STOP)
static void tokay_diagnostic_reset(void);
#endif

static void tokay_wire_devices(void) {
  device_attrs = 0;
  /* device_untyped cursors are address-ordered. Allocate every low MMIO page
   * before the Open Runtime log and /apps; display_map() reuses these VAs. */
#ifdef TOKAY_QEMU
  device(0, TOKAY_PA_DPP, DPP0_VA, 12);
  tokay_dpp_frame = WINDOW_FIRST;
  device(0, TOKAY_PA_DECON, DECON0_VA, 12);
  device(0, TOKAY_PA_WDT0, 0x0e102000, 12);
  device(0, TOKAY_PA_WDT1, 0x0e103000, 12);
#else
  device(0, TOKAY_PA_WDT0, 0x0e102000, 12);
  device(0, TOKAY_PA_WDT1, 0x0e103000, 12);
  /* Touch owns its USI2 clock gate and SPI20; no other process sees them.
   * Keep the frames in bootstrap until prepare_process has made Touch. */
  device(0, TOKAY_PA_USI2_CMU, 0x09007000u, 12);
  tokay_touch_frames[0] = WINDOW_FIRST;
  device(0, TOKAY_PA_USI2_CFG, 0x09008000u, 12);
  tokay_touch_frames[1] = WINDOW_FIRST;
  device(0, TOKAY_PA_SPI20, 0x09006000u, 12);
  tokay_touch_frames[2] = WINDOW_FIRST;
  device(0, TOKAY_PA_DECON, DECON0_VA, 12);
  device(0, TOKAY_PA_DPP, DPP0_VA, 12);
  tokay_dpp_frame = WINDOW_FIRST;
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
  tokay_watchdog_tick();
#ifdef VIOLET_TOKAY_RESET_WIRE_DEVICES
  tokay_diagnostic_reset();
#endif
}
static void tokay_map_devices(void) {
  /* prepare_process has made the destination VSpaces by this point. */
  map_shared(tokay_dpp_frame, &procs[DISPLAY].task, DPP0_VA, seL4_CanRead);
#ifndef TOKAY_QEMU
  static const unsigned touch_vas[3] = {0x09007000u, 0x09008000u, 0x09006000u};
  for (unsigned i = 0; i < 3; i++)
    map_shared(tokay_touch_frames[i], &procs[TOUCH].task, touch_vas[i], seL4_AllRights);
#endif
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
  tokay_log_puts("tokay touch: SPI20 mapped\n");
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
  map_shared(create(ram, seL4_ARM_SmallPageObject), &procs[OPEN_RT].task, 0x09000000u, seL4_AllRights);
#endif
#ifdef TOKAY_QEMU
  /* 0x50000000, then the surfaces at 0x58000000/0x58800000. */
  give_pm(PM_SLOT_POOL, device_untyped(TOKAY_PA_POOL0, 27));
#endif
  open_surface(TOKAY_PA_SURFACE0, 0);
  open_surface(TOKAY_PA_SURFACE1, 1);
#ifndef TOKAY_QEMU
  /* The logical scanout is below the app pools. Allocate it here, before their
   * device-untyped cursors advance; board_display_map handles the native one. */
  device_attrs = seL4_ARM_PageCacheable;
  for (unsigned off = 0; off < 720u * 1600u * 4u; off += 65536u)
    device(DISPLAY, TOKAY_PA_SCANOUT + off, 0x08000000u + off, 16);
  device_attrs = 0;
  give_pm(PM_SLOT_POOL, device_untyped(TOKAY_PA_POOL0, 27));
#endif
  give_pm(PM_SLOT_POOL + 1, device_untyped(TOKAY_PA_POOL1, 28));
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
  struct dpp_window native;
  unsigned native_bytes = 0x00a00000u;
  /* DPP0/DECON0 were allocated before the RAM windows in wire_devices(). */
#ifdef TOKAY_QEMU
  native.base = *(volatile unsigned *)(DPP0_VA + 0x40u);
  if (!dpp_live_base_valid(native.base)) native.base = TOKAY_PA_NATIVE;
  native.stride = 1080u * 4u;
  native.format = 0;
#else
  uint32_t regs[DPP_REGISTERS];
  for (unsigned i = 0; i < DPP_REGISTERS; i++)
    regs[i] = *(volatile unsigned *)(DPP0_VA + i * 4u);
  if (!dpp_native_window(regs, &native)) {
    tokay_log_puts("tokay display: invalid DPP0 descriptor\n");
    stop();
  }
  native_bytes = native.bytes;
#endif
  tokay_log_puts("tokay display: native scanout ");
  tokay_log_hex(native.base);
  tokay_log_puts("\n");
  device_attrs = seL4_ARM_PageCacheable;
  /* Hardware allocated the packed logical buffer before the app pools. QEMU's
   * physical order permits it here, before the native mapping. */
#ifdef TOKAY_QEMU
  for (unsigned off = 0; off < 720u * 1600u * 4u; off += 65536u)
    device(DISPLAY, TOKAY_PA_SCANOUT + off, 0x08000000u + off, 16);
#endif
  /* The panel reads this separate native buffer; Display scales and cleans it. */
  for (unsigned off = 0; off < native_bytes; off += 65536u)
    device(DISPLAY, native.base + off, 0x0b200000u + off, 16);
  device_attrs = 0;
  *(volatile unsigned *)(DECON0_VA + 0x30u) = DECON0_TRIG_UNMASK;
  __asm__ volatile("dsb sy" ::: "memory");
}

#if defined(VIOLET_TOKAY_RESET_WIRE_DEVICES) || defined(VIOLET_TOKAY_RESET_AFTER_WIRE) || defined(VIOLET_TOKAY_RESET_ON_STOP)
static void tokay_diagnostic_reset(void) {
#ifdef VIOLET_TOKAY_RESET_AFTER_WIRE
  /* A two-minute differential is unambiguous against the watchdog control.
   * Stop petting afterwards so even a successful probe recovers automatically. */
  seL4_Word started = vm_counter(), hz = vm_counter_frequency();
  if (!hz) hz = 24576000;
  while (vm_counter() - started < 120 * hz) {
    tokay_watchdog_one(0x0e102000);
    tokay_watchdog_one(0x0e103000);
    seL4_Word nap = vm_counter();
    while (vm_counter() - nap < hz) seL4_Yield();
  }
#else
  *(volatile unsigned *)0x0e102008u = 1;
  *(volatile unsigned *)0x0e103008u = 1;
  __asm__ volatile("dsb sy" ::: "memory");
#endif
  for (;;) seL4_Yield();
}
#endif

static void tokay_usb_start(void) {
#ifdef VIOLET_TOKAY_RESET_AFTER_WIRE
  /* A prompt PSCI reset here proves root_main completed wire(). */
  tokay_diagnostic_reset();
#endif
}
static void tokay_usb_stop(void) {}
void tokay_on_stop(void) {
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
    if (!d.isDevice || d.paddr < 0xa0000000u || d.paddr >= 0xc0000000u) continue;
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
  // Exynos WDT: WTCON bit 0 enables reset, WTDAT holds the reload value and
  // WTCNT0 is the live counter. Preserve a disabled watchdog; reload an enabled
  // one without changing its clock, interrupt or reset configuration.
  volatile unsigned *wdt = (volatile unsigned *)va;
  if (!(wdt[0] & 1u)) return;
  wdt[2] = wdt[1];
  __asm__ volatile("dsb sy" ::: "memory");
}

static void tokay_watchdog_tick(void) {
#ifdef VIOLET_TOKAY_WDT_MAINTENANCE
  // RAM trials recover automatically even if the health loop keeps running.
  static unsigned long long started;
  if (!started) started = vm_counter();
  unsigned long long hz = vm_counter_frequency();
  if (hz && vm_counter() - started > 180ull * hz) return;
  tokay_watchdog_one(0x0e102000);
  tokay_watchdog_one(0x0e103000);
#endif
}
