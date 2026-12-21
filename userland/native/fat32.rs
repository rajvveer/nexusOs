// The caller excludes FAT[0], FAT[1] and any sector padding. Offsets in
// these slices therefore correspond to cluster numbers starting at 2.
const BAD: u32 = 0x0fff_fff7;

fn entry(bytes: &[u8; 4]) -> u32 {
    u32::from_le_bytes(*bytes) & 0x0fff_ffff
}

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
