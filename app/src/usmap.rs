//! `.usmap` type mappings: the property layouts of every class and struct in a
//! build, which unversioned packages need to be read.
//!
//! Reads every published version (0 to 4, plus the version 5 variant that
//! adds an engine version to the versioning block) with any of the
//! compression methods (none, Oodle, Brotli, Zstandard). Writes version 4,
//! uncompressed, which every reader understands.

use std::collections::BTreeMap;
use std::io::Read;
use std::path::Path;

const MAGIC: u16 = 0x30C4;
const LATEST_WRITTEN: u8 = 4;

/// Version 2 widened name lengths to 16 bits.
const LONG_FNAME: u8 = 2;
/// Version 3 widened enum member counts to 16 bits.
const LARGE_ENUMS: u8 = 3;
/// Version 4 stores each enum member's value.
const EXPLICIT_ENUM_VALUES: u8 = 4;
/// Mirror's version 5: an FEngineVersion ahead of the package versions.
const ENGINE_VERSIONING: u8 = 5;

pub mod code {
    pub const BYTE: u8 = 0;
    pub const ARRAY: u8 = 8;
    pub const STRUCT: u8 = 9;
    pub const MAP: u8 = 24;
    pub const SET: u8 = 25;
    pub const ENUM: u8 = 26;
    pub const OPTIONAL: u8 = 28;
}

/// Names of the property type codes, as CUE4Parse and Unreal spell them.
pub const TYPE_NAMES: &[&str] = &[
    "ByteProperty", "BoolProperty", "IntProperty", "FloatProperty", "ObjectProperty", "NameProperty",
    "DelegateProperty", "DoubleProperty", "ArrayProperty", "StructProperty", "StrProperty", "TextProperty",
    "InterfaceProperty", "MulticastDelegateProperty", "WeakObjectProperty", "LazyObjectProperty",
    "AssetObjectProperty", "SoftObjectProperty", "UInt64Property", "UInt32Property", "UInt16Property",
    "Int64Property", "Int16Property", "Int8Property", "MapProperty", "SetProperty", "EnumProperty",
    "FieldPathProperty", "OptionalProperty", "Utf8StrProperty", "AnsiStrProperty", "ClassProperty",
    "MulticastInlineDelegateProperty", "SoftClassProperty", "VerseStringProperty", "VerseDynamicProperty",
    "VerseFunctionProperty",
];

#[allow(dead_code)] // used by the class/schema answers
pub fn type_name(code: u8) -> &'static str {
    TYPE_NAMES.get(code as usize).copied().unwrap_or("Unknown")
}

pub fn type_code(name: &str) -> Option<u8> {
    TYPE_NAMES.iter().position(|n| *n == name).map(|i| i as u8)
}

#[derive(Clone, Debug, PartialEq)]
pub struct PropType {
    pub code: u8,
    /// The struct of a struct property, or the enum of an enum property.
    pub name: Option<String>,
    /// Element type of arrays, sets and optionals; key of maps; underlying type of enums.
    pub inner: Option<Box<PropType>>,
    /// Value type of maps.
    pub value: Option<Box<PropType>>,
}

