//! Minimal NexusOS ISO9660 writer with El Torito BIOS and optional UEFI boot.
use anyhow::{Context, Result, ensure};
use std::fs::File;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use tempfile::NamedTempFile;

const SECTOR: usize = 2048;
const ROOT: u32 = 19;
const CATALOG: u32 = 20;
const BOOT: u32 = 21;

fn media_type(bytes: u32) -> u8 {
    match bytes / 512 {
        ..=2880 => 2,     // 1.44 MB floppy
        2881..=5760 => 3, // 2.88 MB floppy
        _ => 0,           // no emulation
    }
}

// ISO9660 stores each number twice, little-endian followed by big-endian.
fn both32(value: u32) -> [u8; 8] {
    let mut bytes = [0; 8];
    bytes[..4].copy_from_slice(&value.to_le_bytes());
    bytes[4..].copy_from_slice(&value.to_be_bytes());
    bytes
}

fn both16(value: u16) -> [u8; 4] {
    let [lo, hi] = value.to_le_bytes();
    [lo, hi, hi, lo]
}

fn record(lba: u32, length: u32, flags: u8, name: &[u8]) -> Vec<u8> {
    let size = (33 + name.len()).next_multiple_of(2);
    let mut rec = vec![0; size];
    rec[0] = size as u8;
    rec[2..10].copy_from_slice(&both32(lba));
    rec[10..18].copy_from_slice(&both32(length));
    rec[25] = flags;
    rec[28..32].copy_from_slice(&both16(1));
    rec[32] = name.len() as u8;
    rec[33..33 + name.len()].copy_from_slice(name);
    rec
}

fn field(dest: &mut [u8], text: &[u8]) {
    dest.fill(b' ');
    dest[..text.len()].copy_from_slice(text);
}

fn header(boot: u32, efi: u32) -> Vec<[u8; SECTOR]> {
    let efi_lba = BOOT + boot.div_ceil(SECTOR as u32);
    let sectors = efi_lba + efi.div_ceil(SECTOR as u32);
    let mut image = vec![[0; SECTOR]; BOOT as usize];
    let root = record(ROOT, SECTOR as u32, 2, &[0]);

    let pvd = &mut image[16];
    pvd[..7].copy_from_slice(b"\x01CD001\x01");
    field(&mut pvd[8..40], b"");
    field(&mut pvd[40..72], b"NEXUSOS");
    pvd[80..88].copy_from_slice(&both32(sectors));
    pvd[120..124].copy_from_slice(&both16(1));
    pvd[124..128].copy_from_slice(&both16(1));
    pvd[128..132].copy_from_slice(&both16(SECTOR as u16));
    pvd[156..190].copy_from_slice(&root);
    field(&mut pvd[318..446], b"NEXUSOS");
    // Preserve the existing preparer ID for byte-identical release images.
    field(&mut pvd[446..574], b"MKISO.PY");
    pvd[881] = 1;

    image[17][..30].copy_from_slice(b"\x00CD001\x01EL TORITO SPECIFICATION");
    image[17][0x47..0x4b].copy_from_slice(&CATALOG.to_le_bytes());
    image[18][..7].copy_from_slice(b"\xffCD001\x01");

    let mut directory = root;
    directory.extend(record(ROOT, SECTOR as u32, 2, &[1]));
    directory.extend(record(BOOT, boot, 0, b"BOOT.IMG;1"));
    if efi != 0 {
        directory.extend(record(efi_lba, efi, 0, b"EFIBOOT.IMG;1"));
    }
    image[ROOT as usize][..directory.len()].copy_from_slice(&directory);

    // The 16 little-endian words in the validation entry must sum to zero.
    let cat = &mut image[CATALOG as usize];
    cat[0] = 1;
    cat[30..32].copy_from_slice(&[0x55, 0xaa]);
    let checksum = (1u16 + 0xaa55).wrapping_neg();
    cat[28..30].copy_from_slice(&checksum.to_le_bytes());
    cat[32] = 0x88;
    cat[33] = media_type(boot);
    cat[38..40].copy_from_slice(&1u16.to_le_bytes());
    cat[40..44].copy_from_slice(&BOOT.to_le_bytes());
    if efi != 0 {
        // Final section, platform EF, one bootable no-emulation entry.
        cat[64..72].copy_from_slice(b"\x91\xef\x01\x00UEFI");
        cat[96] = 0x88;
        let count = u16::try_from(efi.div_ceil(512)).unwrap_or(u16::MAX);
        cat[102..104].copy_from_slice(&count.to_le_bytes());
        cat[104..108].copy_from_slice(&efi_lba.to_le_bytes());
    }
    image
}

fn open_image(path: &Path) -> Result<(File, u32)> {
    let file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
    let size = file
        .metadata()?
        .len()
        .try_into()
        .context("image exceeds ISO9660 file size limit")?;
    Ok((file, size))
}

