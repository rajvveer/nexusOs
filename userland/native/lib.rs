// Host tools only. Build as a cdylib with rustc (see userland/README.md).
#![deny(unsafe_op_in_unsafe_fn)]

mod crc32c;
mod dirhash;

/// Count free FAT32 entries. The caller excludes the two reserved entries
/// and sector padding. High bits belong to the implementation, not the chain.
///
/// # Safety
/// `data` must identify a readable buffer of `len` bytes for this call.
/// Do not mutate or release the buffer until the call returns.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_count_free(data: *const u8, len: usize) -> usize {
    // SAFETY: bindings.py borrows the exact cluster range from the FAT.
    let table = unsafe { std::slice::from_raw_parts(data, len) };
    table
        .as_chunks::<4>()
        .0
        .iter()
        .filter(|entry| u32::from_le_bytes(**entry) & 0x0fff_ffff == 0)
        .count()
}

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
