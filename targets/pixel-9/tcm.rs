//! Pure TouchComm v1 framing, command builders and touch-report decoding.
//!
//! Layouts follow Synaptics' published synaptics_tcm_core.h and
//! synaptics_tcm_touch.c. No I/O and no allocator are used here.

pub const MESSAGE_MARKER: u8 = 0xa5;
pub const MESSAGE_PADDING: u8 = 0x5a;
pub const MESSAGE_HEADER_SIZE: usize = 4;
pub const STATUS_CONTINUED_READ: u8 = 0x03;
pub const RESPONSE_OK: u8 = 0x01;
pub const REPORT_IDENTIFY: u8 = 0x10;
pub const REPORT_TOUCH: u8 = 0x11;
pub const CMD_IDENTIFY: u8 = 0x02;
pub const CMD_ENABLE_REPORT: u8 = 0x05;
pub const CMD_GET_APPLICATION_INFO: u8 = 0x20;
pub const CMD_GET_TOUCH_REPORT_CONFIG: u8 = 0x25;

pub const TOUCH_END: u8 = 0;
pub const TOUCH_FOREACH_ACTIVE_OBJECT: u8 = 1;
pub const TOUCH_FOREACH_OBJECT: u8 = 2;
pub const TOUCH_FOREACH_END: u8 = 3;
pub const TOUCH_PAD_TO_NEXT_BYTE: u8 = 4;
pub const TOUCH_OBJECT_N_INDEX: u8 = 6;
pub const TOUCH_OBJECT_N_CLASSIFICATION: u8 = 7;
pub const TOUCH_OBJECT_N_X_POSITION: u8 = 8;
pub const TOUCH_OBJECT_N_Y_POSITION: u8 = 9;
pub const TOUCH_OBJECT_N_Z: u8 = 10;

