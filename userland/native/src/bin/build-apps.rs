//! Build static i386 applications with the Windows cross toolchain and install
//! all files in a single FAT transaction. Usage: build-apps [disk.img].
use anyhow::{Context, Result, ensure};
use sha2::{Digest, Sha256};
use std::env;
use std::ffi::{OsStr, OsString};
use std::fmt::Write;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::thread;

const VERSION: &str = "1.8.12";
const SHA256: &str = "64e8c412e1c40fa6eb1a72d2b5cdbcbfe6ceca4cbea454edbad54557ffc747fa";
const CORE: &[&str] = &[
    "sh", "ls", "cat", "echo", "wc", "grep", "head", "tail", "cp", "mv", "rm", "mkdir", "pwd",
    "sort", "uniq", "tr", "hexdump",
];

fn run(command: &mut Command) -> Result<()> {
    let status = command
        .status()
        .with_context(|| format!("starting {command:?}"))?;
    ensure!(status.success(), "{command:?} failed with {status}");
    Ok(())
}

fn verify_archive(archive: &Path) -> Result<()> {
    let mut hash = String::new();
    for byte in Sha256::digest(fs::read(archive)?) {
        write!(hash, "{byte:02x}")?;
    }
    ensure!(
        hash == SHA256,
        "Picolibc archive checksum mismatch: {}",
        archive.display()
    );
    Ok(())
}

fn picolibc_source(pico: &Path) -> Result<PathBuf> {
    let name = format!("picolibc-{VERSION}");
    let archive = pico.join(format!("{name}.tar.xz"));
    if archive.exists() {
        verify_archive(&archive)?;
    } else {
        // Never leave an interrupted or invalid download in the cache.
        let download = tempfile::NamedTempFile::new_in(pico)?;
        run(Command::new("curl.exe")
            .args([
                "--disable",
                "--fail",
                "--location",
                "--proto",
                "=https",
                "--output",
            ])
            .arg(download.path())
            .arg(format!(
                "https://github.com/picolibc/picolibc/releases/download/{VERSION}/{name}.tar.xz"
            )))?;
        verify_archive(download.path())?;
        download.persist_noclobber(&archive)?;
    }
    let source = pico.join(&name);
    if !source.is_dir() {
        let staging = tempfile::tempdir_in(pico)?;
        run(Command::new("tar.exe")
            .arg("-xf")
            .arg(&archive)
            .arg("-C")
            .arg(staging.path()))?;
        fs::rename(staging.path().join(name), &source)?;
    }
    Ok(source)
}

