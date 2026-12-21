//! Local QEMU human monitor commands, keyboard driving, and i386 smoke test.
use anyhow::{Context, Result, bail, ensure};
use std::fs;
use std::io::{self, Read, Write};
use std::net::{Ipv4Addr, TcpStream};
use std::path::Path;
use std::time::Duration;

const MONITOR_PORT: u16 = 55555;
const SMOKE_PORT: u16 = 55800;
const HELP: &str = "Usage:
  monitor qmon [COMMAND ...]
  monitor drive [type:TEXT | ret | key:KEY | sleep:SECONDS | shot:NAME ...]
  monitor smoke [PORT]

Connect to the local QEMU human monitor on port 55555 (smoke defaults to 55800).
Drive saves NAME.ppm and NAME.png. Smoke writes four PNGs in test_out and quits QEMU.";

struct Monitor<S = TcpStream> {
    stream: S,
    settle: Duration,
    sleep: fn(Duration),
}

impl Monitor {
    fn connect(port: u16, timeout_ms: u64, settle_ms: u64) -> Result<Self> {
        let stream = TcpStream::connect((Ipv4Addr::LOCALHOST, port))
            .with_context(|| format!("connecting to QEMU monitor at 127.0.0.1:{port}"))?;
        let timeout = Some(Duration::from_millis(timeout_ms));
        stream.set_read_timeout(timeout)?;
        stream.set_write_timeout(timeout)?;
        Ok(Self {
            stream,
            settle: Duration::from_millis(settle_ms),
            sleep: std::thread::sleep,
        })
    }
}

impl<S: Read + Write> Monitor<S> {
    // HMP leaves the socket open between replies. A quiet interval ends a reply.
    fn drain(&mut self) -> Result<Vec<u8>> {
        let mut reply = Vec::new();
        if let Err(err) = self.stream.read_to_end(&mut reply) {
            match err.kind() {
                io::ErrorKind::WouldBlock
                | io::ErrorKind::TimedOut
                | io::ErrorKind::ConnectionReset => {}
                _ => return Err(err.into()),
            }
        }
        Ok(reply)
    }

    fn command(&mut self, line: &str) -> Result<Vec<u8>> {
        self.stream.write_all(format!("{line}\n").as_bytes())?;
        (self.sleep)(self.settle);
        self.drain()
    }

    fn key(&mut self, key: &str) -> Result<()> {
        self.command(&format!("sendkey {key}"))?;
        Ok(())
    }

    fn dump(&mut self, path: &Path, wait_ms: u64) -> Result<()> {
        let name = path.to_str().context("invalid screenshot filename")?;
        ensure!(!name.contains(['\r', '\n']), "invalid screenshot filename");
        let arg = if name.contains([' ', '\t', '"']) {
            format!("\"{}\"", name.replace('\\', "\\\\").replace('"', "\\\""))
        } else {
            name.to_owned()
        };
        self.command(&format!("screendump {arg}"))?;
        (self.sleep)(Duration::from_millis(wait_ms));
        Ok(())
    }
}

fn token<'a>(data: &mut &'a [u8]) -> Result<&'a str> {
    loop {
        *data = data.trim_ascii_start();
        if !data.starts_with(b"#") {
            break;
        }
        let end = data
            .iter()
            .position(|&b| b == b'\n')
            .context("unfinished PPM comment")?;
        *data = &data[end + 1..];
    }
    let end = data
        .iter()
        .position(u8::is_ascii_whitespace)
        .context("missing PPM header field")?;
    let value = std::str::from_utf8(&data[..end])?;
    // Consume just the delimiter. The first pixel can itself start with whitespace.
    *data = data[end..]
        .strip_prefix(b"\r\n")
        .unwrap_or(&data[end + 1..]);
    Ok(value)
}

fn convert(ppm: &Path) -> Result<u64> {
    let bytes = fs::read(ppm).with_context(|| format!("reading {}", ppm.display()))?;
    let mut pixels = bytes.as_slice();
    ensure!(
        token(&mut pixels)? == "P6",
        "expected a binary PPM screenshot"
    );
    let width: u32 = token(&mut pixels)?.parse()?;
    let height: u32 = token(&mut pixels)?.parse()?;
    ensure!(token(&mut pixels)? == "255", "expected 8-bit RGB");
    ensure!(
        width > 0
            && height > 0
            && (width as usize)
                .checked_mul(height as usize)
                .and_then(|n| n.checked_mul(3))
                == Some(pixels.len()),
        "invalid PPM dimensions or payload"
    );

    let mut output = Vec::new();
    let mut encoder = png::Encoder::new(&mut output, width, height);
    encoder.set_color(png::ColorType::Rgb);
    encoder.set_depth(png::BitDepth::Eight);
    let mut writer = encoder.write_header()?;
    writer.write_image_data(pixels)?;
    writer.finish()?;
    fs::write(ppm.with_extension("png"), &output)?;
    Ok(output.len() as u64)
}

