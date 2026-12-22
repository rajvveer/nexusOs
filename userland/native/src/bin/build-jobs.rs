//! Run compiler, assembler and link commands in parallel and skip those whose
//! inputs have not changed.
//!
//! stdin holds NUL-terminated fields. Each job is a working directory followed
//! by three counted lists: extra inputs, outputs and the command line. A
//! command may name another host tool as `@tool:NAME`.
//!
//! A job waits for every earlier job whose output it names. It is skipped only
//! if its command, tool, output and every recorded input still match. Headers
//! and incbin files come from the tool's own dependency file. Anything unknown
//! or unreadable means "run it".
use anyhow::{Context, Result, bail, ensure};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{Condvar, Mutex};
use std::time::{Instant, SystemTime, UNIX_EPOCH};

const USAGE: &str = "usage: build-jobs STATE_DIR < jobs";
type Hash = [u8; 32];
/// Size and modification time in nanoseconds.
type Stamp = (u64, u128);

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Compile,
    Nasm,
    Rustc,
    Other,
}

struct Job {
    cwd: PathBuf,
    needs: Vec<PathBuf>,
    outs: Vec<PathBuf>,
    args: Vec<String>,
    after: Vec<usize>,
    kind: Kind,
}

fn stem(path: &str) -> String {
    let name = Path::new(path).file_stem().unwrap_or_default();
    name.to_string_lossy().to_lowercase()
}

fn kind(args: &[String]) -> Kind {
    match stem(&args[0]).as_str() {
        "nasm" => Kind::Nasm,
        "rustc" => Kind::Rustc,
        "zig" if args[1] == "cc" && args.iter().any(|a| a.ends_with(".c")) => Kind::Compile,
        _ => Kind::Other,
    }
}

/// The file named by an argument, including linker script options.
fn operand(arg: &str) -> &str {
    ["-Wl,-T,", "-Wl,--version-script="]
        .iter()
        .find_map(|p| arg.strip_prefix(p))
        .unwrap_or(arg)
}

fn parse(input: &str) -> Result<Vec<Job>> {
    ensure!(
        input.is_empty() || input.ends_with('\0'),
        "truncated job list"
    );
    let mut fields = input.split_terminator('\0');
    let mut jobs: Vec<Job> = Vec::new();
    let mut producers: HashMap<PathBuf, usize> = HashMap::new();
    while let Some(cwd) = fields.next() {
        let cwd = PathBuf::from(cwd);
        let mut list = || -> Result<Vec<String>> {
            let n: usize = fields.next().context("truncated job")?.parse()?;
            let items: Vec<_> = fields.by_ref().take(n).map(String::from).collect();
            ensure!(items.len() == n, "truncated job");
            Ok(items)
        };
        let mut needs: Vec<_> = list()?.iter().map(|p| cwd.join(p)).collect();
        let mut outs: Vec<_> = list()?.iter().map(|p| cwd.join(p)).collect();
        let args = list()?;
        ensure!(args.len() > 1, "empty command");
        if let Some(i) = args.iter().position(|a| a == "-o") {
            outs.push(cwd.join(args.get(i + 1).context("-o without a file")?));
        }
        ensure!(!outs.is_empty(), "no output for {args:?}");
        for arg in &args[1..] {
            let path = cwd.join(operand(arg));
            if !outs.contains(&path) && (producers.contains_key(&path) || path.is_file()) {
                needs.push(path);
            }
        }
        let mut after: Vec<_> = needs
            .iter()
            .filter_map(|p| producers.get(p).copied())
            .collect();
        after.sort_unstable();
        after.dedup();
        for out in &outs {
            ensure!(
                producers.insert(out.clone(), jobs.len()).is_none(),
                "two jobs write {}",
                out.display()
            );
        }
        let kind = kind(&args);
        jobs.push(Job {
            cwd,
            needs,
            outs,
            args,
            after,
            kind,
        });
    }
    Ok(jobs)
}

fn stamp(path: &Path) -> Option<Stamp> {
    let meta = fs::metadata(path).ok()?;
    let time = meta.modified().ok()?.duration_since(UNIX_EPOCH).ok()?;
    meta.is_file().then_some((meta.len(), time.as_nanos()))
}

