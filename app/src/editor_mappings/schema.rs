//! Engine schema: what each class really has, put over mappings that are short
//! of it.
//!
//! Mappings dumped from a game hold only what a build without editor data
//! reflects. A package the editor saved counted through every property, so
//! from the first missing one onwards each number lands on the wrong property.
//! Refraction's `RefractionSchemaDump` commandlet writes the editor's own
//! layout of every class and struct; this completes a copy of the mappings
//! from it. The mappings file itself is never touched.

use std::path::{Path, PathBuf};

use serde_json::Value;

use crate::usmap::{Mappings, Prop, PropType, Schema, code, type_code};

pub fn file_name(major: u32, minor: u32) -> String {
    format!("EngineSchema-{major}.{minor}.json")
}

/// Beside the mappings or in a folder above them: the one named for this engine,
/// else an unnamed `EngineSchema.json` (checked against the engine it names).
pub fn locate(mappings: &Path, major: u32, minor: u32) -> Option<PathBuf> {
    let wanted = file_name(major, minor);
    let mut dir = mappings.parent();
    while let Some(d) = dir {
        for candidate in [d.join(&wanted), d.join("EngineSchema.json")] {
            if candidate.is_file() {
                return Some(candidate);
            }
        }
        dir = d.parent();
    }
    None
}

fn same(a: &str, b: &str) -> bool {
    a.eq_ignore_ascii_case(b)
}

fn width(entry: &Value) -> u16 {
    entry.get("ArraySize").and_then(Value::as_u64).unwrap_or(1).clamp(1, 255) as u16
}

fn read_type(described: &Value) -> PropType {
    let type_name = described.get("Type").and_then(Value::as_str).unwrap_or("ObjectProperty");
    let str_field = |k: &str| described.get(k).and_then(Value::as_str).map(str::to_string);
    let child = |k: &str| described.get(k).filter(|v| v.is_object()).map(|v| Box::new(read_type(v)));
    let code = type_code(type_name).unwrap_or(4);
    match code {
        code::STRUCT => PropType { code, name: str_field("StructType"), inner: None, value: None },
        code::ENUM => PropType {
            code,
            name: str_field("EnumName"),
            inner: Some(child("InnerType").unwrap_or_else(|| Box::new(PropType::simple(code::BYTE)))),
            value: None,
        },
        code::BYTE if str_field("EnumName").is_some() => {
            PropType { code: code::ENUM, name: str_field("EnumName"), inner: Some(Box::new(PropType::simple(code::BYTE))), value: None }
        }
        code::ARRAY | code::SET | code::OPTIONAL => PropType { code, name: None, inner: child("InnerType"), value: None },
        code::MAP => PropType { code, name: None, inner: child("InnerType"), value: child("ValueType") },
        _ => PropType::simple(code),
    }
}

/// Whether the mappings name the same properties in the same places the engine does.
fn agrees(schema: &Schema, listed: &[Value]) -> bool {
    let mut index = 0u16;
    for entry in listed {
        let name = entry.get("Name").and_then(Value::as_str).unwrap_or("");
        let w = width(entry);
        let Some(p) = schema.props.iter().find(|p| p.index == index) else { return false };
        if !same(&p.name, name) || p.array_dim as u16 != w {
            return false;
        }
        index += w;
    }
    index == schema.prop_count
}

/// Whether the mappings' list is the engine's list with things taken out of it.
fn completes(schema: &Schema, listed: &[Value]) -> bool {
    let names: Vec<&str> = listed.iter().map(|e| e.get("Name").and_then(Value::as_str).unwrap_or("")).collect();
    let mut props: Vec<&Prop> = schema.props.iter().filter(|p| p.index < schema.prop_count).collect();
    props.sort_by_key(|p| p.index);
    let mut at = 0;
    for p in props {
        while at < names.len() && !same(names[at], &p.name) {
            at += 1;
        }
        if at == names.len() {
            return false;
        }
        at += 1;
    }
    true
}

/// The engine's list, keeping what the mappings already say about a property (its type and spelling).
fn rebuild(schema: &mut Schema, listed: &[Value]) {
    let known: Vec<Prop> = std::mem::take(&mut schema.props);
    let mut index = 0u16;
    for entry in listed {
        let Some(name) = entry.get("Name").and_then(Value::as_str) else { continue };
        let w = width(entry);
        let (name, ty) = match known.iter().find(|p| same(&p.name, name)) {
            Some(p) => (p.name.clone(), p.ty.clone()),
            None => (name.to_string(), read_type(entry)),
        };
        schema.props.push(Prop { index, array_dim: w as u8, name, ty });
        index += w;
    }
    schema.prop_count = index;
}