impl PropType {
    pub fn simple(code: u8) -> Self {
        Self { code, name: None, inner: None, value: None }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Prop {
    /// First slot this property takes (fixed-size arrays take `array_dim` slots).
    pub index: u16,
    pub array_dim: u8,
    pub name: String,
    pub ty: PropType,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Schema {
    pub name: String,
    pub super_name: Option<String>,
    /// Total slots, counting every element of fixed-size arrays.
    pub prop_count: u16,
    pub props: Vec<Prop>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CustomVersion {
    pub guid: [u8; 16],
    pub version: i32,
}

impl CustomVersion {
    /// The GUID as Unreal prints it: four 32-bit words in hex.
    pub fn guid_string(&self) -> String {
        let word = |i: usize| u32::from_le_bytes(self.guid[i * 4..i * 4 + 4].try_into().unwrap());
        format!("{:08X}{:08X}{:08X}{:08X}", word(0), word(1), word(2), word(3))
    }
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Versioning {
    pub ue4: i32,
    pub ue5: i32,
    pub custom: Vec<CustomVersion>,
    pub net_cl: u32,
}

#[derive(Clone, Debug, Default)]
pub struct Mappings {
    pub versioning: Option<Versioning>,
    /// Members as (value, name without the enum prefix), in declaration order.
    pub enums: BTreeMap<String, Vec<(i64, String)>>,
    pub schemas: BTreeMap<String, Schema>,
}

// ------------------------------------------------------------------ reading

struct Reader<'a> {
    data: &'a [u8],
    at: usize,
}

impl<'a> Reader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self { data, at: 0 }
    }

    fn bytes(&mut self, n: usize) -> Result<&'a [u8], String> {
        let end = self.at.checked_add(n).filter(|&e| e <= self.data.len()).ok_or("unexpected end of mappings")?;
        let out = &self.data[self.at..end];
        self.at = end;
        Ok(out)
    }

    fn u8(&mut self) -> Result<u8, String> {
        Ok(self.bytes(1)?[0])
    }
    fn u16(&mut self) -> Result<u16, String> {
        Ok(u16::from_le_bytes(self.bytes(2)?.try_into().unwrap()))
    }
    fn u32(&mut self) -> Result<u32, String> {
        Ok(u32::from_le_bytes(self.bytes(4)?.try_into().unwrap()))
    }
    fn i32(&mut self) -> Result<i32, String> {
        Ok(self.u32()? as i32)
    }
    fn i64(&mut self) -> Result<i64, String> {
        Ok(i64::from_le_bytes(self.bytes(8)?.try_into().unwrap()))
    }

    /// An Unreal FString: length with the terminator, negative for UTF-16.
    fn fstring(&mut self) -> Result<String, String> {
        let len = self.i32()?;
        if len == 0 {
            return Ok(String::new());
        }
        if len < 0 {
            let units = self.bytes((-(len as i64) as usize) * 2)?;
            let wide: Vec<u16> = units.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
            return Ok(String::from_utf16_lossy(&wide).trim_end_matches('\0').to_string());
        }
        let raw = self.bytes(len as usize)?;
        Ok(String::from_utf8_lossy(raw).trim_end_matches('\0').to_string())
    }
}

impl Mappings {
    pub fn load(path: &Path) -> Result<Self, String> {
        let data = std::fs::read(path).map_err(|e| format!("Cannot read {}: {e}", path.display()))?;
        Self::parse(&data).map_err(|e| format!("{}: {e}", path.display()))
    }

