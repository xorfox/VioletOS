//! No-hardware touch fixture for early Pixel 9 boots.
//! Keeps the service and compositor alive without claiming a Synaptics device.

#[no_mangle]
pub extern "C" fn touch_initialize(error: *mut u8) {
    if !error.is_null() {
        unsafe { *error = 0; }
    }
}

#[no_mangle]
pub extern "C" fn touch_sample(x: *mut u32, y: *mut u32, down: *mut bool) -> bool {
    unsafe {
        if !x.is_null() { *x = 0; }
        if !y.is_null() { *y = 0; }
        if !down.is_null() { *down = false; }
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
