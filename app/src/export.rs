//! Asset JSON and export to disk. The bridge only decodes: it hands back a package's
//! exports, its raw parts, or a file's bytes. Merging the editor companion, describing
//! loose files, following references and writing files happens here.

use std::path::{Component, Path, PathBuf};

use serde_json::{Value, json};

use crate::bridge::Bridge;
use crate::game::{GameContext, frame_range, parse_frame};

/// Loose files up to this size are inlined into their JSON description when they are text.
const TEXT_INLINE_LIMIT: u64 = 8 * 1024 * 1024;

/// The file a container path or Unreal package path names.
fn find(game: &GameContext, path: &str) -> Result<u32, String> {
    game.index.find_file(path.trim()).or_else(|| game.package_file(path)).ok_or_else(|| format!("File not found: {path}"))
}

/// The package files a package references (imports and soft references).
pub fn package_refs(game: &GameContext, bridge: &Bridge, file: u32) -> Vec<u32> {
    package_refs_and_parents(game, bridge, file).0
}

/// A package's references, and separately the packages of its Blueprint parent classes
/// (hard dependencies: a Blueprint cannot be rebuilt without its parent).
pub fn package_refs_and_parents(game: &GameContext, bridge: &Bridge, file: u32) -> (Vec<u32>, Vec<u32>) {
    let ask = json!({ "op": "package_refs", "path": game.index.path(file) });
    match bridge.request(&ask.to_string()).ok().and_then(|frame| parse_frame(&frame).map(|(h, _)| h)) {
        Some(refs) => (game.references(&refs), game.references(&json!({ "names": refs["parents"] }))),
        None => (Vec::new(), Vec::new()),
    }
}

/// A package's export list with its editor companion merged in.
fn package_exports(game: &GameContext, bridge: &Bridge, file: u32) -> Result<Value, String> {
    let ask = json!({ "op": "package", "path": game.index.path(file) });
    let frame = crate::companion::merge_frame(bridge.request(&ask.to_string())?)?;
    let (header, blob) = parse_frame(&frame).ok_or("The bridge sent an unreadable frame")?;
    let json = frame_range(&header, blob, "json").ok_or("The bridge sent no exports")?;
    serde_json::from_slice(json).map_err(|e| e.to_string())
}

fn file_bytes(game: &GameContext, bridge: &Bridge, file: u32) -> Result<Vec<u8>, String> {
    let ask = json!({ "op": "file", "path": game.index.path(file) });
    let frame = bridge.request(&ask.to_string())?;
    let (header, blob) = parse_frame(&frame).ok_or("The bridge sent an unreadable frame")?;
    Ok(frame_range(&header, blob, "data").ok_or("The bridge sent no data")?.to_vec())
}

fn is_text(ext: &str) -> bool {
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "ini" | "txt" | "json" | "xml" | "csv" | "uplugin" | "uproject" | "locmeta" | "po" | "lua" | "md"
    )
}

pub fn describe_type(ext: &str) -> String {
    match ext.to_ascii_lowercase().as_str() {
        "umap" => "World".into(),
        "uasset" => "Package".into(),
        "ubulk" | "uptnl" | "uexp" => "Package Payload".into(),
        "locres" => "Localization".into(),
        "ini" => "Config".into(),
        "bin" => "Binary".into(),
        "ushaderbytecode" => "Shader Library".into(),
        "wem" | "bnk" => "Wwise Audio".into(),
        "png" | "jpg" | "bmp" | "ico" => "Image".into(),
        "ttf" | "otf" | "ufont" => "Font".into(),
        "" => "File".into(),
        e => e.to_ascii_uppercase(),
    }
}

/// What Prism shows for a file that is not a package.
fn describe(game: &GameContext, bridge: &Bridge, file: u32) -> Result<Value, String> {
    let ext = game.index.extension(file);
    let size = game.index.files[file as usize].size;
    let mut out = json!({ "Path": game.index.path(file), "Size": size, "Type": describe_type(ext) });
    if is_text(ext) && size < TEXT_INLINE_LIMIT {
        out["Content"] = json!(String::from_utf8_lossy(&file_bytes(game, bridge, file)?));
    }
    Ok(out)
}

fn asset_value(game: &GameContext, bridge: &Bridge, file: u32) -> Result<Value, String> {
    if game.is_package(file) { package_exports(game, bridge, file) } else { describe(game, bridge, file) }
}

