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

const EOC: u32 = 0x0fff_ffff;

// Save a checkpoint at powers of two. A cycle eventually returns to one
// of these checkpoints, without a visited set the size of the volume.
fn walk(table: &[[u8; 4]], mut cluster: u32, out: &mut [u32]) -> Option<usize> {
    let mut checkpoint = None;
    let mut count = 0usize;
    while cluster < 0x0fff_fff8 {
        if count == table.len() || checkpoint == Some(cluster) {
            return None;
        }
        if count.is_power_of_two() {
            checkpoint = Some(cluster);
        }
        let index = cluster.checked_sub(2)? as usize;
        let next = entry(table.get(index)?);
        if let Some(slot) = out.get_mut(count) {
            *slot = cluster;
        }
        cluster = next;
        count += 1;
    }
    Some(count)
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

fn allocate(table: &mut [[u8; 4]], hint: usize, out: &mut [u32]) -> bool {
    let end = table.len() + 2;
    if !(2..=end).contains(&hint) || end > BAD as usize || out.len() > table.len() {
        return false;
    }
    // Plan the entire chain before committing a single FAT entry.
    let mut free = (hint..end)
        .chain(2..hint)
        .filter(|&c| entry(&table[c - 2]) == 0);
    for slot in out.iter_mut() {
        let Some(cluster) = free.next() else {
            return false;
        };
        *slot = cluster as u32;
    }
    for (i, &cluster) in out.iter().enumerate() {
        let next = out.get(i + 1).copied().unwrap_or(EOC);
        let bytes = &mut table[cluster as usize - 2];
        // The low 28 bits are zero on a free entry. Preserve the high nibble.
        *bytes = (u32::from_le_bytes(*bytes) | next).to_le_bytes();
    }
    true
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wraps_once_and_preserves_reserved_bits() {
        let mut table = [0xa000_0000u32, BAD, EOC, 0xb000_0000].map(u32::to_le_bytes);
        let original = table;
        assert!(!allocate(&mut table, 4, &mut [0; 3]));
        assert_eq!(table, original);

        let mut out = [0; 2];
        assert!(allocate(&mut table, 4, &mut out));
        assert_eq!(out, [5, 2]);
        assert_eq!(
            table.map(u32::from_le_bytes),
            [0xafff_ffff, BAD, EOC, 0xb000_0002]
        );
    }

    #[test]
    fn validates_beyond_the_output_prefix() {
        let mut table = [4, EOC, 3, 0, 0].map(u32::to_le_bytes);
        let mut prefix = [0; 1];
        assert_eq!(walk(&table, 2, &mut prefix), Some(3));
        assert_eq!(prefix, [2]);
        for link in [0, 1, 3, 4, 7, BAD] {
            table[1] = link.to_le_bytes();
            assert_eq!(walk(&table, 2, &mut prefix), None);
        }
    }
}
