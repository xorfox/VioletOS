#[path = "spi.rs"]
mod spi;

use spi::*;
use std::collections::VecDeque;

struct Model {
    regs: [u32; 12],
    rx: VecDeque<u8>,
    writes: Vec<(u32, u32)>,
    tx_bytes: Vec<u8>,
    selects: Vec<bool>,
    resets: Vec<(bool, u32)>,
    clock: u32,
}

impl Model {
    fn new(rx: &[u8]) -> Self {
        Self {
            regs: [0; 12], rx: rx.iter().copied().collect(), writes: vec![], tx_bytes: vec![],
            selects: vec![], resets: vec![], clock: ENCLK_ENABLE,
        }
    }
    fn writes(&self, offset: u32) -> Vec<u32> {
        self.writes.iter().filter(|(at, _)| *at == offset).map(|(_, value)| *value).collect()
    }
}

impl RegisterIo for Model {
    fn read32(&mut self, offset: u32) -> Option<u32> {
        match offset {
            CLK_CFG => Some(self.clock),
            STATUS => Some((self.rx.len().min(64) as u32) << 15),
            RX_DATA => Some(self.rx.pop_front().unwrap_or(0) as u32),
            _ => Some(self.regs[(offset / 4) as usize]),
        }
    }
    fn write32(&mut self, offset: u32, value: u32) -> Option<()> {
        self.writes.push((offset, value));
        self.regs[(offset / 4) as usize] = value;
        if offset == TX_DATA {
            self.tx_bytes.push(value as u8);
        }
        Some(())
    }
    fn chip_select(&mut self, asserted: bool) {
        self.selects.push(asserted);
        let value = if asserted { 0 } else { SLAVE_SIG_INACT };
        self.write32(SLAVE_SEL, value);
    }
    fn reset(&mut self, asserted: bool) {
        self.resets.push((asserted, 0));
    }
    fn delay_ms(&mut self, ms: u32) {
        if let Some((_, delay)) = self.resets.last_mut() {
            *delay = ms;
        }
    }
}

#[test]
fn configure_preserves_clock_and_resets_touch() {
    let mut model = Model::new(&[]);
    let mut bus = Bus::new(PortConfig::exynos_default());
    bus.configure(&mut model).unwrap();
    assert_eq!(bus.clock_config, ENCLK_ENABLE);
    assert_eq!(model.writes(SWAP_CFG), [0]);
    assert_eq!(model.writes(MODE_CFG), [MODE_TRAILCNT_MAX, MODE_TRAILCNT_MAX]);
    assert_eq!(model.writes(INT_EN), [0]);
    assert_eq!(model.writes(PENDING_CLR), [PENDING_ALL, 0]);
    bus.reset_touch(&mut model);
    assert_eq!(model.resets, [(true, 2), (false, 50)]);
}

#[test]
fn cmu_clocked_port_does_not_require_enclk() {
    let mut model = Model::new(&[]);
    model.clock = 0;
    let mut bus = Bus::new(PortConfig::zuma_cmu());
    bus.configure(&mut model).unwrap();
    assert_eq!(bus.clock_config, 0);
}

#[test]
fn full_duplex_uses_packet_count_and_chip_select() {
    let mut model = Model::new(&[1, 2, 3, 4]);
    let mut bus = Bus::new(PortConfig::exynos_default());
    bus.configure(&mut model).unwrap();
    let mut rx = [0u8; 4];
    bus.transfer(&mut model, &[0xa5, 2, 0, 0], &mut rx).unwrap();
    assert_eq!(rx, [1, 2, 3, 4]);
    assert_eq!(model.tx_bytes, [0xa5, 2, 0, 0]);
    assert_eq!(model.writes(TX_DATA), [0xa5, 2, 0, 0]);
    assert_eq!(model.writes(PACKET_CNT), [0, 0, 0, 4, 0x10004, 0]);
    assert_eq!(model.writes(SLAVE_SEL), [SLAVE_SIG_INACT, 0, SLAVE_SIG_INACT]);
    assert_eq!(model.selects, [true, false]);
}

#[test]
fn long_transfers_split_at_fifo_capacity() {
    let input: Vec<u8> = (0..130).map(|v| v as u8).collect();
    let mut model = Model::new(&[]);
    let mut bus = Bus::new(PortConfig::exynos_default());
    bus.configure(&mut model).unwrap();
    model.rx = input.iter().copied().collect();
    let mut rx = [0u8; 130];
    bus.transfer(&mut model, &input, &mut rx).unwrap();
    assert_eq!(rx.as_slice(), input.as_slice());
    let counts = model.writes(PACKET_CNT);
    assert!(counts.windows(2).any(|pair| pair == [64, 0x10040]));
    assert!(counts.windows(2).any(|pair| pair == [2, 0x10002]));
}

#[test]
fn read_only_needs_no_tx_fifo_writes() {
    let mut model = Model::new(&[9, 8, 7, 6]);
    let mut bus = Bus::new(PortConfig::exynos_default());
    bus.configure(&mut model).unwrap();
    let mut rx = [0u8; 4];
    bus.transfer(&mut model, &[], &mut rx).unwrap();
    assert_eq!(rx, [9, 8, 7, 6]);
    assert!(model.tx_bytes.is_empty());
}

#[test]
fn tx_only_discards_shifted_bytes() {
    let mut model = Model::new(&[0x5a, 0x5a, 0x5a, 0x5a]);
    let mut bus = Bus::new(PortConfig::exynos_default());
    bus.configure(&mut model).unwrap();
    bus.transfer(&mut model, &[0xa5, 2, 0, 0], &mut []).unwrap();
    assert_eq!(model.tx_bytes, [0xa5, 2, 0, 0]);
}

#[test]
fn fifo_wait_times_out_and_releases_cs() {
    let mut model = Model::new(&[]);
    let mut bus = Bus::new(PortConfig { timeout_polls: 3, ..PortConfig::exynos_default() });
    bus.configure(&mut model).unwrap();
    assert_eq!(bus.transfer(&mut model, &[0xa5, 2, 0, 0], &mut [0; 4]), Err(SpiError::Timeout));
    assert_eq!(model.selects, [true, false]);
}

#[test]
fn bad_clock_and_lengths_are_refused() {
    let mut model = Model::new(&[]);
    model.clock = 0;
    let mut bus = Bus::new(PortConfig::exynos_default());
    assert_eq!(bus.configure(&mut model), Err(SpiError::ClockOff));
    assert_eq!(bus.transfer(&mut model, &[1], &mut [0; 2]), Err(SpiError::Fault));
    model.clock = ENCLK_ENABLE;
    bus.configure(&mut model).unwrap();
    assert_eq!(bus.transfer(&mut model, &[1], &mut [0; 2]), Err(SpiError::InvalidLength));
}
