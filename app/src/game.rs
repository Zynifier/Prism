//! The loaded game as Prism's own code sees it: the file index, how Unreal
//! package paths map onto container paths, and the game's type mappings.
//!
//! Refraction's questions that need no package parsing are answered here:
//! which packages a folder holds, a class's parent chain, the layout of game
//! structs, and the import order of a package's dependency closure. Only the
//! list of what one package references comes from the bridge, which parses it.

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::Arc;

use serde_json::{Map, Value, json};

use crate::index::FileIndex;
use crate::usmap::{Mappings, PropType, code, type_name};

pub struct GameContext {
    pub index: Arc<FileIndex>,
    project: String,
    /// Plugin mount name (lowercase) -> its folder in the containers.
    virtual_paths: HashMap<String, String>,
    pub mappings: Option<Arc<Mappings>>,
    /// Lowercase type and enum names -> their spelling in the mappings.
    types_lower: HashMap<String, String>,
    enums_lower: HashMap<String, String>,
}

fn eq(a: &str, b: &str) -> bool {
    a.eq_ignore_ascii_case(b)
}

fn without_extension(path: &str) -> &str {
    let slash = path.rfind('/').map(|i| i + 1).unwrap_or(0);
    match path[slash..].rfind('.') {
        Some(dot) => &path[..slash + dot],
        None => path,
    }
}

fn is_package_ext(ext: &str) -> bool {
    eq(ext, "uasset") || eq(ext, "umap")
}

/// A frame with only a header, in the bridge's `PRB1` layout.
pub fn header_frame(header: &Value) -> Vec<u8> {
    let h = serde_json::to_vec(header).unwrap_or_default();
    let mut out = Vec::with_capacity(8 + h.len());
    out.extend_from_slice(b"PRB1");
    out.extend_from_slice(&(h.len() as u32).to_le_bytes());
    out.extend_from_slice(&h);
    out
}

/// A `PRB1` frame's JSON header and blob.
pub fn parse_frame(frame: &[u8]) -> Option<(Value, &[u8])> {
    if frame.len() < 8 || &frame[..4] != b"PRB1" {
        return None;
    }
    let end = 8 + u32::from_le_bytes(frame[4..8].try_into().ok()?) as usize;
    Some((serde_json::from_slice(frame.get(8..end)?).ok()?, frame.get(end..)?))
}

/// The blob bytes a header's `[offset, length]` range names.
pub fn frame_range<'a>(header: &Value, blob: &'a [u8], key: &str) -> Option<&'a [u8]> {
    let r = header.get(key)?.as_array()?;
    let start = r.first()?.as_u64()? as usize;
    blob.get(start..start.checked_add(r.get(1)?.as_u64()? as usize)?)
}

impl GameContext {
    /// `summary` is the bridge's load summary (`projectName`, `virtualPaths`).
    pub fn new(index: Arc<FileIndex>, summary: &Value, mappings: Option<Arc<Mappings>>) -> Self {
        let project = summary["projectName"].as_str().unwrap_or("").to_string();
        let mut virtual_paths: HashMap<String, String> = summary["virtualPaths"]
            .as_object()
            .map(|m| m.iter().filter_map(|(k, v)| Some((k.to_ascii_lowercase(), v.as_str()?.to_string()))).collect())
            .unwrap_or_default();
        // Every plugin that ships content mounts at its own name ("/<Plugin>/..."), wherever the
        // plugin sits under a Plugins folder. Read from the containers themselves, so plugins
        // the game's own virtual path list leaves out still resolve.
        for dir in &index.dirs {
            if !eq(&dir.name, "Content") {
                continue;
            }
            let Some(plugin_dir) = dir.parent.map(|p| &index.dirs[p as usize]) else { continue };
            let under_plugins = plugin_dir.path.split('/').rev().skip(1).any(|part| eq(part, "Plugins"));
            if under_plugins && !plugin_dir.name.is_empty() {
                virtual_paths.entry(plugin_dir.name.to_ascii_lowercase()).or_insert_with(|| plugin_dir.path.clone());
            }
        }
        let (types_lower, enums_lower) = match &mappings {
            Some(m) => (
                m.schemas.keys().map(|k| (k.to_ascii_lowercase(), k.clone())).collect(),
                m.enums.keys().map(|k| (k.to_ascii_lowercase(), k.clone())).collect(),
            ),
            None => Default::default(),
        };
        Self { index, project, virtual_paths, mappings, types_lower, enums_lower }
    }

