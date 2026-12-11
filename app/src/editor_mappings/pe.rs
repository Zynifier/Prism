//! A Windows x64 image read as a file, never loaded or run.
//!
//! Addresses are the image's preferred virtual addresses, which is what every
//! pointer stored in it already is, so nothing is relocated. Memory past a
//! section's raw data (its zero-filled tail, where statics built at startup
//! live) reads as zero unless the emulator wrote it.

use std::collections::{HashMap, HashSet};
use std::fs::File;
use std::path::{Path, PathBuf};

use memmap2::Mmap;

#[derive(Clone, Debug)]
pub struct Section {
    pub name: String,
    pub address: u64,
    pub virtual_size: u32,
    pub raw_offset: u64,
    pub raw_size: u32,
}

impl Section {
    pub fn contains(&self, address: u64, width: u64) -> bool {
        address >= self.address && address.checked_add(width).is_some_and(|end| end <= self.address + self.virtual_size.max(self.raw_size) as u64)
    }

    pub fn has_raw(&self, address: u64, width: u64) -> bool {
        address >= self.address && address.checked_add(width).is_some_and(|end| end <= self.address + self.raw_size as u64)
    }
}

pub struct PeImage {
    pub path: PathBuf,
    pub image_base: u64,
    pub sections: Vec<Section>,
    text: usize,
    /// Function bounds from .pdata, sorted by start.
    pub function_starts: Vec<u64>,
    pub function_ends: Vec<u64>,
    /// Exported names and where they point, for resolving another image's imports.
    pub exports: HashMap<String, u64>,
    /// Import address table slots and the `dll!symbol` each is filled with at load time.
    pub imports: HashMap<u64, String>,
    data: Mmap,
    /// What emulated startup code wrote, by 4 KiB page.
    overlay: HashMap<u64, Box<[u8; 4096]>>,
}

fn raw_u16(d: &[u8], at: usize) -> Result<u16, String> {
    d.get(at..at + 2).map(|b| u16::from_le_bytes([b[0], b[1]])).ok_or_else(|| "truncated PE header".into())
}
fn raw_u32(d: &[u8], at: usize) -> Result<u32, String> {
    d.get(at..at + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap())).ok_or_else(|| "truncated PE header".into())
}
fn raw_u64(d: &[u8], at: usize) -> Result<u64, String> {
    d.get(at..at + 8).map(|b| u64::from_le_bytes(b.try_into().unwrap())).ok_or_else(|| "truncated PE header".into())
}

impl PeImage {
    pub fn open(path: &Path) -> Result<Self, String> {
        let file = File::open(path).map_err(|e| format!("Cannot open {}: {e}", path.display()))?;
        // SAFETY: the file is only read, and the editor binaries are not expected to change while mapped.
        let data = unsafe { Mmap::map(&file) }.map_err(|e| format!("Cannot map {}: {e}", path.display()))?;
        let d = &data[..];
        if d.len() < 0x200 || &d[..2] != b"MZ" {
            return Err(format!("{} is not a PE image", path.display()));
        }
        let pe = raw_u32(d, 0x3C)? as usize;
        if raw_u32(d, pe)? != 0x0000_4550 || raw_u16(d, pe + 4)? != 0x8664 {
            return Err(format!("{} is not a Windows x86-64 image", path.display()));
        }
        let section_count = raw_u16(d, pe + 6)? as usize;
        let optional_size = raw_u16(d, pe + 20)? as usize;
        let optional = pe + 24;
        if raw_u16(d, optional)? != 0x20B {
            return Err(format!("{} is not a PE32+ image", path.display()));
        }
        let image_base = raw_u64(d, optional + 24)?;

        let table = optional + optional_size;
        let mut sections = Vec::with_capacity(section_count);
        for i in 0..section_count {
            let entry = table + 40 * i;
            let name_bytes = d.get(entry..entry + 8).ok_or("truncated section table")?;
            let name = String::from_utf8_lossy(name_bytes).trim_end_matches('\0').to_string();
            let virtual_size = raw_u32(d, entry + 8)?;
            let rva = raw_u32(d, entry + 12)?;
            let mut raw_size = raw_u32(d, entry + 16)?;
            let raw_offset = raw_u32(d, entry + 20)? as u64;
            if raw_offset + raw_size as u64 > d.len() as u64 {
                raw_size = (d.len() as u64).saturating_sub(raw_offset) as u32;
            }
            sections.push(Section { name, address: image_base + rva as u64, virtual_size, raw_offset, raw_size });
        }
        let text = sections.iter().position(|s| s.name == ".text").ok_or("no .text section")?;

        let mut image = PeImage {
            path: path.to_path_buf(),
            image_base,
            sections,
            text,
            function_starts: Vec::new(),
            function_ends: Vec::new(),
            exports: HashMap::new(),
            imports: HashMap::new(),
            data,
            overlay: HashMap::new(),
        };

        // Data directories: 0 exports, 1 imports, 3 exceptions (.pdata).
        let directories = optional + 112;
        let d = &image.data[..];
        let (export_rva, export_size) = (raw_u32(d, directories)?, raw_u32(d, directories + 4)?);
        let import_rva = raw_u32(d, directories + 8)?;
        let pdata_rva = raw_u32(d, directories + 24)? as u64;
        let pdata_size = raw_u32(d, directories + 28)? as u64;
        image.read_exports(export_rva, export_size);
        image.read_imports(import_rva);

        let mut ranges = Vec::new();
        let mut at = 0;
        while at + 12 <= pdata_size {
            let begin = image.read_u32(image_base + pdata_rva + at).unwrap_or(0) as u64;
            let end = image.read_u32(image_base + pdata_rva + at + 4).unwrap_or(0) as u64;
            if end > begin {
                ranges.push((image_base + begin, image_base + end));
            }
            at += 12;
        }
        ranges.sort_unstable();
        image.function_starts = ranges.iter().map(|r| r.0).collect();
        image.function_ends = ranges.iter().map(|r| r.1).collect();
        Ok(image)
    }

