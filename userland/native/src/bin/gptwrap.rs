//! Wrap a raw or MBR-partitioned FAT32 volume in a sparse GPT disk image.
use anyhow::{Context, Result, bail, ensure};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::PathBuf;
use uuid::{Uuid, uuid};

#[path = "../gpt.rs"]
mod gpt;
#[cfg(windows)]
#[path = "../sparse.rs"]
mod sparse;
use gpt::{EFI_SYSTEM, ENTRIES, ENTRY_SIZE, Gpt, entry, protective_mbr};

const NEXUS_ROOT: Uuid = uuid!("7d1b4f2c-3a86-4e59-9c0d-4e45585553f1");
const BASIC_DATA: Uuid = uuid!("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7");
const MIB: u64 = 1 << 20;

const HELP: &str = "Wrap a FAT32 image or MBR FAT32 partition in a new GPT disk image.

Usage: gptwrap <source.img> <dest.img> [options]
  --start LBA        First FAT32 sector (default: 1 MiB aligned after the ESP)
  --esp MIB          Reserve a leading EFI system partition (default: 0)
  --type nexus|basic Root partition type (default: nexus)
  --sector 512|4096  Logical sector size in bytes (default: 512)
  --name NAME        Root partition name (default: NEXUSROOT)
  --damage-primary   Corrupt the primary header CRC for backup recovery tests";

struct Options {
    source: PathBuf,
    dest: PathBuf,
    start: Option<u64>,
    esp: u64,
    kind: String,
    sector: u64,
    name: String,
    damage_primary: bool,
}

fn parse(args: impl Iterator<Item = String>) -> Result<Options> {
    let mut args = args;
    let mut paths = Vec::new();
    let mut start = None;
    let mut esp = 0;
    let mut kind = String::from("nexus");
    let mut sector = 512;
    let mut name = String::from("NEXUSROOT");
    let mut damage_primary = false;
    while let Some(arg) = args.next() {
        if arg == "--" {
            paths.extend(args);
            break;
        }
        if !arg.starts_with('-') {
            paths.push(arg);
            continue;
        }
        let (flag, inline) = arg
            .split_once('=')
            .map_or((arg.as_str(), None), |(f, v)| (f, Some(v)));
        let mut value = || {
            inline
                .map(String::from)
                .or_else(|| args.next())
                .with_context(|| format!("missing value for {flag}"))
        };
        match flag {
            "--start" => start = Some(value()?.parse().context("invalid --start LBA")?),
            "--esp" => esp = value()?.parse().context("invalid --esp size")?,
            "--type" => kind = value()?,
            "--sector" => sector = value()?.parse().context("invalid --sector size")?,
            "--name" => name = value()?,
            "--damage-primary" if inline.is_none() => damage_primary = true,
            _ => bail!("unknown option {arg}\n{HELP}"),
        }
    }
    ensure!(
        matches!(kind.as_str(), "nexus" | "basic"),
        "--type must be nexus or basic"
    );
    ensure!(matches!(sector, 512 | 4096), "--sector must be 512 or 4096");
    let [source, dest] = paths.as_slice() else {
        bail!("{HELP}")
    };
    Ok(Options {
        source: source.into(),
        dest: dest.into(),
        start,
        esp,
        kind,
        sector,
        name,
        damage_primary,
    })
}

fn fat32_volume(src: &mut File) -> Result<(u64, u64)> {
    // Source sectors are always 512 bytes, even on a 4Kn destination.
    let mut boot = [0; 512];
    src.read_exact(&mut boot)
        .context("truncated source boot sector")?;
    ensure!(
        boot[510..] == [0x55, 0xaa],
        "source has neither an MBR nor a FAT32 boot sector"
    );
    let size = src.metadata()?.len();
    let le32 = |bytes: &[u8]| u64::from(u32::from_le_bytes(bytes.try_into().unwrap()));
    if boot[11..13] == 512u16.to_le_bytes() && boot[13] != 0 && le32(&boot[36..40]) != 0 {
        let length = le32(&boot[32..36]) * 512;
        ensure!(
            length != 0 && length <= size,
            "empty or truncated source volume"
        );
        return Ok((0, length));
    }
    for entry in boot[446..510].as_chunks::<16>().0 {
        let offset = le32(&entry[8..12]) * 512;
        let length = le32(&entry[12..16]) * 512;
        if matches!(entry[4], 0x0b | 0x0c) && length != 0 && offset + length <= size {
            return Ok((offset, length));
        }
    }
    bail!("no FAT32 partition in the source MBR")
}