    /// The container path of a package or file path, without its extension. Takes container
    /// paths, Unreal package paths ("/Game/X", "/Plugin/X") and object paths ("/Game/X.X").
    /// Follows CUE4Parse's FixPath, so both sides name the same file.
    pub fn container_path(&self, path: &str) -> String {
        let path = path.replace('\\', "/");
        let path = path.trim_start_matches('/');
        let (dir, last) = match path.rfind('/') {
            Some(i) => (&path[..=i], &path[i + 1..]),
            None => ("", path),
        };
        // "Name.Name" is an object path; any other dot starts an extension.
        let last = match last.split_once('.') {
            Some((before, _)) => before,
            None => last,
        };
        let path = format!("{dir}{last}");
        let (root, tree) = path.split_once('/').unwrap_or((path.as_str(), ""));
        if eq(root, "Game") || eq(root, "Engine") {
            let project = if eq(root, "Engine") { "Engine" } else { self.project.as_str() };
            let first = tree.split('/').next().unwrap_or("");
            if eq(first, "Config") || eq(first, "Content") || eq(first, "Plugins") {
                format!("{project}/{tree}")
            } else {
                format!("{project}/Content/{tree}")
            }
        } else if eq(root, &self.project) {
            path.clone()
        } else if let Some(mount) = self.virtual_paths.get(&root.to_ascii_lowercase()) {
            format!("{mount}/Content/{tree}")
        } else {
            path.clone()
        }
    }

    /// The package file (`.uasset` or `.umap`) a path names.
    pub fn package_file(&self, path: &str) -> Option<u32> {
        let base = self.container_path(path.trim());
        [format!("{base}.uasset"), format!("{base}.umap"), base.clone()].iter().find_map(|p| self.index.find_file(p))
    }

    pub fn is_package(&self, id: u32) -> bool {
        // An IoStore optional segment (".o.uasset") belongs to its package; it is not one.
        is_package_ext(self.index.extension(id)) && !without_extension(self.index.name(id)).to_ascii_lowercase().ends_with(".o")
    }

    fn describe(&self, id: u32, with_size: bool) -> Value {
        let path = self.index.path(id);
        let mut v = json!({ "path": without_extension(path), "isMap": eq(self.index.extension(id), "umap") });
        if with_size {
            v["size"] = json!(self.index.files[id as usize].size);
        }
        v
    }

    // ------------------------------------------------------------ requests

    /// Packages under a folder (a container path or an Unreal path).
    pub fn folder(&self, req: &Value) -> Value {
        let folder = req["path"].as_str().unwrap_or("").trim();
        let dir = if folder.starts_with('/') {
            let probe = self.container_path(&format!("{}/__prism__", folder.trim_end_matches('/')));
            probe.strip_suffix("__prism__").map(str::to_string).unwrap_or_else(|| format!("{}/", folder.trim_matches('/')))
        } else {
            format!("{}/", folder.trim_matches('/'))
        };
        let recursive = req["recursive"].as_bool().unwrap_or(true);
        let packages: Vec<Value> = self
            .index
            .files_with_prefix(&dir)
            .filter(|&id| self.is_package(id))
            .filter(|&id| recursive || !self.index.path(id)[dir.len()..].contains('/'))
            .map(|id| self.describe(id, false))
            .collect();
        json!({ "packages": packages })
    }

    /// A native class's super chain from the mappings, nearest first.
    pub fn class_chain(&self, req: &Value) -> Value {
        let name = req["name"].as_str().unwrap_or("");
        let mut supers = Vec::new();
        if let Some(m) = &self.mappings {
            let mut seen = HashSet::new();
            let mut current = name.to_string();
            while let Some(schema) = self.types_lower.get(&current.to_ascii_lowercase()).and_then(|n| m.schemas.get(n)) {
                if !seen.insert(schema.name.to_ascii_lowercase()) {
                    break;
                }
                match schema.super_name.as_deref().filter(|s| !s.is_empty()) {
                    Some(s) => {
                        supers.push(json!(s));
                        current = s.to_string();
                    }
                    None => break,
                }
            }
        }
        json!({ "name": name, "supers": supers })
    }

