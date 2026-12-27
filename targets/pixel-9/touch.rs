//! Pixel 9 touch backend selection. Staged QEMU keeps a no-hardware fixture;
//! the handset uses the real Synaptics TouchComm path.

#[cfg(any(tokay_qemu, tokay_no_touch))]
#[path = "touch_fixture.rs"]
mod fixture;

#[cfg(not(any(tokay_qemu, tokay_no_touch)))]
#[path = "touch_hardware.rs"]
mod hardware;