fn wrap(opts: &Options) -> Result<()> {
    let mut src = File::open(&opts.source).with_context(|| opts.source.display().to_string())?;
    let (offset, length) = fat32_volume(&mut src)?;
    let sector = opts.sector;
    let volume_blocks = length.div_ceil(sector);
    let table_blocks = (ENTRIES * ENTRY_SIZE) as u64 / sector;
    let first_usable = 2 + table_blocks;
    let align = MIB / sector;
    let default_start = opts
        .esp
        .checked_add(1)
        .and_then(|mib| mib.checked_mul(align))
        .context("ESP too large")?;
    let start = opts.start.unwrap_or(default_start);
    ensure!(
        start >= first_usable && (opts.esp == 0 || start >= default_start),
        "partition start overlaps the GPT or the ESP"
    );
    ensure!(
        start < i64::MAX as u64 / sector - volume_blocks - table_blocks,
        "disk image too large"
    );
    let backup_table = start + volume_blocks;
    let backup_header = backup_table + table_blocks;
    let size = (backup_header + 1) * sector;

    let disk = Uuid::new_v5(
        &Uuid::NAMESPACE_URL,
        format!("nexusos-gptwrap-disk-{sector}-{start}").as_bytes(),
    );
    let mut table = [[0; ENTRY_SIZE]; ENTRIES];
    if opts.esp != 0 {
        entry(
            &mut table[0],
            EFI_SYSTEM,
            Uuid::new_v5(&disk, b"esp"),
            align,
            default_start - 1,
            "EFI system",
        );
    }
    let kind = if opts.kind == "nexus" {
        NEXUS_ROOT
    } else {
        BASIC_DATA
    };
    entry(
        &mut table[usize::from(opts.esp != 0)],
        kind,
        Uuid::new_v5(&disk, b"root"),
        start,
        backup_table - 1,
        &opts.name,
    );
    let table = table.as_flattened();
    let gpt = Gpt {
        disk,
        first_usable,
        last_usable: backup_table - 1,
        table_crc: crc32fast::hash(table),
    };

    let mbr = protective_mbr(sector, backup_header);
    let mut primary = gpt.header(sector, 1, backup_header, 2);
    if opts.damage_primary {
        primary[16] ^= 0xff;
    }
    let backup = gpt.header(sector, backup_header, 1, backup_table);

    let mut out = File::create_new(&opts.dest)
        .with_context(|| format!("cannot create {}", opts.dest.display()))?;
    #[cfg(windows)]
    let _ = sparse::mark_sparse(&out); // A dense GPT copy is still valid.
    out.set_len(size)?;
    out.write_all(&mbr)?;
    out.write_all(&primary)?;
    out.write_all(table)?;
    out.seek(SeekFrom::Start(backup_table * sector))?;
    out.write_all(table)?;
    out.write_all(&backup)?;

    src.seek(SeekFrom::Start(offset))?;
    let mut buf = vec![0; MIB as usize];
    for done in (0..length).step_by(buf.len()) {
        let block = &mut buf[..(length - done).min(MIB) as usize];
        src.read_exact(block)?;
        if block.iter().any(|&b| b != 0) {
            out.seek(SeekFrom::Start(start * sector + done))?;
            out.write_all(block)?;
        }
    }
    println!(
        "[gptwrap] {}: {sector}-byte sectors, {} FAT32 partition at LBA {start} ({volume_blocks} blocks){}, {} MiB total{}",
        opts.dest.display(),
        opts.kind,
        if opts.esp != 0 { ", ESP first" } else { "" },
        size / MIB,
        if opts.damage_primary {
            ", primary header damaged"
        } else {
            ""
        }
    );
    Ok(())
}

