//! Synaptics TouchComm touch backend for the Pixel 9, polled over SPI20.
//! No reset or PMIC writes: the probe must establish that ABL left them usable.

#[path = "spi.rs"]
mod spi;
#[path = "tcm.rs"]
mod tcm;
#[path = "scale.rs"]
mod scale;

use spi::{Bus, PortConfig, RegisterIo, CLK_CFG, ENCLK_ENABLE, SLAVE_AUTO, SLAVE_NSC_CNT_2, SLAVE_SEL, SLAVE_SIG_INACT};
use tcm::{ApplicationInfo, Identify, ReportLayout, TouchReport};

// Supervisor maps physical SPI20 (0x111d0000) here in Touch's VSpace.
// A userspace driver must not dereference the physical address directly.
const SPI20_VA: usize = 0x0900_6000;
const USI2_QCH_VA: usize = 0x0900_a0cc;
const USI2_RESET_VA: usize = 0x0900_80c4;
const USI2_CONF_VA: usize = 0x0900_901c;
const STATUS_BYTES: usize = 40;

struct Mmio;
impl RegisterIo for Mmio {
    fn read32(&mut self, offset: u32) -> Option<u32> {
        unsafe { ((SPI20_VA + offset as usize) as *const u32).read_volatile().into() }
    }
    fn write32(&mut self, offset: u32, value: u32) -> Option<()> {
        unsafe { ((SPI20_VA + offset as usize) as *mut u32).write_volatile(value) };
        Some(())
    }
    fn chip_select(&mut self, asserted: bool) {
        // The stock node has no controller-data override: automatic CS with
        // two non-sequential clock cycles, quiesced after the packet.
        let value = if asserted { SLAVE_SIG_INACT | SLAVE_AUTO | SLAVE_NSC_CNT_2 } else { SLAVE_SIG_INACT };
        let _ = self.write32(SLAVE_SEL, value);
    }
    fn reset(&mut self, _asserted: bool) {
        // The reset GPIO address is deliberately not guessed. ABL's power/reset
        // state is used as-is, exactly as in the standalone IDENTIFY probe.
    }
    fn delay_ms(&mut self, ms: u32) {
        let start = unsafe { ticks() };
        let span = unsafe { ticks_per_ms }.saturating_mul(ms).max(1);
        while unsafe { ticks() }.wrapping_sub(start) < span {}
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

struct Touch {
    bus: Bus,
    identify: Identify,
    app: ApplicationInfo,
    layout: ReportLayout,
}

static mut TOUCH: Option<Touch> = None;
static mut SAMPLE_LOGGED: bool = false;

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

fn read_reply(io: &mut Mmio, bus: &Bus, bytes: usize) -> Result<tcm::Message, &'static [u8]> {
    io.delay_ms(2);
    let mut raw = [0u8; 160];
    if bytes > raw.len() {
        return Err(b"TCM BUFFER");
    }
    bus.transfer(io, &[], &mut raw[..bytes]).map_err(|_| &b"TCM READ FAILED"[..])?;
    tcm::parse_message(&raw[..bytes]).map_err(|_| &b"TCM BAD MESSAGE"[..])
}

fn write_command(io: &mut Mmio, bus: &Bus, message: &tcm::Message) -> Result<(), &'static [u8]> {
    bus.transfer(io, message.payload(), &mut []).map_err(|_| &b"TCM WRITE FAILED"[..])
}

fn initialize(error: *mut u8) {
    log(b"touch: init\n");
    let mut io = Mmio;
    unsafe {
        if (USI2_RESET_VA as *const u32).read_volatile() & 1 != 0 {
            // The stock driver requires reset deasserted. Do not change it here.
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
    if let Some(clock) = io.read32(CLK_CFG) {
        if clock & ENCLK_ENABLE == 0 {
            // ABL leaves this clock disabled. Set only ENCLK_ENABLE and keep
            // the source/divider fields exactly as handed off.
            let _ = io.write32(CLK_CFG, clock | ENCLK_ENABLE);
        }
    }
    let mut bus = Bus::new(PortConfig::exynos_default());
    if bus.configure(&mut io).is_err() {
        status(error, b"SPI CLOCK FAILED");
        return;
    }
    log(b"touch: configured\n");
    if write_command(&mut io, &bus, &tcm::identify_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    log(b"touch: identify written\n");
    let reply = match read_reply(&mut io, &bus, 28) {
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
    if write_command(&mut io, &bus, &tcm::application_info_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    let reply = match read_reply(&mut io, &bus, 50) {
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
    if write_command(&mut io, &bus, &tcm::touch_report_config_command()).is_err() {
        status(error, b"TCM WRITE FAILED");
        return;
    }
    let config_bytes = 4 + app.max_touch_report_config_size as usize;
    let reply = match read_reply(&mut io, &bus, config_bytes) {
        Ok(reply) => reply,
        Err(text) => {
            status(error, text);
            return;
        }
    };
    log(b"touch: report config read\n");
    let layout = match tcm::parse_report_layout(reply.payload(), false) {
        Ok(layout) => layout,
        Err(_) => {
            status(error, b"TOUCH REPORT CONFIG");
            return;
        }
    };
    // Keep the firmware's existing reporting configuration for this polled
    // bring-up. No ENABLE_REPORT result has been proven on this handset yet.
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
    let reply = match read_reply(&mut io, &touch.bus, bytes) {
        Ok(reply) => reply,
        Err(text) => {
            unsafe {
                if !SAMPLE_LOGGED {
                    SAMPLE_LOGGED = true;
                    log(b"touch: sample ");
                    log(text);
                    log(b"\n");
                }
            }
            return None;
        }
    };
    unsafe {
        if !SAMPLE_LOGGED {
            SAMPLE_LOGGED = true;
            log_hex(reply.code);
            log(b" sample\n");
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
