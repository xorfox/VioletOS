//! Polled Exynos s3c64xx SPI, with hardware access behind one trait.
//!
//! Register order follows Google's spi-s3c64xx.c. Eight-bit mode writes zero to
//! SWAP_CFG (the stock swap-mode=<1> needs no software or hardware swapping).

pub const CH_CFG: u32 = 0x00;
pub const CLK_CFG: u32 = 0x04;
pub const MODE_CFG: u32 = 0x08;
pub const SLAVE_SEL: u32 = 0x0c;
pub const INT_EN: u32 = 0x10;
pub const STATUS: u32 = 0x14;
pub const TX_DATA: u32 = 0x18;
pub const RX_DATA: u32 = 0x1c;
pub const PACKET_CNT: u32 = 0x20;
pub const PENDING_CLR: u32 = 0x24;
pub const SWAP_CFG: u32 = 0x28;
pub const FB_CLK: u32 = 0x2c;

pub const CH_TXCH_ON: u32 = 1 << 0;
pub const CH_RXCH_ON: u32 = 1 << 1;
pub const CH_SW_RST: u32 = 1 << 5;
pub const CH_CPOL_L: u32 = 1 << 3;
pub const CH_CPHA_B: u32 = 1 << 2;
pub const ENCLK_ENABLE: u32 = 1 << 8;
pub const SLAVE_SIG_INACT: u32 = 1 << 0;
pub const MODE_TRAILCNT_MAX: u32 = 0x3ff << 19;
pub const PACKET_CNT_EN: u32 = 1 << 16;
pub const MODE_4BURST: u32 = 1 << 0;
pub const MODE_TXDMA_ON: u32 = 1 << 1;
pub const MODE_RXDMA_ON: u32 = 1 << 2;
pub const MODE_BUS_TSZ_MASK: u32 = 3 << 17;
pub const MODE_CH_TSZ_MASK: u32 = 3 << 29;
pub const PENDING_ALL: u32 = 0x1f;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum SpiError {
    Fault,
    ClockOff,
    InvalidLength,
    Timeout,
}

/// MMIO and the two GPIOs used by the touch controller. `ticks` need not be
/// exposed: every FIFO wait has a bounded poll count supplied by PortConfig.
pub trait RegisterIo {
    fn read32(&mut self, offset: u32) -> Option<u32>;
    fn write32(&mut self, offset: u32, value: u32) -> Option<()>;
    /// Drive the controller's nSS pin. Tokay's Touch controller-data selects
    /// MANUAL_CS_MODE: zero asserts CS, SLAVE_SIG_INACT releases it.
    fn chip_select(&mut self, asserted: bool);
    fn reset(&mut self, asserted: bool);
    fn delay_ms(&mut self, ms: u32);
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct PortConfig {
    pub fifo_bytes: usize,
    pub rx_level_offset: u32,
    pub tx_done: u32,
    pub timeout_polls: u32,
    /// Older Exynos ports gate SCLK with CLK_CFG.ENCLK. Zuma's SPI20 is
    /// clocked by the CMU instead, so ENCLK is not a validity requirement.
    pub require_enclk: bool,
}

impl PortConfig {
    /// Stock SPI20 shape: 64-byte FIFO, RX level at 15 and TX-done at 25.
    pub const fn exynos_default() -> Self {
        Self { fifo_bytes: 64, rx_level_offset: 15, tx_done: 25, timeout_polls: 100_000, require_enclk: true }
    }

    /// SPI20 on Zuma Pro: the four CMU gates and oscillator mux control the
    /// clock. CLK_CFG is preserved for diagnostics, not treated as a gate.
    pub const fn zuma_cmu() -> Self {
        Self { require_enclk: false, ..Self::exynos_default() }
    }
}

pub struct Bus {
    pub config: PortConfig,
    pub clock_config: u32,
    configured: bool,
}

impl Bus {
    pub const fn new(config: PortConfig) -> Self {
        Self { config, clock_config: 0, configured: false }
    }

    fn read(io: &mut impl RegisterIo, offset: u32) -> Result<u32, SpiError> {
        io.read32(offset).ok_or(SpiError::Fault)
    }
    fn write(io: &mut impl RegisterIo, offset: u32, value: u32) -> Result<(), SpiError> {
        io.write32(offset, value).ok_or(SpiError::Fault)
    }

    /// Initialize polling without recomputing the boot clock divider. Ports
    /// with an ENCLK gate require it; CMU-clocked ports retain CLK_CFG only for
    /// diagnostics after their external clocks have been enabled.
    pub fn configure(&mut self, io: &mut impl RegisterIo) -> Result<(), SpiError> {
        self.clock_config = Self::read(io, CLK_CFG)?;
        if self.config.require_enclk && self.clock_config & ENCLK_ENABLE == 0 {
            return Err(SpiError::ClockOff);
        }
        Self::write(io, SLAVE_SEL, SLAVE_SIG_INACT)?;
        Self::write(io, INT_EN, 0)?;
        Self::write(io, MODE_CFG, MODE_TRAILCNT_MAX)?;
        Self::write(io, PACKET_CNT, 0)?;
        Self::write(io, PENDING_CLR, PENDING_ALL)?;
        Self::write(io, PENDING_CLR, 0)?;
        Self::write(io, SWAP_CFG, 0)?;
        Self::write(io, FB_CLK, 0)?;
        self.flush(io)?;
        self.configured = true;
        Ok(())
    }

