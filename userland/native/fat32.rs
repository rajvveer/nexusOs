// The caller excludes FAT[0], FAT[1] and any sector padding. Offsets in
// these slices therefore correspond to cluster numbers starting at 2.
pub(crate) const BAD: u32 = 0x0fff_fff7;

pub(crate) fn entry(bytes: &[u8; 4]) -> u32 {
    u32::from_le_bytes(*bytes) & 0x0fff_ffff
}

pub(crate) const EOC: u32 = 0x0fff_ffff;

// Save a checkpoint at powers of two. A cycle eventually returns to one
// of these checkpoints, without a visited set the size of the volume.
pub(crate) fn walk(table: &[[u8; 4]], mut cluster: u32, out: &mut [u32]) -> Option<usize> {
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

pub(crate) fn allocate(table: &mut [[u8; 4]], hint: usize, out: &mut [u32]) -> bool {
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