fn bootstrap(tools: &Path) -> Result<()> {
    let pico = tools.join("picolibc");
    if pico.join("sysroot/picolibc/lib/libc.a").is_file() {
        return Ok(());
    }
    // Keep Meson's runtime and pinned build tools isolated from the host.
    let venv = tools.join("userland-build");
    let scripts = venv.join("Scripts");
    if !venv.join("pyvenv.cfg").is_file() {
        run(Command::new("uv").arg("venv").arg(&venv))?;
    }
    run(Command::new("uv")
        .args(["pip", "install", "--python"])
        .arg(&venv)
        .args(["meson==1.12.1", "ninja==1.13.2"]))?;

    fs::create_dir_all(&pico)?;
    let source = picolibc_source(&pico)?;
    let tc = tools.join("i686-elf/bin");
    let tc = tc
        .to_str()
        .context("invalid toolchain path")?
        .replace('\\', "/")
        .replace('\'', "\\'");
    let cross = pico.join("nexus.cross");
    fs::write(&cross, format!("[binaries]
c = '{tc}/i686-elf-gcc.exe'
ar = '{tc}/i686-elf-ar.exe'
strip = '{tc}/i686-elf-strip.exe'
[host_machine]
system = 'none'
cpu_family = 'x86'
cpu = 'i686'
endian = 'little'
[properties]
needs_exe_wrapper = true
skip_sanity_check = true
[built-in options]
c_std = 'gnu11'
c_args = ['-m32', '-ffreestanding', '-fno-stack-protector', '-ffunction-sections', '-fdata-sections']
"))?;
    let path = env::var_os("PATH").unwrap_or_default();
    let path = env::join_paths(std::iter::once(scripts.clone()).chain(env::split_paths(&path)))?;
    let meson = scripts.join("meson.exe");
    let build = pico.join("build");
    run(Command::new(&meson)
        .env("PATH", &path)
        .arg("setup")
        .arg(&build)
        .arg(source)
        .arg("--cross-file")
        .arg(cross)
        .args([
            "--prefix",
            "/picolibc",
            "-Dmultilib=false",
            "-Dpicocrt=false",
            "-Dsemihost=false",
            "-Dtests=false",
            "-Dthread-local-storage=false",
            "-Dsingle-thread=true",
            "-Dposix-console=true",
            "-Dio-long-long=true",
            "-Dnewlib-global-errno=true",
            "-Ddefault_library=static",
            "-Dc_std=gnu11",
        ]))?;
    run(Command::new(scripts.join("ninja.exe"))
        .env("PATH", &path)
        .arg("-C")
        .arg(&build)
        .args(["-j", "8"]))?;
    run(Command::new(meson)
        .env("PATH", path)
        .args(["install", "-C"])
        .arg(build)
        .arg("--destdir")
        .arg(pico.join("sysroot")))
}

fn sources(dir: &Path) -> Result<Vec<PathBuf>> {
    let mut paths = Vec::new();
    for entry in fs::read_dir(dir).with_context(|| format!("reading {}", dir.display()))? {
        let path = entry?.path();
        if path.extension() == Some(OsStr::new("c")) {
            paths.push(path);
        }
    }
    paths.sort();
    Ok(paths)
}

fn lua_sources(dir: &Path) -> Result<Vec<PathBuf>> {
    let mut paths = sources(dir)?;
    // The standalone bytecode compiler has its own main().
    paths.retain(|src| src.file_name() != Some(OsStr::new("luac.c")));
    Ok(paths)
}

fn build(user: &Path, tools: &Path) -> Result<Vec<String>> {
    let cc = tools.join("i686-elf/bin/i686-elf-gcc.exe");
    ensure!(cc.is_file(), "missing cross compiler: {}", cc.display());
    bootstrap(tools)?;
    let sysroot = tools.join("picolibc/sysroot/picolibc");
    let out = user.join("out");
    fs::create_dir_all(&out)?;
    let mut include = OsString::from("-I");
    include.push(user.join("libc/include"));
    let mut library = OsString::from("-L");
    library.push(sysroot.join("lib"));
    let compile = |src: &Path| -> Result<PathBuf> {
        let obj = out
            .join(src.file_name().context("missing source name")?)
            .with_extension("o");
        run(Command::new(&cc)
            .args([
                "-std=gnu11",
                "-O2",
                "-m32",
                "-ffreestanding",
                "-fno-stack-protector",
                "-ffunction-sections",
                "-fdata-sections",
                "-Wall",
                "-Wextra",
            ])
            .arg(&include)
            .arg("-isystem")
            .arg(sysroot.join("include"))
            .arg("-c")
            .arg(src)
            .arg("-o")
            .arg(&obj))?;
        Ok(obj)
    };

    let platform = compile(&user.join("libc/src/platform.c"))?;
    let crt = compile(&user.join("libc/src/crt0.S"))?;
    let lua = lua_sources(&user.join("vendor/lua-5.4.7/src"))?;
    let mut objects = Vec::new();
    // Bound concurrency while preserving the source order at link time.
    for batch in lua.chunks(8) {
        thread::scope(|scope| -> Result<()> {
            let jobs: Vec<_> = batch
                .iter()
                .map(|src| scope.spawn(|| compile(src)))
                .collect();
            for job in jobs {
                objects.push(job.join().expect("compiler worker panicked")?);
            }
            Ok(())
        })?;
    }
    let mut programs = vec![
        ("lua".to_owned(), objects),
        (
            "kilo".to_owned(),
            vec![compile(&user.join("vendor/kilo.c"))?],
        ),
    ];
    for src in sources(&user.join("apps"))? {
        let name = src
            .file_stem()
            .and_then(OsStr::to_str)
            .context("invalid app name")?;
        programs.push((name.to_owned(), vec![compile(&src)?]));
    }
    let mut names = Vec::new();
    for (name, objects) in programs {
        let elf = out.join(format!("{name}.elf"));
        run(Command::new(&cc)
            .args([
                "-m32",
                "-nostdlib",
                "-static",
                "-s",
                "-Wl,--gc-sections",
                "-T",
            ])
            .arg(user.join("libc/user.ld"))
            .arg(&crt)
            .arg(&platform)
            .args(objects)
            .arg(&library)
            .args(["-lc", "-lgcc", "-o"])
            .arg(&elf))?;
        let mut size = elf.metadata()?.len().to_string();
        for i in (1..size.len()).rev().skip(2).step_by(3) {
            size.insert(i, ',');
        }
        println!("{name}: {size} bytes");
        names.push(name);
    }
    Ok(names)
}

fn install(user: &Path, disk: &Path, programs: &[String]) -> Command {
    let mut command = Command::new(env::var_os("CARGO").unwrap_or_else(|| "cargo".into()));
    command
        .args(["run", "--quiet", "--release", "--locked", "--manifest-path"])
        .arg(user.join("native/Cargo.toml"))
        .args(["--bin", "fatput", "--"])
        .arg(disk);
    let out = user.join("out");
    for name in programs {
        command
            .arg("put")
            .arg(out.join(format!("{name}.elf")))
            .arg(format!("bin/{name}"));
    }
    command
        .arg("put")
        .arg(user.join("tests/check.lua"))
        .arg("tests/check.lua");
    for (app, aliases) in [("core", CORE), ("game", &["2048", "tetris"][..])] {
        if programs.iter().any(|name| name == app) {
            for alias in aliases {
                command
                    .arg("put")
                    .arg(out.join(format!("{app}.elf")))
                    .arg(format!("bin/{alias}"));
            }
        }
    }
    command
}

fn main() -> Result<()> {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .nth(2)
        .unwrap();
    let mut args = env::args_os().skip(1);
    let disk = match args.next() {
        Some(path) => std::path::absolute(path)?,
        None => root.join("disk.img"),
    };
    ensure!(args.next().is_none(), "usage: build-apps [disk.img]");
    env::set_current_dir(root)?;
    let user = root.join("userland");
    let programs = build(&user, &root.join("tools"))?;
    run(&mut install(&user, &disk, &programs))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lua_link_order_excludes_the_standalone_compiler() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let src = dir.path();
        for file in ["lua.c", "luac.c", "lapi.c", "lua.h", "Makefile"] {
            fs::write(src.join(file), [])?;
        }
        assert_eq!(lua_sources(src)?, [src.join("lapi.c"), src.join("lua.c")]);
        Ok(())
    }

    #[test]
    fn corrupt_picolibc_archive_is_rejected_even_with_cached_source() -> Result<()> {
        let pico = tempfile::tempdir()?;
        let name = format!("picolibc-{VERSION}");
        fs::create_dir(pico.path().join(&name))?;
        fs::write(pico.path().join(format!("{name}.tar.xz")), b"bad archive")?;
        let err = picolibc_source(pico.path()).unwrap_err();
        assert!(err.to_string().contains("checksum mismatch"));
        Ok(())
    }

    #[test]
    fn cached_library_skips_bootstrap() -> Result<()> {
        let tools = tempfile::tempdir()?;
        let lib = tools.path().join("picolibc/sysroot/picolibc/lib");
        fs::create_dir_all(&lib)?;
        fs::write(lib.join("libc.a"), [])?;
        bootstrap(tools.path())?;
        assert!(!tools.path().join("userland-build").exists());
        Ok(())
    }

    #[test]
    fn install_uses_one_transaction_and_only_available_aliases() {
        let user = Path::new("test user");
        let disk = Path::new("test disk.img");
        let command = install(user, disk, &["lua".into(), "game".into()]);
        let args: Vec<_> = command
            .get_args()
            .skip_while(|a| *a != "--")
            .skip(1)
            .collect();
        assert_eq!(args[0], disk);
        let files: Vec<_> = args[1..]
            .as_chunks::<3>()
            .0
            .iter()
            .map(|put| {
                assert_eq!(put[0], "put");
                (Path::new(put[1]), put[2].to_str().unwrap())
            })
            .collect();
        let lua = user.join("out").join("lua.elf");
        let game = user.join("out").join("game.elf");
        let check = user.join("tests/check.lua");
        assert_eq!(
            files,
            [
                (lua.as_path(), "bin/lua"),
                (game.as_path(), "bin/game"),
                (check.as_path(), "tests/check.lua"),
                (game.as_path(), "bin/2048"),
                (game.as_path(), "bin/tetris"),
            ]
        );

        let command = install(user, disk, &["core".into()]);
        let args: Vec<_> = command.get_args().collect();
        let aliases = args[args.len() - 3 * 17..].as_chunks::<3>().0.iter();
        for (put, alias) in aliases.zip(CORE) {
            assert_eq!(put[1], user.join("out").join("core.elf"));
            assert_eq!(put[2], OsStr::new(&format!("bin/{alias}")));
        }
    }
}
