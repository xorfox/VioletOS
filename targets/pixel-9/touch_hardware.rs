//! Synaptics TouchComm touch backend for the Pixel 9, polled over SPI20.
//! No touch-controller reset or PMIC writes: ABL leaves those rails usable.
//! The USI block's own reset is released exactly as Google's SPI driver does.

#[path = "spi.rs"]
mod spi;
#[path = "tcm.rs"]
mod tcm;
#[path = "scale.rs"]
mod scale;
#[path = "acpm.rs"]
mod acpm;

use spi::{Bus, PortConfig, RegisterIo, CLK_CFG, ENCLK_ENABLE, SLAVE_SEL, SLAVE_SIG_INACT};
use tcm::{ApplicationInfo, Identify, ReportLayout, TouchReport};

// Supervisor maps physical SPI20 (0x111d0000) here in Touch's VSpace.
// A userspace driver must not dereference the physical address directly.
const SPI20_VA: usize = 0x0900_6000;
const USI2_QCH_VA: usize = 0x0900_a0cc;
const USI2_MUX_VA: usize = 0x0900_b01c;
const USI2_RESET_CLOCK_VA: usize = 0x0900_c0bc;
const USI2_IPCLK_VA: usize = 0x0900_c0fc;
const USI2_PCLK_VA: usize = 0x0900_c100;
const USI2_GATE_VA: usize = 0x0900_c120;
const TOUCH_RESET_CON_VA: usize = 0x0900_d020;
const TOUCH_RESET_DAT_VA: usize = 0x0900_d024;
const TOUCH_IRQ_DAT_VA: usize = 0x0900_f004;
// USI_CON/USI_OPTION live in the SPI20 register frame at 0xc4/0xc8, not in
// SYSREG_HSI0. Google's spi-s3c64xx.c clears USI_RESET through this address.
const USI2_RESET_VA: usize = SPI20_VA + 0xc4;
const USI2_CONF_VA: usize = 0x0900_901c;
const STATUS_BYTES: usize = 40;

struct Mmio;
impl Mmio {
    fn read_address(&mut self, address: usize) -> Option<u32> {
        unsafe { (address as *const u32).read_volatile().into() }
    }

    fn write_address(&mut self, address: usize, value: u32) -> Option<()> {
        unsafe { (address as *mut u32).write_volatile(value) };
        Some(())
    }

    fn pause(&mut self, ms: u32) {
        let start = unsafe { ticks() };
        let span = unsafe { ticks_per_ms }.saturating_mul(ms).max(1);
        while unsafe { ticks() }.wrapping_sub(start) < span {}
    }
}

impl RegisterIo for Mmio {
    fn read32(&mut self, offset: u32) -> Option<u32> {
        self.read_address(SPI20_VA + offset as usize)
    }
    fn write32(&mut self, offset: u32, value: u32) -> Option<()> {
        self.write_address(SPI20_VA + offset as usize, value)
    }
    fn chip_select(&mut self, asserted: bool) {
        // The Touch node's controller-data selects MANUAL_CS_MODE. Keep nSS
        // asserted for the entire command or reply, then quiesce it high.
        let value = if asserted { 0 } else { SLAVE_SIG_INACT };
        let _ = self.write32(SLAVE_SEL, value);
    }
    fn reset(&mut self, asserted: bool) {
        // gpp1-1 is active low. Select output on every call so the release
        // cannot silently remain in ABL's input/low handoff state.
        if let Some(con) = self.read_address(TOUCH_RESET_CON_VA) {
            let _ = self.write_address(TOUCH_RESET_CON_VA, (con & !(0xf << 4)) | (1 << 4));
        }
        if let Some(dat) = self.read_address(TOUCH_RESET_DAT_VA) {
            let value = if asserted { dat & !(1 << 1) } else { dat | (1 << 1) };
            let _ = self.write_address(TOUCH_RESET_DAT_VA, value);
        }
    }
    fn delay_ms(&mut self, ms: u32) {
        self.pause(ms);
    }
}

impl acpm::Io for Mmio {
    fn read32(&mut self, address: usize) -> Option<u32> {
        self.read_address(address)
    }

    fn write32(&mut self, address: usize, value: u32) -> Option<()> {
        self.write_address(address, value)
    }

    fn delay_ms(&mut self, ms: u32) {
        self.pause(ms);
    }
}

extern "C" {
    fn ticks() -> u32;
    static ticks_per_ms: u32;
    fn touch_debug(text: *const u8, length: usize);
}

fn log(text: &'static [u8]) {
    unsafe { touch_debug(text.as_ptr(), text.len()) }
}

