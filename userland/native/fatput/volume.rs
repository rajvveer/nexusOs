// FAT32 volumes inside a legacy NexusOS window, an MBR partition or a GPT disk.
use super::fat32;
use anyhow::{Context, Result, bail, ensure};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};

pub const LEGACY_END: u64 = 20480 * 512;
pub const DATA_START: u64 = 32768 * 512;
const SECTOR: u64 = 512;

pub fn word(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes(b[at..at + 2].try_into().unwrap())
}
pub fn dword(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn qword(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}
pub fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}
pub fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

fn read(file: &mut File, pos: u64, buf: &mut [u8]) -> Result<()> {
    file.seek(SeekFrom::Start(pos))?;
    file.read_exact(buf)?;
    Ok(())
}
fn write(file: &mut File, pos: u64, buf: &[u8]) -> Result<()> {
    file.seek(SeekFrom::Start(pos))?;
    file.write_all(buf)?;
    Ok(())
}
fn valid(b: &[u8]) -> bool {
    b[510..] == [0x55, 0xaa]
        && word(b, 11) == 512
        && b[13].is_power_of_two()
        && dword(b, 36) > 0
        && &b[82..87] == b"FAT32"
}

fn gpt(file: &mut File, size: u64) -> Result<(u64, u64)> {
    const TYPES: [[u8; 16]; 2] = [
        0x2c4f1b7d863a594e9c0d4e45585553f1_u128.to_be_bytes(),
        0xa2a0d0ebe5b9334487c068b6b72699c7_u128.to_be_bytes(),
    ];
    for sector in [512, 4096] {
        let mut h = [0; 92];
        read(file, sector, &mut h)?;
        if &h[..8] != b"EFI PART" {
            continue;
        }
        let lba = qword(&h, 72);
        let count = u64::from(dword(&h, 80));
        let stride = u64::from(dword(&h, 84));
        ensure!(
            lba <= size / sector && stride >= 128 && count <= (size - lba * sector) / stride,
            "invalid GPT table"
        );
        for i in 0..count {
            let mut e = [0; 48];
            read(file, lba * sector + i * stride, &mut e)?;
            if TYPES.iter().any(|ty| ty == &e[..16]) {
                let (start, last) = (qword(&e, 32), qword(&e, 40));
                ensure!(
                    start >= qword(&h, 40)
                        && start > 1
                        && start <= last
                        && last <= qword(&h, 48)
                        && last < size / sector,
                    "invalid GPT range"
                );
                return Ok((start * sector, (last - start + 1) * sector));
            }
        }
    }
    bail!("no supported GPT partition")
}

// Only used on a known-empty legacy window or a newly created partition.
pub fn format_empty(file: &mut File, base: u64, total: u32) -> Result<()> {
    let mut spc = if total > 16 * 1024 * 1024 { 64 } else { 8 };
    while base != 0 && spc > 1 && (total - 4096) / spc < 65525 {
        spc /= 2;
    }
    let stride = ((total - 32) / spc).div_ceil(128);
    let mut b = [0; 512];
    b[..11].copy_from_slice(b"\xeb\x58\x90NEXUSOS ");
    put16(&mut b, 11, 512);
    b[13] = spc as u8;
    put16(&mut b, 14, 32);
    b[16] = 2;
    b[21] = 0xf8;
    put16(&mut b, 24, 63);
    put16(&mut b, 26, 16);
    put32(&mut b, 28, (base / SECTOR) as u32);
    put32(&mut b, 32, total);
    put32(&mut b, 36, stride);
    put32(&mut b, 44, 2);
    put16(&mut b, 48, 1);
    put16(&mut b, 50, 6);
    b[64] = 0x80;
    b[66] = 0x29;
    put32(&mut b, 67, 0x4e585553);
    b[71..90].copy_from_slice(b"NEXUSOS    FAT32   ");
    b[510..].copy_from_slice(&[0x55, 0xaa]);
    write(file, base, &b)?;
    write(file, base + 6 * SECTOR, &b)?;
    let mut info = [0; 512];
    put32(&mut info, 0, 0x41615252);
    put32(&mut info, 484, 0x61417272);
    info[488..496].fill(0xff);
    info[510..].copy_from_slice(&[0x55, 0xaa]);
    write(file, base + SECTOR, &info)?;
    for sector in [32, 32 + stride] {
        write(
            file,
            base + u64::from(sector) * SECTOR,
            b"\xf8\xff\xff\x0f\xff\xff\xff\x0f\xff\xff\xff\x0f",
        )?;
    }
    write(
        file,
        base + u64::from(32 + 2 * stride) * SECTOR,
        b"NEXUSOS    \x08",
    )
}

