// A read-only look at the Pixel 9's radio handoff: the Wi-Fi endpoint's PCIe
// root complex, the Bluetooth controller's UART, and the ten pins that power
// and wake both. Nothing here powers a chip, starts a link or configures a
// pin; every read goes through probe_read32, which survives a bus error.
//
// The Bluetooth UART's receive and transmit registers are deliberately not
// read: taking a byte out of the receive FIFO would change the controller's
// state. With TOKAY_RADIO_PCIE the probe also reads the root complex's own
// registers, which the bootloader may have left unclocked: a read that hangs
// the bus cannot be survived, so each one is announced first.
#include "radio_probe.h"

int probe_read32(uint64_t addr, uint32_t *out);

static int dump(const char *what, uint64_t base, uint32_t from, uint32_t words);

// Announce, then read. A hang names the read that caused it.
static int radio_read(const char *what, uint64_t addr, uint32_t *out) {
    out_str("radio: reading "); out_str(what); out_str(" at "); out_hex(addr); out_str(" ...\n");
    if (probe_read32(addr, out)) {
        out_str("radio: "); out_str(what); out_str(" FAULT, ESR "); out_hex(probe_esr); out_char('\n');
        return 1;
    }
    return 0;
}

static void radio_fault(const char *what) {
    out_str("radio:   "); out_str(what); out_str(" FAULT, ESR "); out_hex(probe_esr); out_char('\n');
}

static void radio_pins_report(void) {
    for (unsigned i = 0; i < RADIO_PIN_COUNT; i++) {
        const struct radio_pin *p = &radio_pins[i];
        uint32_t con = 0, dat = 0, pud = 0, drv = 0;
        out_str("radio: pin "); out_str(p->name); out_str(" at "); out_hex(p->bank); out_str(" ...\n");
        if (probe_read32(p->bank, &con)) { radio_fault("CON"); continue; }
        if (probe_read32(p->bank + 4, &dat)) { radio_fault("DAT"); continue; }
        if (probe_read32(p->bank + 8, &pud)) { radio_fault("PUD"); continue; }
        if (probe_read32(p->bank + 0xc, &drv)) { radio_fault("DRV"); continue; }
        uint32_t function = radio_pin_function(con, p->pin);
        uint32_t pull = radio_pin_pull(pud, p->pin);
        out_str("radio:   con "); out_hex(con);
        out_str(" dat "); out_hex(dat);
        out_str(" pud "); out_hex(pud);
        out_str(" drv "); out_hex(drv); out_char('\n');
        out_str("radio:   function "); out_str(radio_function_name(function));
        out_str(" (stock wants "); out_str(radio_function_name(p->want_function));
        out_str("), pull "); out_str(radio_pull_name(pull));
        out_str(" (stock wants "); out_str(radio_pull_name(p->want_pull));
        out_str("), level "); out_dec(radio_pin_level(dat, p->pin)); out_char('\n');
        if (!p->has_pdn) continue;
        uint32_t con_pdn = 0, pud_pdn = 0;
        if (probe_read32(p->bank + 0x10, &con_pdn) || probe_read32(p->bank + 0x14, &pud_pdn)) {
            radio_fault("CON_PDN/PUD_PDN");
            continue;
        }
        out_str("radio:   power-down con "); out_hex(con_pdn);
        out_str(" pud "); out_hex(pud_pdn); out_char('\n');
    }
}