fn log_hex(value: u8) {
    static HEX: &[u8; 16] = b"0123456789abcdef";
    let text = [HEX[(value >> 4) as usize], HEX[(value & 15) as usize]];
    unsafe { touch_debug(text.as_ptr(), text.len()) }
}

fn log_part_number(part_number: &[u8; 16]) {
    let length = part_number.iter().position(|byte| *byte == 0).unwrap_or(part_number.len());
    unsafe { touch_debug(part_number.as_ptr(), length) }
}

fn log_hex32(value: u32) {
    for shift in [24, 16, 8, 0] {
        log_hex((value >> shift) as u8);
    }
}

struct Touch {
    bus: Bus,
    identify: Identify,
    app: ApplicationInfo,
    layout: ReportLayout,
}

static mut TOUCH: Option<Touch> = None;
static mut SAMPLE_ERROR_LOGGED: bool = false;
static mut IRQ_LOGGED: bool = false;
static mut LAST_DOWN: bool = false;

fn status(error: *mut u8, text: &'static [u8]) {
    if error.is_null() {
        return;
    }
    unsafe {
        let mut out = [0u8; STATUS_BYTES];
        let count = text.len().min(STATUS_BYTES - 1);
        out[..count].copy_from_slice(&text[..count]);
        core::ptr::copy_nonoverlapping(out.as_ptr(), error, STATUS_BYTES);
    }
}

fn read_reply(io: &mut Mmio, bus: &Bus, bytes: usize, attempts: u32) -> Result<tcm::Message, &'static [u8]> {
    let mut raw = [0u8; tcm::MAX_MESSAGE];
    if bytes > raw.len() {
        return Err(b"TCM BUFFER");
    }
    for attempt in 0..attempts.max(1) {
        // Contact samples are a single nonblocking poll: sleeping here on
        // every empty report adds milliseconds to each Display/input turn.
        // Command replies keep their bounded 2 ms retry cadence.
        if attempts > 1 {
            io.delay_ms(2);
        }
        bus.transfer(io, &[], &mut raw[..bytes]).map_err(|_| &b"TCM READ FAILED"[..])?;
        let reply = tcm::parse_message(&raw[..bytes]).map_err(|_| &b"TCM BAD MESSAGE"[..])?;
        // a5 00 00 00 is the controller's no-response-yet frame. Commands
        // need a bounded wait; contact sampling passes attempts=1 and stays
        // nonblocking when no report is available.
        if reply.code != 0 || attempts == 1 {
            return Ok(reply);
        }
        if attempt + 1 == attempts {
            return Err(b"TCM NO RESPONSE");
        }
    }
    unreachable!()
}

fn write_command(io: &mut Mmio, bus: &Bus, message: &tcm::Message) -> Result<(), &'static [u8]> {
    bus.transfer(io, message.payload(), &mut []).map_err(|_| &b"TCM WRITE FAILED"[..])
}

fn reset_released(io: &mut Mmio) -> bool {
    let Some(con) = io.read_address(TOUCH_RESET_CON_VA) else { return false };
    let Some(dat) = io.read_address(TOUCH_RESET_DAT_VA) else { return false };
    con & (0xf << 4) == 1 << 4 && dat & (1 << 1) != 0
}

fn force_gate(io: &mut Mmio, address: usize) -> bool {
    let Some(value) = io.read_address(address) else { return false };
    // CMU_GATE manual mode plus CG_VAL: force this clock on, preserving every
    // unrelated bit. The standalone IDENTIFY probe proved all four addresses.
    if io.write_address(address, value | (1 << 20) | (1 << 21)).is_none() {
        return false;
    }
    io.read_address(address).is_some_and(|value| value & (1 << 21) != 0)
}

fn select_osc(io: &mut Mmio) -> bool {
    let Some(mux) = io.read_address(USI2_MUX_VA) else { return false };
    if io.write_address(USI2_MUX_VA, mux | 1).is_none() {
        return false;
    }
    for _ in 0..100_000 {
        let Some(value) = io.read_address(USI2_MUX_VA) else { return false };
        if value & (1 << 16) == 0 {
            return value & 1 != 0;
        }
    }
    false
}