fn hex(hash: &[u8]) -> String {
    hash.iter().map(|b| format!("{b:02x}")).collect()
}

/// Split a make-style dependency file. Backslashes are literal except before a
/// space, a '#' or a line end, so Windows paths survive.
fn dependencies(text: &str) -> Option<Vec<String>> {
    let text = text.replace("\\\r\n", " ").replace("\\\n", " ");
    // The first rule holds everything. Later ones are phony header targets.
    let rule = text.lines().find(|l| !l.trim().is_empty())?;
    let (_, list) = rule.split_once(": ")?;
    let (mut out, mut word) = (Vec::new(), String::new());
    let mut chars = list.chars().peekable();
    while let Some(c) = chars.next() {
        match c {
            '\\' if matches!(chars.peek(), Some(' ' | '#')) => word.extend(chars.next()),
            '$' if chars.peek() == Some(&'$') => word.extend(chars.next()),
            c if c.is_whitespace() => {
                if !word.is_empty() {
                    out.push(std::mem::take(&mut word));
                }
            }
            c => word.push(c),
        }
    }
    if !word.is_empty() {
        out.push(word);
    }
    Some(out)
}

struct Runner {
    state: PathBuf,
    tools: PathBuf,
    /// Hashes by path, valid for the stamp they were taken at.
    hashes: Mutex<HashMap<PathBuf, (Stamp, Hash)>>,
}

impl Runner {
    fn hash(&self, path: &Path) -> Option<(Stamp, Hash)> {
        let now = stamp(path)?;
        if let Some(known) = self.hashes.lock().unwrap().get(path)
            && known.0 == now
        {
            return Some(*known);
        }
        let entry = (now, Sha256::digest(fs::read(path).ok()?).into());
        self.hashes
            .lock()
            .unwrap()
            .insert(path.to_path_buf(), entry);
        Some(entry)
    }

    fn program(&self, job: &Job) -> PathBuf {
        match job.args[0].strip_prefix("@tool:") {
            Some(name) => self
                .tools
                .join(format!("{name}{}", std::env::consts::EXE_SUFFIX)),
            None => PathBuf::from(&job.args[0]),
        }
    }

    fn signature(&self, job: &Job) -> Result<String> {
        let mut sig = Sha256::new();
        sig.update(b"build-jobs 1\0");
        if job.kind == Kind::Rustc {
            // rustc on PATH is usually a rustup proxy; ask which compiler it runs.
            let version = Command::new(&job.args[0]).arg("-vV").output();
            sig.update(version.context("cannot run rustc")?.stdout);
        } else {
            let program = self.program(job);
            let tool = stamp(&program).with_context(|| format!("no tool {}", program.display()))?;
            sig.update(format!("{tool:?}"));
        }
        for field in job.args.iter().map(String::as_str).chain(job.cwd.to_str()) {
            sig.update(field.as_bytes());
            sig.update([0]);
        }
        Ok(hex(&sig.finalize()))
    }

    fn files(&self, job: &Job) -> (PathBuf, PathBuf) {
        let name = hex(&Sha256::digest(job.outs[0].to_string_lossy().as_bytes())[..8]);
        let name = format!("{}-{name}", stem(&job.outs[0].to_string_lossy()));
        (
            self.state.join(format!("{name}.state")),
            self.state.join(format!("{name}.d")),
        )
    }

    fn fresh(&self, job: &Job, signature: &str, state: &Path) -> bool {
        let check = || -> Option<bool> {
            let text = fs::read_to_string(state).ok()?;
            let mut lines = text.lines();
            if lines.next()? != signature {
                return Some(false);
            }
            for out in &job.outs {
                let (size, time) = stamp(out)?;
                if lines.next()? != format!("{size} {time}") {
                    return Some(false);
                }
            }
            for line in lines {
                let mut parts = line.splitn(4, ' ');
                let size: u64 = parts.next()?.parse().ok()?;
                let time: u128 = parts.next()?.parse().ok()?;
                let (hash, path) = (parts.next()?, Path::new(parts.next()?));
                let now = stamp(path)?;
                if now != (size, time) && (now.0 != size || hex(&self.hash(path)?.1) != hash) {
                    return Some(false);
                }
            }
            Some(true)
        };
        check().unwrap_or(false)
    }