pub const MAX_MESSAGE: usize = 512;
pub const MAX_FIELDS: usize = 16;
pub const MAX_CONTACTS: usize = 10;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ParseError {
    Truncated,
    BadMarker,
    BadContinuation,
    Length,
    TrailingData,
    InvalidField,
    TooManyFields,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Message {
    pub code: u8,
    bytes: [u8; MAX_MESSAGE],
    len: usize,
}

impl Message {
    pub const fn new(code: u8) -> Self {
        Self { code, bytes: [0; MAX_MESSAGE], len: 0 }
    }
    pub fn payload(&self) -> &[u8] {
        &self.bytes[..self.len]
    }
    fn append(&mut self, bytes: &[u8]) -> Result<(), ParseError> {
        let end = self.len.checked_add(bytes.len()).ok_or(ParseError::Length)?;
        if end > MAX_MESSAGE || end < self.len {
            return Err(ParseError::Length);
        }
        self.bytes[self.len..end].copy_from_slice(bytes);
        self.len = end;
        Ok(())
    }
}

pub fn command(code: u8, payload: &[u8]) -> Result<Message, ParseError> {
    if payload.len() > u16::MAX as usize {
        return Err(ParseError::Length);
    }
    // Synaptics' syna_tcm_write_message() writes command, length and payload.
    // MESSAGE_MARKER is present in reads, not in command writes.
    let mut out = Message::new(code);
    out.append(&[code, payload.len() as u8, (payload.len() >> 8) as u8])?;
    out.append(payload)?;
    Ok(out)
}

pub fn identify_command() -> Message {
    command(CMD_IDENTIFY, &[]).expect("empty command fits")
}
pub fn application_info_command() -> Message {
    command(CMD_GET_APPLICATION_INFO, &[]).expect("empty command fits")
}
pub fn touch_report_config_command() -> Message {
    command(CMD_GET_TOUCH_REPORT_CONFIG, &[]).expect("empty command fits")
}
pub fn enable_touch_command() -> Message {
    command(CMD_ENABLE_REPORT, &[REPORT_TOUCH]).expect("one-byte command fits")
}

/// Parse a complete first read. Trailing bytes are allowed only when they are
/// the protocol's padding byte.
pub fn parse_message(input: &[u8]) -> Result<Message, ParseError> {
    if input.len() < MESSAGE_HEADER_SIZE {
        return Err(ParseError::Truncated);
    }
    if input[0] != MESSAGE_MARKER {
        return Err(ParseError::BadMarker);
    }
    let declared = u16::from_le_bytes([input[2], input[3]]) as usize;
    let end = MESSAGE_HEADER_SIZE.checked_add(declared).ok_or(ParseError::Length)?;
    if end > input.len() {
        return Err(ParseError::Truncated);
    }
    if input[end..].iter().any(|&b| b != MESSAGE_PADDING) {
        return Err(ParseError::TrailingData);
    }
    let mut out = Message::new(input[1]);
    out.append(&input[MESSAGE_HEADER_SIZE..end])?;
    Ok(out)
}

/// Parse a first read followed by continued-read chunks. Each continuation
/// starts with the marker and STATUS_CONTINUED_READ, then carries payload.
pub fn parse_continued(first: &[u8], chunks: &[&[u8]]) -> Result<Message, ParseError> {
    if first.len() < MESSAGE_HEADER_SIZE {
        return Err(ParseError::Truncated);
    }
    if first[0] != MESSAGE_MARKER {
        return Err(ParseError::BadMarker);
    }
    let declared = u16::from_le_bytes([first[2], first[3]]) as usize;
    let available = (first.len() - MESSAGE_HEADER_SIZE).min(declared);
    let mut out = Message::new(first[1]);
    out.append(&first[MESSAGE_HEADER_SIZE..MESSAGE_HEADER_SIZE + available])?;
    let mut remaining = declared - available;
    let mut index = 0;
    while remaining != 0 {
        let chunk = chunks.get(index).ok_or(ParseError::Truncated)?;
        index += 1;
        if chunk.len() < 2 {
            return Err(ParseError::Truncated);
        }
        if chunk[0] != MESSAGE_MARKER {
            return Err(ParseError::BadMarker);
        }
        if chunk[1] != STATUS_CONTINUED_READ {
            return Err(ParseError::BadContinuation);
        }
        let take = remaining.min(chunk.len() - 2);
        out.append(&chunk[2..2 + take])?;
        remaining -= take;
        if take == chunk.len() - 2 {
            continue;
        }
        if chunk[2 + take..].iter().any(|&b| b != MESSAGE_PADDING) {
            return Err(ParseError::TrailingData);
        }
    }
    if index != chunks.len() {
        return Err(ParseError::TrailingData);
    }
    Ok(out)
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Identify {
    pub version: u8,
    pub mode: u8,
    pub part_number: [u8; 16],
    pub build_id: u32,
    pub max_write_size: u16,
}

pub fn parse_identify(payload: &[u8]) -> Result<Identify, ParseError> {
    if payload.len() < 24 {
        return Err(ParseError::Truncated);
    }
    let mut part_number = [0; 16];
    part_number.copy_from_slice(&payload[2..18]);
    Ok(Identify {
        version: payload[0],
        mode: payload[1],
        part_number,
        build_id: u32::from_le_bytes(payload[18..22].try_into().unwrap()),
        max_write_size: u16::from_le_bytes(payload[22..24].try_into().unwrap()),
    })
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct ApplicationInfo {
    pub max_touch_report_config_size: u16,
    pub max_touch_report_payload_size: u16,
    pub max_x: u16,
    pub max_y: u16,
    pub max_objects: u16,
}

pub fn parse_application_info(payload: &[u8]) -> Result<ApplicationInfo, ParseError> {
    if payload.len() < 46 {
        return Err(ParseError::Truncated);
    }
    Ok(ApplicationInfo {
        max_touch_report_config_size: u16::from_le_bytes(payload[12..14].try_into().unwrap()),
        max_touch_report_payload_size: u16::from_le_bytes(payload[14..16].try_into().unwrap()),
        max_x: u16::from_le_bytes(payload[32..34].try_into().unwrap()),
        max_y: u16::from_le_bytes(payload[34..36].try_into().unwrap()),
        max_objects: u16::from_le_bytes(payload[36..38].try_into().unwrap()),
    })
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Field {
    pub kind: u8,
    pub bits: u8,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct ReportLayout {
    pub active_only: bool,
    prefix: [Field; MAX_FIELDS],
    prefix_count: usize,
    fields: [Field; MAX_FIELDS],
    count: usize,
    suffix: [Field; MAX_FIELDS],
    suffix_count: usize,
}

impl ReportLayout {
    pub const fn new(active_only: bool) -> Self {
        Self {
            active_only,
            prefix: [Field { kind: 0, bits: 0 }; MAX_FIELDS],
            prefix_count: 0,
            fields: [Field { kind: 0, bits: 0 }; MAX_FIELDS],
            count: 0,
            suffix: [Field { kind: 0, bits: 0 }; MAX_FIELDS],
            suffix_count: 0,
        }
    }
}

fn push_field(fields: &mut [Field; MAX_FIELDS], count: &mut usize, kind: u8, bits: u8) -> Result<(), ParseError> {
    if *count == MAX_FIELDS {
        return Err(ParseError::TooManyFields);
    }
    if kind != TOUCH_PAD_TO_NEXT_BYTE && bits == 0 {
        return Err(ParseError::InvalidField);
    }
    if matches!(kind, TOUCH_OBJECT_N_INDEX | TOUCH_OBJECT_N_CLASSIFICATION |
        TOUCH_OBJECT_N_X_POSITION | TOUCH_OBJECT_N_Y_POSITION | TOUCH_OBJECT_N_Z) && bits > 32 {
        return Err(ParseError::InvalidField);
    }
    fields[*count] = Field { kind, bits };
    *count += 1;
    Ok(())
}

/// Read every field in the firmware's report configuration. Contact values are
/// decoded, while report-wide, tuning and other skipped fields retain their
/// widths so the live decoder still lands on the right bit.
pub fn parse_report_layout(config: &[u8], active_only: bool) -> Result<ReportLayout, ParseError> {
    let mut layout = ReportLayout::new(active_only);
    let mut index = 0;
    let mut in_foreach = false;
    let mut after_foreach = false;
    while index < config.len() {
        let kind = config[index];
        index += 1;
        match kind {
            TOUCH_END => break,
            TOUCH_FOREACH_ACTIVE_OBJECT | TOUCH_FOREACH_OBJECT => {
                if in_foreach {
                    return Err(ParseError::InvalidField);
                }
                in_foreach = true;
                layout.active_only = kind == TOUCH_FOREACH_ACTIVE_OBJECT;
            }
            TOUCH_FOREACH_END => {
                if !in_foreach {
                    return Err(ParseError::InvalidField);
                }
                in_foreach = false;
                after_foreach = true;
            }
            TOUCH_PAD_TO_NEXT_BYTE => {
                if in_foreach {
                    push_field(&mut layout.fields, &mut layout.count, kind, 0)?;
                } else if after_foreach {
                    push_field(&mut layout.suffix, &mut layout.suffix_count, kind, 0)?;
                } else {
                    push_field(&mut layout.prefix, &mut layout.prefix_count, kind, 0)?;
                }
            }
            _ => {
                if index == config.len() {
                    return Err(ParseError::Truncated);
                }
                let bits = config[index];
                index += 1;
                if in_foreach {
                    push_field(&mut layout.fields, &mut layout.count, kind, bits)?;
                } else if after_foreach {
                    push_field(&mut layout.suffix, &mut layout.suffix_count, kind, bits)?;
                } else {
                    push_field(&mut layout.prefix, &mut layout.prefix_count, kind, bits)?;
                }
            }
        }
    }
    Ok(layout)
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Contact {
    pub id: u32,
    pub x: u32,
    pub y: u32,
    pub pressure: u32,
    pub down: bool,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct TouchReport {
    pub contacts: [Contact; MAX_CONTACTS],
    pub count: usize,
}

impl TouchReport {
    pub fn down_count(&self) -> usize {
        self.contacts[..self.count].iter().filter(|contact| contact.down).count()
    }
}

fn bits(input: &[u8], offset: &mut usize, width: u8) -> Result<u32, ParseError> {
    if width == 0 || width > 32 {
        return Err(ParseError::InvalidField);
    }
    let end = offset.checked_add(width as usize).ok_or(ParseError::Length)?;
    if end > input.len() * 8 {
        return Err(ParseError::Truncated);
    }
    let mut value = 0u32;
    for (shift, bit) in (*offset..end).enumerate() {
        value |= (((input[bit / 8] >> (bit % 8)) & 1) as u32) << shift;
    }
    *offset = end;
    Ok(value)
}

fn skip_bits(input: &[u8], offset: &mut usize, width: u8) -> Result<(), ParseError> {
    let end = offset.checked_add(width as usize).ok_or(ParseError::Length)?;
    if end > input.len() * 8 {
        return Err(ParseError::Truncated);
    }
    *offset = end;
    Ok(())
}

fn advance_field(input: &[u8], offset: &mut usize, field: &Field) -> Result<(), ParseError> {
    if field.kind == TOUCH_PAD_TO_NEXT_BYTE {
        let padding = (8 - *offset % 8) % 8;
        skip_bits(input, offset, padding as u8)
    } else {
        skip_bits(input, offset, field.bits)
    }
}

/// Decode contacts using the bit widths and object order supplied by the
/// firmware. Active-only reports stop at the first lifted object; full reports
/// include that lifted object so its release is visible to the caller.
pub fn parse_touch_report(layout: &ReportLayout, payload: &[u8]) -> Result<TouchReport, ParseError> {
    let mut report = TouchReport { contacts: [Contact { id: 0, x: 0, y: 0, pressure: 0, down: false }; MAX_CONTACTS], count: 0 };
    let mut object = 0usize;
    let mut offset = 0usize;
    let mut stopped_at_lift = false;
    for field in &layout.prefix[..layout.prefix_count] {
        advance_field(payload, &mut offset, field)?;
    }
    while object < MAX_CONTACTS {
        if offset == payload.len() * 8 {
            break;
        }
        let mut contact = Contact { id: object as u32, x: 0, y: 0, pressure: 0, down: false };
        for field in &layout.fields[..layout.count] {
            if field.kind == TOUCH_PAD_TO_NEXT_BYTE {
                advance_field(payload, &mut offset, field)?;
                continue;
            }
            match field.kind {
                TOUCH_OBJECT_N_INDEX => contact.id = bits(payload, &mut offset, field.bits)?,
                TOUCH_OBJECT_N_CLASSIFICATION => contact.down = bits(payload, &mut offset, field.bits)? != 0,
                TOUCH_OBJECT_N_X_POSITION => contact.x = bits(payload, &mut offset, field.bits)?,
                TOUCH_OBJECT_N_Y_POSITION => contact.y = bits(payload, &mut offset, field.bits)?,
                TOUCH_OBJECT_N_Z => contact.pressure = bits(payload, &mut offset, field.bits)?,
                _ => advance_field(payload, &mut offset, field)?,
            }
        }
        report.contacts[object] = contact;
        object += 1;
        report.count = object;
        if layout.active_only && !contact.down {
            stopped_at_lift = true;
            break;
        }
    }
    if !stopped_at_lift {
        for field in &layout.suffix[..layout.suffix_count] {
            advance_field(payload, &mut offset, field)?;
        }
    }
    if offset < payload.len() * 8 {
        let padding = 8 - offset % 8;
        if padding != 8 {
            let _ = bits(payload, &mut offset, padding as u8)?;
        }
    }
    if !stopped_at_lift && payload[offset / 8..].iter().any(|&b| b != 0 && b != MESSAGE_PADDING) {
        return Err(ParseError::TrailingData);
    }
    Ok(report)
}
