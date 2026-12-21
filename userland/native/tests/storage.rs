//! Exercise the disk migration CLI and inspect its MBR, FAT copies and files.
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashSet};
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;
use std::process::{Command, Output};

const MIB: usize = 1 << 20;
const LEGACY_END: usize = 10 * MIB;
const BASE: usize = 16 * MIB;
const NAMES: [&str; 4] = [
    "simple.bin",
    "a b.zip",
    "archive.tar.gz",
    "Long Name - café.iso",
];

fn run(image: &Path, args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_fatput"))
        .current_dir(image.parent().unwrap())
        .arg(image)
        .args(args)
        .output()
        .unwrap()
}

fn success(image: &Path, args: &[&str]) {
    let out = run(image, args);
    assert!(out.status.success(), "{args:?}: {out:?}");
}

fn digest(image: &Path) -> [u8; 32] {
    let mut file = File::open(image).unwrap();
    let mut hash = Sha256::new();
    let mut buf = vec![0; MIB];
    loop {
        let n = file.read(&mut buf).unwrap();
        if n == 0 {
            return hash.finalize().into();
        }
        hash.update(&buf[..n]);
    }
}

fn read(file: &mut File, offset: usize, length: usize) -> Vec<u8> {
    file.seek(SeekFrom::Start(offset as u64)).unwrap();
    let mut bytes = vec![0; length];
    file.read_exact(&mut bytes).unwrap();
    bytes
}

fn le32(b: &[u8], at: usize) -> usize {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap()) as usize
}

fn first(entry: &[u8]) -> usize {
    u32::from_le_bytes([entry[26], entry[27], entry[20], entry[21]]) as usize
}

// All fixture names require VFAT records to preserve case or punctuation.
// Decode them directly so listing and migration cannot mask the same bug.
fn entries(dir: &[u8]) -> BTreeMap<String, [u8; 32]> {
    let mut files = BTreeMap::new();
    let mut slots = Vec::new();
    for entry in dir.as_chunks::<32>().0 {
        if entry[0] == 0 {
            break;
        }
        if entry[0] == 0xe5 || entry[0] == b'.' {
            continue;
        }
        if entry[11] == 0x0f {
            slots.push(entry);
            continue;
        }
        if entry[11] & 8 != 0 {
            continue;
        }
        let checksum = entry[..11]
            .iter()
            .fold(0u8, |sum, b| sum.rotate_right(1).wrapping_add(*b));
        let mut units = Vec::new();
        for slot in slots.drain(..).rev() {
            assert_eq!(slot[13], checksum);
            for at in [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30] {
                let unit = u16::from_le_bytes([slot[at], slot[at + 1]]);
                if matches!(unit, 0 | 0xffff) {
                    break;
                }
                units.push(unit);
            }
        }
        let name = String::from_utf16(&units).unwrap();
        assert!(!name.is_empty() && files.insert(name, *entry).is_none());
    }
    assert!(slots.is_empty(), "orphaned long name");
    files
}

fn payload(index: usize) -> Vec<u8> {
    // Distinguish both files and sectors, including a partial final sector.
    (0..256 * 300 + index)
        .map(|i| (i + i / 512 + index * 31) as u8)
        .collect()
}

// Give one short entry distinct DOS attributes and dates before migration.
// A regenerated entry could otherwise have the same timestamps within a run.
const ATTRS_AND_CREATED: [u8; 9] = [0x23, 0, 17, 0, 0x60, 0x21, 0x52, 0x22, 0x52];
const MODIFIED: [u8; 4] = [0, 0x68, 0x23, 0x52];

fn stamp_file(image: &Path) {
    let mut disk = File::options().read(true).write(true).open(image).unwrap();
    let data = 72 * 512;
    let root = entries(&read(&mut disk, data, 4096));
    let downloads = data + (first(&root["Downloads"]) - 2) * 4096;
    let dir = read(&mut disk, downloads, 4096);
    let slot = dir
        .as_chunks::<32>()
        .0
        .iter()
        .position(|e| &e[..11] == b"SIMPLE  BIN")
        .unwrap();
    let offset = (downloads + slot * 32) as u64;
    disk.seek(SeekFrom::Start(offset + 11)).unwrap();
    disk.write_all(&ATTRS_AND_CREATED).unwrap();
    disk.seek(SeekFrom::Start(offset + 22)).unwrap();
    disk.write_all(&MODIFIED).unwrap();
}

