use super::volume::{Volume, dword, put16, put32, word};
use anyhow::{Result, bail, ensure};
use chrono::{Datelike, Local, Timelike};
use std::collections::HashSet;

type Slot = (u32, usize);
const LFN: u8 = 15;
const UNITS: [usize; 13] = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30];

pub struct Entry {
    pub name: String,
    raw: [u8; 32],
    alias: [u8; 11],
    pub dir: bool,
    pub first: u32,
    pub size: u32,
    slot: Slot,
    long_slots: Vec<Slot>,
}

fn short_name(raw: &[u8]) -> String {
    let part = |bytes: &[u8]| {
        bytes
            .iter()
            .copied()
            .map(char::from)
            .collect::<String>()
            .trim_end()
            .to_string()
    };
    let mut name = part(&raw[..8]);
    let ext = part(&raw[8..11]);
    if !ext.is_empty() {
        name.push('.');
        name.push_str(&ext)
    }
    name
}
fn checksum(alias: &[u8]) -> u8 {
    alias
        .iter()
        .fold(0u8, |sum, &b| sum.rotate_right(1).wrapping_add(b))
}

#[derive(Default)]
struct LongName {
    slots: Vec<Slot>,
    units: Vec<u16>,
    next: usize,
    sum: u8,
}

impl LongName {
    fn add(&mut self, e: &[u8], slot: Slot) {
        let order = usize::from(e[0] & 31);
        if e[0] & 64 != 0 && (1..=20).contains(&order) {
            *self = Self {
                slots: Vec::new(),
                units: vec![0; order * 13],
                next: order,
                sum: e[13],
            };
        }
        if order == 0 || order != self.next || self.sum != e[13] || e[12] != 0 || word(e, 26) != 0 {
            *self = Self::default();
            return;
        }
        self.next -= 1;
        for (i, pos) in UNITS.iter().enumerate() {
            self.units[self.next * 13 + i] = word(e, *pos);
        }
        self.slots.push(slot);
    }

    fn finish(self, alias: &[u8]) -> (String, Vec<Slot>) {
        if self.next == 0 && !self.units.is_empty() && self.sum == checksum(alias) {
            let len = self
                .units
                .iter()
                .position(|&c| c == 0 || c == 0xffff)
                .unwrap_or(self.units.len());
            if let Ok(name) = String::from_utf16(&self.units[..len]) {
                return (name, self.slots);
            }
        }
        (short_name(alias), Vec::new())
    }
}

