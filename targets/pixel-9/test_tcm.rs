#[path = "tcm.rs"]
mod tcm;

use tcm::*;

#[test]
fn command_builders_use_the_documented_frame() {
    assert_eq!(identify_command().payload(), &[0x02, 0, 0]);
    assert_eq!(application_info_command().payload(), &[0x20, 0, 0]);
    assert_eq!(touch_report_config_command().payload(), &[0x25, 0, 0]);
    assert_eq!(enable_touch_command().payload(), &[0x05, 1, 0, 0x11]);
}

#[test]
fn framing_rejects_damage_and_accepts_padding() {
    assert_eq!(parse_message(&[0xa5]), Err(ParseError::Truncated));
    assert_eq!(parse_message(&[0x5a, 0x10, 0, 0]), Err(ParseError::BadMarker));
    assert_eq!(parse_message(&[0xa5, 0x10, 4, 0, 1, 2]), Err(ParseError::Truncated));
    assert_eq!(parse_message(&[0xa5, 0x10, 1, 0, 7, 0x5a]).unwrap().payload(), &[7]);
    assert_eq!(parse_message(&[0xa5, 0x10, 1, 0, 7, 0]), Err(ParseError::TrailingData));
}

#[test]
fn continued_reads_reassemble_the_payload() {
    let first = [0xa5, 0x10, 6, 0, 1, 2];
    let chunks: [&[u8]; 2] = [
        &[0xa5, 0x03, 3, 4],
        &[0xa5, 0x03, 5, 6],
    ];
    let message = parse_continued(&first, &chunks).unwrap();
    assert_eq!(message.code, REPORT_IDENTIFY);
    assert_eq!(message.payload(), &[1, 2, 3, 4, 5, 6]);
    assert_eq!(parse_continued(&first, &chunks[..1]), Err(ParseError::Truncated));
    let bad = [&[0xa5, 0x01, 3, 4][..], &[0xa5, 0x03, 5, 6][..]];
    assert_eq!(parse_continued(&first, &bad), Err(ParseError::BadContinuation));
}

#[test]
fn identify_and_application_info_use_the_published_offsets() {
    let mut id = [0u8; 24];
    id[0] = 1;
    id[1] = 1;
    id[2..18].copy_from_slice(b"S3908GA1B0-15.0\0");
    id[18..22].copy_from_slice(&4104960u32.to_le_bytes());
    id[22..24].copy_from_slice(&512u16.to_le_bytes());
    let parsed = parse_identify(&id).unwrap();
    assert_eq!(parsed.mode, 1);
    assert_eq!(&parsed.part_number, b"S3908GA1B0-15.0\0");
    assert_eq!(parsed.build_id, 4104960);
    assert_eq!(parsed.max_write_size, 512);

    let mut app = [0u8; 46];
    app[12..14].copy_from_slice(&128u16.to_le_bytes());
    app[14..16].copy_from_slice(&64u16.to_le_bytes());
    app[32..34].copy_from_slice(&10799u16.to_le_bytes());
    app[34..36].copy_from_slice(&24239u16.to_le_bytes());
    app[36..38].copy_from_slice(&10u16.to_le_bytes());
    let app = parse_application_info(&app).unwrap();
    assert_eq!(app.max_touch_report_config_size, 128);
    assert_eq!(app.max_touch_report_payload_size, 64);
    assert_eq!((app.max_x, app.max_y, app.max_objects), (10799, 24239, 10));
}

fn put_bits(out: &mut [u8], offset: &mut usize, width: u8, value: u32) {
    for shift in 0..width as usize {
        let bit = *offset + shift;
        out[bit / 8] |= (((value >> shift) & 1) as u8) << (bit % 8);
    }
    *offset += width as usize;
}

fn contact_bytes(objects: &[(u32, u32, u32, u32, u32)]) -> ([u8; 32], usize) {
    let mut out = [0u8; 32];
    let mut offset = 0;
    for &(id, class, x, y, z) in objects {
        put_bits(&mut out, &mut offset, 4, id);
        put_bits(&mut out, &mut offset, 4, class);
        put_bits(&mut out, &mut offset, 12, x);
        put_bits(&mut out, &mut offset, 12, y);
        put_bits(&mut out, &mut offset, 8, z);
    }
    (out, (offset + 7) / 8)
}

