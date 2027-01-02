// Minimal read-only USB diagnostics for the tokay probe loader.
//
// The bootloader has already enabled the Samsung glue and eUSB2 PHY. This file
// deliberately leaves both alone and configures only the generic DWC3 device
// core. A host reads plog.keep through vendor request 0x52, in the same 256-byte
// chunks used by the fogona diagnostics tool. No writes from the host are
// accepted and no storage is accessed.
//
// This file is included by loader.c after the probe's MMIO/cache declarations.
// TOKAY_USB_HOST_TEST replaces AArch64 barriers with compiler barriers so the
// same code can run against the fake register file in test_usb.c.

#define USB_REG(off) ((off) + 0xc000u)
#define USB_GCTL          USB_REG(0x110u)
// The PHY interface registers the generic core owns, at the offsets Linux's
// dwc3 uses: GUSB2PHYCFG(0) at 0xc200 and GUSB3PIPECTL(0) at 0xc2c0.
#define USB_GUSB2PHYCFG   USB_REG(0x200u)
#define USB_GUSB3PIPECTL  USB_REG(0x2c0u)
// The eUSB2 PHY in front of the controller, at the address the zumapro device
// tree gives it (phy@11110000) and with the register map and the sequence the
// gs driver uses (drivers/phy/phy-snps-eusb2.c, Exynos variant). The reference
// clock's FSEL and dividers are left as the bootloader set them: this only
// runs the reset and enable sequence around them.
#ifndef EUSB2_BASE
#define EUSB2_BASE          0x11110000ul
#endif
#define EUSB2_RST           0x00u
#define EUSB2_COMMON        0x04u
#define EUSB2_CFG_TX        0x14u
#define EUSB2_UTMI_TESTSE   0x20u
#define EUSB2_USB_PHY_RST   0x3u          // GENMASK(1, 0)
#define EUSB2_UTMI_PORT_RST 0x30u         // GENMASK(5, 4)
#define EUSB2_RPTR_MODE     (1u << 10)
#define EUSB2_TX_FSLS_VREF  0x6u          // GENMASK(2, 1)
#define EUSB2_TEST_IDDQ     (1u << 6)
#define EUSB2_PHY_ENABLE    (1u << 0)
#define USB2_SUSPHY       (1u << 6)     // DWC3_GUSB2PHYCFG_SUSPHY
#define USB2_ENBLSLPM     (1u << 8)     // DWC3_GUSB2PHYCFG_ENBLSLPM
#define USB3_SUSPHY       (1u << 17)    // DWC3_GUSB3PIPECTL_SUSPHY
#define USB3_UX_EXIT_PX   (1u << 27)    // DWC3_GUSB3PIPECTL_UX_EXIT_PX
#define USB_GEVNTADRLO    USB_REG(0x400u)
#define USB_GEVNTADRHI    USB_REG(0x404u)
#define USB_GEVNTSIZ      USB_REG(0x408u)
#define USB_GEVNTCOUNT    USB_REG(0x40cu)
#define USB_DCFG          USB_REG(0x700u)
#define USB_DCTL          USB_REG(0x704u)
#define USB_DEVTEN        USB_REG(0x708u)
#define USB_DSTS          USB_REG(0x70cu)
#define USB_DALEPENA      USB_REG(0x720u)
#define USB_DEPCMDPAR2(n) USB_REG(0x800u + (u32)(n) * 0x10u)
#define USB_DEPCMDPAR1(n) USB_REG(0x804u + (u32)(n) * 0x10u)
#define USB_DEPCMDPAR0(n) USB_REG(0x808u + (u32)(n) * 0x10u)
#define USB_DEPCMD(n)     USB_REG(0x80cu + (u32)(n) * 0x10u)
#define USB_CMD_FAILED    (0x80000000u | (0xfu << 12) | (1u << 10))

// The address the controller is told to DMA to. In the loader virtual and
// physical addresses are the same; a system image whose root task is linked at
// a different address than it is loaded at overrides this.
#ifndef USB_DMA_OF
#define USB_DMA_OF(ptr) ((u64)(uintptr_t)(ptr))
#endif

