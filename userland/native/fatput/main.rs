// Host-side NexusOS FAT32 installer. Edits are atomic unless explicitly staged in place.
#![deny(unsafe_code)]
mod directory;
#[path = "../fat32.rs"]
mod fat32;
mod grow;
#[cfg(windows)]
#[allow(unsafe_code)]
#[path = "../src/sparse.rs"]
mod sparse;
mod volume;

use anyhow::{Context, Result, bail, ensure};
use sha2::{Digest, Sha256};
use std::collections::HashSet;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;
use volume::{DATA_START, LEGACY_END, Volume};

const USAGE: &str = "fatput [--in-place] IMAGE [ls [PATH] | mkdir DIR | put SOURCE DEST | rm FILE | rmdir DIR] ... | fatput IMAGE grow MIB|--ensure";

fn parts(path: &str) -> Result<Vec<&str>> {
    let parts: Vec<_> = path
        .split(['/', '\\'])
        .filter(|p| !p.is_empty() && *p != ".")
        .collect();
    ensure!(
        !parts.contains(&".."),
        "parent directory components are not allowed"
    );
    Ok(parts)
}

impl Volume<'_> {
    fn put(&mut self, source: &str, dir: u32, name: &str) -> Result<()> {
        let mut file = File::open(source).with_context(|| format!("opening {source}"))?;
        let meta = file.metadata()?;
        ensure!(meta.is_file(), "source must be a regular file");
        let size = u32::try_from(meta.len()).context("file exceeds FAT32 maximum size")?;
        let existing = self.find(dir, name)?;
        if let Some(e) = &existing {
            ensure!(
                !e.dir && e.first != self.root,
                CommandError(format!("{name} is a directory"))
            );
            self.free(e.first)?;
        }
        let cl = self.cluster_size;
        let reserved = self.reserve((size as usize).div_ceil(cl))?;
        // The allocator already returned disk order. Combine adjacent clusters
        // into bounded writes and zero only the final unused bytes.
        let mut remaining = size as usize;
        let mut buf = Vec::new();
        let mut i = 0;
        while i < reserved.len() {
            let mut j = i + 1;
            while j < reserved.len() && reserved[j] == reserved[j - 1] + 1 && (j - i) * cl < 8 << 20
            {
                j += 1
            }
            let bytes = (j - i) * cl;
            let n = remaining.min(bytes);
            buf.resize(bytes, 0);
            file.read_exact(&mut buf[..n])?;
            buf[n..].fill(0);
            self.write_at(reserved[i], 0, &buf)?;
            remaining -= n;
            i = j;
        }
        let first = reserved.first().copied().unwrap_or(0);
        if let Some(e) = existing {
            self.replace(e, first, size)
        } else {
            self.create(dir, name, false, first, size)
        }
    }

    fn list(&mut self, root: u32) -> Result<()> {
        let mut seen = HashSet::from([root]);
        let mut stack = vec![self.entries(root)?.into_iter()];
        while let Some(dir) = stack.last_mut() {
            let Some(entry) = dir.next() else {
                stack.pop();
                continue;
            };
            if matches!(entry.name.as_str(), "." | "..") {
                continue;
            }
            let indent = "  ".repeat(stack.len() - 1);
            if entry.dir {
                ensure!(seen.insert(entry.first), "cyclic or shared directory");
                println!("{indent}{}/ <DIR>", entry.name);
                stack.push(self.entries(entry.first)?.into_iter());
            } else {
                println!("{indent}{} {}", entry.name, entry.size);
            }
        }
        Ok(())
    }

    fn edit(&mut self, mut args: &[String]) -> Result<()> {
        while let Some((cmd, rest)) = args.split_first() {
            if cmd == "ls" {
                ensure!(rest.len() <= 1, "ls must be the final command");
                let path = rest.first().map_or("", String::as_str);
                let dir = self.lookup(&parts(path)?, false)?;
                return self.list(dir);
            }
            let arity = if cmd == "put" { 2 } else { 1 };
            ensure!(rest.len() >= arity, "{USAGE}");
            let path = &rest[arity - 1];
            let components = parts(path)?;
            let (name, parents) = components
                .split_last()
                .ok_or_else(|| CommandError("empty FAT path".into()))?;
            match cmd.as_str() {
                "mkdir" => {
                    self.lookup(&components, true)?;
                }
                "put" => {
                    let dir = self.lookup(parents, true)?;
                    self.put(&rest[0], dir, name)?;
                }
                "rm" | "rmdir" => {
                    let dir = self.lookup(parents, false)?;
                    let entry = self
                        .find(dir, name)?
                        .ok_or_else(|| CommandError(format!("not found: {path}")))?;
                    self.remove(entry, cmd == "rmdir")?;
                }
                _ => bail!("unknown command {cmd}"),
            }
            println!("  {cmd} /disk/{path}");
            args = &rest[arity..];
        }
        Ok(())
    }
}

