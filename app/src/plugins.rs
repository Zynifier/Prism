//! Game plugins: the only place game-specific behavior lives.
//!
//! Prism's parser and importer are written for every Unreal game alike. When one game writes
//! data in a way that cannot be detected from the files themselves, the fix for it goes in a
//! plugin: a JSON file in a `plugins` folder, never in code.
//!
//! ```json
//! {
//!   "id": "example-game-1.0",
//!   "name": "Example Game 1.0",
//!   "description": "Why this game needs these fixes.",
//!   "match": { "project": ["ExampleGame"], "versions": ["GAME_UE4_16"] },
//!   "fixes": { "versionOptions": { "StaticMesh.HasLODsShareStaticLighting": false } }
//! }
//! ```
//!
//! * `match` is optional. A plugin with a `match` applies on its own to profiles whose game
//!   project name and engine version it lists (an empty list matches any); a plugin without
//!   one applies only to profiles that turn it on. A profile can turn any plugin on or off.
//! * `fixes` goes to the bridge with the load request (see `bridge/PrismBridge/GameFixes.cs`
//!   for the switches it knows). Fixes of several plugins merge in load order; later values win.
//!
//! Plugins are read from Prism's data folder (`<data dir>/plugins`) and from the `plugins`
//! folder shipped next to the app. A plugin in the data folder replaces a shipped one with the
//! same id.

use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use crate::config::{Profile, data_dir};

#[derive(Clone, Debug, Default, Deserialize, Serialize, PartialEq)]
#[serde(default)]
pub struct PluginMatch {
    pub project: Vec<String>,
    pub versions: Vec<String>,
}

#[derive(Clone, Debug, Default, Deserialize, Serialize, PartialEq)]
#[serde(default)]
pub struct GamePlugin {
    pub id: String,
    pub name: String,
    pub description: String,
    #[serde(rename = "match")]
    pub matches: Option<PluginMatch>,
    pub fixes: Map<String, Value>,
    #[serde(skip)]
    pub file: PathBuf,
}

fn eq(a: &str, b: &str) -> bool {
    a.eq_ignore_ascii_case(b)
}

impl GamePlugin {
    /// Whether the plugin applies on its own to a game with this project name and version.
    pub fn matches(&self, project: Option<&str>, version: &str) -> bool {
        let Some(m) = &self.matches else { return false };
        let project_ok = m.project.is_empty() || project.is_some_and(|p| m.project.iter().any(|x| eq(x, p)));
        let version_ok = m.versions.is_empty() || m.versions.iter().any(|v| eq(v, version));
        project_ok && version_ok
    }

    /// Whether the plugin is on for a profile: the profile's own choice, else its match.
    pub fn enabled_for(&self, profile: &Profile, project: Option<&str>) -> bool {
        if profile.plugins_off.iter().any(|id| eq(id, &self.id)) {
            return false;
        }
        profile.plugins_on.iter().any(|id| eq(id, &self.id)) || self.matches(project, &profile.version)
    }
}

/// The folders plugins are read from, lowest priority first.
pub fn plugin_dirs() -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            dirs.push(dir.join("plugins"));
            // macOS app bundle: Contents/MacOS/Prism -> Contents/Resources/plugins.
            dirs.push(dir.join("../Resources/plugins"));
        }
    }
    // A development build runs from app/target/<profile>; the repository's plugins folder.
    dirs.push(PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../plugins"));
    dirs.push(data_dir().join("plugins"));
    dirs
}

/// Reads every plugin in `dirs`; later folders replace plugins with the same id.
pub fn load_from(dirs: &[PathBuf]) -> (Vec<GamePlugin>, Vec<String>) {
    let mut plugins: Vec<GamePlugin> = Vec::new();
    let mut errors = Vec::new();
    for dir in dirs {
        let Ok(entries) = std::fs::read_dir(dir) else { continue };
        let mut files: Vec<PathBuf> = entries.flatten().map(|e| e.path()).filter(|p| has_json_ext(p)).collect();
        files.sort();
        for file in files {
            match read_plugin(&file) {
                Ok(plugin) => match plugins.iter_mut().find(|p| eq(&p.id, &plugin.id)) {
                    Some(existing) => *existing = plugin,
                    None => plugins.push(plugin),
                },
                Err(e) => errors.push(format!("{}: {e}", file.display())),
            }
        }
    }
    (plugins, errors)
}

pub fn load_all() -> (Vec<GamePlugin>, Vec<String>) {
    load_from(&plugin_dirs())
}

fn has_json_ext(p: &Path) -> bool {
    p.extension().is_some_and(|e| e.eq_ignore_ascii_case("json"))
}