#ifdef TOKAY_USB_HOST_TEST
#define USB_DSB() __asm__ volatile("" ::: "memory")
#else
#define USB_DSB() __asm__ volatile("dsb sy" ::: "memory")
#endif

struct usb_trb {
    u32 bpl, bph, status, ctrl;
};

// Keep the offsets used by the TRBs explicit: setup at +128, data at +256.
static struct {
    struct usb_trb trb[2];
    u8 pad0[96];
    u8 setup[8];
    u8 pad1[120];
    u8 data[3584];
} usb_ep0 __attribute__((aligned(64)));
static volatile u32 usb_events[1024] __attribute__((aligned(64)));

static u64 usb_base;
static struct plog *usb_log;
static u32 usb_event_pos, usb_ep0_state, usb_tx_len, usb_asked;
static u32 usb_rsc[2], usb_active[2];
static u32 usb_ready, usb_configured, usb_command_error, usb_polls;

static int usb_read(u32 reg, u32 *value) {
    int fault = probe_read32(usb_base + reg, value);
    USB_DSB();
    return fault;
}

static int usb_write(u32 reg, u32 value) {
    USB_DSB();
    int fault = probe_write32(usb_base + reg, value);
    USB_DSB();
    return fault;
}

static void usb_delay_us(u32 us) {
    u64 state[10];
    read_cpu_state(state);
    u64 hz = state[3] ? state[3] : 24576000ul;
    u64 start = read_counter();
    while (read_counter() - start < ((u64)us * hz + 999999u) / 1000000u) {}
}

static u32 usb_depcmd(u32 ep, u32 cmd, u32 p0, u32 p1, u32 p2) {
    if (usb_write(USB_DEPCMDPAR2(ep), p2) || usb_write(USB_DEPCMDPAR1(ep), p1) ||
        usb_write(USB_DEPCMDPAR0(ep), p0) || usb_write(USB_DEPCMD(ep), cmd | (1u << 10)))
        return 0x80000000u;
    u32 result = 0x80000000u;
    for (u32 i = 0; i < 20000u; i++) {
        if (usb_read(USB_DEPCMD(ep), &result)) return 0x80000000u;
        if (!(result & (1u << 10))) break;
    }
    if (result & USB_CMD_FAILED) {
        if (!usb_command_error)
            usb_command_error = (ep << 24) | ((cmd & 0xfu) << 16) | (result & 0xffffu);
        return result;
    }
    return result;
}

static void usb_ep0_end(u32 ep) {
    if (!usb_active[ep]) return;
    (void)usb_depcmd(ep, 8 | (1u << 11) | (usb_rsc[ep] << 16), 0, 0, 0);
    usb_delay_us(100);
    usb_active[ep] = 0;
}

static void usb_ep0_trb(u32 ep, u64 buffer, u32 len, u32 type) {
    volatile struct usb_trb *t = &usb_ep0.trb[ep];
    t->bpl = (u32)buffer;
    t->bph = (u32)(buffer >> 32);
    t->status = len & 0xffffffu;
    t->ctrl = (type << 4) | (1u << 11) | (1u << 10) | (1u << 1) | 1u;
    cache_sync((u64)(uintptr_t)t, sizeof(*t));
    u64 trb = USB_DMA_OF(&usb_ep0.trb[ep]);   // the controller DMAs the TRB
    u32 result = usb_depcmd(ep, 6, (u32)(trb >> 32), (u32)trb, 0);
    usb_active[ep] = !(result & USB_CMD_FAILED);
    if (usb_active[ep]) usb_rsc[ep] = (result >> 16) & 0x7fu;
}

static u64 usb_dma_address(u32 offset) {
    return USB_DMA_OF(&usb_ep0) + offset;
}

static void usb_arm_setup(void) {
    usb_ep0_state = 0;
    cache_sync((u64)(uintptr_t)&usb_ep0 + 128, 8);   // cache_sync is by virtual address
    usb_ep0_trb(0, usb_dma_address(128), 8, 2);
}

