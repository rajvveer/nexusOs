// Host tools only. Build as a cdylib with rustc (see userland/README.md).
#![deny(unsafe_op_in_unsafe_fn)]

mod crc32c;
mod dirhash;
mod fat32;
mod fat32_ffi;

/// Return the first clear bit in [start, end), or -1 for a full range.
/// ext4 numbers the low bit of each byte first.
///
/// # Safety
/// `data` must point to `len` bytes that remain readable and unchanged.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ext4_find_zero(
    data: *const u8,
    len: usize,
    start: usize,
    end: usize,
) -> isize {
    if start >= end || end.div_ceil(8) > len {
        return -1;
    }
    // SAFETY: the caller supplies a live bitmap and the range was checked above.
    let map = unsafe { std::slice::from_raw_parts(data, len) };
    let first = start / 8;
    let mut byte = map[first] | ((1u8 << (start % 8)) - 1);
    let mut i = first;
    while byte == 0xff {
        i += 1;
        if i == end.div_ceil(8) {
            return -1;
        }
        byte = map[i];
    }
    let bit = i * 8 + byte.trailing_ones() as usize;
    if bit < end { bit as isize } else { -1 }
}