fn append(out: &mut File, (mut src, size): (File, u32)) -> Result<()> {
    ensure!(
        io::copy(&mut src, out)? == u64::from(size),
        "image size changed while copying"
    );
    let padding = (SECTOR - size as usize % SECTOR) % SECTOR;
    out.write_all(&[0; SECTOR][..padding])?;
    Ok(())
}

fn make_iso(boot: &Path, dest: &Path, efi: Option<&Path>) -> Result<()> {
    let bios = open_image(boot)?;
    let optional = efi.map(open_image).transpose()?;
    let boot_bytes = bios.1;
    let efi_bytes = optional.as_ref().map_or(0, |img| img.1);
    let mut iso = NamedTempFile::new_in(dest.parent().context("invalid ISO path")?)?;
    iso.write_all(header(boot_bytes, efi_bytes).as_flattened())?;
    append(iso.as_file_mut(), bios)?;
    if let Some(image) = optional {
        append(iso.as_file_mut(), image)?;
    }
    let size = iso.as_file().metadata()?.len();
    iso.persist(dest)
        .with_context(|| format!("writing {}", dest.display()))?;

    print!(
        "[mkiso] wrote {}: {size} bytes ({} x 2048), El Torito media 0x{:02X}, boot image {} ({boot_bytes} bytes)",
        dest.display(),
        size / SECTOR as u64,
        media_type(boot_bytes),
        boot.display()
    );
    if let Some(path) = efi.filter(|_| efi_bytes != 0) {
        print!(", UEFI image {} ({efi_bytes} bytes)", path.display());
    }
    println!();
    Ok(())
}

fn main() -> Result<()> {
    let mut args = std::env::args_os().skip(1).map(PathBuf::from);
    let boot = args.next().unwrap_or_else(|| "nexus.img".into());
    let dest = args.next().unwrap_or_else(|| "nexus.iso".into());
    let efi = args.next();
    ensure!(
        args.next().is_none(),
        "usage: mkiso [boot_image] [output.iso] [efi_image]"
    );
    ensure!(
        boot.exists(),
        "[mkiso] boot image not found: {}",
        boot.display()
    );
    make_iso(&boot, &dest, efi.as_deref())
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};
    use std::fs;

    #[test]
    fn bios_and_dual_boot_images_match_original_bytes() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let boot = dir.path().join("boot.img");
        let efi = dir.path().join("efi.img");
        let dest = dir.path().join("test disk.iso");
        fs::write(&boot, [1, 2, 3])?;
        fs::write(&efi, b"efi")?;

        // Digests of complete images produced by the previous generator.
        for (image, expected) in [
            (
                None,
                "bafdf5fef3680629d85788a309cbdca067007186c7fb75e87da9d2a9038a8e9f",
            ),
            (
                Some(efi.as_path()),
                "286f5227105dbf71b4525ea0aaf1f4e00ea5e6c7b56dfb40760b77d054750e3f",
            ),
        ] {
            make_iso(&boot, &dest, image)?;
            let data = fs::read(&dest)?;
            let digest = Sha256::digest(&data);
            for (i, byte) in digest.iter().enumerate() {
                assert_eq!(*byte, u8::from_str_radix(&expected[2 * i..2 * i + 2], 16)?);
            }
        }
        Ok(())
    }

    #[test]
    fn catalog_uses_2048_byte_addresses_and_512_byte_load_counts() {
        let iso = header(2_949_120, 4_194_304);
        let lba = u32::from_le_bytes(iso[17][0x47..0x4b].try_into().unwrap());
        let cat = &iso[lba as usize];
        let sum = cat[..32].as_chunks::<2>().0.iter().fold(0u16, |sum, pair| {
            sum.wrapping_add(u16::from_le_bytes([pair[0], pair[1]]))
        });
        assert_eq!(sum, 0);
        assert_eq!(&cat[32..34], &[0x88, 3]);
        assert_eq!(&cat[64..68], &[0x91, 0xef, 1, 0]);
        assert_eq!(&cat[96..98], &[0x88, 0]);
        assert_eq!(&cat[102..104], &8192u16.to_le_bytes());
        assert_eq!(&cat[104..108], &1461u32.to_le_bytes());
        let large = header(2_949_632, 33_554_432);
        assert_eq!(large[20][33], 0);
        assert_eq!(&large[20][102..104], &[0xff, 0xff]);
    }

    #[test]
    fn missing_efi_input_leaves_existing_iso_intact() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let boot = dir.path().join("boot.img");
        let dest = dir.path().join("nexus.iso");
        fs::write(&boot, [0; SECTOR])?;
        fs::write(&dest, b"keep")?;
        assert!(make_iso(&boot, &dest, Some(&dir.path().join("missing"))).is_err());
        assert_eq!(fs::read(dest)?, b"keep");
        Ok(())
    }
}
