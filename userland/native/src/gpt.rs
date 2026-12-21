//! Shared GPT structures for the NexusOS host image writers.
use uuid::{Uuid, uuid};

pub(super) const EFI_SYSTEM: Uuid = uuid!("c12a7328-f81f-11d2-ba4b-00a0c93ec93b");
pub(super) const ENTRIES: usize = 128;
pub(super) const ENTRY_SIZE: usize = 128;

pub(super) fn entry(row: &mut [u8], kind: Uuid, unique: Uuid, first: u64, last: u64, name: &str) {
    row[..16].copy_from_slice(&kind.to_bytes_le());
    row[16..32].copy_from_slice(&unique.to_bytes_le());
    row[32..40].copy_from_slice(&first.to_le_bytes());
    row[40..48].copy_from_slice(&last.to_le_bytes());
    for (dst, unit) in row[56..ENTRY_SIZE]
        .as_chunks_mut::<2>()
        .0
        .iter_mut()
        .zip(name.encode_utf16())
    {
        dst.copy_from_slice(&unit.to_le_bytes());
    }
}

pub(super) struct Gpt {
    pub(super) disk: Uuid,
    pub(super) first_usable: u64,
    pub(super) last_usable: u64,
    pub(super) table_crc: u32,
}

impl Gpt {
    pub(super) fn header(
        &self,
        sector: u64,
        current: u64,
        alternate: u64,
        table_lba: u64,
    ) -> Vec<u8> {
        let mut h = vec![0; sector as usize];
        h[..8].copy_from_slice(b"EFI PART");
        h[8..12].copy_from_slice(&0x0001_0000u32.to_le_bytes());
        h[12..16].copy_from_slice(&92u32.to_le_bytes());
        h[24..32].copy_from_slice(&current.to_le_bytes());
        h[32..40].copy_from_slice(&alternate.to_le_bytes());
        h[40..48].copy_from_slice(&self.first_usable.to_le_bytes());
        h[48..56].copy_from_slice(&self.last_usable.to_le_bytes());
        h[56..72].copy_from_slice(&self.disk.to_bytes_le());
        h[72..80].copy_from_slice(&table_lba.to_le_bytes());
        h[80..84].copy_from_slice(&(ENTRIES as u32).to_le_bytes());
        h[84..88].copy_from_slice(&(ENTRY_SIZE as u32).to_le_bytes());
        h[88..92].copy_from_slice(&self.table_crc.to_le_bytes());
        let crc = crc32fast::hash(&h[..92]);
        h[16..20].copy_from_slice(&crc.to_le_bytes());
        h
    }
}

pub(super) fn protective_mbr(sector: u64, backup_header: u64) -> Vec<u8> {
    // Protective MBR. The signature stays at byte 510 even with 4 KiB sectors.
    let mut mbr = vec![0; sector as usize];
    mbr[446..454].copy_from_slice(&[0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff]);
    mbr[454..458].copy_from_slice(&1u32.to_le_bytes());
    mbr[458..462].copy_from_slice(
        &u32::try_from(backup_header)
            .unwrap_or(u32::MAX)
            .to_le_bytes(),
    );
    mbr[510..512].copy_from_slice(&[0x55, 0xaa]);
    mbr
}
