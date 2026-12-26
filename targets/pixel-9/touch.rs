//! Pixel 9 touch backend selection. Staged QEMU keeps a no-hardware fixture;
//! the handset uses the real Synaptics TouchComm path.

#[cfg(tokay_qemu)]
#[path = "touch_fixture.rs"]
mod fixture;

#[cfg(not(tokay_qemu))]
#[path = "touch_hardware.rs"]
mod hardware;
