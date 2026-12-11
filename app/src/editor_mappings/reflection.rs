//! What an editor image says its reflected types are.
//!
//! Every class, struct and enum is registered by a small generated function
//! that hands a table of parameters (name, parent, property list) to the
//! engine's constructor for that kind. Those calls are found by their shape
//! (the table's address loaded into the second argument register just before
//! a call), grouped by what they call, and each group is recognised by whether
//! its tables read as classes, structs or enums.
//!
//! The tables are the engine's `UECodeGen_Private` parameter structs, whose
//! layout changed between engine versions. Nothing in the image says which
//! version it is, so every known layout is a candidate and the image's own
//! tables decide.
//!
//! Some editors build part of these tables at startup (a record pointing at a
//! function in another module is filled in by startup code). That code is
//! found by what it writes and run through a small emulator.

use std::collections::{HashMap, HashSet};

use super::pe::PeImage;
use super::x64::{self, Emulator};
use crate::usmap::{PropType, code};

pub const IMPORT_TOKEN_BASE: u64 = 0x7FFF_0000_0000_0000;
const EDITOR_ONLY_PROPERTY: u64 = 0x0000_0008_0000_0000;

/// EPropertyGenFlags kind to usmap property type.
fn usmap_code(kind: u8) -> Option<u8> {
    Some(match kind {
        0x00 => 0,
        0x01 => 23,
        0x02 => 22,
        0x03 => 2,
        0x04 => 21,
        0x05 => 20,
        0x06 => 19,
        0x07 => 18,
        0x0A => 3,
        0x0B => 7,
        0x0C => 1,
        0x0D => 17,
        0x0E => 14,
        0x0F => 15,
        0x10 => 17,
        0x11 => 4,
        0x12 => 4,
        0x13 => 12,
        0x14 => 5,
        0x15 => 10,
        0x16 => 8,
        0x17 => 24,
        0x18 => 25,
        0x19 => 9,
        0x1A => 6,
        0x1B => 13,
        0x1C => 13,
        0x1D => 11,
        0x1E => 26,
        0x1F => 27,
        0x20 => 7,
        0x21 => 28,
        0x22 => 29,
        0x23 => 30,
        _ => return None,
    })
}

#[derive(Clone, Debug)]
pub struct Field {
    pub name: String,
    pub array_dim: u8,
    pub ty: PropType,
    #[allow(dead_code)]
    pub editor_only: bool,
}

#[derive(Clone, Debug)]
pub struct TypeEntry {
    pub super_name: Option<String>,
    pub fields: Vec<Field>,
}

/// Where a property record keeps its ArrayDim and the struct or enum it refers to.
#[derive(Clone, Copy)]
struct PropertyLayout {
    name: &'static str,
    array_dim_at: u64,
    type_reference_at: u64,
}

const PROPERTY_LAYOUTS: [PropertyLayout; 2] = [
    PropertyLayout { name: "setter and getter", array_dim_at: 48, type_reference_at: 56 },
    PropertyLayout { name: "no setter or getter", array_dim_at: 32, type_reference_at: 40 },
];

/// Where an enum's parameters keep how many enumerators it has.
#[derive(Clone, Copy)]
struct EnumLayout {
    name: &'static str,
    count_at: u64,
    wide: bool,
}

const ENUM_LAYOUTS: [EnumLayout; 2] =
    [EnumLayout { name: "compact", count_at: 44, wide: false }, EnumLayout { name: "plain", count_at: 40, wide: true }];

struct StructHeader {
    name: String,
    super_function: u64,
    properties: u64,
    count: usize,
}

struct EnumHeader {
    name: String,
    entries: u64,
    count: usize,
}

struct ClassHeader {
    name: String,
    function: u64,
    dependencies: u64,
    dependency_count: usize,
    properties: u64,
    count: usize,
}

fn is_identifier(text: &str) -> bool {
    let mut chars = text.chars();
    matches!(chars.next(), Some(c) if c.is_ascii_alphabetic() || c == '_') && chars.all(|c| c.is_ascii_alphanumeric() || c == '_')
}

fn is_alignment(align: u64) -> bool {
    matches!(align, 1 | 2 | 4 | 8 | 16 | 32 | 64)
}

/// Resolves an import slot of one image to the type registered by the image exporting it.
pub type ImportResolver<'a> = dyn Fn(u64) -> Option<String> + 'a;

