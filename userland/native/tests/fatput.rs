//! Check the installed bytes independently of fatput's FAT reader.
use std::fs;
use std::path::Path;
use std::process::{Command, Output};
use tempfile::{TempDir, tempdir};

// Legacy NexusOS images reserve 10 MiB for FAT. Everything after it belongs to
// the persistence layer and must survive even the initial formatting pass.
const LIMIT: usize = 20480 * 512;
const FAT: usize = 32 * 512;
const FAT_SIZE: usize = 20 * 512;
const DATA: usize = FAT + 2 * FAT_SIZE;
const CLUSTER: usize = 4096;
const COUNT: usize = (LIMIT - DATA) / CLUSTER;
const ROOT: usize = 2;
const EOC: usize = 0x0fff_fff8;

fn image() -> TempDir {
    let work = tempdir().unwrap();
    let mut bytes = vec![0; LIMIT];
    bytes.extend(b"PERSIST-DO-NOT-TOUCH".repeat(1024));
    fs::write(work.path().join("disk.img"), bytes).unwrap();
    work
}

fn run(work: &Path, args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_fatput"))
        .current_dir(work)
        .arg(work.join("disk.img"))
        .args(args)
        .output()
        .unwrap()
}

fn success(work: &Path, args: &[&str]) {
    let out = run(work, args);
    assert!(out.status.success(), "{args:?}: {out:?}");
}

fn reject(work: &Path, args: &[&str], message: &str) {
    let path = work.join("disk.img");
    let before = fs::read(&path).unwrap();
    let out = run(work, args);
    assert!(!out.status.success(), "accepted {args:?}");
    assert!(
        String::from_utf8_lossy(&out.stderr).contains(message),
        "{args:?}: {out:?}"
    );
    assert!(
        fs::read(path).unwrap() == before,
        "failed {args:?} changed the disk"
    );
}

fn le32(b: &[u8], at: usize) -> usize {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap()) as usize
}

fn first(entry: &[u8]) -> usize {
    u32::from_le_bytes([entry[26], entry[27], entry[20], entry[21]]) as usize
}

fn fat(disk: &[u8], c: usize) -> usize {
    le32(disk, FAT + c * 4) & 0x0fff_ffff
}

fn cluster(disk: &[u8], c: usize) -> &[u8] {
    assert!((2..COUNT + 2).contains(&c));
    let start = DATA + (c - 2) * CLUSTER;
    &disk[start..start + CLUSTER]
}

fn checked_disk(work: &Path, allocated: usize) -> Vec<u8> {
    let disk = fs::read(work.join("disk.img")).unwrap();
    assert_eq!(&disk[LIMIT..], b"PERSIST-DO-NOT-TOUCH".repeat(1024));
    assert_eq!(&disk[510..512], &[0x55, 0xaa]);
    assert_eq!(&disk[..512], &disk[6 * 512..7 * 512]);
    assert_eq!(&disk[11..17], &[0, 2, 8, 32, 0, 2]);
    assert_eq!(le32(&disk, 32) * 512, LIMIT);
    assert_eq!(le32(&disk, 36) * 512, FAT_SIZE);
    assert_eq!(le32(&disk, 44), ROOT);
    assert_eq!(&disk[FAT..FAT + FAT_SIZE], &disk[FAT + FAT_SIZE..DATA]);
    assert_eq!(disk[65] & 1, 0);
    assert_eq!(fat(&disk, 1) & 0x0c00_0000, 0x0c00_0000);
    let used = (2..COUNT + 2).filter(|&c| fat(&disk, c) != 0).count();
    assert_eq!(used, allocated);
    assert_eq!(le32(&disk, 512), 0x4161_5252);
    assert_eq!(le32(&disk, 512 + 484), 0x6141_7272);
    let free = le32(&disk, 512 + 488);
    let hint = le32(&disk, 512 + 492);
    assert!(free == 0xffff_ffff || free == COUNT - used);
    assert!(hint == 0xffff_ffff || (2..COUNT + 2).contains(&hint));
    disk
}

