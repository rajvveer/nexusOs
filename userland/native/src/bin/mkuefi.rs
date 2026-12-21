//! Generate NexusOS UEFI media with reproducible GPT identifiers, timestamps
//! and FAT allocation order. Each FAT cluster occupies exactly one sector.
use anyhow::{Context, Result, bail, ensure};
use std::fs::{self, File};
use std::io::{Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use uuid::{Uuid, uuid};

#[path = "../gpt.rs"]
mod gpt;
use gpt::{EFI_SYSTEM, ENTRIES, ENTRY_SIZE, Gpt, entry, protective_mbr};

const SECTOR: usize = 512;
const ESP_START: usize = 2048;
const NAMESPACE: Uuid = uuid!("6e657875-736f-532d-9165-666962756c64");
const HELP: &str = "Usage: mkuefi BOOTX64.EFI kernel.bin out.img [options]
  --cmdline TEXT     Set the ASCII kernel command line
  --kernel-sig FILE  Stage a detached KERNEL.SIG on the FAT32 partition
  --efiboot FILE     Also create a 4 MiB FAT16 El Torito boot image
  --size-mib N       Output size in MiB (default 64)
  --usb-esp LBA      Write the USB installer's raw FAT32 partition at this hidden-sector offset";

struct Options {
    loader: PathBuf,
    kernel: PathBuf,
    image: PathBuf,
    size_mib: usize,
    cmdline: String,
    kernel_sig: Option<PathBuf>,
    efiboot: Option<PathBuf>,
    usb_esp: Option<u32>,
}

fn parse(mut args: impl Iterator<Item = String>) -> Result<Options> {
    let mut files = Vec::new();
    let mut size_mib = 64;
    let mut cmdline = String::new();
    let mut kernel_sig = None;
    let mut efiboot = None;
    let mut usb_esp = None;
    while let Some(arg) = args.next() {
        if arg == "--" {
            files.extend(args);
            break;
        }
        if !arg.starts_with('-') {
            files.push(arg);
            continue;
        }
        let (flag, inline) = arg
            .split_once('=')
            .map_or((arg.as_str(), None), |(k, v)| (k, Some(v)));
        let mut value = || {
            inline
                .map(String::from)
                .or_else(|| args.next())
                .with_context(|| format!("missing value for {flag}"))
        };
        match flag {
            "--size-mib" => size_mib = value()?.parse().context("invalid --size-mib")?,
            "--cmdline" => cmdline = value()?,
            "--kernel-sig" => kernel_sig = Some(value()?.into()),
            "--efiboot" => efiboot = Some(value()?.into()),
            "--usb-esp" => usb_esp = Some(value()?.parse().context("invalid --usb-esp LBA")?),
            _ => bail!("unknown option {arg}\n{HELP}"),
        }
    }
    let [loader, kernel, image] = files.as_slice() else {
        bail!("{HELP}")
    };
    ensure!(cmdline.is_ascii(), "command line must be ASCII");
    if usb_esp.is_some() {
        ensure!(cmdline.len() < SECTOR, "USB command line too long");
        // The installer overwrites this file in place, including its final LF.
        cmdline = format!("{cmdline:<511}");
    }
    Ok(Options {
        loader: loader.into(),
        kernel: kernel.into(),
        image: image.into(),
        size_mib,
        cmdline,
        kernel_sig,
        efiboot,
        usb_esp,
    })
}

// Only materialize the populated prefix. The output file's remaining free
// sectors are zero-filled by set_len, including on larger --size-mib images.
struct Fat {
    bytes: Vec<u8>,
    reserved: usize,
    fat_sectors: usize,
    clusters: usize,
    fat32: bool,
    next: usize,
}

impl Fat {
    fn new(sectors: usize, hidden: Option<u32>) -> Result<Self> {
        let fat32 = hidden.is_some();
        let (reserved, root_sectors, width, label) = if fat32 {
            (32, 0, 4, b"NEXUS ESP  ")
        } else {
            (4, 32, 2, b"NEXUS EFI  ")
        };
        // Size both FAT copies from the initial data area (one sector per
        // table). Keep the resulting slack for compatibility with older media.
        let available = sectors
            .checked_sub(reserved + root_sectors)
            .context("volume too small")?;
        let fat_sectors = available
            .checked_mul(width)
            .context("volume too large")?
            .div_ceil(SECTOR);
        let clusters = available
            .checked_sub(2 * fat_sectors)
            .context("volume too small")?;
        let range = if fat32 {
            65525..0x0fff_fff5
        } else {
            4085..65525
        };
        ensure!(
            range.contains(&clusters),
            "{sectors} sectors give {clusters} clusters: wrong FAT type"
        );
        let mut volume = Self {
            bytes: vec![0; (sectors - clusters) * SECTOR],
            reserved,
            fat_sectors,
            clusters,
            fat32,
            next: 2,
        };
        let boot = &mut volume.bytes[..SECTOR];
        boot[..3].copy_from_slice(if fat32 {
            b"\xeb\x58\x90"
        } else {
            b"\xeb\x3c\x90"
        });
        boot[3..11].copy_from_slice(b"NEXUSOS ");
        boot[11..13].copy_from_slice(&(SECTOR as u16).to_le_bytes());
        boot[13] = 1;
        boot[14..16].copy_from_slice(&(reserved as u16).to_le_bytes());
        boot[16] = 2;
        boot[21] = 0xf8;
        boot[24..26].copy_from_slice(&63u16.to_le_bytes());
        boot[26..28].copy_from_slice(&255u16.to_le_bytes());
        let ext = if let Some(start) = hidden {
            boot[28..32].copy_from_slice(&start.to_le_bytes());
            boot[32..36].copy_from_slice(&(sectors as u32).to_le_bytes());
            boot[36..40].copy_from_slice(&(fat_sectors as u32).to_le_bytes());
            boot[44] = 2; // root cluster
            boot[48] = 1; // FSInfo
            boot[50] = 6; // backup boot
            64
        } else {
            boot[17..19].copy_from_slice(&512u16.to_le_bytes());
            boot[19..21].copy_from_slice(&u16::try_from(sectors)?.to_le_bytes());
            boot[22..24].copy_from_slice(&(fat_sectors as u16).to_le_bytes());
            36
        };
        boot[ext] = 0x80;
        boot[ext + 2] = 0x29;
        boot[ext + 3..ext + 7].copy_from_slice(&0x4e45_5855u32.to_le_bytes());
        boot[ext + 7..ext + 18].copy_from_slice(label);
        boot[ext + 18..ext + 26].copy_from_slice(if fat32 { b"FAT32   " } else { b"FAT16   " });
        boot[510..512].copy_from_slice(b"\x55\xaa");
        volume.set_link(0, 0x0fff_fff8);
        volume.set_link(1, 0x0fff_ffff);
        let root = if fat32 {
            volume.allocate(&[0; SECTOR])?
        } else {
            0
        };
        volume.record(root, 0, label, 0x08, 0, 0);
        Ok(volume)
    }

    fn set_link(&mut self, cluster: usize, value: u32) {
        let width = if self.fat32 { 4 } else { 2 };
        let at = self.reserved * SECTOR + cluster * width;
        self.bytes[at..at + width].copy_from_slice(&value.to_le_bytes()[..width]);
    }

    fn allocate(&mut self, data: &[u8]) -> Result<usize> {
        if data.is_empty() {
            return Ok(0);
        }
        let count = data.len().div_ceil(SECTOR);
        let first = self.next;
        ensure!(count <= self.clusters + 2 - first, "FAT volume full");
        self.next += count;
        for c in first..self.next {
            self.set_link(
                c,
                if c + 1 == self.next {
                    0x0fff_ffff
                } else {
                    (c + 1) as u32
                },
            );
        }
        self.bytes.extend_from_slice(data);
        self.bytes
            .resize(self.bytes.len().next_multiple_of(SECTOR), 0);
        Ok(first)
    }

    fn record(
        &mut self,
        dir: usize,
        index: usize,
        name: &[u8; 11],
        attr: u8,
        cluster: usize,
        size: u32,
    ) {
        let root = self.reserved + 2 * self.fat_sectors;
        let sector = if dir == 0 {
            root
        } else {
            root + if self.fat32 { 0 } else { 32 } + (dir - 2)
        };
        let start = sector * SECTOR + index * 32;
        let row = &mut self.bytes[start..start + 32];
        row[..11].copy_from_slice(name);
        row[11] = attr;
        for at in [16, 18, 24] {
            // fixed 2026-01-01
            row[at..at + 2].copy_from_slice(&(((2026 - 1980) << 9 | 33) as u16).to_le_bytes());
        }
        row[20..22].copy_from_slice(&((cluster >> 16) as u16).to_le_bytes());
        row[26..28].copy_from_slice(&(cluster as u16).to_le_bytes());
        row[28..32].copy_from_slice(&size.to_le_bytes());
    }

    fn mkdir(&mut self, parent: usize, index: usize, name: &[u8; 11]) -> Result<usize> {
        let cluster = self.allocate(&[0; SECTOR])?;
        self.record(parent, index, name, 0x10, cluster, 0);
        self.record(cluster, 0, b".          ", 0x10, cluster, 0);
        self.record(
            cluster,
            1,
            b"..         ",
            0x10,
            if parent == self.root() { 0 } else { parent },
            0,
        );
        Ok(cluster)
    }

    fn root(&self) -> usize {
        if self.fat32 { 2 } else { 0 }
    }

    fn put(&mut self, dir: usize, index: usize, name: &[u8; 11], data: &[u8]) -> Result<()> {
        let size = u32::try_from(data.len()).context("FAT file exceeds 4 GiB")?;
        let cluster = self.allocate(data)?;
        self.record(dir, index, name, 0x20, cluster, size);
        Ok(())
    }

    fn finish(mut self) -> Vec<u8> {
        if self.fat32 {
            let info = &mut self.bytes[SECTOR..2 * SECTOR];
            info[..4].copy_from_slice(&0x4161_5252u32.to_le_bytes());
            info[484..488].copy_from_slice(&0x6141_7272u32.to_le_bytes());
            info[488..492].copy_from_slice(&((self.clusters + 2 - self.next) as u32).to_le_bytes());
            info[492..496].copy_from_slice(&(self.next as u32).to_le_bytes());
            info[510..512].copy_from_slice(b"\x55\xaa");
            self.bytes.copy_within(..2 * SECTOR, 6 * SECTOR);
        }
        let second = (self.reserved + self.fat_sectors) * SECTOR;
        self.bytes
            .copy_within(self.reserved * SECTOR..second, second);
        self.bytes
    }
}

fn fill(
    mut fat: Fat,
    loader: &[u8],
    kernel: &[u8],
    cmdline: &str,
    signature: Option<&[u8]>,
) -> Result<Vec<u8>> {
    let root = fat.root();
    let efi = fat.mkdir(root, 1, b"EFI        ")?;
    let boot = fat.mkdir(efi, 2, b"BOOT       ")?;
    fat.put(boot, 2, b"BOOTX64 EFI", loader)?;
    let nexus = fat.mkdir(efi, 3, b"NEXUS      ")?;
    fat.put(nexus, 2, b"KERNEL  BIN", kernel)?;
    if let Some(sig) = signature {
        fat.put(nexus, 3, b"KERNEL  SIG", sig)?;
    }
    if !cmdline.is_empty() {
        fat.put(
            nexus,
            3 + usize::from(signature.is_some()),
            b"CMDLINE TXT",
            format!("{cmdline}\n").as_bytes(),
        )?;
    }
    fat.put(root, 2, b"STARTUP NSH", b"\\EFI\\BOOT\\BOOTX64.EFI\r\n")?;
    Ok(fat.finish())
}

fn write_gpt(file: &mut File, sectors: usize) -> Result<()> {
    let total = sectors as u64;
    let last = total - 34;
    let mut table = [[0; ENTRY_SIZE]; ENTRIES];
    entry(
        &mut table[0],
        EFI_SYSTEM,
        Uuid::new_v5(&NAMESPACE, b"esp"),
        ESP_START as u64,
        last,
        "EFI System Partition",
    );
    let table = table.as_flattened();
    let gpt = Gpt {
        disk: Uuid::new_v5(&NAMESPACE, b"disk"),
        first_usable: 34,
        last_usable: last,
        table_crc: crc32fast::hash(table),
    };
    let block = SECTOR as u64;
    file.write_all(&protective_mbr(block, total - 1))?;
    file.write_all(&gpt.header(block, 1, total - 1, 2))?;
    file.write_all(table)?;
    file.seek(SeekFrom::Start((total - 33) * block))?;
    file.write_all(table)?;
    file.write_all(&gpt.header(block, total - 1, 1, total - 33))?;
    file.seek(SeekFrom::Start((ESP_START * SECTOR) as u64))?;
    Ok(())
}

fn write_image(path: &Path, sectors: usize, prefix: &[u8], gpt: bool) -> Result<()> {
    let mut out = File::create(path).with_context(|| format!("creating {}", path.display()))?;
    out.set_len(sectors as u64 * SECTOR as u64)?;
    if gpt {
        write_gpt(&mut out, sectors)?;
    }
    out.write_all(prefix)?;
    Ok(())
}

fn run(opts: &Options) -> Result<()> {
    let read = |path: &Path| fs::read(path).with_context(|| format!("reading {}", path.display()));
    let loader = read(&opts.loader)?;
    ensure!(loader.starts_with(b"MZ"), "loader is not a PE image");
    let kernel = read(&opts.kernel)?;
    let signature = opts.kernel_sig.as_deref().map(read).transpose()?;
    let total = opts
        .size_mib
        .checked_mul((1 << 20) / SECTOR)
        .context("disk too large")?;
    let (sectors, hidden) = if let Some(lba) = opts.usb_esp {
        (total, lba)
    } else {
        (
            total
                .checked_sub(ESP_START + 33)
                .context("ESP does not fit the disk")?,
            ESP_START as u32,
        )
    };
    let esp = fill(
        Fat::new(sectors, Some(hidden))?,
        &loader,
        &kernel,
        &opts.cmdline,
        signature.as_deref(),
    )?;
    write_image(&opts.image, total, &esp, opts.usb_esp.is_none())?;
    if opts.usb_esp.is_none() {
        let suffix = if opts.cmdline.is_empty() {
            String::new()
        } else {
            format!(", cmdline \"{}\"", opts.cmdline)
        };
        println!(
            "[mkuefi] wrote {}: GPT, ESP FAT32 {} MiB at LBA {ESP_START}{suffix}",
            opts.image.display(),
            sectors / ((1 << 20) / SECTOR)
        );
    }
    if let Some(path) = &opts.efiboot {
        // Legacy El Torito media includes the cmdline but no detached signature.
        let boot = fill(Fat::new(8192, None)?, &loader, &kernel, &opts.cmdline, None)?;
        write_image(path, 8192, &boot, false)?;
        println!(
            "[mkuefi] wrote {}: FAT16 El Torito EFI image",
            path.display()
        );
    }
    Ok(())
}

fn main() -> Result<()> {
    if std::env::args()
        .skip(1)
        .take_while(|s| s != "--")
        .any(|arg| arg == "-h" || arg == "--help")
    {
        println!("{HELP}");
        return Ok(());
    }
    run(&parse(std::env::args().skip(1))?)
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};
    use std::fmt::Write as _;
    use tempfile::tempdir;

    fn digest(path: &Path) -> String {
        Sha256::digest(fs::read(path).unwrap())
            .iter()
            .fold(String::new(), |mut s, byte| {
                write!(s, "{byte:02x}").unwrap();
                s
            })
    }

    #[test]
    fn matches_signed_gpt_and_unsigned_el_torito_reference_images() -> Result<()> {
        let tmp = tempdir()?;
        let path = |name: &str| tmp.path().join(name);
        let options = Options {
            loader: path("loader"),
            kernel: path("kernel"),
            image: path("disk.img"),
            size_mib: 64,
            cmdline: "noioapic quiet".into(),
            kernel_sig: Some(path("kernel.sig")),
            efiboot: Some(path("efiboot.img")),
            usb_esp: None,
        };
        fs::write(&options.loader, b"MZloader")?;
        fs::write(&options.kernel, b"example")?;
        fs::write(path("kernel.sig"), b"signature")?;
        run(&options)?;
        // SHA-256 of the original 64 MiB GPT and 4 MiB El Torito outputs.
        assert_eq!(
            digest(&options.image),
            "66fcf32bb3676a77a9a66b733d65f31b8a00c2ec7d4936b5c0b6e571dbcf8fd6"
        );
        assert_eq!(
            digest(&path("efiboot.img")),
            "c88f23059ed116a9185b01567a86579c253714e6135dcb95fe1799e4f0d26f28"
        );
        Ok(())
    }

    #[test]
    fn usb_installer_has_one_sector_cmdline_and_mirrored_boot_records() -> Result<()> {
        let opts = parse(
            [
                "loader",
                "kernel",
                "esp",
                "--cmdline=quiet",
                "--usb-esp",
                "18432",
            ]
            .into_iter()
            .map(String::from),
        )?;
        let esp = fill(
            Fat::new(131072, opts.usb_esp)?,
            b"MZ",
            &[0x5a; 1537],
            &opts.cmdline,
            None,
        )?;
        assert_eq!(&esp[28..32], &18432u32.to_le_bytes());
        assert_eq!(&esp[..1024], &esp[3072..4096]);
        let lines: Vec<_> = esp
            .as_chunks::<512>()
            .0
            .iter()
            .filter(|s| s.starts_with(b"quiet"))
            .collect();
        assert_eq!(lines.len(), 1);
        assert!(lines[0][5..511].iter().all(|&b| b == b' '));
        assert_eq!(lines[0][511], b'\n');
        Ok(())
    }

    #[test]
    fn rejects_invalid_geometry_out_of_space_and_non_ascii_options() {
        assert!(Fat::new(1024, Some(2048)).is_err());
        assert!(Fat::new(131072, None).is_err());
        let mut fat = Fat::new(8192, None).unwrap();
        assert!(fat.allocate(&vec![0; 8192 * SECTOR]).is_err());
        assert!(
            parse(
                ["loader", "kernel", "out", "--cmdline=é"]
                    .into_iter()
                    .map(String::from)
            )
            .is_err()
        );
    }
}
