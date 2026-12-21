use super::fat32::{BAD, allocate, entry, walk};

/// # Safety
/// `data` must remain readable and unchanged for `len` bytes during the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_count_free(data: *const u8, len: usize) -> usize {
    // SAFETY: bindings.py borrows the exact cluster range from the FAT.
    let table = unsafe { std::slice::from_raw_parts(data, len) };
    table
        .as_chunks::<4>()
        .0
        .iter()
        .filter(|e| entry(e) == 0)
        .count()
}

/// Return the offset of the next invalid link, or the entry count at EOF.
/// Free, bad and end-of-chain markers are all legal FAT entries.
///
/// # Safety
/// `data` must remain readable and unchanged for `len` bytes during the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_next_invalid(data: *const u8, len: usize, start: usize) -> usize {
    // SAFETY: bindings.py passes a live buffer and its byte length.
    let table = unsafe { std::slice::from_raw_parts(data, len) }
        .as_chunks::<4>()
        .0;
    let end = table.len() + 2;
    for (i, bytes) in table.iter().enumerate().skip(start) {
        let v = entry(bytes);
        if v != 0 && v < BAD && !(2..end).contains(&(v as usize)) {
            return i;
        }
    }
    table.len()
}

/// Return the offset of the next unclaimed allocation, or the entry count.
/// Both visible and hidden directory entries can own clusters.
///
/// # Safety
/// `data` and `claimed` must stay readable and unchanged for `len` and
/// `len / 4` bytes respectively during the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_next_lost(
    data: *const u8,
    len: usize,
    start: usize,
    claimed: *const u8,
) -> usize {
    // SAFETY: bindings.py derives both views from the same cluster count.
    let table = unsafe { std::slice::from_raw_parts(data, len) }
        .as_chunks::<4>()
        .0;
    let owners = unsafe { std::slice::from_raw_parts(claimed, table.len()) };
    for (i, (bytes, &owner)) in table.iter().zip(owners).enumerate().skip(start) {
        if owner == 0 && !matches!(entry(bytes), 0 | BAD) {
            return i;
        }
    }
    table.len()
}

/// Return the full length even when the output fits only a prefix. Return
/// -1 for an invalid link or cycle. The caller discards the prefix on error.
///
/// # Safety
/// For the duration of the call, `data` must be readable and unchanged for
/// `len` bytes. `out` must be a separate, exclusive array of `capacity` u32s.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_chain(
    data: *const u8,
    len: usize,
    first: u32,
    out: *mut u32,
    capacity: usize,
) -> isize {
    // SAFETY: bindings.py keeps both the FAT and the output array alive.
    let table = unsafe { std::slice::from_raw_parts(data, len) };
    let output = unsafe { std::slice::from_raw_parts_mut(out, capacity) };
    walk(table.as_chunks::<4>().0, first, output).map_or(-1, |n| n as isize)
}

/// Link `count` free clusters in search order and return their numbers in
/// `out`. On failure the FAT is unchanged and the caller discards `out`.
///
/// # Safety
/// `data` and `out` must be separate, exclusively borrowed arrays of
/// `len` bytes and `count` u32s respectively for the duration of the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn fat32_alloc(
    data: *mut u8,
    len: usize,
    hint: usize,
    out: *mut u32,
    count: usize,
) -> bool {
    // SAFETY: the caller borrows the mutable FAT and a fresh result array.
    let table = unsafe { std::slice::from_raw_parts_mut(data, len) };
    let output = unsafe { std::slice::from_raw_parts_mut(out, count) };
    allocate(table.as_chunks_mut::<4>().0, hint, output)
}
