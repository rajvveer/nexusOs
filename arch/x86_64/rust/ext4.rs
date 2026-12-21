//! Read-only block and inode searches in a pinned 4 KiB ext4 bitmap.

const BYTES: usize = 4096;
type Bitmap = [[u8; 8]; BYTES / 8];

/// With min_free = 0 find a set bit. Otherwise find a possible free run start.
#[inline]
fn next_bit(map: &Bitmap, pos: u32, end: u32, min_free: u32) -> u32 {
    let mut base = pos & !63;
    let mut mask = u64::MAX << (pos % 64);
    while base < end {
        let Some(&bytes) = map.get((base / 64) as usize) else {
            break;
        };
        let mut word = u64::from_le_bytes(bytes);
        if min_free != 0 {
            // Mark starts blocked by an occupied bit within this word. High
            // bits stay eligible for runs continuing into the next word.
            let mut width = 1;
            while width < min_free && width < 64 {
                let step = width.min(min_free - width);
                word |= word >> step;
                width += step;
            }
            word = !word;
        }
        let matches = word & mask;
        if matches != 0 {
            return end.min(base + matches.trailing_zeros());
        }
        mask = u64::MAX;
        base += 64;
    }
    end
}

/// Return the first free run of at least min_len bits, capped at want, or zero
/// on a miss. Only the start must be in [from, start_limit). On a wrapped
/// search the run may cross start_limit, but must stay inside the group.
///
/// # Safety
/// A non-null bitmap must reference 4096 initialized bytes held read-only for
/// this call. A non-null start must be writable, aligned and outside the bitmap.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nexus_ext4_find_run(
    bitmap: *const u8,
    mut from: u32,
    start_limit: u32,
    bits: u32,
    min_len: u32,
    want: u32,
    start: *mut u32,
) -> u32 {
    if bitmap.is_null()
        || start.is_null()
        || bits > BYTES as u32 * 8
        || start_limit > bits
        || min_len == 0
        || min_len > want
    {
        return 0;
    }
    // SAFETY: Bitmap has byte alignment and exactly the size of the pinned buffer.
    let map = unsafe { &*bitmap.cast::<Bitmap>() };
    while from < start_limit {
        let i = next_bit(map, from, start_limit, min_len);
        if i == start_limit || bits - i < min_len {
            break;
        }
        let end = next_bit(map, i + 1, bits.min(i.saturating_add(want)), 0);
        if end - i >= min_len {
            // SAFETY: the caller supplies a separate output slot.
            unsafe { start.write(i) };
            return end - i;
        }
        // A short run ended at a set bit. Skip that bit too.
        from = end + 1;
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    fn find(
        map: &[u8; BYTES],
        from: u32,
        limit: u32,
        bits: u32,
        min: u32,
        want: u32,
    ) -> (u32, u32) {
        let mut start = u32::MAX;
        // SAFETY: the bitmap and output are distinct and valid for the call.
        let len =
            unsafe { nexus_ext4_find_run(map.as_ptr(), from, limit, bits, min, want, &mut start) };
        (start, len)
    }

    #[test]
    fn wrap_limits_only_the_start() {
        let mut map = [0xff; BYTES];
        map[7..10].fill(0);
        assert_eq!(find(&map, 68, 80, 80, 16, 24), (u32::MAX, 0));
        assert_eq!(find(&map, 0, 68, 80, 16, 24), (56, 24));
        assert_eq!(find(&map, 0, 56, 80, 1, 1), (u32::MAX, 0));
        assert_eq!(find(&map, 63, 64, 75, 1, u32::MAX), (63, 12));
    }

    #[test]
    fn handles_full_bitmap_and_extreme_bounds() {
        let bits = BYTES as u32 * 8;
        let mut map = [0xff; BYTES];
        assert_eq!(find(&map, 0, bits, bits, 1, 1), (u32::MAX, 0));
        map[BYTES - 1] = 0x7f;
        assert_eq!(find(&map, 0, bits, bits, 1, 16), (bits - 1, 1));
        map.fill(0);
        assert_eq!(find(&map, 0, bits, bits, 65, u32::MAX), (0, bits));
        assert_eq!(find(&map, u32::MAX, bits, bits, 1, 1), (u32::MAX, 0));
        assert_eq!(find(&map, 0, bits, bits + 1, 1, 1), (u32::MAX, 0));
        assert_eq!(find(&map, 0, bits, bits, 0, 0), (u32::MAX, 0));
        assert_eq!(find(&map, 0, bits, bits, 2, 1), (u32::MAX, 0));
    }

    #[test]
    fn matches_bitwise_search_across_word_and_group_boundaries() {
        let mut map = [0u8; BYTES];
        for (i, byte) in map.iter_mut().enumerate() {
            *byte = [0xff, 0x5a, 0x01, 0, 0, 0xc0, 0, 0][i % 8];
        }
        let free = |i: u32| map[i as usize / 8] & (1 << (i % 8)) == 0;
        for bits in [1u32, 63, 64, 65, 135, 32768] {
            for from in bits.saturating_sub(135)..=bits {
                for limit in from..=bits {
                    for (min, want) in [(1, 1), (1, 30), (3, 8), (4, 8), (11, 17), (16, 128)] {
                        let mut expected = (u32::MAX, 0);
                        let mut i = from;
                        while i < limit {
                            let mut len = 0;
                            while i + len < bits && len < want && free(i + len) {
                                len += 1;
                            }
                            if len >= min {
                                expected = (i, len);
                                break;
                            }
                            i += len + 1;
                        }
                        assert_eq!(find(&map, from, limit, bits, min, want), expected);
                    }
                }
            }
        }
    }
}
