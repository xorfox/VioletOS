#[path = "acpm.rs"]
mod acpm;

use acpm::{Acpm, Error, Io, MAILBOX_VA, SRAM_BYTES, SRAM_VA};

struct Model {
    words: Vec<u32>,
    rails: [u8; 256],
    commands: Vec<[u32; 4]>,
    delays: Vec<u32>,
    answer: bool,
}

impl Model {
    fn new() -> Self {
        let mut model = Self {
            words: vec![0; SRAM_BYTES / 4],
            rails: [0; 256],
            commands: vec![],
            delays: vec![],
            answer: true,
        };
        model.rails[0x2e] = 0x3c;
        model.rails[0x43] = 0x2c;
        model.set(0xa008, 0x1000); // ipc_channels
        model.set(0xa018, 3); // ipc_ap_max
        let desc = 0x1000 + 2 * 72;
        model.set(desc, 2);
        model.set(desc + 12, 1); // TYPE_QUEUE
        model.set(desc + 16, 0x3000); // AP TX rear pointer
        model.set(desc + 20, 0x3004); // AP TX front pointer
        model.set(desc + 24, 0x4000); // AP TX queue
        model.set(desc + 40, 0x3008); // AP RX rear pointer
        model.set(desc + 44, 0x300c); // AP RX front pointer
        model.set(desc + 48, 0x5000); // AP RX queue
        model.set(desc + 52, 4);
        model.set(desc + 56, 16);
        model
    }

    fn get(&self, offset: usize) -> u32 {
        self.words[offset / 4]
    }

    fn set(&mut self, offset: usize, value: u32) {
        self.words[offset / 4] = value;
    }

    fn respond(&mut self) {
        let tx_front = self.get(0x3004) as usize;
        let request = (tx_front + 3) % 4;
        let at = 0x4000 + request * 16;
        let command = [self.get(at), self.get(at + 4), self.get(at + 8), self.get(at + 12)];
        self.commands.push(command);
        if !self.answer {
            return;
        }
        self.set(0x3000, tx_front as u32); // firmware consumed the request
        let reg = (command[0] & 0xff) as usize;
        let function = command[1] & 0xff;
        let value = ((command[1] >> 8) & 0xff) as u8;
        let mask = ((command[1] >> 16) & 0xff) as u8;
        let response = match function {
            0 => (self.rails[reg] as u32) << 8,
            2 => {
                self.rails[reg] = (self.rails[reg] & !mask) | (value & mask);
                command[1]
            }
            _ => 7 << 24,
        };
        let rx_front = self.get(0x300c) as usize;
        let reply = 0x5000 + rx_front * 16;
        self.set(reply, command[0]);
        self.set(reply + 4, response);
        self.set(reply + 8, 0);
        self.set(reply + 12, 0);
        self.set(0x300c, ((rx_front + 1) % 4) as u32);
    }
}

impl Io for Model {
    fn read32(&mut self, address: usize) -> Option<u32> {
        let offset = address.checked_sub(SRAM_VA)?;
        if offset >= SRAM_BYTES || offset & 3 != 0 {
            return None;
        }
        Some(self.get(offset))
    }

    fn write32(&mut self, address: usize, value: u32) -> Option<()> {
        if address == MAILBOX_VA + 0x40 {
            self.respond();
            return Some(());
        }
        if address == MAILBOX_VA + 0x24 {
            return Some(());
        }
        let offset = address.checked_sub(SRAM_VA)?;
        if offset >= SRAM_BYTES || offset & 3 != 0 {
            return None;
        }
        self.set(offset, value);
        Some(())
    }

    fn delay_ms(&mut self, ms: u32) {
        self.delays.push(ms);
    }
}

#[test]
fn off_rails_are_enabled_without_changing_voltage() {
    let mut model = Model::new();
    let rails = Acpm::new().enable_touch_rails(&mut model).unwrap();
    assert_eq!(rails.ldo4_before, 0x3c);
    assert_eq!(rails.ldo25_before, 0x2c);
    assert_eq!(rails.ldo4_after, 0xfc);
    assert_eq!(rails.ldo25_after, 0xec);
    assert_eq!(model.rails[0x2e], 0xfc);
    assert_eq!(model.rails[0x43], 0xec);
    assert_eq!(model.commands.len(), 6);
    for (index, reg) in [(2, 0x2e), (3, 0x43)] {
        let command = model.commands[index];
        assert_eq!(command[0] & 0xff, reg);
        assert_eq!(command[1], 2 | (0xc0 << 8) | (0xc0 << 16));
    }
    for (index, command) in model.commands.iter().enumerate() {
        assert_eq!((command[0] >> 16) & 0x3f, index as u32 + 1);
    }
    assert_eq!(model.delays, [200]);
}

#[test]
fn enabled_rails_are_not_rewritten() {
    let mut model = Model::new();
    model.rails[0x2e] = 0xfc;
    model.rails[0x43] = 0xec;
    let rails = Acpm::new().enable_touch_rails(&mut model).unwrap();
    assert_eq!(rails.ldo4_after, 0xfc);
    assert_eq!(rails.ldo25_after, 0xec);
    assert_eq!(model.commands.len(), 4);
    assert!(model.commands.iter().all(|command| command[1] & 0xff == 0));
}

#[test]
fn invalid_descriptor_is_refused_before_a_command() {
    let mut model = Model::new();
    model.set(0xa008, SRAM_BYTES as u32);
    assert_eq!(Acpm::new().enable_touch_rails(&mut model), Err(Error::Layout));
    assert!(model.commands.is_empty());
}

#[test]
fn missing_firmware_response_is_bounded() {
    let mut model = Model::new();
    model.answer = false;
    assert_eq!(Acpm::new().enable_touch_rails(&mut model), Err(Error::Timeout));
    assert_eq!(model.commands.len(), 1);
    assert_eq!(model.delays.len(), 200);
    assert!(model.delays.iter().all(|delay| *delay == 1));
}