fn alias_for(name: &str, existing: &[Entry]) -> Result<[u8; 11]> {
    ensure!(
        !name.is_empty()
            && !name.ends_with(['.', ' '])
            && name.len() <= 255
            && !name.chars().any(|c| c < ' ' || r#""*/:<>?\|"#.contains(c)),
        "invalid FAT filename {name:?}"
    );
    let (stem, ext) = name.rsplit_once('.').unwrap_or((name, ""));
    let mut alias = [b' '; 11];
    if name.is_ascii()
        && !stem.is_empty()
        && stem.len() <= 8
        && ext.len() <= 3
        && !stem.contains(['.', ' '])
        && !ext.contains(' ')
        && !name.contains(['+', ',', ';', '=', '[', ']'])
    {
        alias[..stem.len()].copy_from_slice(stem.as_bytes());
        alias[8..8 + ext.len()].copy_from_slice(ext.as_bytes());
        alias.make_ascii_uppercase();
        return Ok(alias);
    }
    for (slot, c) in alias[8..].iter_mut().zip(ext.chars()) {
        *slot = if c.is_ascii_alphanumeric() {
            c.to_ascii_uppercase() as u8
        } else {
            b'_'
        };
    }
    let used: HashSet<_> = existing.iter().map(|e| e.alias).collect();
    for n in 1..=65536 {
        alias[..8].copy_from_slice(format!("N{n:07}").as_bytes());
        if !used.contains(&alias) {
            return Ok(alias);
        }
    }
    bail!("directory has no available short name")
}

fn record(alias: &[u8; 11], dir: bool, first: u32, size: u32) -> [u8; 32] {
    let mut raw = [0; 32];
    raw[..11].copy_from_slice(alias);
    raw[11] = if dir { 16 } else { 32 };
    let now = Local::now();
    let date =
        (((now.year().clamp(1980, 2107) - 1980) as u32) << 9) | (now.month() << 5) | now.day();
    let time = (now.hour() << 11) | (now.minute() << 5) | (now.second() / 2);
    for i in [14, 22] {
        put16(&mut raw, i, time as u16)
    }
    for i in [16, 18, 24] {
        put16(&mut raw, i, date as u16)
    }
    put16(&mut raw, 20, (first >> 16) as u16);
    put16(&mut raw, 26, first as u16);
    put32(&mut raw, 28, size);
    raw
}

impl Volume<'_> {
    pub fn entries(&mut self, dir: u32) -> Result<Vec<Entry>> {
        let mut names = Vec::new();
        let mut long = LongName::default();
        for c in self.chain(dir)? {
            for (i, e) in self.read_cluster(c)?.as_chunks::<32>().0.iter().enumerate() {
                let slot = (c, i * 32);
                if e[0] == 0 {
                    return Ok(names);
                }
                if e[0] == 0xe5 {
                    long = LongName::default();
                    continue;
                }
                if e[11] == LFN {
                    long.add(e, slot);
                    continue;
                }
                if e[11] & 8 != 0 {
                    long = LongName::default();
                    continue;
                }
                let alias = e[..11].try_into().unwrap();
                let (name, long_slots) = std::mem::take(&mut long).finish(&e[..11]);
                names.push(Entry {
                    raw: *e,
                    name,
                    alias,
                    dir: e[11] & 16 != 0,
                    first: (u32::from(word(e, 20)) << 16) | u32::from(word(e, 26)),
                    size: dword(e, 28),
                    slot,
                    long_slots,
                });
            }
        }
        Ok(names)
    }

    pub fn find(&mut self, dir: u32, name: &str) -> Result<Option<Entry>> {
        Ok(self.entries(dir)?.into_iter().find(|e| {
            unicase::eq(e.name.as_str(), name) || unicase::eq(short_name(&e.alias).as_str(), name)
        }))
    }

    // VFAT slots must be adjacent in the logical chain, even across clusters.
    fn slots(&mut self, dir: u32, count: usize) -> Result<Vec<Slot>> {
        let chain = self.chain(dir)?;
        let mut slots = Vec::new();
        let mut ended = false;
        for (i, &c) in chain.iter().enumerate() {
            for (j, e) in self.read_cluster(c)?.as_chunks::<32>().0.iter().enumerate() {
                let off = j * 32;
                ended |= e[0] == 0;
                if ended || e[0] == 0xe5 {
                    slots.push((c, off))
                } else {
                    slots.clear()
                }
                if slots.len() == count {
                    if ended {
                        if off + 32 < self.cluster_size {
                            self.write_at(c, off + 32, &[0])?
                        } else if let Some(&next) = chain.get(i + 1) {
                            self.write_at(next, 0, &[0])?
                        }
                    }
                    return Ok(slots);
                }
            }
        }
        let mut prev = *chain.last().unwrap();
        while slots.len() < count {
            prev = self.new_dir_cluster(Some(prev))?;
            slots.extend(
                (0..self.cluster_size)
                    .step_by(32)
                    .take(count - slots.len())
                    .map(|off| (prev, off)),
            );
        }
        Ok(slots)
    }

    pub fn create(
        &mut self,
        dir: u32,
        name: &str,
        is_dir: bool,
        first: u32,
        size: u32,
    ) -> Result<()> {
        let alias = alias_for(name, &self.entries(dir)?)?;
        self.insert(dir, name, record(&alias, is_dir, first, size))
    }

    pub fn copy_entry(&mut self, dir: u32, e: &Entry, first: u32) -> Result<()> {
        // Preserve timestamps, short aliases and NexusOS-specific metadata.
        let mut raw = e.raw;
        put16(&mut raw, 20, (first >> 16) as u16);
        put16(&mut raw, 26, first as u16);
        self.insert(dir, &e.name, raw)
    }

    fn insert(&mut self, dir: u32, name: &str, raw: [u8; 32]) -> Result<()> {
        let alias = &raw[..11];
        let mut units: Vec<_> = name.encode_utf16().collect();
        let count = if name == short_name(alias) {
            0
        } else {
            units.len().div_ceil(13)
        };
        let slots = self.slots(dir, count + 1)?;
        units.push(0);
        units.resize(count * 13, 0xffff);
        for (i, chunk) in units.as_chunks::<13>().0.iter().rev().enumerate() {
            let mut e = [0; 32];
            e[0] = (count - i) as u8 | if i == 0 { 64 } else { 0 };
            e[11] = LFN;
            e[13] = checksum(alias);
            for (&pos, &value) in UNITS.iter().zip(chunk) {
                put16(&mut e, pos, value)
            }
            self.write_at(slots[i].0, slots[i].1, &e)?;
        }
        let (c, off) = slots[count];
        self.write_at(c, off, &raw)
    }

    pub fn replace(&mut self, e: Entry, first: u32, size: u32) -> Result<()> {
        self.write_at(e.slot.0, e.slot.1, &record(&e.alias, false, first, size))
    }

    pub fn remove(&mut self, e: Entry, is_dir: bool) -> Result<()> {
        ensure!(is_dir == e.dir, "wrong entry type for {}", e.name);
        ensure!(e.first != self.root, "refusing to remove root");
        if e.dir {
            ensure!(
                self.entries(e.first)?
                    .iter()
                    .all(|item| matches!(item.name.as_str(), "." | "..")),
                super::CommandError("directory is not empty".into())
            );
        }
        self.free(e.first)?;
        for (c, off) in e.long_slots {
            let mut deleted = [0; 32];
            deleted[0] = 0xe5;
            self.write_at(c, off, &deleted)?;
        }
        self.write_at(e.slot.0, e.slot.1, &[0xe5])
    }

    pub fn directory(&mut self, parent: u32) -> Result<u32> {
        let child = self.new_dir_cluster(None)?;
        let up = if parent == self.root { 0 } else { parent };
        self.write_at(child, 0, &record(b".          ", true, child, 0))?;
        self.write_at(child, 32, &record(b"..         ", true, up, 0))?;
        Ok(child)
    }

    pub fn lookup(&mut self, parts: &[&str], create: bool) -> Result<u32> {
        let mut parent = self.root;
        for &name in parts {
            if let Some(e) = self.find(parent, name)? {
                ensure!(
                    e.dir,
                    super::CommandError(format!("{name} is not a directory"))
                );
                parent = e.first;
            } else {
                ensure!(
                    create,
                    super::CommandError(format!("no such directory {name}"))
                );
                let child = self.directory(parent)?;
                self.create(parent, name, true, child, 0)?;
                parent = child;
            }
        }
        Ok(parent)
    }
}