static void usb_stall_restart(void) {
    usb_ep0_end(1);
    usb_ep0_end(0);
    (void)usb_depcmd(0, 4, 0, 0, 0);
    usb_arm_setup();
}

static int usb_needs_empty(u32 sent, u32 asked) {
    return sent && sent < asked && !(sent & 63u);
}

static const u8 usb_device_descriptor[18] = {
    18, 1, 0x00, 0x02, 0xff, 0, 0, 64,
    0x09, 0x12, 0x02, 0x00, 0x00, 0x02, 1, 2, 3, 1
};
static const u8 usb_config_descriptor[18] = {
    9, 2, 18, 0, 1, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 0, 0xff, 0, 0, 0
};
static const u8 usb_qualifier_descriptor[10] = {10, 6, 0x00, 0x02, 0xff, 0, 0, 64, 1, 0};
static const u8 usb_language_descriptor[4] = {4, 3, 0x09, 0x04};

static void usb_reply(u32 len, u32 asked) {
    if (len > asked) len = asked;
    if (len > sizeof(usb_ep0.data)) len = sizeof(usb_ep0.data);
    usb_tx_len = len;
    usb_ep0_state = 1;
    cache_sync((u64)(uintptr_t)&usb_ep0 + 256, (len + 63u) & ~63u);
    usb_ep0_trb(1, usb_dma_address(256), len, 5);
}

static void usb_copy_reply(const u8 *source, u32 len, u32 asked) {
    if (len > asked) len = asked;
    for (u32 i = 0; i < len; i++) usb_ep0.data[i] = source[i];
    usb_reply(len, asked);
}

static u32 usb_string(const char *text) {
    u32 n = 0;
    while (text[n]) {
        usb_ep0.data[2 + 2 * n] = (u8)text[n];
        usb_ep0.data[3 + 2 * n] = 0;
        n++;
    }
    usb_ep0.data[0] = (u8)(2 + 2 * n);
    usb_ep0.data[1] = 3;
    return 2 + 2 * n;
}

static void usb_handle_setup(void) {
    cache_sync((u64)(uintptr_t)&usb_ep0 + 128, 8);
    u8 bm = usb_ep0.setup[0], request = usb_ep0.setup[1];
    u32 value = (u32)usb_ep0.setup[2] | ((u32)usb_ep0.setup[3] << 8);
    u32 length = (u32)usb_ep0.setup[6] | ((u32)usb_ep0.setup[7] << 8);
    usb_tx_len = 0;
    usb_asked = length;

    if ((bm & 0x60u) == 0) {
        if (request == 5) { // SET_ADDRESS
            u32 config;
            if (!usb_read(USB_DCFG, &config))
                (void)usb_write(USB_DCFG, (config & ~(0x7fu << 3)) | ((value & 0x7fu) << 3));
            usb_configured = value != 0;
            usb_ep0_state = 2;
            return;
        }
        if (request == 9 || request == 11) { // SET_CONFIGURATION / SET_INTERFACE
            if (request == 9) usb_configured = value != 0;
            usb_ep0_state = 2;
            return;
        }
        if (request == 6) { // GET_DESCRIPTOR
            u32 type = value >> 8, index = value & 0xffu;
            if (type == 1) { usb_copy_reply(usb_device_descriptor, sizeof(usb_device_descriptor), length); return; }
            if (type == 2) { usb_copy_reply(usb_config_descriptor, sizeof(usb_config_descriptor), length); return; }
            if (type == 6) { usb_copy_reply(usb_qualifier_descriptor, sizeof(usb_qualifier_descriptor), length); return; }
            if (type == 3) {
                if (index == 0) { usb_copy_reply(usb_language_descriptor, sizeof(usb_language_descriptor), length); return; }
                u32 len = index == 1 ? usb_string("VioletOS") :
                          index == 2 ? usb_string("VioletOS Tokay Probe") :
                          index == 3 ? usb_string("TOKAYPROBE") : 0;
                if (len) { usb_reply(len, length); return; }
            }
        }
        if (request == 0 && length == 2) { // GET_STATUS: self-powered
            usb_ep0.data[0] = 1;
            usb_ep0.data[1] = 0;
            usb_reply(2, length);
            return;
        }
    } else if (bm == 0xc0 && request == 0x52) {
        // Read-only log pages. wVal is a 256-byte page number, not a byte offset.
        u32 total = usb_log ? usb_log->kept : 0;
        u32 offset = value * 256u;
        u32 len = offset < total ? total - offset : 0;
        if (len > length) len = length;
        if (len > sizeof(usb_ep0.data)) len = sizeof(usb_ep0.data);
        for (u32 i = 0; i < len; i++) usb_ep0.data[i] = (u8)usb_log->keep[offset + i];
        usb_reply(len, length);
        return;
    }
    usb_stall_restart();
}

