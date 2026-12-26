#[path = "scale.rs"]
mod scale;
use scale::*;

#[test]
fn origin_expands_to_two_by_two() {
    let mut src = vec![7; LOGICAL_W * LOGICAL_H];
    src[0] = 0x1234;
    let mut dst = vec![0xaaaa; NATIVE_W * NATIVE_PANEL_H];
    scale_rows(&src, &mut dst, NATIVE_W, 0, 1);
    assert_eq!(&dst[..4], &[0x1234, 0x1234, 7, 7]);
    assert_eq!(&dst[NATIVE_W..NATIVE_W + 4], &[0x1234, 0x1234, 7, 7]);
    assert_eq!(&dst[2 * NATIVE_W..2 * NATIVE_W + 4], &[0xaaaa; 4]);
}

#[test]
fn full_frame_matches_nearest_neighbour_and_preserves_dead_rows() {
    let src: Vec<u32> = (0..LOGICAL_W * LOGICAL_H).map(|i| i as u32).collect();
    let mut dst = vec![0xdead_beef; NATIVE_W * NATIVE_PANEL_H];
    scale_rows(&src, &mut dst, NATIVE_W, 0, LOGICAL_H);
    for y in 0..NATIVE_H {
        for x in 0..NATIVE_W {
            assert_eq!(dst[y * NATIVE_W + x], src[y * 2 / 3 * LOGICAL_W + x * 2 / 3], "at {x},{y}");
        }
    }
    assert!(dst[NATIVE_W * NATIVE_H..].iter().all(|&p| p == 0xdead_beef));
}

#[test]
fn dirty_rows_respect_stride_and_canaries() {
    let src: Vec<u32> = (0..LOGICAL_W * LOGICAL_H).map(|i| i as u32).collect();
    let stride = NATIVE_W + 20;
    let mut dst = vec![0xcccc; stride * NATIVE_PANEL_H];
    scale_rows(&src, &mut dst, stride, 3, 2);
    let (first, end) = native_rows(3, 2);
    assert_eq!((first, end), (5, 8));
    for y in 0..NATIVE_PANEL_H {
        for x in 0..stride {
            let expected = if (first..end).contains(&y) && x < NATIVE_W {
                src[y * 2 / 3 * LOGICAL_W + x * 2 / 3]
            } else {
                0xcccc
            };
            assert_eq!(dst[y * stride + x], expected, "at {x},{y}");
        }
    }
}

#[test]
fn dirty_bounds_and_touch_coordinates_cover_edges() {
    assert_eq!(native_rows(0, 1), (0, 2));
    assert_eq!(native_rows(1, 1), (2, 3));
    assert_eq!(native_rows(0, LOGICAL_H), (0, NATIVE_H));
    assert_eq!(native_rows(LOGICAL_H, 1), (0, 0));
    assert_eq!(touch_to_logical(0, 0), Some((0, 0)));
    assert_eq!(touch_to_logical(10799, 23999), Some((719, 1599)));
    assert_eq!(touch_to_logical(10800, 0), None);
    assert_eq!(touch_to_logical(0, 24000), None);
    assert_eq!(touch_to_logical(0, 24239), None);
}