pub struct ReflectionReader {
    #[allow(dead_code)] // kept for diagnostics
    pub image_index: usize,
    /// Generated Z_Construct function to the type it registers.
    pub struct_functions: HashMap<u64, String>,
    pub enum_functions: HashMap<u64, String>,
    pub class_functions: HashMap<u64, String>,
    pub enums: HashMap<String, Vec<(i64, String)>>,
    pub types: HashMap<String, TypeEntry>,
    pub unresolved: HashSet<String>,
    pub log: Vec<String>,
    property_layout: PropertyLayout,
    enum_layout: EnumLayout,
    struct_calls: Vec<(u64, u64)>,
    enum_calls: Vec<(u64, u64)>,
    class_calls: Vec<(u64, u64)>,
    written: HashSet<u64>,
}

impl ReflectionReader {
    pub fn new(image_index: usize) -> Self {
        Self {
            image_index,
            struct_functions: HashMap::new(),
            enum_functions: HashMap::new(),
            class_functions: HashMap::new(),
            enums: HashMap::new(),
            types: HashMap::new(),
            unresolved: HashSet::new(),
            log: Vec::new(),
            property_layout: PROPERTY_LAYOUTS[0],
            enum_layout: ENUM_LAYOUTS[0],
            struct_calls: Vec::new(),
            enum_calls: Vec::new(),
            class_calls: Vec::new(),
            written: HashSet::new(),
        }
    }

    // ------------------------------------------------------------ finding the registrations

    pub fn find_registrations(&mut self, image: &PeImage) {
        let text = image.text_raw();
        let base = image.text().address;
        let rel32 = |at: usize| i32::from_le_bytes(text[at..at + 4].try_into().unwrap()) as i64 as u64;
        let mut groups: HashMap<u64, Vec<(u64, u64)>> = HashMap::new();

        let mut at = 0usize;
        while at + 7 < text.len() {
            // lea rdx, [rip+disp32]
            if text[at] != 0x48 || text[at + 1] != 0x8D || text[at + 2] != 0x15 {
                at += 1;
                continue;
            }
            let lea = base + at as u64;
            let parameters = (lea + 7).wrapping_add(rel32(at + 3));
            if !image.is_mapped(parameters, 8) || image.in_text(parameters) {
                at += 1;
                continue;
            }

            // The call it feeds, within a few instructions.
            let mut target = None;
            let mut look = at + 7;
            while look < at + 7 + 24 && look + 6 <= text.len() {
                if text[look] == 0xFF && text[look + 1] == 0x15 {
                    let slot = (base + look as u64 + 6).wrapping_add(rel32(look + 2));
                    match image.read_u64(slot) {
                        Some(pointee) if image.in_text(pointee) => target = Some(image.follow_jumps(pointee)),
                        _ if image.imports.contains_key(&slot) => target = Some(slot),
                        _ => {}
                    }
                    break;
                }
                if text[look] == 0xE8 || text[look] == 0xE9 {
                    let callee = (base + look as u64 + 5).wrapping_add(rel32(look + 1));
                    if image.in_text(callee) {
                        target = Some(image.follow_jumps(callee));
                        break;
                    }
                }
                look += 1;
            }

            if let (Some(key), Some((function, _))) = (target, image.function_at(lea)) {
                groups.entry(key).or_default().push((function, parameters));
            }
            at += 1;
        }

        // Each kind of registration is the one large group whose tables read as that kind.
        let mut ordered: Vec<_> = groups.into_values().filter(|g| g.len() >= 32).collect();
        ordered.sort_by(|a, b| b.len().cmp(&a.len()));
        for calls in ordered {
            let sample = &calls[..calls.len().min(96)];
            let need = sample.len() as f64 * 0.9;
            let structs = sample.iter().filter(|c| self.read_struct_header(image, c.1).is_some()).count() as f64;
            let enums =
                sample.iter().filter(|c| ENUM_LAYOUTS.iter().any(|l| Self::read_enum_header_with(image, c.1, *l).is_some())).count() as f64;
            let classes = sample.iter().filter(|c| self.read_class_header(image, c.1).is_some()).count() as f64;
            if structs >= need && self.struct_calls.is_empty() {
                self.struct_calls = calls;
            } else if enums >= need && self.enum_calls.is_empty() {
                self.enum_calls = calls;
            } else if classes >= need && self.class_calls.is_empty() {
                self.class_calls = calls;
            }
        }
        self.log.push(format!(
            "{}: {} struct, {} enum and {} class registrations",
            image.file_name(),
            self.struct_calls.len(),
            self.enum_calls.len(),
            self.class_calls.len()
        ));
    }

