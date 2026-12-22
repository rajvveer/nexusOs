//! Print the path of every file in a set of Debian packages, one per line, in
//! argument order. Reading them means decompressing each whole package, so the
//! lists are cached by package name, size and modification time.
use anyhow::{Context, Result, bail, ensure};
use std::collections::HashMap;
use std::fmt::Write as _;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::UNIX_EPOCH;

const USAGE: &str = "usage: deb-names CACHE (PACKAGE.deb | DIRECTORY)...";

fn names(path: &Path) -> Result<Vec<String>> {
    let mut file = std::io::BufReader::new(File::open(path)?);
    let mut magic = [0; 8];
    file.read_exact(&mut magic)?;
    ensure!(&magic == b"!<arch>\n", "not a Debian package");
    loop {
        let mut head = [0; 60];
        file.read_exact(&mut head).context("no data.tar member")?;
        let name = std::str::from_utf8(&head[..16])?
            .trim()
            .trim_end_matches('/');
        let size: u64 = std::str::from_utf8(&head[48..58])?.trim().parse()?;
        if !name.starts_with("data.tar") {
            file.seek(SeekFrom::Current((size + (size & 1)) as i64))?;
            continue;
        }
        let data = file.take(size);
        let data: Box<dyn Read> = match name {
            "data.tar" => Box::new(data),
            "data.tar.xz" => Box::new(lzma_rust2::XzReader::new(data, true)),
            _ => bail!("unsupported member {name}"),
        };
        let mut found = Vec::new();
        for entry in tar::Archive::new(data).entries()? {
            let entry = entry?;
            let name = String::from_utf8_lossy(&entry.path_bytes()).into_owned();
            ensure!(!name.contains(['\n', '\r']), "line break in a file name");
            found.push(name);
        }
        return Ok(found);
    }
}

/// Cache layout: "=key" starts a package and its paths follow, one per line.
fn load(cache: &Path) -> HashMap<String, Vec<String>> {
    let text = format!("\n{}", fs::read_to_string(cache).unwrap_or_default());
    // The trailer proves that the file was written to its end.
    let Some(text) = text.strip_suffix("=end\n") else {
        return HashMap::new();
    };
    let mut out = HashMap::new();
    for block in text.split("\n=deb ").skip(1) {
        let mut lines = block.lines().map(String::from);
        if let Some(key) = lines.next() {
            out.insert(key, lines.map(|l| l[1..].to_string()).collect());
        }
    }
    out
}

fn key(path: &Path) -> Result<String> {
    let meta = fs::metadata(path)?;
    let time = meta.modified()?.duration_since(UNIX_EPOCH)?.as_nanos();
    let name = path.file_name().context("no file name")?.to_string_lossy();
    Ok(format!("{} {time} {name}", meta.len()))
}

fn main() -> Result<()> {
    let mut args = std::env::args_os().skip(1).map(PathBuf::from);
    let cache = args.next().context(USAGE)?;
    let mut debs = Vec::new();
    for arg in args {
        if arg.is_dir() {
            let mut found: Vec<_> = fs::read_dir(&arg)?
                .map(|e| Ok(e?.path()))
                .collect::<Result<Vec<_>>>()?;
            found.retain(|p| p.extension().is_some_and(|e| e == "deb"));
            found.sort();
            debs.extend(found);
        } else {
            debs.push(arg);
        }
    }
    let keys = debs.iter().map(|p| key(p)).collect::<Result<Vec<_>>>()?;
    let known = load(&cache);
    let lists: Vec<OnceLock<Vec<String>>> = debs.iter().map(|_| OnceLock::new()).collect();
    let mut missing: Vec<usize> = (0..debs.len())
        .filter(|&i| !known.contains_key(&keys[i]))
        .collect();
    // Largest first, so the longest package does not start last.
    missing.sort_by_key(|&i| std::cmp::Reverse(fs::metadata(&debs[i]).map_or(0, |m| m.len())));
    let next = AtomicUsize::new(0);
    let error = Mutex::new(None);
    std::thread::scope(|scope| {
        for _ in 0..std::thread::available_parallelism().map_or(4, usize::from) {
            scope.spawn(|| {
                while let Some(&i) = missing.get(next.fetch_add(1, Ordering::Relaxed)) {
                    match names(&debs[i]).with_context(|| debs[i].display().to_string()) {
                        Ok(list) => drop(lists[i].set(list)),
                        Err(e) => *error.lock().unwrap() = Some(e),
                    }
                }
            });
        }
    });
    if let Some(e) = error.into_inner().unwrap() {
        return Err(e);
    }
    let mut out = String::new();
    let mut text = String::new();
    for (key, list) in keys.iter().zip(&lists) {
        writeln!(text, "=deb {key}")?;
        for name in list.get().unwrap_or_else(|| &known[key]) {
            writeln!(text, " {name}")?;
            writeln!(out, "{name}")?;
        }
    }
    if !missing.is_empty() {
        if let Some(dir) = cache.parent() {
            fs::create_dir_all(dir)?;
        }
        // A failed write only costs the next run its head start.
        let _ = fs::write(&cache, text + "=end\n");
    }
    std::io::stdout().write_all(out.as_bytes())?;
    Ok(())
}