// Read-modify-write one field of an eUSB2 PHY register, as the driver's
// snps_eusb2_hsphy_write_mask does.
static int eusb2_write_mask(u32 offset, u32 mask, u32 value) {
    u32 reg = 0;
    if (probe_read32(EUSB2_BASE + offset, &reg)) return 1;
    reg = (reg & ~mask) | (value & mask);
    return probe_write32(EUSB2_BASE + offset, reg);
}

// The Exynos eUSB2 PHY's init, in the driver's order: hold the PHY and its UTMI
// port in reset, set repeater mode, clear the FS/LS reference tune, take the
// PHY out of test, release the PHY reset, enable it, then release the port.
static int eusb2_init(void) {
    if (eusb2_write_mask(EUSB2_RST, EUSB2_USB_PHY_RST | EUSB2_UTMI_PORT_RST,
                         EUSB2_USB_PHY_RST | EUSB2_UTMI_PORT_RST)) return -20;
    usb_delay_us(50);                    // required after holding the PHY in reset
    if (eusb2_write_mask(EUSB2_COMMON, EUSB2_RPTR_MODE, EUSB2_RPTR_MODE)) return -21;
    if (eusb2_write_mask(EUSB2_CFG_TX, EUSB2_TX_FSLS_VREF, 0)) return -22;
    if (eusb2_write_mask(EUSB2_UTMI_TESTSE, EUSB2_TEST_IDDQ, 0)) return -23;
    usb_delay_us(10);                    // required after releasing test_iddq
    if (eusb2_write_mask(EUSB2_RST, EUSB2_USB_PHY_RST, 0)) return -24;
    if (eusb2_write_mask(EUSB2_COMMON, EUSB2_PHY_ENABLE, EUSB2_PHY_ENABLE)) return -25;
    if (eusb2_write_mask(EUSB2_RST, EUSB2_UTMI_PORT_RST, 0)) return -26;
    return 0;
}