fn fingerprint(mut reader: impl Read) -> Result<[u8; 32]> {
    let mut hash = Sha256::new();
    let mut buf = vec![0; 1 << 20];
    loop {
        let n = reader.read(&mut buf)?;
        if n == 0 {
            return Ok(hash.finalize().into());
        }
        hash.update(&buf[..n]);
    }
}
fn persistence(file: &mut File) -> Result<[u8; 32]> {
    file.seek(SeekFrom::Start(LEGACY_END))?;
    fingerprint(file.take(DATA_START - LEGACY_END))
}

fn run(path: &Path, commands: &[String], in_place: bool) -> Result<()> {
    if commands[0] == "grow" {
        ensure!(commands.len() == 2, "{USAGE}");
        return grow::grow(path, &commands[1]);
    }
    if commands[0] == "ls" {
        return Volume::open(&mut File::open(path)?, false)?.edit(commands);
    }
    if in_place {
        // Some existing builders work on a private staging image. They must
        // retain its file identity and cannot afford a second full disk copy.
        let mut file = File::options().read(true).write(true).open(path)?;
        let mut volume = Volume::open(&mut file, true)?;
        volume.edit(commands)?;
        volume.flush()?;
        return Ok(file.sync_all()?);
    }
    let original = fingerprint(File::open(path)?)?;
    let mut tmp = tempfile::Builder::new()
        .prefix(".fatput-")
        .tempfile_in(path.parent().context("invalid image path")?)?;
    fs::copy(path, tmp.path())?;
    let file = tmp.as_file_mut();
    let before = persistence(file)?;
    let mut volume = Volume::open(file, true)?;
    volume.edit(commands)?;
    volume.flush()?;
    let gpt = volume.is_gpt;
    let free = volume.free_count();
    drop(volume);
    ensure!(
        gpt || persistence(file)? == before,
        "NPFS/persistence region changed"
    );
    file.sync_all()?;
    ensure!(
        fingerprint(File::open(path)?)? == original,
        "disk changed during installation"
    );
    tmp.persist(path)?;
    println!("[fatput] done: {free} clusters free");
    Ok(())
}
// Preserve the existing scripting API's distinction between an unsatisfied
// operation (exit 2) and a malformed image or invalid entry (exit 1).
#[derive(Debug)]
struct CommandError(String);

impl std::fmt::Display for CommandError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for CommandError {}

fn main() -> std::process::ExitCode {
    match cli() {
        Ok(()) => std::process::ExitCode::SUCCESS,
        Err(err) => {
            eprintln!("fatput: {err:#}");
            std::process::ExitCode::from(if err.is::<CommandError>() { 2 } else { 1 })
        }
    }
}

fn cli() -> Result<()> {
    let mut args: Vec<_> = std::env::args().skip(1).collect();
    // Large installers can exceed the Windows command line limit. Keep the
    // image path and write mode explicit, and accept NUL-separated operations.
    let in_place = args.first().is_some_and(|v| v == "--in-place");
    if in_place {
        args.remove(0);
    }
    if args.len() == 2 && args[1] == "--commands0" {
        args.pop();
        let mut input = String::new();
        std::io::stdin().read_to_string(&mut input)?;
        ensure!(input.ends_with('\0'), "truncated command list");
        args.extend(input.split_terminator('\0').map(String::from));
    }
    if matches!(args.first().map(String::as_str), Some("--help" | "-h")) {
        println!("{USAGE}");
        return Ok(());
    }
    ensure!(args.len() >= 2, "{USAGE}");
    run(Path::new(&args[0]), &args[1..], in_place)
}