    // ------------------------------------------------------------ reading the tables

    /// The name is at 24 in every layout. What follows is one of three layouts,
    /// each of whose numbers only hold in that layout, so each record is read
    /// whichever way it holds.
    fn read_struct_header(&self, image: &PeImage, at: u64) -> Option<StructHeader> {
        let name = image.read_string(image.read_u64(at + 24)?, false, 256);
        if !is_identifier(&name) {
            return None;
        }
        let holds = |properties: u64, count: i64| (0..=4096).contains(&count) && (count == 0 || image.is_mapped(properties, 8));
        let with = |properties: u64, count: i64| StructHeader {
            name: name.clone(),
            super_function: image.read_u64(at + 8).unwrap_or(0),
            properties,
            count: count as usize,
        };

        if let Some(properties) = image.read_u64(at + 32) {
            if let (Some(count), Some(size_align)) = (image.read_i32(at + 40), image.read_u32(at + 44)) {
                if is_alignment((size_align >> 24) as u64) && size_align & 0xFF_FFFF > 0 && holds(properties, count as i64) {
                    return Some(with(properties, count as i64));
                }
            }
            if let (Some(count), Some(size), Some(align)) = (image.read_i16(at + 40), image.read_u16(at + 42), image.read_u8(at + 44)) {
                if size > 0 && is_alignment(align as u64) && holds(properties, count as i64) {
                    return Some(with(properties, count as i64));
                }
            }
        }
        if let (Some(size), Some(alignment), Some(properties), Some(count)) =
            (image.read_u64(at + 32), image.read_u64(at + 40), image.read_u64(at + 48), image.read_i32(at + 56))
        {
            if size > 0 && size <= 0xFF_FFFF && is_alignment(alignment) && holds(properties, count as i64) {
                return Some(with(properties, count as i64));
            }
        }
        None
    }

    fn read_enum_header(&self, image: &PeImage, at: u64) -> Option<EnumHeader> {
        Self::read_enum_header_with(image, at, self.enum_layout)
    }

    fn read_enum_header_with(image: &PeImage, at: u64, layout: EnumLayout) -> Option<EnumHeader> {
        let name_pointer = image.read_u64(at + 16)?;
        let entries = image.read_u64(at + 32)?;
        let count = if layout.wide { image.read_i32(at + layout.count_at)? } else { image.read_i16(at + layout.count_at)? as i32 };
        let name = image.read_string(name_pointer, false, 256);
        if !is_identifier(&name) || count <= 0 || count > 8192 || !image.is_mapped(entries, 16) {
            return None;
        }
        Some(EnumHeader { name, entries, count: count as usize })
    }

    /// An enum's members, as many as read, and whether all of them read as members.
    fn read_enum_members(image: &PeImage, header: &EnumHeader) -> (Vec<(i64, String)>, bool) {
        let mut members = Vec::new();
        let mut whole = true;
        for i in 0..header.count as u64 {
            let entry = header.entries + 16 * i;
            let (Some(member_name), Some(value)) = (image.read_u64(entry), image.read_u64(entry + 8)) else {
                whole = false;
                break;
            };
            let member = image.read_string(member_name, false, 256);
            let short = member.rfind("::").map(|i| member[i + 2..].to_string()).unwrap_or(member);
            if !is_identifier(&short) {
                whole = false;
            }
            members.push((value as i64, short));
        }
        (members, whole)
    }

    fn read_class_header(&self, image: &PeImage, at: u64) -> Option<ClassHeader> {
        let function = image.read_u64(at)?;
        if !image.in_text(function) {
            return None;
        }
        let dependencies = image.read_u64(at + 24)?;
        let properties = image.read_u64(at + 40)?;
        let counts = image.read_u32(at + 56)?;
        let count = ((counts >> 15) & 0x7FF) as usize;
        if count > 0 && !image.is_mapped(properties, 8) {
            return None;
        }
        let name = Self::class_name(image, function)?;
        Some(ClassHeader {
            name,
            function: image.follow_jumps(function),
            dependencies,
            dependency_count: (counts & 15) as usize,
            properties,
            count,
        })
    }