pub struct Volume<'a> {
    file: &'a mut File,
    data: u64,
    fat_start: u64,
    info: Option<u64>,
    stride: u64,
    copies: u8,
    fat: Vec<u8>,
    next: usize,
    pub root: u32,
    pub cluster_size: usize,
    pub is_gpt: bool,
    pub base: u64,
    pub total: u64,
}

impl<'a> Volume<'a> {
    pub fn open(file: &'a mut File, create: bool) -> Result<Self> {
        let size = file.metadata()?.len();
        ensure!(
            size >= LEGACY_END,
            "disk smaller than the legacy FAT window"
        );
        let mut b = [0; 512];
        read(file, 0, &mut b)?;
        let (mut base, mut limit) = (0, LEGACY_END);
        let mut is_gpt = false;
        if !valid(&b) && b[510..] == [0x55, 0xaa] {
            for e in b[446..510].as_chunks::<16>().0 {
                let first = u64::from(dword(e, 8)) * SECTOR;
                let length = u64::from(dword(e, 12)) * SECTOR;
                if matches!(e[4], 0x0b | 0x0c) && first >= DATA_START && length > 0 {
                    ensure!(first + length <= size, "FAT partition extends beyond disk");
                    (base, limit) = (first, length);
                    break;
                }
                if e[4] == 0xee {
                    (base, limit) = gpt(file, size)?;
                    is_gpt = true;
                    break;
                }
            }
            read(file, base, &mut b)?;
        }
        if !valid(&b) {
            ensure!(create && base == 0, "no valid FAT32 volume");
            let mut buf = [0; 65536];
            for i in 0..LEGACY_END / buf.len() as u64 {
                read(file, i * buf.len() as u64, &mut buf)?;
                ensure!(
                    buf.iter().all(|&x| x == 0),
                    "refusing to format a nonempty FAT window"
                );
            }
            format_empty(file, 0, 20480)?;
            read(file, 0, &mut b)?;
        }
        let rsv = u64::from(word(&b, 14));
        let copies = b[16];
        let stride = u64::from(dword(&b, 36));
        let total = u64::from(dword(&b, 32));
        let data = rsv + u64::from(copies) * stride;
        let root = dword(&b, 44);
        ensure!(
            matches!(copies, 1 | 2) && rsv >= 2 && data < total && total * SECTOR <= limit,
            "invalid FAT32 geometry"
        );
        let n = (total - data) / u64::from(b[13]);
        ensure!(
            n + 2 <= u64::from(fat32::BAD)
                && (2..n + 2).contains(&u64::from(root))
                && (n + 2) * 4 <= stride * SECTOR,
            "invalid FAT or root cluster"
        );
        let info_sector = u64::from(word(&b, 48));
        let info = (1..rsv)
            .contains(&info_sector)
            .then_some(base + info_sector * SECTOR);
        let fat_start = base + rsv * SECTOR;
        let mut fat = vec![0; n as usize * 4];
        read(file, fat_start + 8, &mut fat)?;
        Ok(Self {
            file,
            data: base + data * SECTOR,
            fat_start,
            info,
            stride: stride * SECTOR,
            copies,
            fat,
            next: 2,
            root,
            cluster_size: usize::from(b[13]) * 512,
            is_gpt,
            base,
            total: total * SECTOR,
        })
    }