    pub fn parse(data: &[u8]) -> Result<Self, String> {
        let mut r = Reader::new(data);
        if r.u16()? != MAGIC {
            return Err("not a usmap file".into());
        }
        let version = r.u8()?;
        if version > ENGINE_VERSIONING {
            return Err(format!("usmap version {version} is newer than Prism knows"));
        }

        let mut versioning = None;
        if version >= 1 && r.i32()? != 0 {
            if version == ENGINE_VERSIONING {
                // FEngineVersion: major, minor, patch, changelist, branch.
                r.bytes(2 + 2 + 2 + 4)?;
                r.fstring()?;
            }
            let ue4 = r.i32()?;
            let ue5 = r.i32()?;
            let count = r.i32()?.max(0) as usize;
            let mut custom = Vec::with_capacity(count);
            for _ in 0..count {
                let guid: [u8; 16] = r.bytes(16)?.try_into().unwrap();
                custom.push(CustomVersion { guid, version: r.i32()? });
            }
            versioning = Some(Versioning { ue4, ue5, custom, net_cl: r.u32()? });
        }

        let method = r.u8()?;
        let compressed = r.u32()? as usize;
        let size = r.u32()? as usize;
        let payload = r.bytes(compressed)?;
        let body = decompress(method, payload, size)?;
        let effective = if version == ENGINE_VERSIONING { EXPLICIT_ENUM_VALUES } else { version };
        let mut mappings = parse_body(&body, effective)?;
        mappings.versioning = versioning;
        Ok(mappings)
    }
}

fn decompress(method: u8, payload: &[u8], size: usize) -> Result<Vec<u8>, String> {
    match method {
        0 => Ok(payload.to_vec()),
        1 => {
            let mut out = vec![0u8; size];
            let n = oozextract::Extractor::new()
                .read_from_slice(payload, &mut out)
                .map_err(|e| format!("Oodle decompression failed: {e:?}"))?;
            if n != size {
                return Err(format!("Oodle decompressed {n} of {size} bytes"));
            }
            Ok(out)
        }
        2 => {
            let mut out = Vec::with_capacity(size);
            brotli_decompressor::Decompressor::new(payload, 4096)
                .read_to_end(&mut out)
                .map_err(|e| format!("Brotli decompression failed: {e}"))?;
            Ok(out)
        }
        3 => {
            let mut out = Vec::with_capacity(size);
            let mut input = payload;
            ruzstd::decoding::StreamingDecoder::new(&mut input)
                .map_err(|e| format!("Zstandard decompression failed: {e}"))?
                .read_to_end(&mut out)
                .map_err(|e| format!("Zstandard decompression failed: {e}"))?;
            Ok(out)
        }
        other => Err(format!("unknown usmap compression {other}")),
    }
}

fn parse_body(body: &[u8], version: u8) -> Result<Mappings, String> {
    let mut r = Reader::new(body);
    let name_count = r.u32()? as usize;
    let mut names = Vec::with_capacity(name_count);
    for _ in 0..name_count {
        let len = if version >= LONG_FNAME { r.u16()? as usize } else { r.u8()? as usize };
        names.push(String::from_utf8_lossy(r.bytes(len)?).into_owned());
    }
    let name = |r: &mut Reader| -> Result<Option<String>, String> {
        let i = r.i32()?;
        if i < 0 {
            return Ok(None);
        }
        names.get(i as usize).cloned().map(Some).ok_or_else(|| format!("name index {i} out of range"))
    };

    let mut mappings = Mappings::default();
    let enum_count = r.u32()?;
    for _ in 0..enum_count {
        let enum_name = name(&mut r)?.unwrap_or_default();
        let count = if version >= LARGE_ENUMS { r.u16()? as usize } else { r.u8()? as usize };
        let mut members = Vec::with_capacity(count);
        for i in 0..count {
            if version >= EXPLICIT_ENUM_VALUES {
                let value = r.i64()?;
                members.push((value, name(&mut r)?.unwrap_or_default()));
            } else {
                members.push((i as i64, name(&mut r)?.unwrap_or_default()));
            }
        }
        // The first of two enums with one name wins, as in CUE4Parse.
        mappings.enums.entry(enum_name).or_insert(members);
    }

    fn prop_type(r: &mut Reader, name: &dyn Fn(&mut Reader) -> Result<Option<String>, String>) -> Result<PropType, String> {
        let code = r.u8()?;
        let mut ty = PropType::simple(code);
        match code {
            code::STRUCT => ty.name = name(r)?,
            code::ENUM => {
                ty.inner = Some(Box::new(prop_type(r, name)?));
                ty.name = name(r)?;
            }
            code::ARRAY | code::SET | code::OPTIONAL => ty.inner = Some(Box::new(prop_type(r, name)?)),
            code::MAP => {
                ty.inner = Some(Box::new(prop_type(r, name)?));
                ty.value = Some(Box::new(prop_type(r, name)?));
            }
            _ => {}
        }
        Ok(ty)
    }

    let schema_count = r.u32()?;
    for _ in 0..schema_count {
        let schema_name = name(&mut r)?.unwrap_or_default();
        let super_name = name(&mut r)?;
        let prop_count = r.u16()?;
        let serializable = r.u16()?;
        let mut props = Vec::with_capacity(serializable as usize);
        for _ in 0..serializable {
            let index = r.u16()?;
            let array_dim = r.u8()?;
            let prop_name = name(&mut r)?.unwrap_or_default();
            let ty = prop_type(&mut r, &name)?;
            props.push(Prop { index, array_dim, name: prop_name, ty });
        }
        mappings.schemas.entry(schema_name.clone()).or_insert(Schema { name: schema_name, super_name, prop_count, props });
    }
    Ok(mappings)
}

// ------------------------------------------------------------------ writing

impl Mappings {
    /// Version 4, uncompressed. The versioning block is written when present.
    pub fn to_bytes(&self) -> Vec<u8> {
        let mut names: Vec<&str> = Vec::new();
        let mut index: std::collections::HashMap<&str, i32> = std::collections::HashMap::new();
        // Names are numbered in first-use order: enums first, then schemas.
        fn add<'a>(s: &'a str, names: &mut Vec<&'a str>, index: &mut std::collections::HashMap<&'a str, i32>) -> i32 {
            *index.entry(s).or_insert_with(|| {
                names.push(s);
                (names.len() - 1) as i32
            })
        }
        fn opt<'a>(s: Option<&'a String>, names: &mut Vec<&'a str>, index: &mut std::collections::HashMap<&'a str, i32>) -> i32 {
            s.map_or(-1, |s| add(s, names, index))
        }
        fn write_type<'a>(out: &mut Vec<u8>, t: &'a PropType, names: &mut Vec<&'a str>, index: &mut std::collections::HashMap<&'a str, i32>) {
            // A missing element type is written as a byte property.
            fn child<'a>(out: &mut Vec<u8>, t: Option<&'a PropType>, names: &mut Vec<&'a str>, index: &mut std::collections::HashMap<&'a str, i32>) {
                match t {
                    Some(t) => write_type(out, t, names, index),
                    None => out.push(code::BYTE),
                }
            }
            out.push(t.code);
            match t.code {
                code::STRUCT => out.extend(opt(t.name.as_ref(), names, index).to_le_bytes()),
                code::ENUM => {
                    child(out, t.inner.as_deref(), names, index);
                    out.extend(opt(t.name.as_ref(), names, index).to_le_bytes());
                }
                code::ARRAY | code::SET | code::OPTIONAL => child(out, t.inner.as_deref(), names, index),
                code::MAP => {
                    child(out, t.inner.as_deref(), names, index);
                    child(out, t.value.as_deref(), names, index);
                }
                _ => {}
            }
        }

        let mut enum_data = Vec::new();
        for (enum_name, members) in &self.enums {
            enum_data.extend(add(enum_name, &mut names, &mut index).to_le_bytes());
            enum_data.extend((members.len().min(u16::MAX as usize) as u16).to_le_bytes());
            for (value, member) in members.iter().take(u16::MAX as usize) {
                enum_data.extend(value.to_le_bytes());
                enum_data.extend(add(member, &mut names, &mut index).to_le_bytes());
            }
        }

        let mut schema_data = Vec::new();
        for (schema_name, schema) in &self.schemas {
            schema_data.extend(add(schema_name, &mut names, &mut index).to_le_bytes());
            schema_data.extend(opt(schema.super_name.as_ref(), &mut names, &mut index).to_le_bytes());
            schema_data.extend(schema.prop_count.to_le_bytes());
            schema_data.extend((schema.props.len() as u16).to_le_bytes());
            for p in &schema.props {
                schema_data.extend(p.index.to_le_bytes());
                schema_data.push(p.array_dim);
                schema_data.extend(add(&p.name, &mut names, &mut index).to_le_bytes());
                write_type(&mut schema_data, &p.ty, &mut names, &mut index);
            }
        }

        let mut body = Vec::with_capacity(enum_data.len() + schema_data.len() + names.len() * 24);
        body.extend((names.len() as u32).to_le_bytes());
        for n in &names {
            let bytes = n.as_bytes();
            let len = bytes.len().min(u16::MAX as usize);
            body.extend((len as u16).to_le_bytes());
            body.extend(&bytes[..len]);
        }
        body.extend((self.enums.len() as u32).to_le_bytes());
        body.extend(enum_data);
        body.extend((self.schemas.len() as u32).to_le_bytes());
        body.extend(schema_data);

        let mut out = Vec::with_capacity(body.len() + 64);
        out.extend(MAGIC.to_le_bytes());
        out.push(LATEST_WRITTEN);
        match &self.versioning {
            Some(v) => {
                out.extend(1i32.to_le_bytes());
                out.extend(v.ue4.to_le_bytes());
                out.extend(v.ue5.to_le_bytes());
                out.extend((v.custom.len() as i32).to_le_bytes());
                for c in &v.custom {
                    out.extend(c.guid);
                    out.extend(c.version.to_le_bytes());
                }
                out.extend(v.net_cl.to_le_bytes());
            }
            None => out.extend(0i32.to_le_bytes()),
        }
        out.push(0); // uncompressed
        out.extend((body.len() as u32).to_le_bytes());
        out.extend((body.len() as u32).to_le_bytes());
        out.extend(body);
        out
    }

    /// Writes beside the destination first and renames, so a reader never sees half a file.
    pub fn write(&self, path: &Path) -> Result<(), String> {
        let partial = path.with_extension("usmap.partial");
        std::fs::write(&partial, self.to_bytes()).map_err(|e| format!("Cannot write {}: {e}", partial.display()))?;
        std::fs::rename(&partial, path).map_err(|e| format!("Cannot write {}: {e}", path.display()))
    }

    /// Adds every schema and enum of `other` this one lacks. Existing entries win.
    pub fn fill_from(&mut self, other: &Mappings) -> usize {
        let mut added = 0;
        for (name, schema) in &other.schemas {
            if !self.schemas.contains_key(name) {
                self.schemas.insert(name.clone(), schema.clone());
                added += 1;
            }
        }
        for (name, members) in &other.enums {
            self.enums.entry(name.clone()).or_insert_with(|| members.clone());
        }
        added
    }

    /// The schema and every parent it names, nearest first.
    #[allow(dead_code)] // used by the class/schema answers
    pub fn super_chain(&self, name: &str) -> Vec<&Schema> {
        let mut chain = Vec::new();
        let mut current = self.schemas.get(name);
        while let Some(schema) = current {
            if chain.iter().any(|s: &&Schema| s.name == schema.name) {
                break;
            }
            chain.push(schema);
            current = schema.super_name.as_deref().and_then(|s| self.schemas.get(s));
        }
        chain
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Mappings {
        let mut m = Mappings::default();
        m.enums.insert("EColor".into(), vec![(0, "Red".into()), (5, "Blue".into()), (6, "EColor_MAX".into())]);
        m.schemas.insert(
            "Thing".into(),
            Schema {
                name: "Thing".into(),
                super_name: Some("Object".into()),
                prop_count: 4,
                props: vec![
                    Prop { index: 0, array_dim: 2, name: "Pair".into(), ty: PropType::simple(2) },
                    Prop {
                        index: 2,
                        array_dim: 1,
                        name: "Color".into(),
                        ty: PropType { code: code::ENUM, name: Some("EColor".into()), inner: Some(Box::new(PropType::simple(code::BYTE))), value: None },
                    },
                    Prop {
                        index: 3,
                        array_dim: 1,
                        name: "Lookup".into(),
                        ty: PropType {
                            code: code::MAP,
                            name: None,
                            inner: Some(Box::new(PropType::simple(5))),
                            value: Some(Box::new(PropType { code: code::STRUCT, name: Some("Vector".into()), inner: None, value: None })),
                        },
                    },
                ],
            },
        );
        m
    }

    #[test]
    fn round_trip() {
        let mut m = sample();
        m.versioning = Some(Versioning { ue4: 522, ue5: 1009, custom: vec![CustomVersion { guid: [7; 16], version: 3 }], net_cl: 1 });
        let back = Mappings::parse(&m.to_bytes()).unwrap();
        assert_eq!(back.schemas, m.schemas);
        assert_eq!(back.enums, m.enums);
        assert_eq!(back.versioning, m.versioning);
    }

    #[test]
    fn fill_keeps_existing() {
        let mut editor = sample();
        let mut cooked = sample();
        cooked.schemas.get_mut("Thing").unwrap().prop_count = 1;
        cooked.schemas.insert("Other".into(), Schema { name: "Other".into(), super_name: None, prop_count: 0, props: vec![] });
        assert_eq!(editor.fill_from(&cooked), 1);
        assert_eq!(editor.schemas["Thing"].prop_count, 4);
        assert!(editor.schemas.contains_key("Other"));
    }
}