    /// A class's name is the wide string its construct (or StaticClass) function passes in rdx.
    fn class_name(image: &PeImage, function: u64) -> Option<String> {
        let start = image.follow_jumps(function);
        let (begin, end) = image.function_at(start)?;
        let mut at = begin;
        while at + 7 <= end {
            let Some(ins) = x64::decode(image, at) else { break };
            if ins.length == 0 {
                break;
            }
            if ins.map == 0 && ins.opcode == 0x8D && ins.rip_relative && ins.reg == 2 {
                let target = (at + ins.length as u64).wrapping_add(ins.displacement as u64);
                let name = image.read_string(target, true, 256);
                if is_identifier(&name) {
                    return Some(name);
                }
            }
            at += ins.length as u64;
        }
        None
    }

    /// A parent registered without generated parameters (intrinsic classes such as
    /// `UInterface`): its construct function returns `StaticClass()`, whose code
    /// passes the class name. Looked for in the function and the first calls it makes.
    fn intrinsic_class_name(image: &PeImage, pointer: u64) -> Option<String> {
        if pointer >= IMPORT_TOKEN_BASE || !image.in_text(pointer) {
            return None;
        }
        let start = image.follow_jumps(pointer);
        if let Some(name) = Self::class_name(image, start) {
            return Some(name);
        }
        // The function may be split, with its .pdata entry covering only the head,
        // so it is walked by instructions up to its return.
        let mut at = start;
        let mut calls = 0;
        while at < start + 256 && calls < 6 {
            let ins = x64::decode(image, at)?;
            if ins.length == 0 || (ins.map == 0 && ins.opcode == 0xC3) {
                break;
            }
            if ins.map == 0 && (ins.opcode == 0xE8 || ins.opcode == 0xE9) {
                calls += 1;
                let target = image.follow_jumps((at + ins.length as u64).wrapping_add(ins.immediate as u64));
                if let Some(name) = Self::class_name(image, target) {
                    return Some(name);
                }
            }
            at += ins.length as u64;
        }
        None
    }

    // ------------------------------------------------------------ startup code

    /// Fills in the records the image builds at startup. Ranges needed come from
    /// the tables read so far, their writers from a scan of the code, and the
    /// reading repeats until nothing new turns up.
    pub fn emulate_startup_tables(&mut self, image: &mut PeImage) {
        let mut emulated = HashSet::new();
        let mut emulator = Emulator::new();

        for round in 0..4 {
            let mut wanted = HashSet::new();
            {
                let img: &PeImage = image;
                let mut want = |address: u64, bytes: u64| {
                    if address == 0 || !is_zero_fill(img, address) {
                        return;
                    }
                    for slot in (address >> 3)..=((address + bytes - 1) >> 3) {
                        wanted.insert(slot);
                    }
                };
                for (_, params) in self.struct_calls.iter().chain(&self.enum_calls).chain(&self.class_calls) {
                    want(*params, 96);
                }
                for (_, params) in &self.struct_calls {
                    if let Some(h) = self.read_struct_header(img, *params) {
                        want_properties(img, h.properties, h.count, &mut want);
                    }
                }
                for (_, params) in &self.class_calls {
                    if let Some(h) = self.read_class_header(img, *params) {
                        want(h.dependencies, 8 * h.dependency_count.max(1) as u64);
                        want_properties(img, h.properties, h.count, &mut want);
                    }
                }
            }

            wanted.retain(|slot| !self.written.contains(slot));
            if wanted.is_empty() {
                break;
            }
            let writers: Vec<u64> = find_writers(image, &wanted).into_iter().filter(|f| emulated.insert(*f)).collect();
            self.log.push(format!("round {}: {} unfilled slots, {} startup functions to run", round + 1, wanted.len(), writers.len()));
            if writers.is_empty() {
                break;
            }
            for function in writers {
                if let Some((start, end)) = image.function_at(function) {
                    emulator.run(image, start, end);
                }
            }
            for slot in wanted {
                if image.read_u64(slot << 3).is_some_and(|v| v != 0) {
                    self.written.insert(slot);
                }
            }
        }
        self.log.push(format!(
            "emulated {} startup functions, {} instructions, {} stores",
            emulated.len(),
            emulator.instructions,
            emulator.stores
        ));
    }

    // ------------------------------------------------------------ telling the layouts apart

