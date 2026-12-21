//! Create the NexusOS startup disk. FAT32 occupies only the first 10 MiB,
//! leaving the rest of the image for NPFS (kernel/npfs.h).
use std::env;
use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, ensure};

const MIB: usize = 1024 * 1024;
const DISK_SIZE: usize = 16 * MIB;
const SECTOR: usize = 512;
const NPFS_WINDOW_LBA: usize = 20480;
const SECTORS_PER_CLUSTER: usize = 8;
const RESERVED: usize = 32;
const NUM_FATS: usize = 2;
const FAT_SECTORS: usize =
    ((NPFS_WINDOW_LBA - RESERVED) / SECTORS_PER_CLUSTER).div_ceil(SECTOR / 4);
const DATA_START: usize = RESERVED + NUM_FATS * FAT_SECTORS;
const CLUSTERS: usize = (NPFS_WINDOW_LBA - DATA_START) / SECTORS_PER_CLUSTER;
const LABEL: &[u8; 11] = b"NEXUSOS    ";
const WELCOME: &[u8] =
    b"Welcome to NexusOS!\nThis is the FAT32 persistent disk.\nFiles saved here survive reboots.\n";

const _: () = assert!(NPFS_WINDOW_LBA * SECTOR < DISK_SIZE);
const _: () = assert!(FAT_SECTORS * SECTOR >= (CLUSTERS + 2) * 4);

fn disk_image() -> Vec<u8> {
    let mut disk = vec![0; DISK_SIZE];

    // BIOS parameter block and its backup in sector 6.
    let boot = &mut disk[..SECTOR];
    boot[..3].copy_from_slice(&[0xeb, 0x58, 0x90]);
    boot[3..11].copy_from_slice(b"NEXUSOS ");
    boot[11..13].copy_from_slice(&(SECTOR as u16).to_le_bytes());
    boot[13] = SECTORS_PER_CLUSTER as u8;
    boot[14..16].copy_from_slice(&(RESERVED as u16).to_le_bytes());
    boot[16] = NUM_FATS as u8;
    boot[21] = 0xf8;
    boot[24..26].copy_from_slice(&63u16.to_le_bytes()); // sectors per track
    boot[26..28].copy_from_slice(&16u16.to_le_bytes()); // heads
    boot[32..36].copy_from_slice(&(NPFS_WINDOW_LBA as u32).to_le_bytes());
    boot[36..40].copy_from_slice(&(FAT_SECTORS as u32).to_le_bytes());
    boot[44..48].copy_from_slice(&2u32.to_le_bytes()); // root cluster
    boot[48..50].copy_from_slice(&1u16.to_le_bytes()); // FSInfo
    boot[50..52].copy_from_slice(&6u16.to_le_bytes()); // backup boot
    boot[64] = 0x80;
    boot[66] = 0x29;
    boot[67..71].copy_from_slice(&0x1234_5678u32.to_le_bytes());
    boot[71..82].copy_from_slice(LABEL);
    boot[82..90].copy_from_slice(b"FAT32   ");
    boot[510..512].copy_from_slice(&[0x55, 0xaa]);
    disk.copy_within(..SECTOR, 6 * SECTOR);

    let info = &mut disk[SECTOR..2 * SECTOR];
    info[..4].copy_from_slice(&0x4161_5252u32.to_le_bytes());
    info[484..488].copy_from_slice(&0x6141_7272u32.to_le_bytes());
    info[488..492].copy_from_slice(&((CLUSTERS - 2) as u32).to_le_bytes());
    info[492..496].copy_from_slice(&3u32.to_le_bytes()); // legacy search hint
    info[510..512].copy_from_slice(&[0x55, 0xaa]);

    // FAT entries 0 and 1 are reserved. Clusters 2 and 3 each end a chain.
    let fats = &mut disk[RESERVED * SECTOR..DATA_START * SECTOR];
    for fat in fats.as_chunks_mut::<{ FAT_SECTORS * SECTOR }>().0 {
        fat[..4].copy_from_slice(&0x0fff_fff8u32.to_le_bytes());
        fat[4..16]
            .as_chunks_mut::<4>()
            .0
            .fill(0x0fff_ffffu32.to_le_bytes());
    }

    let (root, data) = disk[DATA_START * SECTOR..].split_at_mut(SECTORS_PER_CLUSTER * SECTOR);
    root[..11].copy_from_slice(LABEL);
    root[11] = 0x08; // volume ID
    let readme = &mut root[32..64];
    readme[..11].copy_from_slice(b"README  TXT");
    readme[11] = 0x20; // archive
    readme[26..28].copy_from_slice(&3u16.to_le_bytes());
    readme[28..32].copy_from_slice(&(WELCOME.len() as u32).to_le_bytes());
    data[..WELCOME.len()].copy_from_slice(WELCOME);

    disk
}