/// Puts the schema over `mappings`. Returns a summary line.
pub fn apply(mappings: &mut Mappings, file: &Path, major: u32, minor: u32) -> Result<String, String> {
    let text = std::fs::read_to_string(file).map_err(|e| format!("Cannot read {}: {e}", file.display()))?;
    let written: Value = serde_json::from_str(text.trim_start_matches('\u{feff}')).map_err(|e| format!("{}: {e}", file.display()))?;

    // A dump from another engine is a confident wrong answer, so it is refused outright.
    let engine = written.get("$Engine");
    let said = (
        engine.and_then(|e| e.get("Major")).and_then(Value::as_u64),
        engine.and_then(|e| e.get("Minor")).and_then(Value::as_u64),
    );
    if said != (Some(major as u64), Some(minor as u64)) {
        return Err(format!(
            "the engine schema at {} is not from UE {major}.{minor}; dump one from a {major}.{minor} editor as {}",
            file.display(),
            file_name(major, minor)
        ));
    }

    let (mut completed, mut added, mut reordered, mut refused) = (0, 0, 0, 0);
    let Some(entries) = written.as_object() else { return Err(format!("{} is not a JSON object", file.display())) };
    for (name, entry) in entries {
        let Some(listed) = entry.get("Properties").and_then(Value::as_array) else { continue };
        let slots = entry.get("Slots").and_then(Value::as_u64).unwrap_or(0);
        match mappings.schemas.get_mut(name) {
            None => {
                let mut schema = Schema {
                    name: name.clone(),
                    super_name: entry.get("Super").and_then(Value::as_str).map(str::to_string),
                    prop_count: 0,
                    props: Vec::new(),
                };
                rebuild(&mut schema, listed);
                mappings.schemas.insert(name.clone(), schema);
                added += 1;
            }
            Some(schema) if schema.prop_count as u64 >= slots => {
                if !agrees(schema, listed) {
                    rebuild(schema, listed);
                    reordered += 1;
                }
            }
            Some(schema) if completes(schema, listed) => {
                rebuild(schema, listed);
                completed += 1;
            }
            Some(_) => refused += 1,
        }
    }
    Ok(format!("engine schema: completed {completed}, added {added}, reordered {reordered}, left alone {refused}"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn completes_a_short_class() {
        let mut m = Mappings::default();
        m.schemas.insert(
            "Node".into(),
            Schema {
                name: "Node".into(),
                super_name: None,
                prop_count: 2,
                props: vec![
                    Prop { index: 0, array_dim: 1, name: "NodeGUID".into(), ty: PropType::simple(9) },
                    Prop { index: 1, array_dim: 1, name: "Pos".into(), ty: PropType::simple(2) },
                ],
            },
        );
        let dir = std::env::temp_dir().join(format!("prism-schema-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("EngineSchema-5.4.json");
        let dump = json!({
            "$Engine": {"Major": 5, "Minor": 4, "Patch": 0},
            "Node": {"Slots": 3, "Properties": [
                {"Name": "NodeGuid", "Type": "StructProperty", "StructType": "Guid"},
                {"Name": "Comment", "Type": "StrProperty"},
                {"Name": "Pos", "Type": "IntProperty"}
            ]}
        });
        std::fs::write(&file, dump.to_string()).unwrap();
        let summary = apply(&mut m, &file, 5, 4).unwrap();
        assert!(summary.contains("completed 1"), "{summary}");
        let node = &m.schemas["Node"];
        assert_eq!(node.prop_count, 3);
        assert_eq!(node.props[0].name, "NodeGUID");
        assert_eq!(node.props[1].name, "Comment");
        assert_eq!(node.props[2].index, 2);
        assert!(apply(&mut m, &file, 5, 3).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }

    /// Applies a real dump to real mappings: PRISM_TEST_SCHEMA (EngineSchema-<maj>.<min>.json) over PRISM_TEST_USMAP.
    #[test]
    fn applies_local_schema() {
        let (Ok(schema), Ok(usmap)) = (std::env::var("PRISM_TEST_SCHEMA"), std::env::var("PRISM_TEST_USMAP")) else { return };
        let mut m = Mappings::load(Path::new(&usmap)).unwrap();
        let before = m.schemas.get("NiagaraScript").map(|s| s.prop_count);
        let summary = apply(&mut m, Path::new(&schema), 5, 4).unwrap();
        println!("{summary}; NiagaraScript {before:?} -> {:?}", m.schemas.get("NiagaraScript").map(|s| s.prop_count));
    }
}