fn qmon(
    m: &mut Monitor<impl Read + Write>,
    commands: &[String],
    mut out: impl Write,
) -> Result<()> {
    m.command("")?;
    for command in commands {
        writeln!(out, "=== {command}")?;
        writeln!(out, "{}", String::from_utf8_lossy(&m.command(command)?))?;
    }
    Ok(())
}

fn drive(m: &mut Monitor<impl Read + Write>, actions: &[String]) -> Result<()> {
    m.drain()?;
    for action in actions {
        if let Some(text) = action.strip_prefix("type:") {
            for ch in text.chars() {
                match ch {
                    '.' => m.key("dot")?,
                    '/' => m.key("slash")?,
                    '-' => m.key("minus")?,
                    ' ' => m.key("spc")?,
                    '\\' => m.key("backslash")?,
                    c if c.is_alphanumeric() => m.key(&c.to_lowercase().to_string())?,
                    _ => {}
                }
                (m.sleep)(Duration::from_millis(30));
            }
        } else if action == "ret" {
            m.key("ret")?;
        } else if let Some(key) = action.strip_prefix("key:") {
            m.key(key)?;
        } else if let Some(seconds) = action.strip_prefix("sleep:") {
            (m.sleep)(Duration::try_from_secs_f64(seconds.parse()?)?);
        } else if let Some(name) = action.strip_prefix("shot:") {
            let ppm = format!("{name}.ppm");
            m.dump(Path::new(&ppm), 400)?;
            convert(Path::new(&ppm))?;
            println!("saved {name}.png");
        }
    }
    println!("done");
    Ok(())
}

fn smoke<S: Read + Write>(m: &mut Monitor<S>, out: &Path) -> Result<()> {
    let shot = |m: &mut Monitor<S>, name: &str| -> Result<()> {
        let ppm = out.join(format!("{name}.ppm"));
        m.dump(&ppm, 600)?;
        if ppm.is_file() {
            let size = convert(&ppm)?;
            fs::remove_file(ppm)?;
            println!("OK shot {name} {size} bytes");
        } else {
            println!("FAIL no ppm for {name}");
        }
        Ok(())
    };
    m.drain()?;
    println!("waiting for boot...");
    (m.sleep)(Duration::from_secs(16));
    shot(m, "smoke_login")?;
    for _ in 0..2 {
        for key in ["r", "o", "o", "t", "ret"] {
            m.key(key)?;
        }
    }
    (m.sleep)(Duration::from_secs(4));
    shot(m, "smoke_desktop")?;
    m.key("f12")?;
    (m.sleep)(Duration::from_millis(1500));
    shot(m, "smoke_shell")?;
    for key in ["h", "e", "l", "p", "ret"] {
        m.key(key)?;
    }
    (m.sleep)(Duration::from_secs(1));
    shot(m, "smoke_help")?;
    m.command("quit")?;
    println!("smoke done");
    Ok(())
}

