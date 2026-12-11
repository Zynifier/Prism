//! Merges a package's editor-only companion (the `.o.uasset` optional segment
//! UEFN builds ship) into its cooked exports.
//!
//! The cooked package holds what the game needs; the companion, written by
//! the editor, holds the rest: editor-only properties of the same objects
//! (a Niagara script's graph source, version data, validation rules) and
//! objects only the editor has (graphs, nodes and their pins). Both arrive as
//! CUE4Parse export JSON; the result is one export list in the cooked shape.
//!
//! Rules, by what the files themselves don't say:
//! * An editor export matches the cooked export with the same path and type.
//!   A companion may keep an object's editor fields in a separate
//!   `<Object>EditorOnlyData` export.
//! * The companion fills fields the cooked object lacks; structs merge field
//!   by field; arrays listed in `ARRAY_KEYS` match entries by a key inside
//!   them.
//! * An export whose companion read failed inside its properties, or that was
//!   read without the editor's layout while the cooked object has properties,
//!   is misaligned: its values sit in the wrong slots, so the cooked copy is
//!   kept as is and flagged `EditorCompanionIgnored`.
//! * Companion-only exports are appended; references into the package are
//!   renumbered to the merged list.

use std::collections::HashMap;

use serde_json::{Map, Value};

/// Classes whose companion properties replace the cooked ones: the cook empties them.
const REPLACE_PROPERTIES_TYPES: &[&str] = &["NiagaraValidationRuleSet"];

/// Properties that come out wrong from a companion read without the editor layout.
/// A Niagara script has editor-only properties ahead of UsageId, so without the
/// layout its slot holds the version guid one byte along.
const UNRELIABLE_WITHOUT_EDITOR_LAYOUT: &[(&str, &[&str])] = &[("NiagaraScript", &["UsageId"])];

/// Array properties whose entries are matched by a field inside them rather than by
/// position: (property, key path, append entries without a key when the cooked array is empty).
const ARRAY_KEYS: &[(&str, &str, bool)] = &[("VersionData", "Version.VersionGuid", true), ("EmitterHandles", "Id", false)];

const EDITOR_ONLY_DATA_SUFFIX: &str = "EditorOnlyData";

#[derive(Debug, Default, PartialEq)]
pub struct Outcome {
    pub merged: usize,
    pub appended: usize,
    pub ignored: usize,
}

/// The text between the outer quotes of `Class'Outer:Name'`, with `:` as `.`.
fn relative_name(name: &str) -> String {
    let relative = match (name.find('\''), name.rfind('\'')) {
        (Some(first), Some(last)) if last > first => &name[first + 1..last],
        _ => name,
    };
    relative.replace(':', ".")
}

fn object_path(export: &Value) -> String {
    let name = export.get("Name").and_then(Value::as_str).unwrap_or("");
    match export.get("Outer").and_then(|o| o.get("ObjectName")).and_then(Value::as_str) {
        Some(outer) if !outer.is_empty() => format!("{}.{name}", relative_name(outer)),
        _ => name.to_string(),
    }
}

fn type_of(export: &Value) -> &str {
    export.get("Type").and_then(Value::as_str).unwrap_or("")
}

fn is_reference(v: &Value) -> bool {
    v.as_object().is_some_and(|o| o.contains_key("ObjectPath"))
}

fn select<'a>(value: &'a Value, path: &str) -> Option<&'a Value> {
    path.split('.').try_fold(value, |v, key| v.get(key))
}

fn key_of(entry: &Value, path: &str) -> Option<String> {
    match select(entry, path)? {
        Value::String(s) => Some(s.to_ascii_lowercase()),
        Value::Number(n) => Some(n.to_string()),
        Value::Bool(b) => Some(b.to_string()),
        _ => None,
    }
}