    pub fn text(&self) -> &Section {
        &self.sections[self.text]
    }

    pub fn file_name(&self) -> String {
        self.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()
    }

    pub fn section_at(&self, address: u64, width: u64) -> Option<&Section> {
        self.sections.iter().find(|s| s.contains(address, width))
    }

    pub fn is_mapped(&self, address: u64, width: u64) -> bool {
        self.section_at(address, width).is_some()
    }

    pub fn in_text(&self, address: u64) -> bool {
        self.text().contains(address, 1)
    }

    /// The bytes of the file behind a section's raw data.
    pub fn raw_of(&self, section: &Section) -> &[u8] {
        let start = section.raw_offset as usize;
        &self.data[start..start + section.raw_size as usize]
    }

    pub fn text_raw(&self) -> &[u8] {
        self.raw_of(self.text())
    }

    /// A byte as the file has it: inside a section's raw data, or zero.
    fn raw_byte(&self, address: u64) -> u8 {
        for s in &self.sections {
            if s.has_raw(address, 1) {
                let offset = s.raw_offset + (address - s.address);
                return self.data.get(offset as usize).copied().unwrap_or(0);
            }
        }
        0
    }

    /// Fills `out` from mapped memory, through anything the emulator wrote.
    pub fn read(&self, address: u64, out: &mut [u8]) -> bool {
        if self.section_at(address, out.len() as u64).is_none() {
            return false;
        }
        let mut i = 0;
        while i < out.len() {
            let at = address + i as u64;
            let page = at & !0xFFF;
            let in_page = ((out.len() - i) as u64).min(page + 0x1000 - at) as usize;
            if let Some(written) = self.overlay.get(&page) {
                let from = (at - page) as usize;
                out[i..i + in_page].copy_from_slice(&written[from..from + in_page]);
            } else if let Some(s) = self.sections.iter().find(|s| s.has_raw(at, in_page as u64)) {
                // Fast path: the whole run is inside one section's file bytes.
                let offset = (s.raw_offset + (at - s.address)) as usize;
                out[i..i + in_page].copy_from_slice(&self.data[offset..offset + in_page]);
            } else {
                for step in 0..in_page {
                    out[i + step] = self.raw_byte(at + step as u64);
                }
            }
            i += in_page;
        }
        true
    }

    pub fn write(&mut self, address: u64, source: &[u8]) {
        if self.section_at(address, source.len() as u64).is_none() {
            return;
        }
        for (i, byte) in source.iter().enumerate() {
            let at = address + i as u64;
            let page = at & !0xFFF;
            if !self.overlay.contains_key(&page) {
                let mut fresh = Box::new([0u8; 4096]);
                for (step, slot) in fresh.iter_mut().enumerate() {
                    *slot = self.raw_byte(page + step as u64);
                }
                self.overlay.insert(page, fresh);
            }
            self.overlay.get_mut(&page).unwrap()[(at - page) as usize] = *byte;
        }
    }

    pub fn read_u8(&self, address: u64) -> Option<u8> {
        let mut b = [0u8; 1];
        self.read(address, &mut b).then_some(b[0])
    }
    pub fn read_u16(&self, address: u64) -> Option<u16> {
        let mut b = [0u8; 2];
        self.read(address, &mut b).then(|| u16::from_le_bytes(b))
    }
    pub fn read_i16(&self, address: u64) -> Option<i16> {
        self.read_u16(address).map(|v| v as i16)
    }
    pub fn read_u32(&self, address: u64) -> Option<u32> {
        let mut b = [0u8; 4];
        self.read(address, &mut b).then(|| u32::from_le_bytes(b))
    }
    pub fn read_i32(&self, address: u64) -> Option<i32> {
        self.read_u32(address).map(|v| v as i32)
    }
    pub fn read_u64(&self, address: u64) -> Option<u64> {
        let mut b = [0u8; 8];
        self.read(address, &mut b).then(|| u64::from_le_bytes(b))
    }