static void radio_wifi_report(void) {
    uint32_t word = 0;
    out_str("radio: wifi PCIe channel 1 PMU state\n");
    if (!radio_read("PMU PCIe ch1 control", RADIO_PMU + RADIO_PMU_PCIE_CH1, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(radio_pmu_phy_bypass(word) ? " PHY bypassed\n" : " PHY isolated\n");
    }
    if (!radio_read("PMU PCIe ch0 control", RADIO_PMU + RADIO_PMU_PCIE_CH0, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(radio_pmu_phy_bypass(word) ? " PHY bypassed\n" : " PHY isolated\n");
    }
    if (!radio_read("PMU IDLE_IP3", RADIO_PMU + RADIO_PMU_IDLE_IP3, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(" rc1 idle "); out_dec(radio_pmu_idle_rc1(word));
        out_str(" rc0 idle "); out_dec(radio_pmu_idle_rc0(word)); out_char('\n');
    }

    out_str("radio: wifi PCIe sysreg\n");
    if (!radio_read("SYSREG Wi-Fi PHY control", RADIO_SYSREG + RADIO_SYSREG_WIFI0_PHY_CONTROL, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(" link1 "); out_dec(radio_sysreg_link1_enabled(word));
        out_str(" link0 "); out_dec(radio_sysreg_link0_enabled(word));
        out_str(" pcs_lane1 "); out_dec(radio_sysreg_pcs_lane1_enabled(word));
        out_str(" pcs_lane0 "); out_dec(radio_sysreg_pcs_lane0_enabled(word));
        out_str(" bifurcation "); out_str(radio_sysreg_bifurcation_disabled(word) ? "disabled" : "enabled");
        out_char('\n');
    }
    if (!radio_read("SYSREG sharability", RADIO_SYSREG + RADIO_SYSREG_SHARABILITY, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(radio_sysreg_shareable(word, 8) ? " shareable\n" : " not shareable\n");
    }
    if (!radio_read("SYSREG HSI2 sharability", RADIO_SYSREG + RADIO_SYSREG_HSI2_SHARABILITY, &word)) {
        out_str("radio:   "); out_hex(word);
        out_str(radio_sysreg_shareable(word, 0) ? " shareable\n" : " not shareable\n");
    }

    dump("S2MPU hsi2 (PCIe ch1, Wi-Fi)", RADIO_S2MPU_HSI2, 0, 16);

#ifdef TOKAY_RADIO_PCIE
    // The root complex's own registers. ABL does not initialise PCIe, so this
    // block may be unclocked and a read may hang the bus.
    uint32_t rdlh = 0;
    dump("PCIe1 ELBI LTSSM enable", RADIO_PCIE1_ELBI, RADIO_ELBI_LTSSM_ENABLE, 1);
    if (!radio_read("PCIe1 ELBI RDLH_LINKUP", RADIO_PCIE1_ELBI + RADIO_ELBI_RDLH_LINKUP, &rdlh)) {
        uint32_t state = radio_ltssm_state(rdlh);
        out_str("radio:   LTSSM "); out_hex(state); out_str(" "); out_str(radio_ltssm_name(state));
        out_str(radio_ltssm_link_up(rdlh) ? ": link up\n" : ": link down\n");
    }
    dump("PCIe1 ELBI state history", RADIO_PCIE1_ELBI, RADIO_ELBI_STATE_HISTORY, 16);
    dump("PCIe1 DBI root port", RADIO_PCIE1_DBI, 0, 8);
    dump("PCIe1 DBI link control and status", RADIO_PCIE1_DBI, RADIO_DBI_LINK_CTRL_STAT, 4);
    dump("PCIe1 DBI port link control", RADIO_PCIE1_DBI, RADIO_DBI_PORT_LINK_CTRL, 1);
#endif
}

static void radio_bt_report(void) {
    uint32_t word = 0;
    out_str("radio: bluetooth USI syscon\n");
    for (unsigned i = 0; i < 4; i++) {
        if (radio_read("USI syscon word", RADIO_USI_SYSREG + 4 * i, &word)) continue;
        out_str("radio:   +"); out_hex(4 * i); out_char(' '); out_hex(word);
        if (4 * i == RADIO_USI18_OFFSET) out_str(" (serial_18)");
        out_char('\n');
    }

    out_str("radio: bluetooth UART18 registers\n");
    uint32_t regs[RADIO_UART_SAFE_WORDS / 4];
    for (uint32_t off = 0; off < RADIO_UART_SAFE_WORDS; off += 4) {
        regs[off / 4] = 0;
        if (probe_read32(RADIO_UART18 + off, &regs[off / 4])) {
            radio_fault("UART register");
            regs[off / 4] = 0xffffffffu;
            continue;
        }
        out_str("radio:   +"); out_hex(off); out_char(' '); out_hex(regs[off / 4]); out_char('\n');
    }
    for (uint32_t off = RADIO_UART_UBRDIV; off <= RADIO_UART_UFRACVAL; off += 4) {
        if (probe_read32(RADIO_UART18 + off, &word)) { radio_fault("UART baud register"); continue; }
        out_str("radio:   +"); out_hex(off); out_char(' '); out_hex(word); out_char('\n');
    }
    uint32_t ulcon = regs[0], ucon = regs[1], ufcon = regs[2], umcon = regs[3];
    if (ulcon == 0xffffffffu || ucon == 0xffffffffu) {
        out_str("radio:   UART18 did not answer; its clock is probably gated\n");
        return;
    }
    out_str("radio:   "); out_dec(radio_uart_word_bits(ulcon));
    out_str(" data bits, "); out_dec(radio_uart_stop_bits(ulcon));
    out_str(" stop, parity field "); out_dec(radio_uart_parity(ulcon));
    out_str("; tx "); out_str(radio_uart_tx_enabled(ucon) ? "on" : "off");
    out_str(" rx "); out_str(radio_uart_rx_enabled(ucon) ? "on" : "off");
    out_str("; fifo "); out_str(radio_uart_fifo_enabled(ufcon) ? "on" : "off");
    out_str(" rts "); out_str(radio_uart_rts_enabled(umcon) ? "on" : "off");
    out_char('\n');
}

int tokay_radio_probe(void) {
    out_str("radio: read-only Wi-Fi and Bluetooth handoff probe\n");
    radio_pins_report();
    radio_wifi_report();
    radio_bt_report();
    out_str("radio: probe complete; no pin, link or controller was changed\n");
    return 1;
}

#ifdef TOKAY_RADIO_REPORT
// One register, reported through the length of the trial. The bootloader
// rewrites the ramoops console on every boot and this phone has no serial
// adapter, so the log cannot be read back; the Mac measures how long the phone
// stays off the bus instead, and the hold carries the value:
//   hold = TOKAY_REPORT_BASE + value seconds.
// A read that faults reports -1, which the caller holds as the base alone.
// TOKAY_REPORT_CONST reports a constant without touching hardware, which is
// how the Mac calibrates the reset and bootloader time around the hold.
#ifndef TOKAY_REPORT_FAULT
#define TOKAY_REPORT_FAULT 100
#endif
int tokay_radio_report(void) {
#ifdef TOKAY_REPORT_CONST
    out_str("report: constant "); out_dec(TOKAY_REPORT_CONST); out_char('\n');
    return (int)TOKAY_REPORT_CONST;
#else
    uint32_t word = 0;
    out_str("report: address "); out_hex(TOKAY_REPORT_ADDR);
    out_str(" shift "); out_dec(TOKAY_REPORT_SHIFT);
    out_str(" bits "); out_dec(TOKAY_REPORT_BITS); out_char('\n');
    if (probe_read32(TOKAY_REPORT_ADDR, &word)) {
        // The report path turns any non-positive value into a bare base hold,
        // which reads as zero - so a fault has to be a positive value no field
        // can produce. A hold of base + this is a read that faulted.
        out_str("report: read FAULT, ESR "); out_hex(probe_esr); out_char('\n');
        return (int)TOKAY_REPORT_FAULT;
    }
    uint32_t value = TOKAY_REPORT_BITS >= 32 ? word :
                     (word >> TOKAY_REPORT_SHIFT) & ((1u << TOKAY_REPORT_BITS) - 1u);
    out_str("report: word "); out_hex(word);
    out_str(" value "); out_dec(value); out_char('\n');
    return (int)value;
#endif
}
#endif

#if defined(TOKAY_USB_REPORT)
// What the USB controller the bootloader left behind can do: the DWC3 at
// 0x11210000 and the S2MPU in front of its DMA at 0x11070000. The report runs
// before the hold, so it does the re-attach itself and says what happened.
//   1   the DCTL read did not fault
//   2   the DSTS read did not fault
//   4   the S2MPU write did not fault
//   8   the DCTL write did not fault
//   16  the controller's run bit is set after the write
//   32  the GCTL read did not fault
static int tokay_usb_report(void) {
    int bits = 0;
    u32 dctl = 0, dsts = 0, gctl = 0, after = 0;
    if (!probe_read32(USB_DWC3 + 0xc704, &dctl)) bits |= 1;
    if (!probe_read32(USB_DWC3 + 0xc70c, &dsts)) bits |= 2;
    if (!probe_read32(USB_DWC3 + 0xc110, &gctl)) bits |= 32;
    if (!probe_write32(S2MPU_HSI0 + 0x54, 0xff)) bits |= 4;
    if (!probe_write32(USB_DWC3 + 0xc704, (dctl | (1u << 31)) & ~(1u << 16))) bits |= 8;
    if (!probe_read32(USB_DWC3 + 0xc704, &after) && (after & (1u << 31))) bits |= 16;
    out_str("usb: dctl "); out_hex(dctl);
    out_str(" dsts "); out_hex(dsts);
    out_str(" gctl "); out_hex(gctl);
    out_str(" after "); out_hex(after);
    out_str(" prtcapdir "); out_dec((gctl >> 12) & 3);
    out_str(" halted "); out_dec((dsts >> 22) & 1);
    out_char('\n');
    return bits;
}
#endif

#if defined(TOKAY_USB_REPORT_MODE)
// The same controller's state rather than its accessibility: whether it is in
// device mode, whether it is halted, whether a speed has been negotiated and
// whether any endpoint is enabled. That is what decides the branch package 5.2
// takes.
//   1   GCTL PrtCapDir is 2, device mode
//   2   DSTS bit 22 is clear, the controller is not halted
//   4   DSTS bits 0-2 are not zero, a speed has been negotiated
//   8   DALEPENA is not zero, an endpoint is enabled
//   16  DSTS bit 21 is clear, no device-controller error
static int tokay_usb_mode_report(void) {
    int bits = 0;
    u32 dctl = 0, dsts = 0, gctl = 0, dalepena = 0;
    if (probe_write32(S2MPU_HSI0 + 0x54, 0xff)) { out_str("usb: S2MPU write FAULT\n"); return 0; }
    if (probe_read32(USB_DWC3 + 0xc704, &dctl)) { out_str("usb: DCTL read FAULT\n"); return 0; }
    if (probe_write32(USB_DWC3 + 0xc704, (dctl | (1u << 31)) & ~(1u << 16)))
        { out_str("usb: DCTL write FAULT\n"); return 0; }
    // the controller needs time to leave halt and report a speed
    u64 state[10];
    read_cpu_state(state);
    u64 hz = state[3] ? state[3] : 24576000ul;
    u64 until = read_counter() + hz / 10;
    while (read_counter() < until) { }
    if (probe_read32(USB_DWC3 + 0xc110, &gctl)) { out_str("usb: GCTL read FAULT\n"); return 0; }
    if (probe_read32(USB_DWC3 + 0xc70c, &dsts)) { out_str("usb: DSTS read FAULT\n"); return 0; }
    if (probe_read32(USB_DWC3 + 0xc720, &dalepena)) { out_str("usb: DALEPENA read FAULT\n"); return 0; }
    if (((gctl >> 12) & 3) == 2) bits |= 1;
    if (!(dsts & (1u << 22))) bits |= 2;
    if ((dsts & 7) != 0) bits |= 4;
    if (dalepena != 0) bits |= 8;
    if (!(dsts & (1u << 21))) bits |= 16;
    out_str("usb: gctl "); out_hex(gctl);
    out_str(" dsts "); out_hex(dsts);
    out_str(" dalepena "); out_hex(dalepena);
    out_str(" dctl "); out_hex(dctl);
    out_char('\n');
    return bits;
}
#endif