/// The JSON Prism shows for any file: a package's exports, or a description of a loose file.
pub fn asset_json(game: &GameContext, bridge: &Bridge, path: &str) -> Result<String, String> {
    let file = find(game, path)?;
    serde_json::to_string_pretty(&asset_value(game, bridge, file)?).map_err(|e| e.to_string())
}

/// A file's bytes as they would be on disk: the parts of a package (`.uasset`, `.uexp`,
/// `.ubulk`, ...) or the file itself. Each entry is (extension with dot, bytes).
fn raw_parts(game: &GameContext, bridge: &Bridge, file: u32) -> Result<Vec<(String, Vec<u8>)>, String> {
    if game.is_package(file) {
        let ask = json!({ "op": "package_parts", "path": game.index.path(file) });
        let frame = bridge.request(&ask.to_string())?;
        let (header, blob) = parse_frame(&frame).ok_or("The bridge sent an unreadable frame")?;
        let mut parts = Vec::new();
        for part in header["parts"].as_array().into_iter().flatten() {
            let ext = part["ext"].as_str().unwrap_or_default().to_string();
            let bytes = frame_range(part, blob, "range").ok_or("The bridge sent a part out of bounds")?;
            parts.push((ext, bytes.to_vec()));
        }
        if !parts.is_empty() {
            return Ok(parts);
        }
    }
    Ok(vec![(format!(".{}", game.index.extension(file)), file_bytes(game, bridge, file)?)])
}

/// `root/sub/relative`, refusing any relative path that would leave `root/sub`.
pub fn safe_join(root: &Path, sub: &str, relative: &str) -> Result<PathBuf, String> {
    let mut out = root.join(sub);
    for part in Path::new(relative.trim_start_matches(['/', '\\'])).components() {
        match part {
            Component::Normal(p) => out.push(p),
            Component::CurDir => {}
            _ => return Err(format!("Refusing to write outside the export directory: {relative}")),
        }
    }
    Ok(out)
}

fn write(path: &Path, bytes: &[u8]) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent).map_err(|e| format!("{}: {e}", parent.display()))?;
    }
    std::fs::write(path, bytes).map_err(|e| format!("{}: {e}", path.display()))
}

pub struct Exported {
    /// Written files, relative to the export directory, with forward slashes.
    pub files: Vec<String>,
    /// Container paths of the packages it references.
    pub references: Vec<String>,
}

/// Writes one file under `out_dir`: its raw parts to `raw/<target>.<ext>` and its JSON to
/// `json/<target>.json`. `target` is the (redirected) path without extension.
pub fn export_one(game: &GameContext, bridge: &Bridge, path: &str, out_dir: &Path, target: &str, include_references: bool) -> Result<Exported, String> {
    let file = find(game, path)?;
    let full = game.index.path(file);
    let target = match target.trim_matches('/') {
        "" => full.rsplit_once('.').map_or(full, |(stem, _)| stem),
        t => t,
    };
    let relative = |p: &Path| p.strip_prefix(out_dir).unwrap_or(p).to_string_lossy().replace('\\', "/");
    let mut files = Vec::new();

    for (ext, bytes) in raw_parts(game, bridge, file)? {
        let dest = safe_join(out_dir, "raw", &format!("{target}{ext}"))?;
        write(&dest, &bytes)?;
        files.push(relative(&dest));
    }
    let dest = safe_join(out_dir, "json", &format!("{target}.json"))?;
    let json = serde_json::to_vec_pretty(&asset_value(game, bridge, file)?).map_err(|e| e.to_string())?;
    write(&dest, &json)?;
    files.push(relative(&dest));

    let references = if include_references && game.is_package(file) {
        package_refs(game, bridge, file).into_iter().map(|id| game.index.path(id).to_string()).collect()
    } else {
        Vec::new()
    };
    Ok(Exported { files, references })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn safe_join_stays_inside() {
        let root = Path::new("out");
        assert_eq!(safe_join(root, "raw", "/Game/A/B.uasset").unwrap(), Path::new("out").join("raw").join("Game").join("A").join("B.uasset"));
        assert!(safe_join(root, "raw", "Game/../../x").is_err());
        assert!(safe_join(root, "json", "C:/Windows/x").is_err() || cfg!(not(windows)));
    }

    #[test]
    fn describes_types() {
        assert_eq!(describe_type("UEXP"), "Package Payload");
        assert_eq!(describe_type("wav"), "WAV");
        assert!(is_text("Ini"));
    }
}