    pub fn flush(&mut self) -> Result<()> {
        for k in 0..self.copies {
            write(
                self.file,
                self.fat_start + u64::from(k) * self.stride + 8,
                &self.fat,
            )?;
        }
        // Preserve the unknown-count sentinel on volumes that do not track
        // free space. Update only a valid FSInfo sector in the reserved area.
        if let Some(pos) = self.info {
            let mut sector = [0; 512];
            read(self.file, pos, &mut sector)?;
            if dword(&sector, 0) == 0x4161_5252
                && dword(&sector, 484) == 0x6141_7272
                && sector[510..] == [0x55, 0xaa]
                && dword(&sector, 488) != u32::MAX
            {
                let free = self.free_count() as u32;
                write(self.file, pos + 488, &free.to_le_bytes())?;
            }
        }
        Ok(())
    }

    pub fn free_count(&self) -> usize {
        self.fat
            .as_chunks::<4>()
            .0
            .iter()
            .filter(|e| fat32::entry(e) == 0)
            .count()
    }

    pub fn chain(&self, start: u32) -> Result<Vec<u32>> {
        let table = self.fat.as_chunks::<4>().0;
        let mut short = [0; 64];
        let n = fat32::walk(table, start, &mut short).context("invalid or cyclic FAT chain")?;
        ensure!(n != 0, "missing FAT chain");
        if n <= short.len() {
            return Ok(short[..n].to_vec());
        }
        let mut out = vec![0; n];
        fat32::walk(table, start, &mut out).context("invalid FAT chain")?;
        Ok(out)
    }

    pub fn reserve(&mut self, n: usize) -> Result<Vec<u32>> {
        ensure!(
            n <= self.fat.len() / 4,
            super::CommandError(format!("FAT32 volume full ({n} clusters needed)"))
        );
        let mut out = vec![0; n];
        ensure!(
            fat32::allocate(self.fat.as_chunks_mut::<4>().0, self.next, &mut out),
            super::CommandError(format!("FAT32 volume full ({n} clusters needed)"))
        );
        if let Some(last) = out.last() {
            self.next = *last as usize + 1;
        }
        Ok(out)
    }

    fn set(&mut self, c: u32, next: u32) {
        let at = (c as usize - 2) * 4;
        let high = dword(&self.fat, at) & 0xf0000000;
        put32(&mut self.fat, at, high | next);
    }

    pub fn free(&mut self, head: u32) -> Result<()> {
        if head != 0 {
            for c in self.chain(head)? {
                self.set(c, 0);
                self.next = self.next.min(c as usize);
            }
        }
        Ok(())
    }

    pub fn new_dir_cluster(&mut self, after: Option<u32>) -> Result<u32> {
        let c = self.reserve(1)?[0];
        self.write_at(c, 0, &vec![0; self.cluster_size])?;
        if let Some(prev) = after {
            self.set(prev, c)
        }
        Ok(c)
    }

    pub fn read_cluster(&mut self, c: u32) -> Result<Vec<u8>> {
        let pos = self.offset(c, 0, self.cluster_size)?;
        let mut data = vec![0; self.cluster_size];
        read(self.file, pos, &mut data)?;
        Ok(data)
    }

    fn offset(&self, c: u32, off: usize, len: usize) -> Result<u64> {
        let at = (c as usize).checked_sub(2).context("invalid cluster")?;
        let size = self.cluster_size;
        ensure!(
            at < self.fat.len() / 4 && off < size && len <= (self.fat.len() / 4 - at) * size - off,
            "write outside the FAT32 partition"
        );
        Ok(self.data + (at * size + off) as u64)
    }

    pub fn write_at(&mut self, c: u32, off: usize, data: &[u8]) -> Result<()> {
        let pos = self.offset(c, off, data.len())?;
        write(self.file, pos, data)
    }
}