fn main() -> Result<()> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    let Some((mode, args)) = args.split_first() else {
        bail!("{HELP}")
    };
    match mode.as_str() {
        "qmon" => qmon(
            &mut Monitor::connect(MONITOR_PORT, 2000, 600)?,
            args,
            io::stdout(),
        ),
        "drive" | "qemu-drive" => drive(&mut Monitor::connect(MONITOR_PORT, 1500, 250)?, args),
        "smoke" if args.len() <= 1 => {
            let port = args
                .first()
                .map(|p| p.parse())
                .transpose()?
                .unwrap_or(SMOKE_PORT);
            let out = Path::new(env!("CARGO_MANIFEST_DIR"))
                .ancestors()
                .nth(2)
                .unwrap()
                .join("test_out");
            fs::create_dir_all(&out)?;
            smoke(&mut Monitor::connect(port, 2000, 250)?, &out)
        }
        "--help" | "-h" => {
            println!("{HELP}");
            Ok(())
        }
        _ => bail!("{HELP}"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    // Replay HMP's greeting, line-oriented requests, replies and quiet intervals.
    struct Server {
        reply: Cursor<Vec<u8>>,
        commands: Vec<String>,
    }

    impl Read for Server {
        fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
            if self.reply.position() == self.reply.get_ref().len() as u64 {
                return Err(io::ErrorKind::TimedOut.into());
            }
            self.reply.read(buf)
        }
    }

    impl Write for Server {
        fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
            let line = std::str::from_utf8(bytes)
                .unwrap()
                .strip_suffix('\n')
                .unwrap();
            if let Some(path) = line.strip_prefix("screendump ") {
                let file = path.trim_matches('"').replace("\\\\", "\\");
                fs::write(file, b"P6\n# QEMU\n2 1\n255\n\x20\x0a\x00\xff\x04\x80")?;
            }
            self.commands.push(line.to_owned());
            self.reply.get_mut().extend_from_slice(b"reply\xff");
            Ok(bytes.len())
        }
        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    fn mock(action: impl FnOnce(&mut Monitor<Server>) -> Result<()>) -> Result<Vec<String>> {
        let mut m = Monitor {
            stream: Server {
                reply: Cursor::new(b"welcome\r\n".to_vec()),
                commands: Vec::new(),
            },
            settle: Duration::ZERO,
            sleep: |_| {},
        };
        action(&mut m)?;
        Ok(m.stream.commands)
    }

    #[test]
    fn raw_monitor_discards_greeting_and_prints_replies() -> Result<()> {
        let mut out = Vec::new();
        let commands = mock(|m| qmon(m, &["info status".into(), "info version".into()], &mut out))?;
        assert_eq!(commands, ["", "info status", "info version"]);
        assert_eq!(
            String::from_utf8(out)?,
            "=== info status\nreply�\n=== info version\nreply�\n"
        );
        Ok(())
    }

    #[test]
    fn drive_maps_keys_and_preserves_rgb_pixels_and_ppm() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let base = dir.path().join("shot 1");
        let commands = mock(|m| {
            drive(
                m,
                &[
                    "type:A9./- \\!".into(),
                    "ret".into(),
                    "sleep:0.5".into(),
                    "key:ctrl-c".into(),
                    format!("shot:{}", base.display()),
                ],
            )
        })?;
        assert_eq!(
            &commands[..9],
            [
                "sendkey a",
                "sendkey 9",
                "sendkey dot",
                "sendkey slash",
                "sendkey minus",
                "sendkey spc",
                "sendkey backslash",
                "sendkey ret",
                "sendkey ctrl-c",
            ]
        );
        assert!(commands[9].starts_with("screendump \""));
        assert!(base.with_extension("ppm").is_file());
        let png = fs::read(base.with_extension("png"))?;
        let mut reader = png::Decoder::new(Cursor::new(png)).read_info()?;
        let mut pixels = [0; 6];
        let info = reader.next_frame(&mut pixels)?;
        assert_eq!((info.width, info.height), (2, 1));
        assert_eq!(pixels, [32, 10, 0, 255, 4, 128]);
        Ok(())
    }

    #[test]
    fn smoke_login_desktop_shell_help_and_quit() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let commands = mock(|m| smoke(m, dir.path()))?;
        let login = [
            "sendkey r",
            "sendkey o",
            "sendkey o",
            "sendkey t",
            "sendkey ret",
        ];
        assert_eq!(&commands[1..6], login);
        assert_eq!(&commands[6..11], login);
        assert_eq!(commands[12], "sendkey f12");
        assert_eq!(
            &commands[14..19],
            [
                "sendkey h",
                "sendkey e",
                "sendkey l",
                "sendkey p",
                "sendkey ret"
            ]
        );
        assert_eq!(commands[20], "quit");
        for (index, name) in [(0, "login"), (11, "desktop"), (13, "shell"), (19, "help")] {
            assert!(commands[index].contains(&format!("smoke_{name}.ppm")));
            assert!(dir.path().join(format!("smoke_{name}.png")).is_file());
            assert!(!dir.path().join(format!("smoke_{name}.ppm")).exists());
        }
        Ok(())
    }

    #[test]
    fn truncated_ppm_does_not_replace_png() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let ppm = dir.path().join("bad.ppm");
        let png = ppm.with_extension("png");
        fs::write(&png, b"old image")?;
        fs::write(&ppm, b"P6\n1 1\n255\n\0")?;
        assert!(convert(&ppm).is_err());
        assert_eq!(fs::read(png)?, b"old image");
        Ok(())
    }
}