static int tokay_usb_init(u64 base, u64 s2mpu, struct plog *log) {
    usb_base = base;
    usb_log = log;
    usb_event_pos = usb_ep0_state = usb_tx_len = usb_asked = 0;
    usb_rsc[0] = usb_rsc[1] = usb_active[0] = usb_active[1] = 0;
    usb_ready = usb_configured = usb_command_error = usb_polls = 0;
    for (u32 i = 0; i < sizeof(usb_ep0); i++) ((volatile u8 *)&usb_ep0)[i] = 0;
    for (u32 i = 0; i < 1024; i++) usb_events[i] = 0;
    cache_sync((u64)(uintptr_t)&usb_ep0, sizeof(usb_ep0));
    cache_sync((u64)(uintptr_t)usb_events, sizeof(usb_events));

    // Google pkvm_s2mpu.c __pkvm_s2mpu_resume: without pKVM (as in
    // userspace fastboot), S2MPU-v9 allows DMA by clearing protection per VID.
    // tokay's HSI0 block is v9; this is REG_NS_V9_CTRL_PROT_EN_PER_VID_CLR.
#ifndef TOKAY_USB_KEEP_S2MPU
    if (s2mpu && probe_write32(s2mpu + 0x54u, 0xffu)) return -17;
#else
    /* A diagnostic build: the S2MPU keeps protecting, so a DMA that leaves the
     * Supervisor's RAM is blocked instead of writing wherever it lands. */
    (void)s2mpu;
#endif
    USB_DSB();

    // The PHY the controller's UTMI port runs on, brought up the way the gs
    // driver does before the core is touched.
    {
        int phy_result = eusb2_init();
        if (phy_result) return phy_result;
    }

    u32 value;
    if (usb_read(USB_DCTL, &value) || usb_write(USB_DCTL, value & ~(1u << 31))) return -1;
    u32 i;
    for (i = 0; i < 10000u; i++) {
        if (usb_read(USB_DSTS, &value)) return -2;
        if (value & (1u << 22)) break;
    }
    if (i == 10000u) return -3;

    // Reset only the generic core. Samsung's glue and the eUSB2 PHY retain the
    // bootloader's configuration; their register maps are not guessed here.
    if (usb_write(USB_DCTL, 1u << 30)) return -4;
    for (i = 0; i < 10000u; i++) {
        if (usb_read(USB_DCTL, &value)) return -5;
        if (!(value & (1u << 30))) break;
    }
    if (i == 10000u) return -6;

    // What Linux's dwc3_phy_setup does between the core soft reset and core
    // init, and what the fogona worker does: both suspend bits are cleared
    // before the PHY is used, and the pipe's exit-from-Px bit too. Without
    // this the core comes up in device mode with an endpoint enabled and the
    // link still never negotiates a speed.
    if (usb_read(USB_GUSB2PHYCFG, &value) ||
        usb_write(USB_GUSB2PHYCFG, value & ~(USB2_SUSPHY | USB2_ENBLSLPM))) return -18;
    if (usb_read(USB_GUSB3PIPECTL, &value) ||
        usb_write(USB_GUSB3PIPECTL, value & ~(USB3_SUSPHY | USB3_UX_EXIT_PX))) return -19;

    if (usb_read(USB_GCTL, &value) ||
        usb_write(USB_GCTL, (value & ~(3u << 12)) | (2u << 12) | 1u)) return -7;

    u64 event = USB_DMA_OF(usb_events);   // the controller writes the ring
    if (usb_write(USB_GEVNTADRLO, (u32)event) || usb_write(USB_GEVNTADRHI, (u32)(event >> 32)) ||
        usb_write(USB_GEVNTSIZ, sizeof(usb_events))) return -8;
    if (usb_read(USB_GEVNTCOUNT, &value)) return -9;
    if ((value & 0xffffu) && usb_write(USB_GEVNTCOUNT, value & 0xffffu)) return -10;

#ifdef TOKAY_USB_NO_ARM
    /* A diagnostic build: the controller's registers are programmed but the
     * endpoint is never armed - no DCFG, no endpoint commands, no DALEPENA, no
     * setup TRB and no DCTL run. */
    return -100;
#endif
    if (usb_write(USB_DCFG, (1u << 17)) || usb_write(USB_DEVTEN, 0x07u | (1u << 9))) return -11;
    if (usb_depcmd(0, 9, 0, 0, 0) & USB_CMD_FAILED) return -12;
    u32 p0 = 64u << 3;
    if ((usb_depcmd(0, 1, p0, (1u << 8) | (1u << 10), 0) & USB_CMD_FAILED) ||
        (usb_depcmd(1, 1, p0, (1u << 25) | (1u << 8) | (1u << 10), 0) & USB_CMD_FAILED) ||
        (usb_depcmd(0, 2, 1, 0, 0) & USB_CMD_FAILED) ||
        (usb_depcmd(1, 2, 1, 0, 0) & USB_CMD_FAILED)) return -13;
    if (usb_write(USB_DALEPENA, 3)) return -14;
    usb_arm_setup();
    if (!usb_active[0]) return -15;
    if (usb_read(USB_DCTL, &value) || usb_write(USB_DCTL, (value & ~(0xfu << 9)) | (1u << 31))) return -16;
    usb_ready = 1;
    return 0;
}

// Polls since the last event, for the recovery below.
static u32 usb_idle;

