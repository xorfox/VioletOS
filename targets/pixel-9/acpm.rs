//! Polled ACPM MFD access for the Pixel 9 Touch rails.
//!
//! The queue layout follows Google's acpm_ipc.c and acpm_mfd.c. Hardware is
//! behind `Io`, so the descriptor validation and request/response protocol are
//! host-testable without mapping the ACPM SRAM.

pub const SRAM_VA: usize = 0x08c0_0000;
pub const MAILBOX_VA: usize = 0x0900_e000;
pub const SRAM_BYTES: usize = 0x58000;
const INITDATA: usize = 0xa000;
const AP_INTCR: usize = 0x24;
const APM_INTGR: usize = 0x40;
const CHANNEL: u32 = 2;
const DESC_BYTES: usize = 72;
const TYPE_PMIC: u32 = 1;
const FUNC_READ: u32 = 0;
const FUNC_UPDATE: u32 = 2;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Error {
    Fault,
    Layout,
    Busy,
    Timeout,
    Firmware(u8),
    Disabled,
}

impl Error {
    pub const fn code(self) -> u8 {
        match self {
            Self::Fault => 1,
            Self::Layout => 2,
            Self::Busy => 3,
            Self::Timeout => 4,
            Self::Firmware(value) => 0x40 | value,
            Self::Disabled => 5,
        }
    }
}

pub trait Io {
    fn read32(&mut self, address: usize) -> Option<u32>;
    fn write32(&mut self, address: usize, value: u32) -> Option<()>;
    fn delay_ms(&mut self, ms: u32);
}

#[derive(Clone, Copy)]
struct Queue {
    tx_rear: usize,
    tx_front: usize,
    tx_base: usize,
    rx_rear: usize,
    rx_front: usize,
    rx_base: usize,
    len: u32,
    size: u32,
}

pub struct Acpm {
    last_sequence: u32,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Rails {
    pub ldo4_before: u8,
    pub ldo25_before: u8,
    pub ldo4_after: u8,
    pub ldo25_after: u8,
}

impl Acpm {
    pub const fn new() -> Self {
        Self { last_sequence: 0 }
    }

    fn read(io: &mut impl Io, address: usize) -> Result<u32, Error> {
        io.read32(address).ok_or(Error::Fault)
    }

    fn write(io: &mut impl Io, address: usize, value: u32) -> Result<(), Error> {
        io.write32(address, value).ok_or(Error::Fault)
    }

    fn channel(io: &mut impl Io) -> Result<Queue, Error> {
        let channels = Self::read(io, SRAM_VA + INITDATA + 8)? as usize;
        let count = Self::read(io, SRAM_VA + INITDATA + 24)?;
        if count <= CHANNEL || count > 32 || channels > SRAM_BYTES - 3 * DESC_BYTES {
            return Err(Error::Layout);
        }
        let desc = channels + CHANNEL as usize * DESC_BYTES;
        if Self::read(io, SRAM_VA + desc)? != CHANNEL || Self::read(io, SRAM_VA + desc + 12)? != 1 {
            return Err(Error::Layout);
        }
        let tx_rear = Self::read(io, SRAM_VA + desc + 16)? as usize;
        let tx_front = Self::read(io, SRAM_VA + desc + 20)? as usize;
        let tx_base = Self::read(io, SRAM_VA + desc + 24)? as usize;
        let rx_rear = Self::read(io, SRAM_VA + desc + 40)? as usize;
        let rx_front = Self::read(io, SRAM_VA + desc + 44)? as usize;
        let rx_base = Self::read(io, SRAM_VA + desc + 48)? as usize;
        let len = Self::read(io, SRAM_VA + desc + 52)?;
        let size = Self::read(io, SRAM_VA + desc + 56)?;
        let bytes = len.checked_mul(size).ok_or(Error::Layout)? as usize;
        if !(3..=1024).contains(&len) || !(16..=64).contains(&size) || size & 3 != 0 ||
            tx_base > SRAM_BYTES || rx_base > SRAM_BYTES || bytes > SRAM_BYTES - tx_base ||
            bytes > SRAM_BYTES - rx_base || tx_rear >= SRAM_BYTES || tx_front >= SRAM_BYTES ||
            rx_rear >= SRAM_BYTES || rx_front >= SRAM_BYTES {
            return Err(Error::Layout);
        }
        Ok(Queue {
            tx_rear: SRAM_VA + tx_rear,
            tx_front: SRAM_VA + tx_front,
            tx_base: SRAM_VA + tx_base,
            rx_rear: SRAM_VA + rx_rear,
            rx_front: SRAM_VA + rx_front,
            rx_base: SRAM_VA + rx_base,
            len,
            size,
        })
    }