fn merge_fields(cooked: &mut Map<String, Value>, editor: &Map<String, Value>, replace: bool) {
    for (name, value) in editor {
        let take = match cooked.get(name) {
            None => true,
            Some(existing) => replace || (existing.is_null() && !value.is_null()),
        };
        if take {
            cooked.insert(name.clone(), value.clone());
            continue;
        }
        let existing = cooked.get_mut(name).unwrap();
        match (existing, value) {
            (Value::Object(c), Value::Object(e)) if !c.contains_key("ObjectPath") && !e.contains_key("ObjectPath") => {
                merge_fields(c, e, false);
            }
            (Value::Array(c), Value::Array(e)) => match ARRAY_KEYS.iter().find(|(prop, _, _)| prop == name) {
                Some((_, key, append_unkeyed)) => {
                    let append = *append_unkeyed && c.is_empty();
                    merge_by_identity(c, e, key, append);
                }
                None => restore_stripped_references(c, e),
            },
            _ => {}
        }
    }
}

fn merge_by_identity(cooked: &mut Vec<Value>, editor: &[Value], key: &str, append_unkeyed: bool) {
    // A cook can strip the key itself (emitter handles lose their Id). The entries of one
    // object's array still line up, so with no keys to go by they are matched in order.
    if !cooked.is_empty() && cooked.len() == editor.len() && cooked.iter().all(|c| key_of(c, key).is_none()) {
        for (c, e) in cooked.iter_mut().zip(editor) {
            if let (Some(c), Some(e)) = (c.as_object_mut(), e.as_object()) {
                merge_fields(c, e, false);
            }
        }
        return;
    }
    for entry in editor.iter().filter(|e| e.is_object()) {
        let id = key_of(entry, key);
        let target = id.as_ref().and_then(|id| cooked.iter().position(|c| c.is_object() && key_of(c, key).as_ref() == Some(id)));
        match target {
            Some(i) => {
                if let (Some(c), Some(e)) = (cooked[i].as_object_mut(), entry.as_object()) {
                    merge_fields(c, e, false);
                }
            }
            None if id.is_some() || append_unkeyed => cooked.push(entry.clone()),
            None => {}
        }
    }
}

/// Cooked object arrays keep null slots for editor-only objects. When every surviving
/// reference lines up by name, the companion's references fill those slots.
fn restore_stripped_references(cooked: &mut [Value], editor: &[Value]) {
    if cooked.len() != editor.len() || !cooked.iter().any(Value::is_null) {
        return;
    }
    let name = |v: &Value| v.get("ObjectName").and_then(Value::as_str).map(str::to_ascii_lowercase);
    for (c, e) in cooked.iter().zip(editor) {
        if c.is_null() && e.is_null() {
            continue;
        }
        if !is_reference(e) || name(e).is_none() {
            return;
        }
        if !c.is_null() && (!is_reference(c) || name(c) != name(e)) {
            return;
        }
    }
    for (c, e) in cooked.iter_mut().zip(editor) {
        if c.is_null() {
            *c = e.clone();
        }
    }
}

fn flag_failed(export: &mut Value, in_properties: bool) {
    if let Some(o) = export.as_object_mut() {
        o.insert("EditorReadFailed".into(), Value::Bool(true));
        if in_properties {
            o.insert("EditorPropertiesIncomplete".into(), Value::Bool(true));
        }
    }
}

