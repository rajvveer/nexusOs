//! Generate the /proc/kallsyms blob from the first x86-64 kernel link.
//! The final link inserts this page-aligned blob immediately before .bss.
use anyhow::{Context, Result, ensure};
use std::{env, fs, path::Path};

const PAGE: usize = 4096;
const USAGE: &str = "usage: gen-kallsyms <kernel.elf> <kallsyms.bin> [--local-data]";

// ELF64 little-endian fields. Callers validate the minimum header or record
// length before accessing fields at fixed offsets.
fn field<const N: usize>(record: &[u8], offset: usize) -> [u8; N] {
    record[offset..offset + N].try_into().unwrap()
}

fn section_data<'a>(elf: &'a [u8], section: &[u8]) -> Result<&'a [u8]> {
    let offset = usize::try_from(u64::from_le_bytes(field(section, 24)))?;
    let size = usize::try_from(u64::from_le_bytes(field(section, 32)))?;
    elf.get(offset..)
        .and_then(|data| data.get(..size))
        .context("ELF section outside input")
}

fn generate(elf: &[u8], local_data: bool) -> Result<(Vec<u8>, u64)> {
    ensure!(
        elf.len() >= 64 && elf.starts_with(b"\x7fELF\x02\x01"),
        "expected a little-endian ELF64 file"
    );
    let offset = usize::try_from(u64::from_le_bytes(field(elf, 40)))?;
    let stride = u16::from_le_bytes(field(elf, 58)) as usize;
    let count = u16::from_le_bytes(field(elf, 60)) as usize;
    ensure!(stride >= 64, "invalid ELF section header size");
    let mut headers = elf
        .get(offset..)
        .and_then(|data| data.get(..count * stride))
        .context("truncated ELF section headers")?
        .chunks_exact(stride);
    let symbols = headers
        .clone()
        .find(|header| u32::from_le_bytes(field(header, 4)) == 2) // SHT_SYMTAB
        .context("gen_kallsyms: kernel.elf has no symbol table")?;
    let link = u32::from_le_bytes(field(symbols, 40)) as usize;
    let strings = headers
        .nth(link)
        .context("invalid ELF string table index")?;
    ensure!(
        u32::from_le_bytes(field(strings, 4)) == 3,
        "expected SHT_STRTAB"
    );
    let names = section_data(elf, strings)?;
    let stride = usize::try_from(u64::from_le_bytes(field(symbols, 56)))?;
    let table = section_data(elf, symbols)?;
    ensure!(
        stride >= 24 && table.len().is_multiple_of(stride),
        "invalid ELF symbol table size"
    );

    let mut bss_start = None;
    let mut entries = Vec::new();
    let mut size = 4usize; // u32 symbol count
    for symbol in table.chunks_exact(stride) {
        let offset = u32::from_le_bytes(field(symbol, 0)) as usize;
        if offset == 0 {
            continue;
        }
        let tail = names
            .get(offset..)
            .context("invalid ELF symbol name offset")?;
        let end = tail
            .iter()
            .position(|&b| b == 0)
            .context("unterminated ELF symbol name")?;
        let name = &tail[..end];
        let value = u64::from_le_bytes(field(symbol, 8));
        if name == b"__bss_start" && bss_start.is_none() {
            bss_start = Some(value);
        }
        if name.is_empty() || name.len() > 255 || u16::from_le_bytes(field(symbol, 6)) == 0 {
            continue;
        }
        // Local data objects are left out to keep the kernel small; the debug kernel
        // names its static locks (lockdep) and takes them (--local-data).
        let kind = match (symbol[4] & 15, symbol[4] >> 4) {
            (1, 1..) => b'D', // global or weak STT_OBJECT
            (1, 0) if local_data => b'd',
            (2, 0) => b't',   // local STT_FUNC
            (2, _) => b'T',
            _ => continue,
        };
        entries.push((value, kind, name));
        size = size
            .checked_add(10 + name.len())
            .context("symbol blob too large")?;
    }

    let padded = size
        .checked_next_multiple_of(PAGE)
        .context("symbol blob too large")?;
    let bss = bss_start.unwrap_or(0);
    // The fixup is monotone. Stable sorting preserves input order for aliases.
    entries.sort_by_key(|e| e.0);
    let mut blob = Vec::with_capacity(padded);
    blob.extend_from_slice(&u32::try_from(entries.len())?.to_le_bytes());
    for (mut addr, kind, name) in entries {
        if bss != 0 && addr >= bss {
            addr = addr
                .checked_add(padded as u64)
                .context("symbol address overflow")?;
        }
        blob.extend_from_slice(&addr.to_le_bytes());
        blob.extend_from_slice(&[kind, name.len() as u8]);
        blob.extend_from_slice(name);
    }
    blob.resize(padded, 0);
    Ok((blob, bss))
}