    /// A NUL-terminated string (UTF-8, or UTF-16 when `wide`), at most `limit` units.
    pub fn read_string(&self, address: u64, wide: bool, limit: usize) -> String {
        if !self.is_mapped(address, 1) {
            return String::new();
        }
        if wide {
            let mut units = Vec::with_capacity(32);
            for i in 0..limit {
                match self.read_u16(address + 2 * i as u64) {
                    Some(0) | None => break,
                    Some(u) => units.push(u),
                }
            }
            String::from_utf16_lossy(&units)
        } else {
            let mut bytes = Vec::with_capacity(32);
            for i in 0..limit {
                match self.read_u8(address + i as u64) {
                    Some(0) | None => break,
                    Some(b) => bytes.push(b),
                }
            }
            String::from_utf8_lossy(&bytes).into_owned()
        }
    }

    /// The function a code address is in, from .pdata.
    pub fn function_at(&self, address: u64) -> Option<(u64, u64)> {
        let i = match self.function_starts.binary_search(&address) {
            Ok(i) => i,
            Err(0) => return None,
            Err(i) => i - 1,
        };
        (address < self.function_ends[i]).then(|| (self.function_starts[i], self.function_ends[i]))
    }

    /// Follows jmp thunks (incremental-link and import thunks) to the code they stand for.
    pub fn follow_jumps(&self, mut address: u64) -> u64 {
        let mut seen = HashSet::new();
        while self.in_text(address) && seen.insert(address) {
            match self.read_u8(address) {
                Some(0xE9) => match self.read_i32(address + 1) {
                    Some(rel) => address = (address + 5).wrapping_add(rel as i64 as u64),
                    None => break,
                },
                Some(0xFF) if self.read_u8(address + 1) == Some(0x25) => {
                    match self.read_i32(address + 2).and_then(|disp| self.read_u64((address + 6).wrapping_add(disp as i64 as u64))) {
                        Some(target) => address = target,
                        None => break,
                    }
                }
                _ => break,
            }
        }
        address
    }

    fn read_exports(&mut self, rva: u32, size: u32) {
        if rva == 0 || size == 0 {
            return;
        }
        let dir = self.image_base + rva as u64;
        let (Some(function_count), Some(name_count), Some(functions), Some(names), Some(ordinals)) = (
            self.read_u32(dir + 20),
            self.read_u32(dir + 24),
            self.read_u32(dir + 28),
            self.read_u32(dir + 32),
            self.read_u32(dir + 36),
        ) else {
            return;
        };
        let (functions, names, ordinals) =
            (self.image_base + functions as u64, self.image_base + names as u64, self.image_base + ordinals as u64);
        for i in 0..name_count as u64 {
            let Some(name_rva) = self.read_u32(names + 4 * i) else { continue };
            let name = self.read_string(self.image_base + name_rva as u64, false, 1024);
            let Some(ordinal) = self.read_u16(ordinals + 2 * i) else { continue };
            if ordinal as u32 >= function_count {
                continue;
            }
            let Some(target) = self.read_u32(functions + 4 * ordinal as u64) else { continue };
            if target >= rva && target < rva + size {
                continue; // forwarded
            }
            self.exports.insert(name, self.image_base + target as u64);
        }
    }

    fn read_imports(&mut self, rva: u32) {
        if rva == 0 {
            return;
        }
        let mut descriptor = self.image_base + rva as u64;
        loop {
            let (Some(lookup), Some(name_rva), Some(iat)) =
                (self.read_u32(descriptor), self.read_u32(descriptor + 12), self.read_u32(descriptor + 16))
            else {
                break;
            };
            if name_rva == 0 && iat == 0 {
                break;
            }
            let dll = self.read_string(self.image_base + name_rva as u64, false, 512);
            let thunks = self.image_base + if lookup != 0 { lookup } else { iat } as u64;
            for i in 0u64.. {
                let Some(entry) = self.read_u64(thunks + 8 * i) else { break };
                if entry == 0 {
                    break;
                }
                if entry & 0x8000_0000_0000_0000 != 0 {
                    continue; // by ordinal
                }
                let symbol = self.read_string(self.image_base + (entry as u32) as u64 + 2, false, 1024);
                self.imports.insert(self.image_base + iat as u64 + 8 * i, format!("{dll}!{symbol}"));
            }
            descriptor += 20;
        }
    }
}