/// `failed` maps a companion export's position to whether its read failed inside its properties.
pub fn merge(cooked: &mut Vec<Value>, editor: Vec<Value>, package_name: &str, failed: &HashMap<usize, bool>, editor_layout_known: bool) -> Outcome {
    let mut outcome = Outcome::default();
    let mut by_path: HashMap<String, Vec<usize>> = HashMap::new();
    for (i, export) in cooked.iter().enumerate() {
        by_path.entry(object_path(export).to_ascii_lowercase()).or_default().push(i);
    }

    for (position, mut data) in editor.into_iter().enumerate() {
        let path = object_path(&data);
        let editor_type = type_of(&data).to_string();
        let mut target = by_path
            .get(&path.to_ascii_lowercase())
            .and_then(|candidates| candidates.iter().copied().find(|&i| type_of(&cooked[i]) == editor_type));
        let mut split_data = false;
        let read_failed = failed.get(&position).copied();
        let failed_in_properties = read_failed == Some(true);

        let name = data.get("Name").and_then(Value::as_str).unwrap_or("");
        if target.is_none() && name.ends_with(EDITOR_ONLY_DATA_SUFFIX) {
            let base = &path[..path.len() - EDITOR_ONLY_DATA_SUFFIX.len()];
            if let Some(candidates) = by_path.get(&base.to_ascii_lowercase()) {
                if candidates.len() == 1 {
                    target = Some(candidates[0]);
                    split_data = true;
                }
            }
        }

        let Some(index) = target else {
            if read_failed.is_some() {
                flag_failed(&mut data, failed_in_properties);
            }
            if !editor_layout_known {
                if let Some((_, fields)) = UNRELIABLE_WITHOUT_EDITOR_LAYOUT.iter().find(|(t, _)| *t == editor_type) {
                    if let Some(props) = data.get_mut("Properties").and_then(Value::as_object_mut) {
                        for f in *fields {
                            props.remove(*f);
                        }
                    }
                }
            }
            by_path.entry(path.to_ascii_lowercase()).or_default().push(cooked.len());
            cooked.push(data);
            outcome.appended += 1;
            continue;
        };

        let cooked_object = &mut cooked[index];
        let cooked_has_properties = cooked_object.get("Properties").and_then(Value::as_object).is_some_and(|p| !p.is_empty());
        let misaligned = failed_in_properties || (!editor_layout_known && cooked_has_properties);
        if read_failed.is_some() {
            flag_failed(cooked_object, failed_in_properties);
        }
        let Some(target) = cooked_object.as_object_mut() else { continue };
        if misaligned {
            target.insert("EditorCompanionIgnored".into(), Value::Bool(true));
            outcome.ignored += 1;
        } else if let Some(editor_props) = data.get("Properties").and_then(Value::as_object) {
            let props = target.entry("Properties").or_insert_with(|| Value::Object(Map::new()));
            if !props.is_object() {
                *props = Value::Object(Map::new());
            }
            let replace = split_data || REPLACE_PROPERTIES_TYPES.contains(&editor_type.as_str());
            merge_fields(props.as_object_mut().unwrap(), editor_props, replace);
            outcome.merged += 1;
        }
        // Native payloads such as graph pins are stored outside the reflected properties.
        // After a misaligned read only pins, which are searched for, can be trusted.
        if let Some(fields) = data.as_object() {
            for (k, v) in fields {
                if misaligned && k != "Pins" {
                    continue;
                }
                if !target.contains_key(k) {
                    target.insert(k.clone(), v.clone());
                }
            }
        }
    }
    remap_local_references(cooked, package_name);
    outcome
}

/// References into this package name an export by its index in the package it came
/// from; after merging they are renumbered by the export they name.
fn remap_local_references(exports: &mut [Value], package_name: &str) {
    let mut indices: HashMap<String, Vec<usize>> = HashMap::new();
    for (i, export) in exports.iter().enumerate() {
        indices.entry(object_path(export).to_ascii_lowercase()).or_default().push(i);
    }
    let prefix = package_name.to_ascii_lowercase();
    fn walk(v: &mut Value, prefix: &str, package_name: &str, indices: &HashMap<String, Vec<usize>>) {
        match v {
            Value::Object(o) => {
                if let (Some(Value::String(path)), Some(Value::String(name))) = (o.get("ObjectPath"), o.get("ObjectName")) {
                    if let Some((head, tail)) = path.rsplit_once('.') {
                        if head.eq_ignore_ascii_case(prefix) && tail.parse::<usize>().is_ok() {
                            if let Some([only]) = indices.get(&relative_name(name).to_ascii_lowercase()).map(Vec::as_slice) {
                                let fresh = format!("{package_name}.{only}");
                                o.insert("ObjectPath".into(), Value::String(fresh));
                            }
                        }
                    }
                }
                for child in o.values_mut() {
                    walk(child, prefix, package_name, indices);
                }
            }
            Value::Array(a) => {
                for child in a {
                    walk(child, prefix, package_name, indices);
                }
            }
            _ => {}
        }
    }
    for export in exports.iter_mut() {
        walk(export, &prefix, package_name, &indices);
    }
}

