//! Material graphs rebuilt from the shader maps a cooked UE4 material keeps inline.
//!
//! The bridge supplies only what needs CUE4Parse (`material_source`: the package bytes and name
//! map, the static switch defaults, the instances that compiled other switch values and the
//! referenced textures). Reading the shader maps, decompiling the pixel shader, building the
//! expression graph and merging the switch permutations all happen here.

pub mod dxbc;
pub mod graph;
pub mod legacy;
pub mod merger;

use serde_json::{Map, Value, json};

use crate::bridge::Bridge;
use crate::game::{frame_range, header_frame, parse_frame};

/// The graph of a package's inline shader maps for a material named `friendly_name` (instances
/// carry their root's name), with the platform and description of the map it came from. SM5
/// first, as it carries the full material.
pub fn decompile(bytes: &[u8], names: &[String], friendly_name: &str, customized_uvs: i32, log: &mut Vec<String>) -> Result<(Value, i32, String), String> {
    let mut maps = legacy::read_all(bytes, names, friendly_name, log);
    if maps.is_empty() {
        return Err("no shader map could be read".into());
    }
    maps.sort_by_key(|m| (m.shader_platform != 0) as u8);
    let mut failure = String::new();
    for map in &maps {
        match decompile_map(map, customized_uvs, false) {
            Ok(graph) => return Ok((graph, map.shader_platform, map.debug_description.clone())),
            Err(e) => failure = e,
        }
    }
    Err(failure)
}

/// The paint layers a shader map was compiled with: its description names every layer the
/// material asks for with its weightmap, -1 (as unsigned) for one this combination lacks.
fn painted_layers(description: &str) -> Vec<String> {
    let mut layers: Vec<String> = description
        .split("StaticTerrainLayer'")
        .skip(1)
        .filter_map(|part| {
            let (name, rest) = part.split_once('\'')?;
            let digits: String = rest.strip_prefix("=Weightmap")?.chars().take_while(|c| c.is_ascii_digit()).collect();
            let index: u32 = digits.parse().ok()?;
            (index != u32::MAX && name != "__LANDSCAPE_VISIBILITY__").then(|| name.to_string())
        })
        .collect();
    layers.sort();
    layers.dedup();
    layers
}

/// The graph of a landscape material: a landscape compiles one shader map per combination of
/// paint layers, into the map package its material instances live in, and the material's own
/// shader map has no layers. The combination with the most layers holds the whole graph, since a
/// layer a component lacks weighs 0. `maps` is `[{ source, bytes: [offset, length], names }]`.
fn decompile_landscape(maps: &Value, blob: &[u8], friendly_name: &str, customized_uvs: i32, log: &mut Vec<String>) -> Option<(Value, i32, String)> {
    let mut found: Vec<(Vec<String>, legacy::ShaderMap)> = Vec::new();
    for m in maps.as_array().into_iter().flatten() {
        let Some(bytes) = frame_range(m, blob, "bytes") else { continue };
        for map in legacy::read_all(bytes, &names_of(&m["names"]), friendly_name, log) {
            found.push((painted_layers(&map.debug_description), map));
        }
    }
    found.retain(|(layers, _)| !layers.is_empty());
    found.sort_by_key(|(layers, map)| (std::cmp::Reverse(layers.len()), (map.shader_platform != 0) as u8));
    for (layers, map) in &found {
        match decompile_map(map, customized_uvs, true) {
            Ok(graph) => {
                let mut missing: Vec<&str> = found.iter().flat_map(|(l, _)| l).filter(|l| !layers.contains(l)).map(String::as_str).collect();
                missing.sort();
                missing.dedup();
                log.push(format!("landscape layers: {}", layers.join(", ")));
                if !missing.is_empty() {
                    log.push(format!("landscape layers only painted without the others, not in the graph: {}", missing.join(", ")));
                }
                return Some((graph, map.shader_platform, map.debug_description.clone()));
            }
            Err(e) => log.push(format!("landscape shader map ({}): {e}", layers.join(", "))),
        }
    }
    None
}

/// One shader map's graph. `landscape` reads the landscape vertex factory's shaders.
fn decompile_map(map: &legacy::ShaderMap, customized_uvs: i32, landscape: bool) -> Result<Value, String> {
    let desc = &map.debug_description;
    let translucent = ["BLEND_Translucent", "BLEND_Additive", "BLEND_Modulate", "BLEND_AlphaComposite"].iter().any(|b| desc.contains(b));
    let mut wiring = dxbc::analyze_legacy(map, !translucent, landscape)?;
    wiring.customized_uvs = customized_uvs;
    Ok(graph::build(&map.set, wiring))
}

fn names_of(v: &Value) -> Vec<String> {
    v.as_array().map(|a| a.iter().map(|n| n.as_str().unwrap_or_default().to_string()).collect()).unwrap_or_default()
}

/// Answers a `material_graph` request: asks the bridge for the material's source data, then
/// decompiles it. The frame carries `graph`, `platform`, `description`, `textures`, `error` and
/// `log` like the bridge's own answer did.
pub fn material_graph(bridge: &Bridge, req: &Value) -> Result<Vec<u8>, String> {
    let mut source_req = req.clone();
    source_req["op"] = json!("material_source");
    let started = std::time::Instant::now();
    let frame = bridge.request(&source_req.to_string())?;
    let source_ms = started.elapsed().as_secs_f64() * 1000.0;
    let (src, blob) = parse_frame(&frame).ok_or("bad material_source frame")?;
    let mut header = answer(&src, blob);
    header["sourceMs"] = json!(source_ms);
    header["decompileMs"] = json!(started.elapsed().as_secs_f64() * 1000.0 - source_ms);
    Ok(header_frame(&header))
}