    /// Record the inputs. Leaves no state behind if any of them is in doubt.
    fn record(&self, job: &Job, sig: &str, state: &Path, deps: &Path, began: u128) -> Option<()> {
        let mut inputs = job.needs.clone();
        if job.kind != Kind::Other {
            let found = dependencies(&fs::read_to_string(deps).ok()?)?;
            inputs.extend(found.iter().map(|d| job.cwd.join(d)));
        }
        inputs.sort_unstable();
        inputs.dedup();
        let mut text = format!("{sig}\n");
        for out in &job.outs {
            let (size, time) = stamp(out)?;
            text += &format!("{size} {time}\n");
        }
        for path in inputs {
            let ((size, time), hash) = self.hash(&path)?;
            // Saved while the command ran: it may have read the older text.
            if time >= began {
                return None;
            }
            text += &format!("{size} {time} {} {}\n", hex(&hash), path.to_str()?);
        }
        fs::write(state, text).ok()
    }

    /// Returns whether the command had to run.
    fn run(&self, job: &Job) -> Result<bool> {
        let signature = self.signature(job)?;
        let (state, deps) = self.files(job);
        if self.fresh(job, &signature, &state) {
            return Ok(false);
        }
        let _ = fs::remove_file(&state);
        let _ = fs::remove_file(&deps);
        let mut command = Command::new(self.program(job));
        command.current_dir(&job.cwd).args(&job.args[1..]);
        match job.kind {
            Kind::Compile => command.args(["-MD", "-MF"]).arg(&deps),
            Kind::Nasm => command.arg("-MD").arg(&deps),
            Kind::Rustc => command.arg(format!("--emit=dep-info={}", deps.display())),
            Kind::Other => &mut command,
        };
        let began = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
        let result = command
            .output()
            .with_context(|| format!("cannot run {}", job.args[0]))?;
        let text = [result.stdout, result.stderr].concat();
        if !text.is_empty() {
            eprintln!("{}", String::from_utf8_lossy(&text).trim_end());
        }
        if !result.status.success() {
            bail!(
                "{} while making {}\n  {}",
                result.status,
                job.outs[0].display(),
                job.args.join(" ")
            );
        }
        self.record(job, &signature, &state, &deps, began);
        Ok(true)
    }
}

#[derive(Default)]
struct Progress {
    started: Vec<bool>,
    done: Vec<bool>,
    ran: usize,
    error: Option<anyhow::Error>,
}

fn run_all(runner: &Runner, jobs: &[Job], threads: usize) -> Result<usize> {
    let blank = vec![false; jobs.len()];
    let progress = Mutex::new(Progress {
        started: blank.clone(),
        done: blank,
        ..Default::default()
    });
    let changed = Condvar::new();
    std::thread::scope(|scope| {
        for _ in 0..threads.min(jobs.len()) {
            scope.spawn(|| {
                let mut now = progress.lock().unwrap();
                loop {
                    if now.error.is_some() || now.started.iter().all(|&s| s) {
                        return;
                    }
                    let ready = (0..jobs.len())
                        .find(|&i| !now.started[i] && jobs[i].after.iter().all(|&j| now.done[j]));
                    let Some(i) = ready else {
                        now = changed.wait(now).unwrap();
                        continue;
                    };
                    now.started[i] = true;
                    drop(now);
                    let result = runner.run(&jobs[i]);
                    now = progress.lock().unwrap();
                    match result {
                        Ok(ran) => {
                            now.done[i] = true;
                            now.ran += usize::from(ran);
                        }
                        Err(e) => now.error = now.error.take().or(Some(e)),
                    }
                    changed.notify_all();
                }
            });
        }
    });
    let progress = progress.into_inner().unwrap();
    progress.error.map_or(Ok(progress.ran), Err)
}