// ------------------------------------------------------------------ frames

/// Rewrites a bridge `package` frame that carries a companion into one with the merged
/// export list. Other frames are returned unchanged.
pub fn merge_frame(frame: Vec<u8>) -> Result<Vec<u8>, String> {
    if frame.len() < 8 || &frame[..4] != b"PRB1" {
        return Ok(frame);
    }
    let header_len = u32::from_le_bytes(frame[4..8].try_into().unwrap()) as usize;
    let header_end = 8 + header_len;
    let mut header: Value = serde_json::from_slice(frame.get(8..header_end).ok_or("truncated frame")?).map_err(|e| e.to_string())?;
    if header.get("companion").is_none() {
        return Ok(frame);
    }
    let blob = &frame[header_end..];
    let range = |key: &str| -> Result<&[u8], String> {
        let r = header.get(key).and_then(Value::as_array).ok_or_else(|| format!("frame has no {key}"))?;
        let (start, end) = (r[0].as_u64().unwrap_or(0) as usize, r[1].as_u64().unwrap_or(0) as usize);
        blob.get(start..end).ok_or_else(|| format!("frame range {key} out of bounds"))
    };
    let mut cooked: Vec<Value> = serde_json::from_slice(range("json")?).map_err(|e| e.to_string())?;
    let editor: Vec<Value> = serde_json::from_slice(range("companion")?).map_err(|e| e.to_string())?;
    let failed: HashMap<usize, bool> = header
        .get("companionFailed")
        .and_then(Value::as_object)
        .map(|m| m.iter().filter_map(|(k, v)| Some((k.parse().ok()?, v.as_bool().unwrap_or(false)))).collect())
        .unwrap_or_default();
    let package_name = header.get("packageName").and_then(Value::as_str).unwrap_or("").to_string();
    let outcome = merge(&mut cooked, editor, &package_name, &failed, true);

    let merged = serde_json::to_vec(&cooked).map_err(|e| e.to_string())?;
    let h = header.as_object_mut().unwrap();
    h.remove("companion");
    h.remove("companionFailed");
    h.insert("json".into(), serde_json::json!([0, merged.len()]));
    h.insert(
        "editorCompanion".into(),
        serde_json::json!({ "merged": outcome.merged, "appended": outcome.appended, "ignored": outcome.ignored }),
    );
    let header_bytes = serde_json::to_vec(&header).map_err(|e| e.to_string())?;
    let mut out = Vec::with_capacity(8 + header_bytes.len() + merged.len());
    out.extend_from_slice(b"PRB1");
    out.extend_from_slice(&(header_bytes.len() as u32).to_le_bytes());
    out.extend_from_slice(&header_bytes);
    out.extend_from_slice(&merged);
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    const PKG: &str = "/Game/FX/NS_Test";

    fn reference(class: &str, path: &str, index: usize) -> Value {
        json!({ "ObjectName": format!("{class}'{path}'"), "ObjectPath": format!("{PKG}.{index}") })
    }

    #[test]
    fn fills_missing_fields_and_keeps_cooked_values() {
        let mut cooked = vec![json!({ "Type": "NiagaraScript", "Name": "S", "Properties": { "Usage": "A", "Nested": { "X": 1 } } })];
        let editor = vec![json!({ "Type": "NiagaraScript", "Name": "S", "Properties": { "Usage": "B", "Source": 5, "Nested": { "X": 9, "Y": 2 } } })];
        let o = merge(&mut cooked, editor, PKG, &HashMap::new(), true);
        assert_eq!(o.merged, 1);
        assert_eq!(cooked[0]["Properties"], json!({ "Usage": "A", "Nested": { "X": 1, "Y": 2 }, "Source": 5 }));
    }

    #[test]
    fn replace_types_and_editor_only_data_replace() {
        let mut cooked = vec![
            json!({ "Type": "NiagaraValidationRuleSet", "Name": "R", "Properties": { "Rules": [] } }),
            json!({ "Type": "Material", "Name": "M", "Properties": { "A": 1 } }),
        ];
        let editor = vec![
            json!({ "Type": "NiagaraValidationRuleSet", "Name": "R", "Properties": { "Rules": [1, 2] } }),
            json!({ "Type": "MaterialEditorOnlyData", "Name": "MEditorOnlyData", "Properties": { "A": 3, "B": 4 } }),
        ];
        merge(&mut cooked, editor, PKG, &HashMap::new(), true);
        assert_eq!(cooked[0]["Properties"]["Rules"], json!([1, 2]));
        assert_eq!(cooked[1]["Properties"], json!({ "A": 3, "B": 4 }));
        assert_eq!(cooked.len(), 2);
    }

    #[test]
    fn misaligned_reads_are_ignored_but_keep_pins() {
        let mut cooked = vec![json!({ "Type": "Node", "Name": "N", "Properties": { "A": 1 } })];
        let editor = vec![json!({ "Type": "Node", "Name": "N", "Properties": { "A": 7, "B": 8 }, "Pins": [1], "Other": 2 })];
        let failed = HashMap::from([(0usize, true)]);
        let o = merge(&mut cooked, editor, PKG, &failed, true);
        assert_eq!(o.ignored, 1);
        assert_eq!(cooked[0]["Properties"], json!({ "A": 1 }));
        assert_eq!(cooked[0]["Pins"], json!([1]));
        assert!(cooked[0].get("Other").is_none());
        assert_eq!(cooked[0]["EditorCompanionIgnored"], json!(true));
        assert_eq!(cooked[0]["EditorPropertiesIncomplete"], json!(true));
    }

    #[test]
    fn keyed_arrays_merge_by_identity() {
        let mut cooked = vec![json!({ "Type": "NiagaraEmitter", "Name": "E", "Properties": {
            "VersionData": [ { "Version": { "VersionGuid": "AA" }, "Spawn": 1 } ],
            "EmitterHandles": []
        } })];
        let editor = vec![json!({ "Type": "NiagaraEmitter", "Name": "E", "Properties": {
            "VersionData": [ { "Version": { "VersionGuid": "aa" }, "Spawn": 2, "Graph": 3 }, { "Version": { "VersionGuid": "BB" } } ],
            "EmitterHandles": [ { "Name": "unkeyed" } ]
        } })];
        merge(&mut cooked, editor, PKG, &HashMap::new(), true);
        let versions = &cooked[0]["Properties"]["VersionData"];
        assert_eq!(versions[0], json!({ "Version": { "VersionGuid": "AA" }, "Spawn": 1, "Graph": 3 }));
        assert_eq!(versions.as_array().unwrap().len(), 2);
        assert_eq!(cooked[0]["Properties"]["EmitterHandles"], json!([]));
    }

    #[test]
    fn restores_stripped_references_and_remaps_indices() {
        let mut cooked = vec![
            json!({ "Type": "NiagaraGraphHolder", "Name": "Holder", "Properties": {
                "Nodes": [ reference("NiagaraNode", "Holder:Kept", 1), null ]
            } }),
            json!({ "Type": "NiagaraNode", "Name": "Kept", "Outer": reference("NiagaraGraphHolder", "Holder", 0) }),
        ];
        // In the companion, the holder is export 2 and the nodes 3 and 4 of the whole package.
        let editor = vec![
            json!({ "Type": "NiagaraGraphHolder", "Name": "Holder", "Properties": {
                "Nodes": [ reference("NiagaraNode", "Holder:Kept", 3), reference("NiagaraNode", "Holder:Extra", 4) ]
            } }),
            json!({ "Type": "NiagaraNode", "Name": "Kept", "Outer": reference("NiagaraGraphHolder", "Holder", 2) }),
            json!({ "Type": "NiagaraNode", "Name": "Extra", "Outer": reference("NiagaraGraphHolder", "Holder", 2) }),
        ];
        let o = merge(&mut cooked, editor, PKG, &HashMap::new(), true);
        assert_eq!(o.appended, 1);
        let nodes = &cooked[0]["Properties"]["Nodes"];
        assert_eq!(nodes[0]["ObjectPath"], json!(format!("{PKG}.1")));
        assert_eq!(nodes[1]["ObjectPath"], json!(format!("{PKG}.2")));
        assert_eq!(cooked[2]["Outer"]["ObjectPath"], json!(format!("{PKG}.0")));
    }

    #[test]
    fn keyed_arrays_without_cooked_keys_merge_in_order() {
        let mut cooked = vec![json!({ "Type": "NiagaraSystem", "Name": "S", "Properties": {
            "EmitterHandles": [ { "Name": "A", "Instance": { "Emitter": null } }, { "Name": "B" } ]
        } })];
        let editor = vec![json!({ "Type": "NiagaraSystem", "Name": "S", "Properties": {
            "EmitterHandles": [ { "Name": "A", "Id": "1", "Instance": { "Emitter": 5 } }, { "Name": "B", "Id": "2" } ]
        } })];
        merge(&mut cooked, editor, PKG, &HashMap::new(), true);
        assert_eq!(cooked[0]["Properties"]["EmitterHandles"], json!([
            { "Name": "A", "Id": "1", "Instance": { "Emitter": 5 } }, { "Name": "B", "Id": "2" }
        ]));
    }

    #[test]
    fn unreliable_fields_dropped_without_layout() {
        let mut cooked = vec![];
        let editor = vec![json!({ "Type": "NiagaraScript", "Name": "S", "Properties": { "UsageId": "x", "Usage": "y" } })];
        merge(&mut cooked, editor, PKG, &HashMap::new(), false);
        assert_eq!(cooked[0]["Properties"], json!({ "Usage": "y" }));
    }

    #[test]
    fn frame_round_trip() {
        let cooked = serde_json::to_vec(&json!([{ "Type": "A", "Name": "A", "Properties": { "X": 1 } }])).unwrap();
        let editor = serde_json::to_vec(&json!([{ "Type": "A", "Name": "A", "Properties": { "Y": 2 } }])).unwrap();
        let mut blob = cooked.clone();
        blob.extend(&editor);
        let header = json!({ "path": "p", "packageName": PKG, "json": [0, cooked.len()], "companion": [cooked.len(), blob.len()], "companionFailed": {} });
        let hb = serde_json::to_vec(&header).unwrap();
        let mut frame = b"PRB1".to_vec();
        frame.extend((hb.len() as u32).to_le_bytes());
        frame.extend(hb);
        frame.extend(blob);
        let out = merge_frame(frame).unwrap();
        let hl = u32::from_le_bytes(out[4..8].try_into().unwrap()) as usize;
        let h: Value = serde_json::from_slice(&out[8..8 + hl]).unwrap();
        assert!(h.get("companion").is_none());
        let merged: Value = serde_json::from_slice(&out[8 + hl..]).unwrap();
        assert_eq!(merged[0]["Properties"], json!({ "X": 1, "Y": 2 }));
    }
}