fn verify(image: &Path, mib: usize, protected: &[u8]) {
    let mut disk = File::open(image).unwrap();
    assert_eq!(disk.metadata().unwrap().len(), (mib * MIB) as u64);
    assert!(read(&mut disk, LEGACY_END, BASE - LEGACY_END) == protected);
    let mbr = read(&mut disk, 0, 512);
    assert_eq!(mbr[450], 0x0c);
    assert_eq!(le32(&mbr, 454) * 512, BASE);
    assert_eq!(le32(&mbr, 458) * 512, mib * MIB - BASE);
    assert_eq!(&mbr[510..], &[0x55, 0xaa]);

    let boot = read(&mut disk, BASE, 512);
    assert_eq!(&boot[82..87], b"FAT32");
    assert_eq!(le32(&boot, 28) * 512, BASE);
    assert_eq!(le32(&boot, 32), le32(&mbr, 458));
    assert_eq!(boot[16], 2);
    let reserved = u16::from_le_bytes([boot[14], boot[15]]) as usize * 512;
    let stride = le32(&boot, 36) * 512;
    let fat = read(&mut disk, BASE + reserved, stride);
    assert!(
        fat == read(&mut disk, BASE + reserved + stride, stride),
        "FAT copies differ"
    );
    let data = BASE + reserved + 2 * stride;
    let cluster_size = usize::from(boot[13]) * 512;
    assert!(cluster_size.is_power_of_two());

    let mut seen = HashSet::new();
    let mut chain = |mut c: usize| {
        let mut bytes = Vec::new();
        while c < 0x0fff_fff8 {
            assert!(c >= 2 && seen.insert(c), "invalid or shared cluster {c}");
            bytes.extend(read(&mut disk, data + (c - 2) * cluster_size, cluster_size));
            c = le32(&fat, 4 * c) & 0x0fff_ffff;
        }
        bytes
    };
    let root = entries(&chain(le32(&boot, 44)));
    let downloads = &root["Downloads"];
    assert_eq!(downloads[11], 0x10);
    let files = entries(&chain(first(downloads)));
    assert_eq!(files.len(), NAMES.len());
    for (i, name) in NAMES.iter().enumerate() {
        let entry = &files[*name];
        let body = payload(i);
        if i == 0 {
            assert_eq!(&entry[..11], b"SIMPLE  BIN");
            assert_eq!(&entry[11..20], &ATTRS_AND_CREATED);
            assert_eq!(&entry[22..26], &MODIFIED);
        } else {
            assert_eq!(entry[11], 0x20);
        }
        assert_eq!(le32(entry, 28), body.len());
        let actual = chain(first(entry));
        assert_eq!(
            actual.len(),
            body.len().div_ceil(cluster_size) * cluster_size
        );
        assert!(actual[..body.len()] == body, "{name} changed at {mib} MiB");
    }
}

#[test]
fn migrates_legacy_and_partitioned_images_without_shrinking() {
    let dir = tempfile::tempdir().unwrap();
    let image = dir.path().join("disk.img");
    let protected = (0..=255u8)
        .collect::<Vec<_>>()
        .repeat((BASE - LEGACY_END) / 256);
    let mut file = File::create(&image).unwrap();
    file.seek(SeekFrom::Start(LEGACY_END as u64)).unwrap();
    file.write_all(&protected).unwrap();
    drop(file);

    for (i, name) in NAMES.iter().enumerate() {
        fs::write(dir.path().join("input.bin"), payload(i)).unwrap();
        success(&image, &["put", "input.bin", &format!("Downloads/{name}")]);
    }
    stamp_file(&image);
    for mib in [64, 128] {
        success(&image, &["grow", &mib.to_string()]);
        verify(&image, mib, &protected);
    }
    let before = digest(&image);
    success(&image, &["grow", "--ensure"]);
    assert_eq!(digest(&image), before, "--ensure changed an expanded image");
    let out = run(&image, &["grow", "64"]);
    assert!(!out.status.success(), "shrink accepted");
    assert!(
        String::from_utf8_lossy(&out.stderr).contains("larger"),
        "{out:?}"
    );
    assert_eq!(digest(&image), before, "failed shrink changed the disk");
}

#[test]
fn ensure_expands_legacy_image_and_adds_downloads() {
    let dir = tempfile::tempdir().unwrap();
    let image = dir.path().join("legacy.img");
    File::create(&image).unwrap().set_len(BASE as u64).unwrap();
    success(&image, &["mkdir", "home"]);
    success(&image, &["grow", "--ensure"]);
    assert_eq!(fs::metadata(&image).unwrap().len(), 1024 * MIB as u64);
    success(&image, &["ls", "Downloads"]);
    success(&image, &["ls", "home"]);
}