    /// Layouts of the requested structs and every struct and enum they use, supers flattened in.
    pub fn schema(&self, req: &Value) -> Value {
        let mut structs = Map::new();
        let mut enums = Map::new();
        if let Some(m) = &self.mappings {
            let mut pending: VecDeque<String> =
                req["structs"].as_array().map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_string)).collect()).unwrap_or_default();
            let mut seen = HashSet::new();
            while let Some(requested) = pending.pop_front() {
                if !seen.insert(requested.to_ascii_lowercase()) {
                    continue;
                }
                let Some(schema) = self.types_lower.get(&requested.to_ascii_lowercase()).and_then(|n| m.schemas.get(n)) else { continue };
                let mut chain = m.super_chain(&schema.name);
                chain.truncate(64);
                chain.reverse();
                let mut props = Vec::new();
                for s in chain {
                    let mut own: Vec<_> = s.props.iter().collect();
                    own.sort_by_key(|p| p.index);
                    for p in own {
                        props.push(json!({ "name": p.name, "dim": p.array_dim, "type": self.type_json(&p.ty, m, &mut pending, &mut enums) }));
                    }
                }
                structs.insert(requested, json!({ "super": schema.super_name, "props": props }));
            }
        }
        json!({ "structs": structs, "enums": enums })
    }

    fn type_json(&self, t: &PropType, m: &Mappings, pending: &mut VecDeque<String>, enums: &mut Map<String, Value>) -> Value {
        let mut o = Map::new();
        o.insert("t".into(), json!(type_name(t.code)));
        if let Some(name) = t.name.as_deref().filter(|n| !n.is_empty()) {
            if t.code == code::STRUCT {
                o.insert("s".into(), json!(name));
                pending.push_back(name.to_string());
            } else if t.code == code::ENUM {
                o.insert("e".into(), json!(name));
                if !enums.contains_key(name) {
                    if let Some(values) = self.enums_lower.get(&name.to_ascii_lowercase()).and_then(|n| m.enums.get(n)) {
                        let mut sorted = values.clone();
                        sorted.sort_by_key(|(v, _)| *v);
                        enums.insert(name.to_string(), json!(sorted.iter().map(|(v, n)| json!([n, v])).collect::<Vec<_>>()));
                    }
                }
            }
        }
        if let Some(inner) = &t.inner {
            o.insert("i".into(), self.type_json(inner, m, pending, enums));
        }
        if let Some(value) = &t.value {
            o.insert("v".into(), self.type_json(value, m, pending, enums));
        }
        Value::Object(o)
    }

    /// Package files a package references, from what the bridge read out of it: package
    /// names (imports and soft references) and, when it could not be parsed, file paths.
    pub fn references(&self, refs: &Value) -> Vec<u32> {
        let mut out = Vec::new();
        let mut seen = HashSet::new();
        let names = refs["names"].as_array().into_iter().flatten().filter_map(Value::as_str);
        let paths = refs["paths"].as_array().into_iter().flatten().filter_map(Value::as_str);
        for name in names.chain(paths) {
            if name.is_empty() || name.len() >= 8 && eq(&name[..8], "/Script/") {
                continue;
            }
            if !seen.insert(name.to_ascii_lowercase()) {
                continue;
            }
            if let Some(id) = self.package_file(name) {
                if self.is_package(id) && !out.contains(&id) {
                    out.push(id);
                }
            }
        }
        out
    }

    /// The dependency closure of the requested packages, dependencies before dependents.
    /// `refs_of` lists a package file's references (see `references`) and, apart, its hard
    /// dependencies (Blueprint parent classes), which are followed past `depth`.
    pub fn resolve(&self, req: &Value, mut refs_of: impl FnMut(u32) -> (Vec<u32>, Vec<u32>)) -> Value {
        let roots: Vec<&str> = req["paths"].as_array().into_iter().flatten().filter_map(Value::as_str).filter(|p| !p.trim().is_empty()).collect();
        let depth = req["depth"].as_u64().unwrap_or(0);
        let skip: Vec<String> =
            req["skipPrefixes"].as_array().into_iter().flatten().filter_map(Value::as_str).filter(|s| !s.is_empty()).map(|s| s.to_ascii_lowercase()).collect();
        let key = |id: u32| without_extension(self.index.path(id)).to_ascii_lowercase();

        let mut order = Vec::new();
        let mut visited: HashSet<String> = HashSet::new();
        let mut missing = Vec::new();
        for root in roots {
            let Some(root_id) = self.package_file(root) else {
                missing.push(json!(root));
                continue;
            };
            if !visited.insert(key(root_id)) {
                continue;
            }
            // Iterative DFS so deep chains cannot overflow the stack.
            let mut stack: Vec<(u32, u64, Option<std::vec::IntoIter<u32>>)> = vec![(root_id, 0, None)];
            while let Some((file, level, mut refs)) = stack.pop() {
                if refs.is_none() {
                    let (all, parents) = refs_of(file);
                    // Parents first, so a Blueprint's parent is built before it.
                    let list: Vec<u32> = if level < depth { parents.into_iter().chain(all).collect() } else { parents };
                    refs = Some(list.into_iter());
                }
                let mut next = None;
                if let Some(it) = refs.as_mut() {
                    for dep in it.by_ref() {
                        let k = key(dep);
                        if visited.contains(&k) || skip.iter().any(|s| k.starts_with(s.as_str())) || !self.is_package(dep) {
                            continue;
                        }
                        visited.insert(k);
                        next = Some(dep);
                        break;
                    }
                }
                match next {
                    Some(dep) => {
                        stack.push((file, level, refs));
                        stack.push((dep, level + 1, None));
                    }
                    None => order.push(file),
                }
            }
        }
        let packages: Vec<Value> = order.into_iter().map(|id| self.describe(id, true)).collect();
        json!({ "packages": packages, "missing": missing })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn game() -> GameContext {
        let listing = "FortniteGame/Content/A.uasset\t1\nFortniteGame/Content/B.uasset\t2\nFortniteGame/Content/C.umap\t3\n\
                       FortniteGame/Content/Sub/D.uasset\t4\nFortniteGame/Content/Sub/D.o.uasset\t4\n\
                       FortniteGame/Plugins/X/Content/E.uasset\t5\nEngine/Content/F.uasset\t6\n\
                       FortniteGame/Plugins/GameFeatures/Y/Content/G.uasset\t7\n";
        let summary = json!({ "projectName": "FortniteGame", "virtualPaths": { "X": "FortniteGame/Plugins/X" } });
        GameContext::new(Arc::new(FileIndex::build(listing.into())), &summary, None)
    }

    #[test]
    fn maps_paths_like_cue4parse() {
        let g = game();
        assert_eq!(g.container_path("/Game/A"), "FortniteGame/Content/A");
        assert_eq!(g.container_path("/Game/A.A"), "FortniteGame/Content/A");
        assert_eq!(g.container_path("/Engine/F"), "Engine/Content/F");
        assert_eq!(g.container_path("/X/E"), "FortniteGame/Plugins/X/Content/E");
        assert_eq!(g.container_path("/Y/G"), "FortniteGame/Plugins/GameFeatures/Y/Content/G");
        assert_eq!(g.container_path("FortniteGame/Content/A.uasset"), "FortniteGame/Content/A");
        assert!(g.package_file("/game/c").is_some());
    }

    #[test]
    fn lists_folders() {
        let g = game();
        let all = g.folder(&json!({ "path": "/Game" }));
        assert_eq!(all["packages"].as_array().unwrap().len(), 4);
        let top = g.folder(&json!({ "path": "FortniteGame/Content", "recursive": false }));
        assert_eq!(top["packages"].as_array().unwrap().len(), 3);
        assert_eq!(top["packages"][2], json!({ "path": "FortniteGame/Content/C", "isMap": true }));
    }

    #[test]
    fn resolves_dependencies_first_and_survives_cycles() {
        let g = game();
        let id = |p: &str| g.package_file(p).unwrap();
        let (a, b, c) = (id("/Game/A"), id("/Game/B"), id("/Game/C"));
        let graph: HashMap<u32, Vec<u32>> = HashMap::from([(a, vec![b, c]), (b, vec![a, c]), (c, vec![])]);
        let r = g.resolve(&json!({ "paths": ["/Game/A", "/Game/Nope"], "depth": 10 }), |f| (graph.get(&f).cloned().unwrap_or_default(), Vec::new()));
        let order: Vec<&str> = r["packages"].as_array().unwrap().iter().map(|p| p["path"].as_str().unwrap()).collect();
        assert_eq!(order, ["FortniteGame/Content/C", "FortniteGame/Content/B", "FortniteGame/Content/A"]);
        assert_eq!(r["missing"], json!(["/Game/Nope"]));
        let shallow = g.resolve(&json!({ "paths": ["/Game/A"] }), |f| (graph.get(&f).cloned().unwrap_or_default(), Vec::new()));
        assert_eq!(shallow["packages"].as_array().unwrap().len(), 1);
    }

    #[test]
    fn follows_blueprint_parents_past_depth() {
        let g = game();
        let id = |p: &str| g.package_file(p).unwrap();
        let (a, b, c) = (id("/Game/A"), id("/Game/B"), id("/Game/C"));
        // A's parent is B, whose parent is C; A also references C plainly.
        let parents: HashMap<u32, Vec<u32>> = HashMap::from([(a, vec![b]), (b, vec![c])]);
        let refs_of = |f: u32| (if f == a { vec![c] } else { Vec::new() }, parents.get(&f).cloned().unwrap_or_default());
        let r = g.resolve(&json!({ "paths": ["/Game/A"], "depth": 0 }), refs_of);
        let order: Vec<&str> = r["packages"].as_array().unwrap().iter().map(|p| p["path"].as_str().unwrap()).collect();
        assert_eq!(order, ["FortniteGame/Content/C", "FortniteGame/Content/B", "FortniteGame/Content/A"]);
    }
}