/// The `material_graph` header from a `material_source` frame.
pub fn answer(src: &Value, blob: &[u8]) -> Value {
    let started = std::time::Instant::now();
    let mut log: Vec<String> = src["log"].as_array().map(|a| a.iter().filter_map(|l| l.as_str().map(String::from)).collect()).unwrap_or_default();
    let name = src["name"].as_str().unwrap_or_default();
    let mut out = Map::new();
    let bytes = frame_range(src, blob, "bytes").unwrap_or_default();
    let customized_uvs = src["numCustomizedUVs"].as_i64().unwrap_or(0) as i32;
    let landscape = src.get("landscapes").and_then(|maps| decompile_landscape(maps, blob, name, customized_uvs, &mut log));
    let is_landscape = landscape.is_some();
    let decompiled = match landscape {
        Some(found) => Ok(found),
        None => decompile(bytes, &names_of(&src["names"]), name, customized_uvs, &mut log),
    };
    match decompiled {
        Ok((own, platform, description)) => {
            let graph = match src.get("switches") {
                Some(_) if is_landscape => own, // compiled with the landscape instance's switch values
                Some(sw) if sw.get("defaults").and_then(Value::as_object).is_some_and(|d| !d.is_empty()) => {
                    with_switches(sw, blob, name, customized_uvs, own, &mut log)
                }
                _ => own,
            };
            out.insert("graph".into(), graph);
            out.insert("platform".into(), json!(platform));
            out.insert("description".into(), json!(description));
        }
        Err(e) => {
            out.insert("error".into(), json!(e));
        }
    }
    out.insert("textures".into(), src.get("textures").cloned().unwrap_or_else(|| json!([])));
    log.push(format!("decompiled in {} ms", started.elapsed().as_millis()));
    out.insert("log".into(), json!(log.into_iter().take(20).collect::<Vec<_>>()));
    Value::Object(out)
}

/// The material's own graph merged with the permutations its instances compiled.
///
/// `sw` is `{ defaults: {name: bool}, defaultInstances, groups: [{ switches, instances,
/// candidates: [{ source, bytes: [offset, length], names }] }] }`, the groups being the switch
/// value sets other than the defaults that some instance uses.
fn with_switches(sw: &Value, blob: &[u8], name: &str, customized_uvs: i32, own: Value, log: &mut Vec<String>) -> Value {
    let started = std::time::Instant::now();
    let defaults: merger::Switches = sw["defaults"].as_object().map(|m| m.iter().map(|(k, v)| (k.clone(), v.as_bool().unwrap_or(false))).collect()).unwrap_or_default();
    let mut perms = vec![merger::Permutation {
        switches: defaults.clone(),
        graph: own,
        source: sw["source"].as_str().unwrap_or_default().to_string(),
        instances: sw["defaultInstances"].as_u64().unwrap_or(0) as usize,
    }];
    let groups = sw["groups"].as_array().cloned().unwrap_or_default();
    for group in &groups {
        let switches: merger::Switches = group["switches"].as_object().map(|m| m.iter().map(|(k, v)| (k.clone(), v.as_bool().unwrap_or(false))).collect()).unwrap_or_default();
        for c in group["candidates"].as_array().into_iter().flatten() {
            let Some(bytes) = frame_range(c, blob, "bytes") else { continue };
            if let Ok((graph, _, _)) = decompile(bytes, &names_of(&c["names"]), name, customized_uvs, log) {
                perms.push(merger::Permutation {
                    switches,
                    graph,
                    source: c["source"].as_str().unwrap_or_default().to_string(),
                    instances: group["instances"].as_u64().unwrap_or(0) as usize,
                });
                break;
            }
        }
    }
    let decompiled = started.elapsed().as_millis();
    let differing = sw["differing"].as_u64().unwrap_or(groups.len() as u64) as usize;
    if differing > perms.len() - 1 {
        log.push(format!("{differing} switch permutation(s) in use, {} decompiled", perms.len() - 1));
    }
    let count = perms.len() - 1;
    let merged = merger::merge(perms, &defaults);
    log.push(format!(
        "static switches: {count} permutation(s) decompiled in {decompiled} ms, merged in {} ms",
        started.elapsed().as_millis() - decompiled
    ));
    merged
}

#[cfg(test)]
mod tests {
    #[test]
    fn reads_painted_layers() {
        let d = "Compiling M: Platform=PCD3D_SM5, StaticTerrainLayer'Grass'=Weightmap0, StaticTerrainLayer'Road'=Weightmap1, \
                 StaticTerrainLayer'Mud'=Weightmap4294967295, StaticTerrainLayer'__LANDSCAPE_VISIBILITY__'=Weightmap4294967295";
        assert_eq!(super::painted_layers(d), ["Grass", "Road"]);
        assert!(super::painted_layers("Compiling M: Platform=PCD3D_SM5").is_empty());
    }
}