    /// The enum header layout under which the most of a sample of this image's
    /// enums read whole and end on a `_MAX` member. The first layout keeps a tie.
    fn detect_enum_layout(&mut self, image: &PeImage) {
        let sample = &self.enum_calls[..self.enum_calls.len().min(512)];
        if sample.is_empty() {
            return;
        }
        let score = |layout: EnumLayout| {
            sample
                .iter()
                .filter(|c| {
                    Self::read_enum_header_with(image, c.1, layout).is_some_and(|h| {
                        let (members, whole) = Self::read_enum_members(image, &h);
                        whole && members.last().is_some_and(|m| m.1.ends_with("_MAX"))
                    })
                })
                .count()
        };
        let scores: Vec<usize> = ENUM_LAYOUTS.iter().map(|l| score(*l)).collect();
        let best = if scores[1] > scores[0] { 1 } else { 0 };
        self.enum_layout = ENUM_LAYOUTS[best];
        self.log.push(format!(
            "enum layout: {} ({} {}, {} {} of {})",
            self.enum_layout.name, ENUM_LAYOUTS[0].name, scores[0], ENUM_LAYOUTS[1].name, scores[1], sample.len()
        ));
    }

    /// The property record layout under which the most of a sample of records
    /// read. Run once every image's functions are indexed, since a reference can
    /// lead into another image.
    fn detect_property_layout(&mut self, image: &PeImage, resolve: &ImportResolver) {
        let mut records = Vec::new();
        for (_, params) in self.struct_calls.iter().chain(&self.class_calls) {
            if records.len() >= 2048 {
                break;
            }
            let (array, count) = if let Some(h) = self.read_struct_header(image, *params) {
                (h.properties, h.count)
            } else if let Some(h) = self.read_class_header(image, *params) {
                (h.properties, h.count)
            } else {
                (0, 0)
            };
            for i in 0..count.min(16) as u64 {
                if let Some(record) = image.read_u64(array + 8 * i).filter(|r| *r != 0) {
                    records.push(record);
                }
            }
        }
        if records.is_empty() {
            return;
        }
        let holds = |at: u64, layout: PropertyLayout| -> bool {
            let Some(name_pointer) = image.read_u64(at) else { return false };
            if !is_identifier(&image.read_string(name_pointer, false, 256)) {
                return false;
            }
            let Some(flags) = image.read_u8(at + 24) else { return false };
            let kind = flags & 0x3F;
            if usmap_code(kind).is_none() {
                return false;
            }
            if !image.read_u16(at + layout.array_dim_at).is_some_and(|d| (1..=255).contains(&d)) {
                return false;
            }
            if kind != 0x19 && kind != 0x1E {
                return true;
            }
            let Some(reference) = image.read_u64(at + layout.type_reference_at) else { return false };
            let table = if kind == 0x19 { &self.struct_functions } else { &self.enum_functions };
            self.resolve_function(image, reference, table, resolve).is_some()
        };
        let scores: Vec<usize> = PROPERTY_LAYOUTS.iter().map(|l| records.iter().filter(|r| holds(**r, *l)).count()).collect();
        let best = if scores[1] > scores[0] { 1 } else { 0 };
        self.property_layout = PROPERTY_LAYOUTS[best];
        self.log.push(format!(
            "property layout: {} ({} {}, {} {} of {})",
            self.property_layout.name, PROPERTY_LAYOUTS[0].name, scores[0], PROPERTY_LAYOUTS[1].name, scores[1], records.len()
        ));
    }

    // ------------------------------------------------------------ building the types

    /// Which generated function registers which type, before any type is built,
    /// so references into this image from another resolve whichever is read first.
    pub fn index_functions(&mut self, image: &PeImage) {
        self.detect_enum_layout(image);
        for (function, params) in self.struct_calls.clone() {
            if let Some(h) = self.read_struct_header(image, params) {
                self.struct_functions.entry(function).or_insert(h.name);
            }
        }
        for (function, params) in self.enum_calls.clone() {
            let Some(h) = self.read_enum_header(image, params) else { continue };
            self.enum_functions.entry(function).or_insert_with(|| h.name.clone());
            let (members, _) = Self::read_enum_members(image, &h);
            self.enums.entry(h.name).or_insert(members);
        }
        for (function, params) in self.class_calls.clone() {
            if let Some(h) = self.read_class_header(image, params) {
                // A class is named by its StaticClass function and, in dependency
                // lists, by the Z_Construct function that registers it.
                self.class_functions.entry(function).or_insert_with(|| h.name.clone());
                self.class_functions.entry(h.function).or_insert(h.name);
            }
        }
    }