fn main() -> Result<()> {
    if std::env::args()
        .skip(1)
        .take_while(|a| a != "--")
        .any(|a| a == "-h" || a == "--help")
    {
        println!("{HELP}");
        return Ok(());
    }
    wrap(&parse(std::env::args().skip(1))?)
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};
    use std::fs;

    fn raw_volume() -> Vec<u8> {
        let mut bytes = vec![0; 9 * 512];
        bytes[510..512].copy_from_slice(&[0x55, 0xaa]);
        bytes[11..14].copy_from_slice(&[0, 2, 8]);
        bytes[32] = 9;
        bytes[36] = 1;
        *bytes.last_mut().unwrap() = 0xd9;
        bytes
    }

    fn options(dir: &std::path::Path, flags: &[&str]) -> Options {
        let mut opts = parse(
            ["source", "dest"]
                .iter()
                .chain(flags)
                .map(|s| s.to_string()),
        )
        .unwrap();
        opts.source = dir.join(opts.source);
        opts.dest = dir.join(opts.dest);
        opts
    }

    #[test]
    fn matches_reference_images() -> Result<()> {
        // Full-image hashes from the original tool check UUIDs, CRCs, both
        // tables, sector padding, the protective MBR and copied volume.
        let raw = raw_volume();
        let mut mbr = vec![0; 1024];
        mbr[510..512].copy_from_slice(&[0x55, 0xaa]);
        mbr[450] = 0x0c;
        mbr[454..458].copy_from_slice(&1000u32.to_le_bytes());
        mbr[458..462].copy_from_slice(&400u32.to_le_bytes());
        // The first partition extends past EOF. Only the second is valid.
        mbr[466] = 0x0b;
        mbr[470] = 2;
        mbr[474] = 9;
        mbr.extend_from_slice(&raw);

        let name = "文😀".repeat(13);
        for (source, flags, hash) in [
            (
                &raw,
                &[][..],
                "4a61d9e1634cff865647ea4265902e155c32ea4ae81727a555c174894cb51b24",
            ),
            (
                &raw,
                &["--damage-primary"],
                "475f4e475d8703725f81eb8107da7163b5e1dc1dcb995590e88dc9e1a9b430db",
            ),
            (
                &mbr,
                &["--esp", "4"],
                "e1f31bf2531c374afff3d32ddbfe60db733e38550ded8ea7e9b5cc4bee44f001",
            ),
            (
                &mbr,
                &["--sector", "4096", "--type", "basic"],
                "cd0fe282eeee2ea50a02bff46b20ca3c9bf55a8ecf09081dcfe9e4d34c05e288",
            ),
            (
                &mbr,
                &[
                    "--esp",
                    "1",
                    "--name",
                    &name,
                    "--sector=4096",
                    "--start",
                    "600",
                ],
                "39bcfb715011fcde40da0eedd82cc062856345caeb9f5a3e74df80419f37cfb1",
            ),
        ] {
            let dir = tempfile::tempdir()?;
            let opts = options(dir.path(), flags);
            fs::write(&opts.source, source)?;
            wrap(&opts)?;
            assert_eq!(
                Sha256::digest(fs::read(opts.dest)?)
                    .iter()
                    .map(|b| format!("{b:02x}"))
                    .collect::<String>(),
                hash,
                "{flags:?}"
            );
            assert_eq!(fs::read(opts.source)?, *source);
        }
        Ok(())
    }

    #[test]
    fn rejects_bad_layout_before_creating_output() -> Result<()> {
        let dir = tempfile::tempdir()?;
        for flags in [
            &["--start", "33"][..],
            &["--start", "4095", "--esp", "1"],
            &["--start", "18446744073709551615"],
            &["--esp", "18446744073709551615"],
        ] {
            let opts = options(dir.path(), flags);
            fs::write(&opts.source, raw_volume())?;
            assert!(wrap(&opts).is_err());
            assert!(!opts.dest.exists());
        }
        Ok(())
    }

    #[test]
    fn refuses_truncated_input_and_existing_destinations() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let mut opts = options(dir.path(), &[]);
        let raw = raw_volume();
        fs::write(&opts.source, &raw[..512])?;
        assert!(wrap(&opts).is_err());
        assert!(!opts.dest.exists());

        fs::write(&opts.source, &raw)?;
        fs::write(&opts.dest, b"keep")?;
        assert!(wrap(&opts).is_err());
        assert_eq!(fs::read(&opts.dest)?, b"keep");
        opts.dest = opts.source.clone();
        assert!(wrap(&opts).is_err());
        assert_eq!(fs::read(&opts.source)?, raw);
        Ok(())
    }
}