// Each test directory fits in one cluster and has at most one child.
fn children(disk: &[u8], dir: usize, parent: usize) -> &[[u8; 32]] {
    assert!(fat(disk, dir) >= EOC);
    let entries = cluster(disk, dir).as_chunks::<32>().0;
    if dir == ROOT {
        assert_eq!(&entries[0][..12], b"NEXUSOS    \x08");
        return &entries[1..];
    }
    assert_eq!(&entries[0][..12], b".          \x10");
    assert_eq!(&entries[1][..12], b"..         \x10");
    assert_eq!(first(&entries[0]), dir);
    assert_eq!(first(&entries[1]), if parent == ROOT { 0 } else { parent });
    &entries[2..]
}

fn child(entries: &[[u8; 32]], name: &str, size: Option<usize>) -> usize {
    let n = entries.iter().position(|e| e[11] != 0x0f).unwrap();
    let e = &entries[n];
    assert!(!matches!(e[0], 0 | 0xe5));
    assert_eq!(e[11], if size.is_some() { 0x20 } else { 0x10 });
    assert_eq!(le32(e, 28), size.unwrap_or(0));
    assert_eq!(entries[n + 1][0], 0);
    if name.len() <= 8 {
        assert_eq!(&e[..11], format!("{:<11}", name.to_uppercase()).as_bytes());
    }

    let checksum = e[..11]
        .iter()
        .fold(0u8, |sum, b| sum.rotate_right(1).wrapping_add(*b));
    let mut units = Vec::new();
    for (i, slot) in entries[..n].iter().rev().enumerate() {
        assert_eq!(
            slot[0] as usize,
            (i + 1) | if i + 1 == n { 0x40 } else { 0 }
        );
        assert_eq!(&slot[12..14], &[0, checksum]);
        assert_eq!(&slot[26..28], &[0, 0]);
        for at in [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30] {
            let unit = u16::from_le_bytes([slot[at], slot[at + 1]]);
            if matches!(unit, 0 | 0xffff) {
                break;
            }
            units.push(unit);
        }
    }
    assert_eq!(String::from_utf16(&units).unwrap(), name);
    first(e)
}

#[test]
fn installs_multicluster_file_and_lists_read_only() {
    let dir = image();
    let work = dir.path();
    let payload = (0..=255u8).collect::<Vec<_>>().repeat(37);
    fs::write(work.join("app.elf"), &payload).unwrap();
    success(work, &["put", "app.elf", "bin/demo"]);
    let disk = checked_disk(work, 5);
    let bin = child(children(&disk, ROOT, 0), "bin", None);
    let mut c = child(children(&disk, bin, ROOT), "demo", Some(payload.len()));
    for chunk in payload.chunks(CLUSTER) {
        assert_eq!(&cluster(&disk, c)[..chunk.len()], chunk);
        c = fat(&disk, c);
    }
    assert!(c >= EOC);

    let path = work.join("disk.img");
    let original = fs::metadata(&path).unwrap().permissions();
    let mut readonly = original.clone();
    readonly.set_readonly(true);
    fs::set_permissions(&path, readonly).unwrap();
    let out = run(work, &["ls", "bin"]);
    fs::set_permissions(&path, original).unwrap();
    assert!(out.status.success(), "{out:?}");
    let listing = String::from_utf8(out.stdout).unwrap();
    assert!(
        listing
            .lines()
            .any(|l| l.contains("demo") && l.contains("9472")),
        "{listing}"
    );
    assert!(fs::read(path).unwrap() == disk, "ls changed the image");
}

#[test]
fn rejects_full_and_corrupt_volume_atomically() {
    let dir = image();
    let work = dir.path();
    let source = work.join("app.elf");
    let put = ["put", "app.elf", "bin/demo"];
    fs::write(&source, b"original").unwrap();
    success(work, &put);
    fs::File::create(&source)
        .unwrap()
        .set_len(12 * 1024 * 1024)
        .unwrap();
    reject(work, &put, "full");

    let path = work.join("disk.img");
    let mut disk = fs::read(&path).unwrap();
    disk[..7].copy_from_slice(b"broken!");
    disk[510..512].copy_from_slice(b"xx");
    fs::write(path, disk).unwrap();
    // A small update would succeed if fatput reformatted the damaged window.
    fs::write(source, b"replacement").unwrap();
    reject(work, &put, "nonempty");
}