#[cfg(test)]
mod local_files {
    /// Reads a real compressed mappings file when one is present on this machine.
    #[test]
    fn reads_local_usmap() {
        let Ok(path) = std::env::var("PRISM_TEST_USMAP") else { return };
        let m = super::Mappings::load(std::path::Path::new(&path)).unwrap();
        assert!(m.schemas.len() > 1000, "{} schemas", m.schemas.len());
        let again = super::Mappings::parse(&m.to_bytes()).unwrap();
        assert_eq!(again.schemas.len(), m.schemas.len());
        assert_eq!(again.enums.len(), m.enums.len());
        eprintln!("{} schemas, {} enums, versioning {:?}", m.schemas.len(), m.enums.len(), m.versioning.as_ref().map(|v| v.custom.len()));
    }
}

#[cfg(test)]
mod compare_files {
    /// Prints one schema from two mappings files: PRISM_CMP_A, PRISM_CMP_B, PRISM_CMP_TYPES (comma list).
    #[test]
    fn compare_local() {
        let (Ok(a), Ok(b), Ok(types)) = (std::env::var("PRISM_CMP_A"), std::env::var("PRISM_CMP_B"), std::env::var("PRISM_CMP_TYPES")) else { return };
        let a = super::Mappings::load(std::path::Path::new(&a)).unwrap();
        let b = super::Mappings::load(std::path::Path::new(&b)).unwrap();
        for t in types.split(',') {
            for (label, m) in [("A", &a), ("B", &b)] {
                match m.schemas.get(t) {
                    Some(s) => eprintln!("{label} {t} : {:?} count {} -> {:?}", s.super_name, s.prop_count, s.props.iter().map(|p| format!("{}:{}", p.name, super::type_name(p.ty.code))).collect::<Vec<_>>()),
                    None => eprintln!("{label} {t} missing"),
                }
            }
        }
    }
}