    fn response(io: &mut impl Io, q: &Queue, sequence: u32) -> Result<[u32; 4], Error> {
        for _ in 0..200 {
            let front = Self::read(io, q.rx_front)?;
            let mut rear = Self::read(io, q.rx_rear)?;
            if front >= q.len || rear >= q.len {
                return Err(Error::Layout);
            }
            while rear != front {
                let at = q.rx_base + q.size as usize * rear as usize;
                let first = Self::read(io, at)?;
                if (first >> 16) & 0x3f == sequence {
                    let mut response = [0; 4];
                    for (i, word) in response.iter_mut().enumerate() {
                        *word = Self::read(io, at + i * 4)?;
                    }
                    Self::write(io, q.rx_rear, front)?;
                    Self::write(io, MAILBOX_VA + AP_INTCR, 1 << CHANNEL)?;
                    return Ok(response);
                }
                rear = (rear + 1) % q.len;
            }
            Self::write(io, q.rx_rear, front)?;
            io.delay_ms(1);
        }
        Err(Error::Timeout)
    }

    fn command(&mut self, io: &mut impl Io, function: u32, reg: u32, value: u32, mask: u32) -> Result<[u32; 4], Error> {
        let q = Self::channel(io)?;
        let rx_front = Self::read(io, q.rx_front)?;
        if rx_front >= q.len {
            return Err(Error::Layout);
        }
        // No other AP is running during this polled initialization. Retire any
        // stale reply before matching this request's sequence number.
        Self::write(io, q.rx_rear, rx_front)?;
        let tx_front = Self::read(io, q.tx_front)?;
        let tx_rear = Self::read(io, q.tx_rear)?;
        let rx_front = Self::read(io, q.rx_front)?;
        if tx_front >= q.len || tx_rear >= q.len || rx_front >= q.len {
            return Err(Error::Layout);
        }
        if (tx_front + 2) % q.len == rx_front || (tx_front + 1) % q.len == tx_rear {
            return Err(Error::Busy);
        }
        self.last_sequence = self.last_sequence % 63 + 1;
        let sequence = self.last_sequence;
        let command = [
            (TYPE_PMIC << 8) | reg | (sequence << 16),
            function | (value << 8) | (mask << 16),
            0,
            0,
        ];
        for i in 0..q.size as usize / 4 {
            Self::write(io, q.tx_base + q.size as usize * tx_front as usize + i * 4,
                        if i < 4 { command[i] } else { 0 })?;
        }
        Self::write(io, q.tx_front, (tx_front + 1) % q.len)?;
        Self::write(io, MAILBOX_VA + APM_INTGR, 1 << CHANNEL)?;
        Self::response(io, &q, sequence)
    }

    fn read_pmic(&mut self, io: &mut impl Io, reg: u32) -> Result<u8, Error> {
        let response = self.command(io, FUNC_READ, reg, 0, 0)?;
        let result = (response[1] >> 24) as u8;
        if result != 0 {
            return Err(Error::Firmware(result));
        }
        Ok((response[1] >> 8) as u8)
    }

    fn update_pmic(&mut self, io: &mut impl Io, reg: u32, value: u32, mask: u32) -> Result<(), Error> {
        let response = self.command(io, FUNC_UPDATE, reg, value, mask)?;
        let result = (response[1] >> 24) as u8;
        if result != 0 {
            return Err(Error::Firmware(result));
        }
        Ok(())
    }

    /// Enable S2MPG14 LDO4 (3.3 V AVDD) and LDO25 (1.8 V DVDD).
    /// Bits 5:0 already select those voltages and are never changed.
    pub fn enable_touch_rails(&mut self, io: &mut impl Io) -> Result<Rails, Error> {
        let ldo4_before = self.read_pmic(io, 0x2e)?;
        let ldo25_before = self.read_pmic(io, 0x43)?;
        if ldo4_before & 0xc0 != 0xc0 {
            self.update_pmic(io, 0x2e, 0xc0, 0xc0)?;
        }
        if ldo25_before & 0xc0 != 0xc0 {
            self.update_pmic(io, 0x43, 0xc0, 0xc0)?;
        }
        let ldo4_after = self.read_pmic(io, 0x2e)?;
        let ldo25_after = self.read_pmic(io, 0x43)?;
        if ldo4_after & 0xc0 != 0xc0 || ldo25_after & 0xc0 != 0xc0 {
            return Err(Error::Disabled);
        }
        // synaptics,power-delay-ms in the stock Touch node.
        io.delay_ms(200);
        Ok(Rails { ldo4_before, ldo25_before, ldo4_after, ldo25_after })
    }
}