static void tokay_usb_poll(void) {
    if (!usb_ready) return;
    usb_polls++;
    u32 count;
    if (usb_read(USB_GEVNTCOUNT, &count)) { usb_ready = 0; return; }
    count &= 0xfffcu;
    if (count < 4) {
        // A host that abandoned a transfer - a read that timed out while the
        // loader was busy - leaves the endpoint waiting for a completion that
        // never comes. After a long quiet spell, end the transfer and arm the
        // setup stage again, so the next request is served.
        if (usb_ep0_state && ++usb_idle > 5000u) {
            usb_idle = 0;
            usb_ep0_end(1);
            usb_ep0_end(0);
            usb_arm_setup();
        }
        return;
    }
    usb_idle = 0;
    cache_sync((u64)(uintptr_t)usb_events, sizeof(usb_events));
    while (count >= 4) {
        USB_DSB();
        u32 event = usb_events[usb_event_pos >> 2];
        usb_event_pos = (usb_event_pos + 4) & 4095u;
        if (usb_write(USB_GEVNTCOUNT, 4)) { usb_ready = 0; return; }
        count -= 4;
        if (event & 1u) {
            u32 type = (event >> 8) & 0xfu;
            if (type == 0 || type == 1) {
                usb_ep0_end(1);
                usb_ep0_end(0);
                usb_ep0_state = 0;
                usb_configured = 0;
            }
            if (type == 0) {
                usb_arm_setup();
            } else if (type == 1) {
                u32 config;
                if (!usb_read(USB_DCFG, &config)) (void)usb_write(USB_DCFG, config & ~(0x7fu << 3));
                (void)usb_depcmd(0, 5, 0, 0, 0);
                if (!usb_active[0]) usb_arm_setup();
            } else if (type == 2) {
                u32 status;
                if (usb_read(USB_DSTS, &status)) { usb_ready = 0; return; }
                u32 mps = (status & 7u) == 4u ? 512u : 64u;
                u32 p0 = (mps << 3) | (2u << 30);
                (void)usb_depcmd(0, 1, p0, (1u << 8) | (1u << 10), 0);
                (void)usb_depcmd(1, 1, p0, (1u << 25) | (1u << 8) | (1u << 10), 0);
                if (!usb_active[0]) usb_arm_setup();
            } else if (type == 9) {
                usb_ready = 0;
                return;
            }
            continue;
        }

        u32 ep = (event >> 1) & 0x1fu, type = (event >> 6) & 0xfu, status = (event >> 12) & 3u;
        if (ep >= 2) continue;
        if (type == 1) { // XferComplete
            usb_active[ep] = 0;
            if (ep == 0 && usb_ep0_state == 0) {
                usb_handle_setup();
            } else if (ep == 1 && usb_ep0_state == 1) {
                if (usb_needs_empty(usb_tx_len, usb_asked)) {
                    usb_tx_len = 0;
                    usb_ep0_trb(1, usb_dma_address(256), 0, 5);
                } else {
                    usb_ep0_state = 3;
                }
            } else if ((ep == 1 && usb_ep0_state == 2) || (ep == 0 && usb_ep0_state == 3)) {
                usb_arm_setup();
            } else {
                usb_stall_restart();
            }
        } else if (type == 3) { // XferNotReady
            if (ep == 1 && usb_ep0_state == 2 && status == 2 && !usb_active[1]) {
                usb_ep0_trb(1, usb_dma_address(256), 0, 3);
            } else if (ep == 0 && usb_ep0_state == 3 && status == 2 && !usb_active[0]) {
                usb_ep0_trb(0, usb_dma_address(256), 0, 4);
            } else if (ep == 0 && usb_ep0_state == 1 && status == 2) {
                usb_ep0_end(1);
                usb_ep0_state = 3;
                usb_ep0_trb(0, usb_dma_address(256), 0, 4);
            } else if (ep == 0 && usb_ep0_state == 0 && !usb_active[0]) {
                usb_arm_setup();
            } else if (!usb_active[ep] && (status == 1 || status == 2)) {
                usb_stall_restart();
            }
        }
    }
}