fn main() -> Result<()> {
    let mut args = env::args_os().skip(1);
    let input = args.next().context(USAGE)?;
    if input == "--help" || input == "-h" {
        println!("{USAGE}");
        return Ok(());
    }
    let output = args.next().context(USAGE)?;
    let local_data = match args.next() {
        None => false,
        Some(flag) => {
            ensure!(flag == "--local-data" && args.next().is_none(), USAGE);
            true
        }
    };
    let elf =
        fs::read(&input).with_context(|| format!("reading {}", Path::new(&input).display()))?;
    let (blob, bss) = generate(&elf, local_data)?;
    fs::write(&output, &blob)
        .with_context(|| format!("writing {}", Path::new(&output).display()))?;
    let count = u32::from_le_bytes(field(&blob, 0));
    let size = blob.len();
    println!("[kallsyms] {count} symbols, {size} bytes (bss fixup +{size} from {bss:#x})");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    // Minimal ELF header, three section headers, symbol records and strings.
    fn fixture(records: &[(&[u8], u8, u16, u64)]) -> Vec<u8> {
        let mut elf = vec![0; 256];
        elf[..6].copy_from_slice(b"\x7fELF\x02\x01");
        elf[40..48].copy_from_slice(&64u64.to_le_bytes());
        elf[58..60].copy_from_slice(&64u16.to_le_bytes());
        elf[60..62].copy_from_slice(&3u16.to_le_bytes());

        let size = 24 * records.len() as u64;
        let sym = &mut elf[128..192];
        sym[4] = 2;
        sym[24..32].copy_from_slice(&256u64.to_le_bytes());
        sym[32..40].copy_from_slice(&size.to_le_bytes());
        sym[40] = 2;
        sym[56] = 24;
        let mut names = vec![0];
        for &(name, info, section, addr) in records {
            elf.extend_from_slice(&(names.len() as u32).to_le_bytes());
            elf.extend_from_slice(&[info, 0]);
            elf.extend_from_slice(&section.to_le_bytes());
            elf.extend_from_slice(&addr.to_le_bytes());
            elf.extend_from_slice(&[0; 8]);
            names.extend_from_slice(name);
            names.push(0);
        }
        let strings = &mut elf[192..256];
        strings[4] = 3;
        strings[24..32].copy_from_slice(&(256 + size).to_le_bytes());
        strings[32..40].copy_from_slice(&(names.len() as u64).to_le_bytes());
        elf.extend(names);
        elf
    }

    #[test]
    fn filters_sorts_and_relocates_bss_while_preserving_aliases() {
        let elf = fixture(&[
            (b"data", 0x11, 1, 0x8000),
            (b"private", 0x01, 1, 0x100),
            (b"undef", 0x12, 0, 0),
            (b"__bss_start", 0x10, 1, 0x8000),
            (b"local", 0x02, 1, 0x400),
            (b"weak", 0x22, 1, 0x400),
            (b"", 0x12, 1, 0x100),
            (&[b'x'; 256], 0x12, 1, 0x200),
        ]);
        let (blob, bss) = generate(&elf, false).unwrap();
        assert_eq!(bss, 0x8000);
        let mut expected = 3u32.to_le_bytes().to_vec();
        expected.extend(0x400u64.to_le_bytes());
        expected.extend(b"t\x05local");
        expected.extend(0x400u64.to_le_bytes());
        expected.extend(b"T\x04weak");
        expected.extend(0x9000u64.to_le_bytes());
        expected.extend(b"D\x04data");
        expected.resize(4096, 0);
        assert_eq!(blob, expected);
        // The debug kernel's table has the static variables too.
        let (blob, _) = generate(&elf, true).unwrap();
        assert_eq!(blob[..4], 4u32.to_le_bytes());
        assert_eq!(blob[4..12], 0x100u64.to_le_bytes());
        assert_eq!(blob[12..21], *b"d\x07private");
    }

    #[test]
    fn keeps_raw_names_and_addresses_without_bss() {
        let elf = fixture(&[(&[0xff; 255][..], 0x12, 1, 0x100); 16]);
        let (blob, bss) = generate(&elf, false).unwrap();
        assert_eq!((bss, blob.len()), (0, 8192));
        assert_eq!(&blob[4..12], &0x100u64.to_le_bytes());
        assert_eq!(&blob[12..14], &[b'T', 255]);
        assert_eq!(&blob[14..269], &[0xff; 255]);
    }

    #[test]
    fn rejects_truncation_invalid_tables_and_overflow() {
        let elf = fixture(&[
            (b"__bss_start", 0x10, 1, 1),
            (b"overflow", 0x11, 1, u64::MAX),
        ]);
        assert!(generate(&elf, false).unwrap_err().to_string().contains("overflow"));
        let mut elf = fixture(&[(b"test", 0x12, 1, 0x100)]);
        assert!(generate(&elf, false).is_ok());
        for i in 0..elf.len() {
            assert!(generate(&elf[..i], false).is_err());
        }
        elf[168] = 3; // out-of-range string table index
        assert!(generate(&elf, false).is_err());
        elf[168] = 2;
        elf[184] = 0; // zero symbol stride
        assert!(generate(&elf, false).is_err());
        elf[132] = 0; // no SHT_SYMTAB
        assert!(
            generate(&elf, false)
                .unwrap_err()
                .to_string()
                .contains("no symbol table")
        );
    }
}