#[test]
fn rmdir_requires_empty_directory_and_frees_both_chains() {
    let dir = image();
    let work = dir.path();
    let cache_path = "home/nexus/.fccache-build";
    let file_path = "home/nexus/.fccache-build/a long name.txt";
    fs::write(work.join("small.txt"), [b'x'; 100]).unwrap();
    success(work, &["mkdir", cache_path, "put", "small.txt", file_path]);
    let before = checked_disk(work, 5);
    let home = child(children(&before, ROOT, 0), "home", None);
    let nexus = child(children(&before, home, ROOT), "nexus", None);
    let cache = child(children(&before, nexus, home), ".fccache-build", None);
    let file = child(
        children(&before, cache, nexus),
        "a long name.txt",
        Some(100),
    );
    assert!(fat(&before, file) >= EOC);
    assert_eq!(&cluster(&before, file)[..100], &[b'x'; 100]);
    reject(work, &["rmdir", cache_path], "not empty");
    reject(work, &["rmdir", file_path], "wrong entry type");
    // The first operation must roll back when the second one fails.
    reject(work, &["rm", file_path, "rmdir", "home/nexus"], "not empty");

    success(work, &["rm", file_path, "rmdir", cache_path]);
    let after = checked_disk(work, 3);
    assert_eq!(fat(&after, file), 0);
    assert_eq!(fat(&after, cache), 0);
    assert_eq!(child(children(&after, ROOT, 0), "home", None), home);
    assert_eq!(child(children(&after, home, ROOT), "nexus", None), nexus);
    assert!(
        children(&after, nexus, home)
            .iter()
            .all(|e| matches!(e[0], 0 | 0xe5)),
        "live or orphaned directory slot after rmdir"
    );
}

#[test]
fn keeps_free_count_and_zeroes_the_reused_tail() {
    let dir = tempdir().unwrap();
    let work = dir.path();
    let path = work.join("disk.img");
    assert!(
        Command::new(env!("CARGO_BIN_EXE_mkfat32"))
            .arg(&path)
            .status()
            .unwrap()
            .success()
    );
    let initial = le32(&fs::read(&path).unwrap(), 512 + 488);
    fs::write(work.join("data"), vec![0x55; CLUSTER * 3]).unwrap();
    success(work, &["put", "data", "demo.bin"]);
    assert_eq!(le32(&fs::read(&path).unwrap(), 512 + 488), initial - 3);
    fs::write(work.join("data"), b"new").unwrap();
    success(work, &["put", "data", "demo.bin"]);
    let disk = fs::read(&path).unwrap();
    assert_eq!(le32(&disk, 512 + 488), initial - 1);
    let data = cluster(&disk, 4);
    assert_eq!(&data[..3], b"new");
    assert!(data[3..].iter().all(|&v| v == 0));
    success(work, &["rm", "demo.bin"]);
    assert_eq!(le32(&fs::read(&path).unwrap(), 512 + 488), initial);
}

#[test]
fn staged_command_list_preserves_the_file_and_accepts_long_batches() {
    use std::io::Write;
    use std::process::Stdio;
    let dir = image();
    let work = dir.path();
    let image = work.join("disk.img");
    // A second link observes in-place writes but not atomic replacements.
    let link = work.join("linked.img");
    fs::hard_link(&image, &link).unwrap();
    fs::write(work.join("payload"), b"hello").unwrap();
    let mut commands = "mkdir\0Repeated folder\0".repeat(1800);
    commands.push_str("put\0payload\0Repeated folder/test café.bin\0");
    assert!(commands.len() > 32768);
    let mut process = Command::new(env!("CARGO_BIN_EXE_fatput"))
        .current_dir(work)
        .args(["--in-place", "disk.img", "--commands0"])
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .spawn()
        .unwrap();
    process
        .stdin
        .take()
        .unwrap()
        .write_all(commands.as_bytes())
        .unwrap();
    assert!(process.wait().unwrap().success());
    let bytes = checked_disk(work, 3);
    assert!(fs::read(link).unwrap() == bytes);
    let folder = child(children(&bytes, ROOT, 0), "Repeated folder", None);
    let file = child(children(&bytes, folder, ROOT), "test café.bin", Some(5));
    assert_eq!(&cluster(&bytes, file)[..5], b"hello");
}
