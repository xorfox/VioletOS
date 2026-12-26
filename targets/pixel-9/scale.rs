//! Pixel 9 logical-to-native display scaling and inverse touch coordinates.
//! No allocation and no hardware access.

pub const LOGICAL_W: usize = 720;
pub const LOGICAL_H: usize = 1600;
pub const NATIVE_W: usize = 1080;
pub const NATIVE_H: usize = 2400;
pub const NATIVE_PANEL_H: usize = 2424;

/// Native rows whose source pixels are in `first_row..first_row + rows`.
/// Both bounds are exclusive at the end and rounded outwards.
pub fn native_rows(first_row: usize, rows: usize) -> (usize, usize) {
    let first = first_row.min(LOGICAL_H);
    let end = first_row.saturating_add(rows).min(LOGICAL_H);
    if first >= end {
        return (0, 0);
    }
    ((3 * first + 1) / 2, (3 * end + 1) / 2)
}

/// Scale dirty logical rows 1.5x with nearest-neighbour sampling. `stride` is
/// in pixels. Rows 2400..2424 and all padding pixels are left untouched.
pub fn scale_rows(src: &[u32], dst: &mut [u32], stride: usize, first_row: usize, rows: usize) {
    assert!(src.len() >= LOGICAL_W * LOGICAL_H);
    assert!(stride >= NATIVE_W);
    assert!(dst.len() >= stride * NATIVE_H);
    let (native_first, native_end) = native_rows(first_row, rows);
    for y in native_first..native_end {
        let source_y = y * 2 / 3;
        for x in 0..NATIVE_W {
            dst[y * stride + x] = src[source_y * LOGICAL_W + x * 2 / 3];
        }
    }
}

/// Touch reports are tenths of a native physical pixel. The unscanned bottom
/// 24 rows are not part of the logical UI and have no logical coordinate.
pub fn touch_to_logical(x: u32, y: u32) -> Option<(u32, u32)> {
    if x >= (NATIVE_W * 10) as u32 || y >= (NATIVE_H * 10) as u32 {
        return None;
    }
    Some((x / 15, y / 15))
}