fn main() -> Result<()> {
    let clock = Instant::now();
    let mut args = std::env::args_os().skip(1);
    let (Some(state), None) = (args.next(), args.next()) else {
        bail!("{USAGE}")
    };
    let state = std::path::absolute(state)?;
    fs::create_dir_all(&state)?;
    let mut input = String::new();
    std::io::stdin().read_to_string(&mut input)?;
    let jobs = parse(&input)?;
    let exe = std::env::current_exe()?;
    let tools = exe.parent().context("no tool directory")?.to_path_buf();
    let threads = match std::env::var("NEXUS_JOBS") {
        Ok(n) => n
            .parse::<usize>()
            .context("NEXUS_JOBS must be a number")?
            .max(1),
        Err(_) => std::thread::available_parallelism().map_or(4, usize::from),
    };
    let runner = Runner {
        state,
        tools,
        hashes: Mutex::default(),
    };
    let ran = run_all(&runner, &jobs, threads)?;
    println!(
        "[jobs] {ran} of {} run in {:.1}s",
        jobs.len(),
        clock.elapsed().as_secs_f32()
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_windows_dependency_files() {
        let text = "C:\\tmp\\a.o: a.c \\\r\n  D:\\x\\b.h C:/New\\ folder/c.h \\\n  d$$.h\n\na.c:\n";
        assert_eq!(
            dependencies(text).unwrap(),
            ["a.c", "D:\\x\\b.h", "C:/New folder/c.h", "d$.h"]
        );
        assert!(dependencies("").is_none());
    }

    fn job(cwd: &Path, needs: &[&str], outs: &[&str], args: &[&str]) -> String {
        let mut text = format!("{}\0", cwd.display());
        for list in [needs, outs, args] {
            text += &format!("{}\0", list.len());
            list.iter().for_each(|item| text += &format!("{item}\0"));
        }
        text
    }

    // rustc stands in for the compiler: it is present wherever these tests run.
    #[test]
    fn rebuilds_only_what_changed() {
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path();
        fs::create_dir(root.join("state")).unwrap();
        let write = |name: &str, text: &str| fs::write(root.join(name), text).unwrap();
        write("a.rs", "mod part; pub fn a() -> u32 { part::N }");
        write("part.rs", "pub const N: u32 = 1;");
        write("b.rs", "pub fn b() {}");
        let input: String = ["a", "b"]
            .map(|n| {
                let (src, out) = (format!("{n}.rs"), format!("{n}.rlib"));
                job(
                    root,
                    &[],
                    &[],
                    &[
                        "rustc",
                        "--crate-type=rlib",
                        "--emit=link",
                        &src,
                        "-o",
                        &out,
                    ],
                )
            })
            .concat();
        let build = || {
            let runner = Runner {
                state: root.join("state"),
                tools: root.to_path_buf(),
                hashes: Mutex::default(),
            };
            run_all(&runner, &parse(&input).unwrap(), 2)
        };
        assert_eq!(build().unwrap(), 2);
        assert_eq!(build().unwrap(), 0);
        write("part.rs", "pub const N: u32 = 1;"); // touched, same text
        assert_eq!(build().unwrap(), 0);
        write("part.rs", "pub const N: u32 = 2;"); // same size, new text
        assert_eq!(build().unwrap(), 1);
        fs::remove_file(root.join("b.rlib")).unwrap();
        assert_eq!(build().unwrap(), 1);
        write("part.rs", "broken");
        assert!(build().is_err());
        assert!(
            build().is_err(),
            "a failure must not be remembered as success"
        );
        write("part.rs", "pub const N: u32 = 2;");
        assert_eq!(build().unwrap(), 1);
    }

    #[test]
    fn orders_jobs_by_the_files_they_name() {
        let dir = Path::new("base");
        let text = job(dir, &[], &["x"], &["t", "1"])
            + &job(dir, &["x"], &["y"], &["t", "2"])
            + &job(dir, &[], &["z"], &["t", "-Wl,-T,y"]);
        let jobs = parse(&text).unwrap();
        assert_eq!(jobs[1].after, [0]);
        assert_eq!(jobs[2].after, [1]);
        assert!(parse(&(text + &job(dir, &[], &["x"], &["t", "3"]))).is_err());
    }
}
