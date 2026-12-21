// Copy the tree to a new sparse image. Never resize the user's disk in place.
use super::volume::{DATA_START, Volume, format_empty, put32};
use super::{fingerprint, persistence};
use anyhow::{Result, ensure};
use std::collections::{HashSet, VecDeque};
use std::fs::File;
use std::io::{Read, Seek, Write};
use std::path::Path;

fn migrate(src: &mut Volume<'_>, dst: &mut Volume<'_>) -> Result<()> {
    let mut pending = VecDeque::from([(src.root, dst.root)]);
    let mut seen = HashSet::from([src.root]);
    while let Some((parent, target)) = pending.pop_front() {
        for e in src.entries(parent)? {
            if matches!(e.name.as_str(), "." | "..") {
                continue;
            }
            if e.dir {
                ensure!(seen.insert(e.first), "cyclic or shared directory");
                let child = dst.directory(target)?;
                dst.copy_entry(target, &e, child)?;
                pending.push_back((e.first, child));
                continue;
            }
            let size = e.size as usize;
            let chain = if size == 0 {
                Vec::new()
            } else {
                src.chain(e.first)?
            };
            ensure!(
                chain.len() >= size.div_ceil(src.cluster_size),
                "truncated source file"
            );
            let allocated = dst.reserve(size.div_ceil(dst.cluster_size))?;
            // Source and destination cluster sizes may differ. Copy directly
            // between clusters and leave unused bytes sparse in the new file.
            let mut pos = 0;
            for c in chain {
                if pos == size {
                    break;
                }
                let data = src.read_cluster(c)?;
                let mut bytes = &data[..(size - pos).min(data.len())];
                while !bytes.is_empty() {
                    let off = pos % dst.cluster_size;
                    let n = bytes.len().min(dst.cluster_size - off);
                    dst.write_at(allocated[pos / dst.cluster_size], off, &bytes[..n])?;
                    pos += n;
                    bytes = &bytes[n..];
                }
            }
            dst.copy_entry(target, &e, allocated.first().copied().unwrap_or(0))?;
        }
    }
    dst.lookup(&["Downloads"], true)?;
    dst.flush()
}

pub fn grow(path: &Path, arg: &str) -> Result<()> {
    let mut original = File::open(path)?;
    let old_size = original.metadata()?.len();
    let src = Volume::open(&mut original, false)?;
    if arg == "--ensure" && src.base >= DATA_START {
        return Ok(());
    }
    let mib = if arg == "--ensure" {
        1024
    } else {
        arg.parse::<u64>()?
    };
    ensure!(
        (64..=131072).contains(&mib),
        "choose a size in 64..131072 MiB"
    );
    let size = mib << 20;
    ensure!(
        size > old_size,
        "new size must be larger than existing disk"
    );
    let legacy = src.base == 0;
    ensure!(
        !src.is_gpt
            && if legacy {
                old_size == DATA_START
            } else {
                src.base == DATA_START && src.base + src.total == old_size
            },
        "unsupported disk layout"
    );
    drop(src);
    let digest = fingerprint(File::open(path)?)?;
    let protected = persistence(&mut original)?;
    original.rewind()?;
    let mut mbr = [0; 512];
    original.read_exact(&mut mbr)?;
    ensure!(
        legacy || mbr[462..510].iter().all(|&v| v == 0),
        "additional partitions present"
    );
    let mut tmp = tempfile::Builder::new()
        .prefix(".storage-")
        .tempfile_in(path.parent().unwrap_or(Path::new(".")))?;
    let file = tmp.as_file_mut();
    #[cfg(windows)]
    super::sparse::mark_sparse(file)?;
    file.set_len(size)?;
    let sectors = ((size - DATA_START) / 512) as u32;
    mbr.fill(0);
    mbr[450] = 0x0c;
    put32(&mut mbr, 454, (DATA_START / 512) as u32);
    put32(&mut mbr, 458, sectors);
    mbr[510..].copy_from_slice(&[0x55, 0xaa]);
    file.write_all(&mbr)?;
    let copied = std::io::copy(&mut (&mut original).take(DATA_START - 512), file)?;
    ensure!(copied == DATA_START - 512, "truncated disk prefix");
    format_empty(file, DATA_START, sectors)?;
    migrate(
        &mut Volume::open(&mut original, false)?,
        &mut Volume::open(file, false)?,
    )?;
    ensure!(
        persistence(file)? == protected,
        "persistence region changed"
    );
    file.sync_all()?;
    drop(original);
    ensure!(
        digest == fingerprint(File::open(path)?)?,
        "disk changed during migration"
    );
    tmp.persist(path)?;
    println!("Grew {} to {mib} MiB", path.display());
    Ok(())
}