#[test]
fn two_objects_include_the_lift_and_scaled_coordinates() {
    let config = [
        TOUCH_FOREACH_OBJECT,
        TOUCH_OBJECT_N_INDEX, 4,
        TOUCH_OBJECT_N_CLASSIFICATION, 4,
        TOUCH_OBJECT_N_X_POSITION, 12,
        TOUCH_OBJECT_N_Y_POSITION, 12,
        TOUCH_OBJECT_N_Z, 8,
        TOUCH_FOREACH_END,
        TOUCH_END,
    ];
    let layout = parse_report_layout(&config, false).unwrap();
    let (bytes, used) = contact_bytes(&[
        (3, 1, 10799, 24239, 77),
        (4, 0, 0, 0, 0),
    ]);
    let report = parse_touch_report(&layout, &bytes[..used]).unwrap();
    assert_eq!(report.count, 2);
    assert_eq!(report.down_count(), 1);
    assert_eq!(report.contacts[0], Contact { id: 3, x: 2607, y: 3759, pressure: 77, down: true });
    assert_eq!(report.contacts[1], Contact { id: 4, x: 0, y: 0, pressure: 0, down: false });
}

#[test]
fn active_objects_stop_at_the_first_lift() {
    let config = [
        TOUCH_FOREACH_ACTIVE_OBJECT,
        TOUCH_OBJECT_N_INDEX, 4,
        TOUCH_OBJECT_N_CLASSIFICATION, 4,
        TOUCH_OBJECT_N_X_POSITION, 12,
        TOUCH_OBJECT_N_Y_POSITION, 12,
        TOUCH_OBJECT_N_Z, 8,
        TOUCH_FOREACH_END,
        TOUCH_END,
    ];
    let layout = parse_report_layout(&config, true).unwrap();
    let (bytes, used) = contact_bytes(&[
        (0, 0, 0, 0, 0),
        (2, 1, 100, 200, 9),
    ]);
    let report = parse_touch_report(&layout, &bytes[..used]).unwrap();
    assert_eq!(report.count, 1);
    assert_eq!(report.down_count(), 0);
}

#[test]
fn tokay_descriptor_skips_wide_prefix_and_per_contact_fields() {
    let mut config = [0u8; 128];
    config[..35].copy_from_slice(&[
        0x10, 0x08, 0x1b, 0x38, 0x1e, 0x08, 0x17, 0x08, 0x18, 0x08,
        TOUCH_PAD_TO_NEXT_BYTE,
        TOUCH_FOREACH_ACTIVE_OBJECT,
        TOUCH_OBJECT_N_INDEX, 4,
        TOUCH_OBJECT_N_CLASSIFICATION, 4,
        TOUCH_PAD_TO_NEXT_BYTE,
        TOUCH_OBJECT_N_X_POSITION, 16,
        TOUCH_OBJECT_N_Y_POSITION, 16,
        TOUCH_OBJECT_N_Z, 16,
        0x0b, 0x08, 0x0c, 0x08, 0xd2, 0x08, 0xd3, 0x08, 0xd1, 0x08,
        TOUCH_FOREACH_END,
        TOUCH_END,
    ]);
    let layout = parse_report_layout(&config, false).unwrap();
    let mut payload = [0u8; 256];
    for (index, byte) in payload[..11].iter_mut().enumerate() {
        *byte = index as u8 + 1; // nonzero report-wide data must be skipped
    }
    let mut offset = 88;
    for &(id, class, x, y, z) in &[(3, 1, 5400, 12000, 77), (4, 0, 0, 0, 0)] {
        put_bits(&mut payload, &mut offset, 4, id);
        put_bits(&mut payload, &mut offset, 4, class);
        put_bits(&mut payload, &mut offset, 16, x);
        put_bits(&mut payload, &mut offset, 16, y);
        put_bits(&mut payload, &mut offset, 16, z);
        for value in [1, 2, 3, 4, 5] {
            put_bits(&mut payload, &mut offset, 8, value);
        }
    }
    payload[offset / 8..].fill(0x5a);
    let report = parse_touch_report(&layout, &payload).unwrap();
    assert_eq!(report.count, 2);
    assert_eq!(report.contacts[0], Contact { id: 3, x: 5400, y: 12000, pressure: 77, down: true });
    assert_eq!(report.contacts[1], Contact { id: 4, x: 0, y: 0, pressure: 0, down: false });
}

#[test]
fn touch_reports_reject_truncation_and_bad_fields() {
    let config = [TOUCH_FOREACH_OBJECT, TOUCH_OBJECT_N_CLASSIFICATION, 0, TOUCH_FOREACH_END, TOUCH_END];
    assert_eq!(parse_report_layout(&config, false), Err(ParseError::InvalidField));
    let config = [TOUCH_FOREACH_OBJECT, TOUCH_OBJECT_N_X_POSITION, 12, TOUCH_FOREACH_END, TOUCH_END];
    let layout = parse_report_layout(&config, false).unwrap();
    assert_eq!(parse_touch_report(&layout, &[0]), Err(ParseError::Truncated));
}