    /// Active-low touch reset from the published board description.
    pub fn reset_touch(&self, io: &mut impl RegisterIo) {
        io.reset(true);
        io.delay_ms(2);
        io.reset(false);
        io.delay_ms(50);
    }

    fn flush(&self, io: &mut impl RegisterIo) -> Result<(), SpiError> {
        let mut ch = Self::read(io, CH_CFG)?;
        ch &= !(CH_TXCH_ON | CH_RXCH_ON);
        Self::write(io, CH_CFG, ch)?;
        Self::write(io, PACKET_CNT, 0)?;
        ch |= CH_SW_RST;
        Self::write(io, CH_CFG, ch)?;
        let mask = (self.config.fifo_bytes as u32) * 2 - 1;
        for _ in 0..self.config.fifo_bytes {
            if Self::read(io, STATUS)? & mask == 0 {
                break;
            }
            let _ = Self::read(io, RX_DATA)?;
        }
        ch &= !CH_SW_RST;
        Self::write(io, CH_CFG, ch)?;
        let mode = Self::read(io, MODE_CFG)? & !(MODE_TXDMA_ON | MODE_RXDMA_ON);
        Self::write(io, MODE_CFG, mode)?;
        Ok(())
    }

    fn wait_rx(&self, io: &mut impl RegisterIo, needed: usize) -> Result<(), SpiError> {
        let mask = (self.config.fifo_bytes as u32) * 2 - 1;
        for _ in 0..self.config.timeout_polls {
            let status = Self::read(io, STATUS)?;
            if ((status >> self.config.rx_level_offset) & mask) as usize >= needed {
                return Ok(());
            }
        }
        Err(SpiError::Timeout)
    }

    fn write_chunk(&self, io: &mut impl RegisterIo, bytes: &[u8]) -> Result<(), SpiError> {
        // Google's 8-bit path uses writesb_32(): one byte per 32-bit FIFO
        // register write, not four bytes packed into one word.
        for &byte in bytes {
            Self::write(io, TX_DATA, byte as u32)?;
        }
        Ok(())
    }

    fn read_chunk(&self, io: &mut impl RegisterIo, out: &mut [u8]) -> Result<(), SpiError> {
        // Likewise readsb_32() returns one byte per 32-bit FIFO register read.
        for byte in out {
            *byte = Self::read(io, RX_DATA)? as u8;
        }
        Ok(())
    }

    fn one_chunk(&self, io: &mut impl RegisterIo, tx: &[u8], rx: &mut [u8]) -> Result<(), SpiError> {
        let count = tx.len().max(rx.len());
        let mut ch = Self::read(io, CH_CFG)?;
        ch &= !(CH_TXCH_ON | CH_CPOL_L | CH_CPHA_B);
        ch |= CH_RXCH_ON;
        if !tx.is_empty() {
            ch |= CH_TXCH_ON;
        }
        Self::write(io, CH_CFG, ch)?;
        let mut mode = Self::read(io, MODE_CFG)?;
        mode &= !(MODE_4BURST | MODE_TXDMA_ON | MODE_RXDMA_ON | MODE_BUS_TSZ_MASK | MODE_CH_TSZ_MASK);
        Self::write(io, MODE_CFG, mode)?;
        Self::write(io, PACKET_CNT, 0)?;
        Self::write(io, PACKET_CNT, count as u32)?;
        Self::write(io, PACKET_CNT, count as u32 | PACKET_CNT_EN)?;
        self.write_chunk(io, tx)?;
        Self::write(io, CH_CFG, ch)?;
        self.wait_rx(io, count)?;
        if !rx.is_empty() {
            self.read_chunk(io, rx)?;
        } else {
            // Tx-only traffic is still shifted in, then discarded by flush().
            let mut discard = [0u8; 128];
            self.read_chunk(io, &mut discard[..count])?;
        }
        Ok(())
    }

    /// Full-duplex FIFO transfer. If both slices are present their lengths must
    /// match. Each chunk is bounded by the controller's FIFO capacity.
    pub fn transfer(&self, io: &mut impl RegisterIo, tx: &[u8], rx: &mut [u8]) -> Result<(), SpiError> {
        if !self.configured {
            return Err(SpiError::Fault);
        }
        if (!tx.is_empty() && !rx.is_empty() && tx.len() != rx.len()) || tx.len().max(rx.len()) == 0 {
            return Err(SpiError::InvalidLength);
        }
        io.chip_select(true);
        let result = (|| {
            let mut done = 0;
            while done < tx.len().max(rx.len()) {
                let count = (tx.len().max(rx.len()) - done).min(self.config.fifo_bytes);
                let tx_chunk = if done < tx.len() { &tx[done..done + count] } else { &[] };
                let rx_chunk = if done < rx.len() { &mut rx[done..done + count] } else { &mut [] };
                self.one_chunk(io, tx_chunk, rx_chunk)?;
                done += count;
            }
            Ok(())
        })();
        io.chip_select(false);
        self.flush(io)?;
        result
    }
}