fn read_plugin(file: &Path) -> Result<GamePlugin, String> {
    let text = std::fs::read_to_string(file).map_err(|e| e.to_string())?;
    let mut plugin: GamePlugin = serde_json::from_str(&text).map_err(|e| e.to_string())?;
    if plugin.id.trim().is_empty() {
        plugin.id = file.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default();
    }
    if plugin.name.trim().is_empty() {
        plugin.name = plugin.id.clone();
    }
    plugin.file = file.to_path_buf();
    Ok(plugin)
}

/// Deep-merges `from` into `into`: objects merge key by key, anything else is replaced.
fn merge(into: &mut Map<String, Value>, from: &Map<String, Value>) {
    for (k, v) in from {
        match (into.get_mut(k), v) {
            (Some(Value::Object(a)), Value::Object(b)) => merge(a, b),
            _ => {
                into.insert(k.clone(), v.clone());
            }
        }
    }
}

/// The plugins on for a profile and their merged fixes.
pub fn resolve<'a>(plugins: &'a [GamePlugin], profile: &Profile, project: Option<&str>) -> (Vec<&'a GamePlugin>, Value) {
    let on: Vec<&GamePlugin> = plugins.iter().filter(|p| p.enabled_for(profile, project)).collect();
    let mut fixes = Map::new();
    for p in &on {
        merge(&mut fixes, &p.fixes);
    }
    (on, Value::Object(fixes))
}

/// The game's project name, read from the container folder names under the game directory
/// ("<Project>/Content/Paks"), before anything is mounted.
pub fn project_from_game_dir(game_dir: &str) -> Option<String> {
    let path = Path::new(game_dir.trim());
    let parts: Vec<String> = path.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
    if let Some(content) = parts.iter().rposition(|p| eq(p, "Content")) {
        let project = parts.get(content.checked_sub(1)?)?;
        return (!project.is_empty() && !eq(project, "Engine")).then(|| project.clone());
    }
    // The game's root folder: the child that holds Content/Paks.
    let mut found: Vec<String> = std::fs::read_dir(path).ok()?.flatten()
        .filter(|e| e.path().join("Content").join("Paks").is_dir())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| !eq(n, "Engine"))
        .collect();
    found.sort();
    found.into_iter().next()
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn plugin(id: &str, m: Option<PluginMatch>, fixes: Value) -> GamePlugin {
        GamePlugin { id: id.into(), name: id.into(), matches: m, fixes: fixes.as_object().unwrap().clone(), ..Default::default() }
    }

    #[test]
    fn matches_and_merges() {
        let a = plugin("a", Some(PluginMatch { project: vec!["Game".into()], versions: vec!["GAME_UE4_16".into()] }), json!({ "x": { "y": 1 }, "z": 1 }));
        let b = plugin("b", None, json!({ "x": { "w": 2 }, "z": 2 }));
        let mut profile = Profile { version: "GAME_UE4_16".into(), ..Default::default() };
        let all = vec![a, b];

        let (on, fixes) = resolve(&all, &profile, Some("game"));
        assert_eq!(on.len(), 1);
        assert_eq!(fixes, json!({ "x": { "y": 1 }, "z": 1 }));

        profile.plugins_on = vec!["b".into()];
        let (_, fixes) = resolve(&all, &profile, Some("Game"));
        assert_eq!(fixes, json!({ "x": { "y": 1, "w": 2 }, "z": 2 }));

        profile.plugins_off = vec!["A".into()];
        let (on, _) = resolve(&all, &profile, Some("Game"));
        assert_eq!(on.iter().map(|p| p.id.as_str()).collect::<Vec<_>>(), ["b"]);

        assert!(resolve(&all, &Profile::default(), Some("Game")).0.is_empty());
    }

    #[test]
    fn finds_project_in_game_dir() {
        assert_eq!(project_from_game_dir("/x/Builds/1.0/MyGame/Content/Paks").as_deref(), Some("MyGame"));
        assert_eq!(project_from_game_dir("/x/Builds/1.0/MyGame/Content/Paks/").as_deref(), Some("MyGame"));
        assert_eq!(project_from_game_dir("/x/Builds/1.0"), None);
    }

    #[test]
    fn later_folders_replace_by_id() {
        let root = std::env::temp_dir().join(format!("prism-plugins-{}", std::process::id()));
        let (low, high) = (root.join("low"), root.join("high"));
        std::fs::create_dir_all(&low).unwrap();
        std::fs::create_dir_all(&high).unwrap();
        std::fs::write(low.join("p.json"), r#"{ "id": "p", "fixes": { "a": 1 } }"#).unwrap();
        std::fs::write(high.join("p.json"), r#"{ "id": "P", "fixes": { "a": 2 } }"#).unwrap();
        std::fs::write(high.join("bad.json"), "{").unwrap();
        let (plugins, errors) = load_from(&[low, high]);
        assert_eq!(plugins.len(), 1);
        assert_eq!(plugins[0].fixes["a"], 2);
        assert_eq!(errors.len(), 1);
        let _ = std::fs::remove_dir_all(root);
    }
}