    pub fn read_types(&mut self, image: &PeImage, resolve: &ImportResolver) {
        self.detect_property_layout(image, resolve);

        for (_, params) in self.struct_calls.clone() {
            let Some(h) = self.read_struct_header(image, params) else { continue };
            let super_name = if h.super_function != 0 {
                Some(
                    self.resolve_function(image, h.super_function, &self.struct_functions, resolve)
                        .unwrap_or_else(|| self.unknown(format!("{} parent", h.name))),
                )
            } else {
                None
            };
            self.add_type(image, &h.name, super_name, h.properties, h.count, resolve);
        }

        for (_, params) in self.class_calls.clone() {
            let Some(h) = self.read_class_header(image, params) else { continue };
            let mut super_name = None;
            if h.dependency_count > 1 {
                if let Some(parent) = image.read_u64(h.dependencies).filter(|p| *p != 0) {
                    let found = self
                        .resolve_function(image, parent, &self.class_functions, resolve)
                        .or_else(|| Self::intrinsic_class_name(image, parent))
                        .filter(|s| *s != h.name);
                    super_name = Some(found.unwrap_or_else(|| self.unknown(format!("{} parent", h.name))));
                }
            }
            self.add_type(image, &h.name, super_name, h.properties, h.count, resolve);
        }
        self.log.push(format!("{} types, {} enums, {} unresolved references", self.types.len(), self.enums.len(), self.unresolved.len()));
    }

    fn unknown(&mut self, what: String) -> String {
        self.unresolved.insert(what);
        "__UnresolvedEditorType".into()
    }

    fn add_type(&mut self, image: &PeImage, name: &str, super_name: Option<String>, properties: u64, count: usize, resolve: &ImportResolver) {
        match self.read_properties(image, name, properties, count, resolve) {
            Ok(fields) => {
                self.types.entry(name.to_string()).or_insert(TypeEntry { super_name, fields });
            }
            Err(e) => {
                self.unresolved.insert(format!("{name}: {e}"));
            }
        }
    }

    /// A type function stored in a record: one of this image's, or an import
    /// resolved through the image that exports it.
    fn resolve_function(&self, image: &PeImage, pointer: u64, table: &HashMap<u64, String>, resolve: &ImportResolver) -> Option<String> {
        if (IMPORT_TOKEN_BASE..IMPORT_TOKEN_BASE + 0x1_0000_0000).contains(&pointer) {
            return resolve(image.image_base + (pointer - IMPORT_TOKEN_BASE));
        }
        let function = image.follow_jumps(pointer);
        if let Some(n) = table.get(&function) {
            return Some(n.clone());
        }
        image.function_at(function).and_then(|(start, _)| table.get(&start)).cloned()
    }

    fn read_properties(&mut self, image: &PeImage, owner: &str, array: u64, count: usize, resolve: &ImportResolver) -> Result<Vec<Field>, String> {
        // Generated arrays list inner properties right after their container's
        // position when read from the end, so the stack pops a container's inner next.
        let mut descriptors: Vec<u64> = Vec::with_capacity(count);
        for i in 0..count as u64 {
            descriptors.push(image.read_u64(array + 8 * i).ok_or_else(|| format!("{owner}: unmapped property array"))?);
        }
        let mut ordered = Vec::new();
        while !descriptors.is_empty() {
            ordered.push(self.read_property(image, owner, &mut descriptors, resolve)?);
        }
        ordered.reverse();
        Ok(ordered)
    }