fn initialize(error: *mut u8) {
    log(b"touch: init\n");
    let mut io = Mmio;
    let rails = match acpm::Acpm::new().enable_touch_rails(&mut io) {
        Ok(rails) => rails,
        Err(failure) => {
            status(error, b"ACPM RAIL FAILED");
            log(b"touch: ACPM error ");
            log_hex(failure.code());
            log(b"\n");
            return;
        }
    };
    log(b"touch: LDO4 ");
    log_hex(rails.ldo4_before);
    log_hex(rails.ldo4_after);
    log(b" LDO25 ");
    log_hex(rails.ldo25_before);
    log_hex(rails.ldo25_after);
    log(b"\n");
    let mut bus = Bus::new(PortConfig::zuma_cmu());
    bus.reset_touch(&mut io);
    if !reset_released(&mut io) {
        status(error, b"TOUCH RESET FAILED");
        return;
    }
    log(b"touch: reset released\n");
    unsafe {
        // exynos_usi_init(): USI_RESET is active high; zero takes the USI
        // block out of reset. This is not the touchscreen's gpp1-1 reset GPIO.
        (USI2_RESET_VA as *mut u32).write_volatile(0);
        if (USI2_RESET_VA as *const u32).read_volatile() & 1 != 0 {
            status(error, b"USI RESET ACTIVE");
            log(b"touch: USI reset active\n");
            return;
        }
        let conf = (USI2_CONF_VA as *const u32).read_volatile();
        if conf & 7 != 2 {
            (USI2_CONF_VA as *mut u32).write_volatile((conf & !7) | 2);
        }
        let qch = (USI2_QCH_VA as *const u32).read_volatile();
        if qch & 1 == 0 {
            (USI2_QCH_VA as *mut u32).write_volatile(qch | 1);
        }
    }
    if !force_gate(&mut io, USI2_GATE_VA) || !force_gate(&mut io, USI2_IPCLK_VA) ||
        !force_gate(&mut io, USI2_PCLK_VA) || !force_gate(&mut io, USI2_RESET_CLOCK_VA) ||
        !select_osc(&mut io) {
        status(error, b"USI CLOCK GATE FAILED");
        return;
    }
    log(b"touch: clocks enabled\n");
    if let Some(clock) = io.read32(CLK_CFG) {
        if clock & ENCLK_ENABLE == 0 {
            // ABL leaves this clock disabled. Set only ENCLK_ENABLE and keep
            // the source/divider fields exactly as handed off.
            let _ = io.write32(CLK_CFG, clock | ENCLK_ENABLE);
        }
    }
    if bus.configure(&mut io).is_err() {
        log(b"touch: SPI configure failed\n");
        status(error, b"SPI CLOCK FAILED");
        return;
    }
    log(b"touch: configured\n");
    if write_command(&mut io, &bus, &tcm::identify_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    log(b"touch: identify written\n");
    let reply = match read_reply(&mut io, &bus, 28, 50) {
        Ok(reply) => reply,
        Err(text) => {
            status(error, text);
            return;
        }
    };
    log(b"touch: identify read\n");
    if reply.code != tcm::REPORT_IDENTIFY {
        status(error, b"TOUCH ID FAILED");
        return;
    }
    let identify = match tcm::parse_identify(reply.payload()) {
        Ok(id) => id,
        Err(_) => {
            status(error, b"TOUCH ID FAILED");
            return;
        }
    };
    log(b"touch: ");
    log_part_number(&identify.part_number);
    log(b"\n");
    if write_command(&mut io, &bus, &tcm::application_info_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    let reply = match read_reply(&mut io, &bus, 50, 50) {
        Ok(reply) => reply,
        Err(text) => {
            status(error, text);
            return;
        }
    };
    log(b"touch: app info read\n");
    let app = match tcm::parse_application_info(reply.payload()) {
        Ok(app) => app,
        Err(_) => {
            status(error, b"TOUCH APP INFO FAILED");
            return;
        }
    };
    if app.max_objects == 0 || app.max_objects as usize > tcm::MAX_CONTACTS {
        status(error, b"TOUCH OBJECT COUNT");
        return;
    }
    log(b"touch: report config ");
    log_hex32(app.max_touch_report_config_size as u32);
    log(b" payload ");
    log_hex32(app.max_touch_report_payload_size as u32);
    log(b"\n");
    if write_command(&mut io, &bus, &tcm::touch_report_config_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    let config_bytes = 4 + app.max_touch_report_config_size as usize;
    let reply = match read_reply(&mut io, &bus, config_bytes, 50) {
        Ok(reply) => reply,
        Err(text) => {
            log(b"touch: report config ");
            log(text);
            log(b"\n");
            status(error, text);
            return;
        }
    };
    log(b"touch: report config read\n");
    let layout = match tcm::parse_report_layout(reply.payload(), false) {
        Ok(layout) => layout,
        Err(_) => {
            log(b"touch: report config rejected\n");
            status(error, b"TOUCH REPORT CONFIG");
            return;
        }
    };
    if write_command(&mut io, &bus, &tcm::enable_touch_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    let reply = match read_reply(&mut io, &bus, 4, 50) {
        Ok(reply) => reply,
        Err(text) => {
            log(b"touch: enable report ");
            log(text);
            log(b"\n");
            status(error, text);
            return;
        }
    };
    if reply.code != tcm::RESPONSE_OK {
        log(b"touch: enable report code ");
        log_hex(reply.code);
        log(b"\n");
        status(error, b"TOUCH ENABLE REPORT");
        return;
    }
    log(b"touch: reports enabled\n");
    log(b"touch: ready\n");
    unsafe { TOUCH = Some(Touch { bus, identify, app, layout }) };
    status(error, b"");
}

#[no_mangle]
pub extern "C" fn touch_initialize(error: *mut u8) {
    initialize(error);
}

fn sample() -> Option<TouchReport> {
    let mut io = Mmio;
    let touch = unsafe { TOUCH.as_ref()? };
    let bytes = 4 + touch.app.max_touch_report_payload_size as usize;
    let reply = match read_reply(&mut io, &touch.bus, bytes, 1) {
        Ok(reply) => reply,
        Err(text) => {
            unsafe {
                if !SAMPLE_ERROR_LOGGED {
                    SAMPLE_ERROR_LOGGED = true;
                    log(b"touch: sample ");
                    log(text);
                    log(b"\n");
                }
            }
            return None;
        }
    };
    unsafe {
        let irq = (TOUCH_IRQ_DAT_VA as *const u32).read_volatile() & 1;
        if irq == 0 && !IRQ_LOGGED {
            IRQ_LOGGED = true;
            log(b"touch: interrupt asserted\n");
        }
    }
    if reply.code != tcm::REPORT_TOUCH {
        return None;
    }
    tcm::parse_touch_report(&touch.layout, reply.payload()).ok()
}

#[no_mangle]
pub extern "C" fn touch_sample(x: *mut u32, y: *mut u32, down: *mut bool) -> bool {
    let Some(report) = sample() else {
        return false;
    };
    let contact = report.contacts[..report.count].iter().find(|contact| contact.down);
    let (sx, sy, is_down) = match contact {
        Some(contact) => {
            let Some((sx, sy)) = scale::touch_to_logical(contact.x, contact.y) else {
                return false;
            };
            (sx, sy, true)
        }
        None => (0, 0, false),
    };
    unsafe {
        if is_down != LAST_DOWN {
            LAST_DOWN = is_down;
            log(b"touch: contact ");
            log_hex(is_down as u8);
            if let Some(contact) = contact {
                log(b" raw ");
                log_hex32(contact.x);
                log(b" ");
                log_hex32(contact.y);
            }
            log(b" logical ");
            log_hex32(sx as u32);
            log(b" ");
            log_hex32(sy as u32);
            log(b"\n");
        }
        if !x.is_null() { *x = sx; }
        if !y.is_null() { *y = sy; }
        if !down.is_null() { *down = is_down; }
    }
    true
}

#[no_mangle]
pub extern "C" fn touch_sample_multi(
    _x: *mut u32, _y: *mut u32, _down: *mut bool, _any_down: *mut bool,
    _primary_id: *mut u32, _slot_count: *mut u32, _slot_words: *mut u32, _max_slots: u32,
) -> bool {
    false
}

#[no_mangle]
pub extern "C" fn touch_sample_multi_liveness(
    _x: *mut u32, _y: *mut u32, _down: *mut bool, _any_down: *mut bool,
    _primary_id: *mut u32, _slot_count: *mut u32, _slot_words: *mut u32, _max_slots: u32,
) -> bool {
    false
}

#[no_mangle]
pub extern "C" fn touch_sample_multi_irq(
    _x: *mut u32, _y: *mut u32, _down: *mut bool, _any_down: *mut bool,
    _primary_id: *mut u32, _handoff_up: *mut bool, _handoff_x: *mut u32, _handoff_y: *mut u32,
    _slot_count: *mut u32, _slot_words: *mut u32, _max_slots: u32,
) -> bool {
    false
}

#[no_mangle]
pub extern "C" fn touch_sample_inject(
    _x: *mut u32, _y: *mut u32, _down: *mut bool, _any_down: *mut bool,
    _primary_id: *mut u32, _slot_count: *mut u32, _slot_words: *mut u32, _max_slots: u32,
) -> bool {
    false
}

#[no_mangle]
pub extern "C" fn touch_irq_start() -> bool { false }
#[no_mangle]
pub extern "C" fn touch_irq_take() -> bool { false }
#[no_mangle]
pub extern "C" fn touch_irq_still_low() -> bool { false }
#[no_mangle]
pub extern "C" fn touch_irq_stop() {}
#[no_mangle]
pub extern "C" fn touch_irq_dbl_mode() -> bool { false }

#[no_mangle]
pub extern "C" fn touch_irq_take_signals(touch_wake: *mut bool, shm_wake: *mut bool) {
    unsafe {
        if !touch_wake.is_null() { *touch_wake = false; }
        if !shm_wake.is_null() { *shm_wake = false; }
    }
}