fn main() -> Result<()> {
    let mut args = env::args_os().skip(1);
    let out = match args.next() {
        Some(arg) if arg == "-h" || arg == "--help" => {
            println!(
                "usage: mkfat32 [OUTPUT]\nCreate or overwrite a 16 MB image (default: repository disk.img)."
            );
            return Ok(());
        }
        Some(arg) => {
            ensure!(
                !arg.as_encoded_bytes().starts_with(b"-"),
                "usage: mkfat32 [OUTPUT]"
            );
            PathBuf::from(arg)
        }
        None => Path::new(env!("CARGO_MANIFEST_DIR"))
            .ancestors()
            .nth(2)
            .context("could not find repository root above userland/native")?
            .join("disk.img"),
    };
    ensure!(args.next().is_none(), "usage: mkfat32 [OUTPUT]");
    fs::write(&out, disk_image()).with_context(|| format!("writing {}", out.display()))?;
    println!(
        "[OK] Created FAT32 disk image: {} ({} MB disk, FAT32 volume {} MB / {CLUSTERS} clusters, NPFS window from LBA {NPFS_WINDOW_LBA})",
        out.display(),
        DISK_SIZE / MIB,
        NPFS_WINDOW_LBA * SECTOR / MIB,
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};

    #[test]
    fn matches_legacy_image_byte_for_byte() {
        let image = disk_image();
        assert_eq!(image.len(), 16 * 1024 * 1024);
        assert_eq!(
            Sha256::digest(image).as_slice(),
            &[
                0xc3, 0x57, 0x1e, 0x7b, 0x7d, 0x5c, 0x74, 0xbe, 0x88, 0x3a, 0xce, 0x0e, 0xe0, 0x3f,
                0xb5, 0x6c, 0x62, 0x05, 0x2e, 0x44, 0xc2, 0xe9, 0x05, 0xf5, 0x5a, 0x5a, 0x42, 0xff,
                0x52, 0x80, 0x0f, 0x6b
            ]
        );
    }

    #[test]
    fn volume_stops_at_npfs_and_both_fats_cover_readme() {
        let image = disk_image();
        let sector = |n: usize| &image[n * 512..(n + 1) * 512];
        assert_eq!(sector(0), sector(6));
        assert_eq!(&sector(0)[32..36], &20480u32.to_le_bytes());
        assert!(image[20480 * 512..].iter().all(|&b| b == 0));

        assert_eq!(&sector(1)[488..492], &2549u32.to_le_bytes());
        assert_eq!(&image[32 * 512..52 * 512], &image[52 * 512..72 * 512]);
        assert_eq!(&sector(32)[12..16], &0x0fff_ffffu32.to_le_bytes());
        let entry = &sector(72)[32..64];
        assert_eq!(&entry[..11], b"README  TXT");
        assert_eq!(&entry[26..28], &3u16.to_le_bytes());
        assert_eq!(&entry[28..32], &(WELCOME.len() as u32).to_le_bytes());
        assert_eq!(&sector(80)[..WELCOME.len()], WELCOME);
    }
}