    fn read_property(&mut self, image: &PeImage, owner: &str, descriptors: &mut Vec<u64>, resolve: &ImportResolver) -> Result<Field, String> {
        let at = descriptors.pop().ok_or_else(|| format!("{owner}: container property without its inner property"))?;
        let unreadable = || format!("{owner}: unreadable property record at 0x{at:X}");
        let name = image.read_string(image.read_u64(at).ok_or_else(unreadable)?, false, 256);
        let kind = image.read_u8(at + 24).ok_or_else(unreadable)? & 0x3F;
        let width = image.read_u16(at + self.property_layout.array_dim_at).ok_or_else(unreadable)?;
        let usmap = usmap_code(kind);
        if !is_identifier(&name) || usmap.is_none() || !(1..=255).contains(&width) {
            return Err(format!(
                "{owner}.{}: unreadable property record (kind 0x{kind:02X}, width {width})",
                if is_identifier(&name) { name.as_str() } else { "?" }
            ));
        }
        let reference = image.read_u64(at + self.property_layout.type_reference_at).unwrap_or(0);
        let mut ty = PropType::simple(usmap.unwrap());
        if kind == 0x19 {
            let found = self.resolve_function(image, reference, &self.struct_functions, resolve);
            if found.is_none() {
                self.unresolved.insert(format!("{owner}.{name} struct (0x{reference:X}, record 0x{at:X})"));
            }
            ty.name = Some(found.unwrap_or_else(|| "__UnresolvedEditorStruct".into()));
        } else if kind == 0x1E || (kind == 0 && reference != 0) {
            let found = self.resolve_function(image, reference, &self.enum_functions, resolve);
            if found.is_none() {
                self.unresolved.insert(format!("{owner}.{name} enum"));
            }
            let inner = if kind == 0x1E { self.read_property(image, owner, descriptors, resolve)?.ty } else { PropType::simple(code::BYTE) };
            ty = PropType { code: code::ENUM, name: found, inner: Some(Box::new(inner)), value: None };
        } else if matches!(kind, 0x16 | 0x18 | 0x21) {
            ty.inner = Some(Box::new(self.read_property(image, owner, descriptors, resolve)?.ty));
        } else if kind == 0x17 {
            let key = self.read_property(image, owner, descriptors, resolve)?.ty;
            let value = self.read_property(image, owner, descriptors, resolve)?.ty;
            ty.inner = Some(Box::new(key));
            ty.value = Some(Box::new(value));
        }
        let editor_only = image.read_u64(at + 16).is_some_and(|f| f & EDITOR_ONLY_PROPERTY != 0);
        Ok(Field { name, array_dim: width as u8, ty, editor_only })
    }
}

fn want_properties(image: &PeImage, array: u64, count: usize, want: &mut impl FnMut(u64, u64)) {
    if count == 0 {
        return;
    }
    want(array, 8 * count as u64);
    for i in 0..count as u64 {
        if let Some(record) = image.read_u64(array + 8 * i).filter(|r| *r != 0) {
            want(record, 72);
        }
    }
}

/// Memory a section has room for but no bytes in the file: zero until startup code writes it.
fn is_zero_fill(image: &PeImage, address: u64) -> bool {
    image.section_at(address, 1).is_some_and(|s| !s.has_raw(address, 1))
}

/// Functions holding a rip-relative store into any of the wanted 8-byte slots.
fn find_writers(image: &PeImage, wanted: &HashSet<u64>) -> HashSet<u64> {
    let text = image.text_raw();
    let base = image.text().address;
    let mut functions = HashSet::new();
    let mut at = 0usize;
    while at + 8 < text.len() {
        let mut opcode_at = at;
        if matches!(text[opcode_at], 0x66 | 0xF3 | 0xF2) {
            opcode_at += 1;
        }
        if (0x40..=0x4F).contains(&text[opcode_at]) {
            opcode_at += 1;
        }
        let b = text[opcode_at];
        let modrm_at = if matches!(b, 0x89 | 0x88 | 0xC7 | 0xC6) {
            opcode_at + 1
        } else if b == 0x0F && matches!(text.get(opcode_at + 1), Some(0x11 | 0x29 | 0x7F | 0xD6)) {
            opcode_at + 2
        } else if b == 0xC5 && matches!(text.get(opcode_at + 2), Some(0x11 | 0x29 | 0x7F | 0xD6)) {
            opcode_at + 3
        } else {
            at += 1;
            continue;
        };
        if text.get(modrm_at).is_none_or(|m| m & 0xC7 != 0x05) {
            at += 1;
            continue;
        }
        let address = base + at as u64;
        if let Some(ins) = x64::decode(image, address).filter(|i| i.rip_relative) {
            let target = (address + ins.length as u64).wrapping_add(ins.displacement as u64);
            if (wanted.contains(&(target >> 3)) || wanted.contains(&((target + 7) >> 3)))
                && let Some((start, _)) = image.function_at(address)
            {
                functions.insert(start);
            }
        }
        at += 1;
    }
    functions
}
