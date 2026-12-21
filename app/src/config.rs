//! Persistent configuration: profiles, asset import settings, redirects and theme.

use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

pub fn now_secs() -> i64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs() as i64).unwrap_or(0)
}

/// Reference depth meaning "every reference". Fits the bridge's 32-bit signed depth.
pub const ALL_REFERENCES: u32 = i32::MAX as u32;

pub fn data_dir() -> PathBuf {
    dirs::data_dir().unwrap_or_else(std::env::temp_dir).join("Prism")
}

fn config_path() -> PathBuf {
    dirs::config_dir().unwrap_or_else(std::env::temp_dir).join("Prism").join("config.json")
}

// ------------------------------------------------------------------ profiles

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
pub struct DynamicKey {
    pub guid: String,
    pub key: String,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct Profile {
    pub id: u64,
    pub name: String,
    pub game_dir: String,
    pub version: String,
    pub mappings_path: String,
    pub main_key: String,
    pub dynamic_keys: Vec<DynamicKey>,
    pub last_opened: Option<i64>,
    /// Game plugins (see `plugins.rs`) turned on for this profile beyond the ones that match it.
    pub plugins_on: Vec<String>,
    /// Game plugins turned off for this profile even though they match it.
    pub plugins_off: Vec<String>,
}

impl Default for Profile {
    fn default() -> Self {
        Self {
            id: 0,
            name: "New Profile".into(),
            game_dir: String::new(),
            version: "GAME_UE5_LATEST".into(),
            mappings_path: String::new(),
            main_key: String::new(),
            dynamic_keys: Vec::new(),
            last_opened: None,
            plugins_on: Vec::new(),
            plugins_off: Vec::new(),
        }
    }
}

impl Profile {
    /// Major and minor engine version of a `GAME_UE<major>_<minor>` version name.
    pub fn engine_version(&self) -> Option<(u32, u32)> {
        let rest = self.version.strip_prefix("GAME_UE")?;
        let (major, minor) = rest.split_once('_')?;
        Some((major.parse().ok()?, minor.parse().ok()?))
    }

    pub fn bridge_config(&self) -> String {
        serde_json::json!({
            "gameDir": self.game_dir,
            "version": self.version,
            "mappingsPath": self.mappings_path,
            "mainKey": self.main_key,
            "dynamicKeys": self.dynamic_keys.iter()
                .map(|k| serde_json::json!({ "guid": k.guid, "key": k.key }))
                .collect::<Vec<_>>(),
        })
        .to_string()
    }
}

// ------------------------------------------------------------------ asset settings
//
// Everything the Refraction importer does is configured here; the editor
// plugin has no settings of its own. The whole `AssetSettings` struct is sent
// to Refraction as JSON (`/v1/settings`), so field names are the contract.

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct GenericSettings {
    /// Folder for "Export to disk" (used when no editor is connected).
    pub export_dir: String,
    pub save_assets_on_import: bool,
    pub import_references: bool,
    /// Re-import assets that already exist in the project.
    pub overwrite_existing: bool,
    pub open_folder_after_export: bool,
    /// Import /Engine content into `engine_content_folder` instead of using the
    /// project's own engine assets.
    pub redirect_engine_content: bool,
    pub engine_content_folder: String,
    /// Apply path redirects only to assets that do not exist at their original path.
    pub redirect_only_missing: bool,
    /// Keep imported assets unsaved and dirty instead of saving them.
    pub keep_packages_dirty: bool,
}

impl Default for GenericSettings {
    fn default() -> Self {
        Self {
            export_dir: data_dir().join("Exports").to_string_lossy().into_owned(),
            save_assets_on_import: true,
            import_references: true,
            overwrite_existing: false,
            open_folder_after_export: false,
            redirect_engine_content: false,
            engine_content_folder: "/Game/Engine".into(),
            redirect_only_missing: false,
            keep_packages_dirty: false,
        }
    }
}

/// Assets Refraction never imports. Types match the class name of the asset
/// ("Texture2D"); with `include_child_types`, subclasses match too. Assets and
/// folders are Unreal paths ("/Game/UI/", "/Game/Maps/Lobby").
#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct BlacklistSettings {
    pub types: Vec<String>,
    pub include_child_types: bool,
    pub assets: Vec<String>,
    pub folders: Vec<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct TextureSettings {
    /// Leave existing textures in the project untouched.
    pub skip_existing: bool,
    /// Skip compressing imported textures until they are first used.
    pub defer_compression: bool,
    /// Keep virtual texturing on textures that were virtual in the game.
    pub keep_virtual_texturing: bool,
}

impl Default for TextureSettings {
    fn default() -> Self {
        Self { skip_existing: false, defer_compression: true, keep_virtual_texturing: true }
    }
}

#[derive(Clone, Copy, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub enum NaniteSource {
    /// Rebuild from the Nanite data when present, else the cooked LODs.
    PreferNanite,
    /// Always use the cooked fallback LODs.
    FallbackOnly,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct MeshSettings {
    /// Import only LOD 0.
    pub best_lod_only: bool,
    pub nanite_source: NaniteSource,
    /// Turn Nanite on for meshes that used it in the game.
    pub enable_nanite: bool,
    pub import_collision: bool,
    pub import_morph_targets: bool,
    pub import_sockets: bool,
    /// Rebuild physics assets for skeletal meshes.
    pub import_physics_assets: bool,
}

impl Default for MeshSettings {
    fn default() -> Self {
        Self {
            best_lod_only: false,
            nanite_source: NaniteSource::PreferNanite,
            enable_nanite: true,
            import_collision: true,
            import_morph_targets: true,
            import_sockets: true,
            import_physics_assets: true,
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct AnimationSettings {
    pub import_curves: bool,
    pub import_notifies: bool,
    /// Rebuild additive animations on their base pose so the editor can recompute them.
    pub rebuild_additive: bool,
}

impl Default for AnimationSettings {
    fn default() -> Self {
        Self { import_curves: true, import_notifies: true, rebuild_additive: true }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct AudioSettings {
    /// Decode sound waves to PCM. Off imports the sound assets without audio data.
    pub import_audio_data: bool,
    /// Rebuild Sound Cue editor graphs.
    pub rebuild_cue_graphs: bool,
}

impl Default for AudioSettings {
    fn default() -> Self {
        Self { import_audio_data: true, rebuild_cue_graphs: true }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct MaterialSettings {
    /// For cooked materials without editor data, rebuild a graph of every
    /// parameter wired to its material output.
    pub rebuild_parameter_graph: bool,
    pub import_instances: bool,
}

impl Default for MaterialSettings {
    fn default() -> Self {
        Self { rebuild_parameter_graph: true, import_instances: true }
    }
}

#[derive(Clone, Copy, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub enum ActorMode {
    Everything,
    NoBlueprints,
    StaticMeshesOnly,
    HlodsOnly,
    Nothing,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct LevelSettings {
    pub actor_mode: ActorMode,
    pub import_all_actors: bool,
    pub import_sublevels: bool,
    pub import_terrain: bool,
    pub import_foliage: bool,
    pub import_lighting: bool,
    pub import_world_settings: bool,
    pub import_hlod: bool,
}

impl Default for LevelSettings {
    fn default() -> Self {
        Self {
            actor_mode: ActorMode::Everything,
            import_all_actors: true,
            import_sublevels: true,
            import_terrain: true,
            import_foliage: true,
            import_lighting: true,
            import_world_settings: false,
            import_hlod: false,
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct BlueprintSettings {
    pub import_logic: bool,
    pub import_variables: bool,
    pub import_components: bool,
    pub import_functions: bool,
    pub import_default_values: bool,
    pub compile_on_import: bool,
    /// Rebuild Animation Blueprint graphs from their compiled nodes.
    pub import_anim_graphs: bool,
    /// Rebuild Widget Blueprint designer trees.
    pub import_widget_trees: bool,
}

impl Default for BlueprintSettings {
    fn default() -> Self {
        Self {
            import_logic: true,
            import_variables: true,
            import_components: true,
            import_functions: true,
            import_default_values: true,
            compile_on_import: false,
            import_anim_graphs: true,
            import_widget_trees: true,
        }
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct AssetSettings {
    pub generic: GenericSettings,
    pub blacklist: BlacklistSettings,
    pub textures: TextureSettings,
    pub meshes: MeshSettings,
    pub animation: AnimationSettings,
    pub audio: AudioSettings,
    pub materials: MaterialSettings,
    pub levels: LevelSettings,
    pub blueprints: BlueprintSettings,
    pub tables: TableSettings,
}

/// Data tables, curve tables and the types their rows use.
#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct TableSettings {
    /// Where game-native structs and enums the project lacks are rebuilt as
    /// user-defined assets (from the game's mappings), so table rows keep every field.
    pub native_types_folder: String,
}

impl Default for TableSettings {
    fn default() -> Self {
        Self { native_types_folder: "/Game/NativeTypes".into() }
    }
}

// ------------------------------------------------------------------ refraction

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct RefractionSettings {
    /// Serve imports to the Refraction editor plugin.
    pub enabled: bool,
    /// Loopback port. If it is taken, the next free port is used.
    pub port: u16,
    /// Last project Refraction was installed into.
    pub last_project: String,
}

impl Default for RefractionSettings {
    fn default() -> Self {
        Self { enabled: true, port: 47311, last_project: String::new() }
    }
}

// ------------------------------------------------------------------ redirection

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct PathRedirect {
    pub enabled: bool,
    /// Profile name this rule applies to; empty applies to every profile.
    pub profile: String,
    pub from: String,
    pub to: String,
}

impl Default for PathRedirect {
    fn default() -> Self {
        Self { enabled: true, profile: String::new(), from: "/Game/".into(), to: "/Game/".into() }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct PropertyRedirect {
    pub enabled: bool,
    pub profile: String,
    /// Optional class filter; empty matches every class.
    pub class: String,
    pub from: String,
    pub to: String,
}

impl Default for PropertyRedirect {
    fn default() -> Self {
        Self { enabled: true, profile: String::new(), class: String::new(), from: String::new(), to: String::new() }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct ClassRedirect {
    pub enabled: bool,
    pub profile: String,
    pub from: String,
    pub to: String,
}

impl Default for ClassRedirect {
    fn default() -> Self {
        Self { enabled: true, profile: String::new(), from: String::new(), to: String::new() }
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct Redirects {
    pub paths: Vec<PathRedirect>,
    pub properties: Vec<PropertyRedirect>,
    pub classes: Vec<ClassRedirect>,
}

impl Redirects {
    /// The enabled rules that apply to `profile` (rules with an empty profile apply to all).
    pub fn for_profile(&self, profile: &str) -> Redirects {
        let ok = |enabled: bool, p: &str| enabled && (p.trim().is_empty() || p.trim().eq_ignore_ascii_case(profile));
        Redirects {
            paths: self.paths.iter().filter(|r| ok(r.enabled, &r.profile)).cloned().collect(),
            properties: self.properties.iter().filter(|r| ok(r.enabled, &r.profile) && !r.from.is_empty()).cloned().collect(),
            classes: self.classes.iter().filter(|r| ok(r.enabled, &r.profile) && !r.from.is_empty()).cloned().collect(),
        }
    }

    /// Applies the longest matching enabled path rule (case-insensitive prefix).
    pub fn redirect_path(&self, ue_path: &str) -> String {
        let lower = ue_path.to_ascii_lowercase();
        let best = self
            .paths
            .iter()
            .filter(|r| r.enabled && !r.from.is_empty())
            .filter(|r| lower.starts_with(&r.from.to_ascii_lowercase()))
            .max_by_key(|r| r.from.len());
        match best {
            Some(r) => format!("{}{}", r.to, &ue_path[r.from.len()..]),
            None => ue_path.to_string(),
        }
    }

    #[allow(dead_code)]
    pub fn redirect_class<'a>(&'a self, class: &'a str) -> &'a str {
        self.classes
            .iter()
            .find(|r| r.enabled && r.from.eq_ignore_ascii_case(class))
            .map(|r| r.to.as_str())
            .unwrap_or(class)
    }
}

/// Converts a container path ("FortniteGame/Content/Foo/Bar.uasset",
/// "FortniteGame/Plugins/GameFeatures/X/Content/Y.uasset") to an Unreal
/// package path ("/Game/Foo/Bar", "/X/Y").
pub fn to_ue_package_path(path: &str) -> String {
    let no_ext = match path.rfind('.') {
        Some(dot) if dot > path.rfind('/').unwrap_or(0) => &path[..dot],
        _ => path,
    };
    if let Some(idx) = no_ext.find("/Content/") {
        let prefix = &no_ext[..idx];
        let rest = &no_ext[idx + "/Content/".len()..];
        let mount = if prefix.eq_ignore_ascii_case("Engine") || prefix.ends_with("/Engine") && !prefix.contains("Plugins") {
            "Engine".to_string()
        } else if prefix.contains('/') {
            // Plugin content: mount point is the plugin folder name.
            prefix.rsplit('/').next().unwrap_or(prefix).to_string()
        } else {
            "Game".to_string()
        };
        return format!("/{mount}/{rest}");
    }
    format!("/{no_ext}")
}

// ------------------------------------------------------------------ theme

#[derive(Clone, Copy, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub enum ThemeKind {
    OledDark,
    Light,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct ThemeSettings {
    pub kind: ThemeKind,
    pub animations: bool,
    /// Cursor-following glow on cards and buttons.
    pub flashlight: bool,
    pub ui_scale: f32,
}

impl Default for ThemeSettings {
    fn default() -> Self {
        Self { kind: ThemeKind::OledDark, animations: true, flashlight: true, ui_scale: 1.0 }
    }
}

// ------------------------------------------------------------------ discord

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct DiscordSettings {
    /// Show Prism as a Discord Rich Presence activity.
    pub enabled: bool,
    /// Include the loaded profile name.
    pub show_profile: bool,
}

impl Default for DiscordSettings {
    fn default() -> Self {
        Self { enabled: true, show_profile: true }
    }
}

// ------------------------------------------------------------------ root

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(default)]
pub struct Config {
    pub profiles: Vec<Profile>,
    pub active_profile: Option<u64>,
    pub assets: AssetSettings,
    pub redirects: Redirects,
    pub theme: ThemeSettings,
    pub discord: DiscordSettings,
    pub refraction: RefractionSettings,
    pub next_id: u64,
}

impl Config {
    pub fn load() -> Self {
        std::fs::read_to_string(config_path())
            .ok()
            .and_then(|s| serde_json::from_str(&s).ok())
            .unwrap_or_default()
    }

    /// Atomic save (write temp file, then rename).
    pub fn save(&self) -> std::io::Result<()> {
        let path = config_path();
        if let Some(dir) = path.parent() {
            std::fs::create_dir_all(dir)?;
        }
        let tmp = path.with_extension("json.tmp");
        std::fs::write(&tmp, serde_json::to_vec_pretty(self).unwrap_or_default())?;
        std::fs::rename(tmp, path)
    }

    pub fn new_profile(&mut self) -> u64 {
        self.next_id = self.next_id.max(self.profiles.iter().map(|p| p.id).max().unwrap_or(0)) + 1;
        let id = self.next_id;
        let n = self.profiles.len() + 1;
        self.profiles.push(Profile { id, name: format!("Profile {n}"), ..Default::default() });
        id
    }

    pub fn profile(&self, id: u64) -> Option<&Profile> {
        self.profiles.iter().find(|p| p.id == id)
    }

    pub fn profile_mut(&mut self, id: u64) -> Option<&mut Profile> {
        self.profiles.iter_mut().find(|p| p.id == id)
    }

    /// Profiles sorted by most recently opened (never-opened last, by name).
    pub fn recent_profiles(&self) -> Vec<&Profile> {
        let mut v: Vec<&Profile> = self.profiles.iter().collect();
        v.sort_by(|a, b| b.last_opened.cmp(&a.last_opened).then_with(|| a.name.cmp(&b.name)));
        v
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ue_paths() {
        assert_eq!(to_ue_package_path("FortniteGame/Content/Athena/Map.umap"), "/Game/Athena/Map");
        assert_eq!(
            to_ue_package_path("FortniteGame/Plugins/GameFeatures/BRCosmetics/Content/Items/A.uasset"),
            "/BRCosmetics/Items/A"
        );
        assert_eq!(to_ue_package_path("Engine/Content/EngineMaterials/M.uasset"), "/Engine/EngineMaterials/M");
    }

    #[test]
    fn redirects() {
        let r = Redirects {
            paths: vec![
                PathRedirect { enabled: true, profile: String::new(), from: "/Game/".into(), to: "/Game/Imported/".into() },
                PathRedirect { enabled: true, profile: "Other".into(), from: "/Game/Athena/".into(), to: "/Game/BR/".into() },
            ],
            ..Default::default()
        };
        assert_eq!(r.redirect_path("/Game/Athena/Map"), "/Game/BR/Map");
        assert_eq!(r.redirect_path("/Game/UI/W"), "/Game/Imported/UI/W");
        assert_eq!(r.redirect_path("/Engine/X"), "/Engine/X");
        // Rules scoped to another profile drop out.
        let mine = r.for_profile("1.7.2");
        assert_eq!(mine.redirect_path("/Game/Athena/Map"), "/Game/Imported/Athena/Map");
        assert_eq!(r.for_profile("other").redirect_path("/Game/Athena/Map"), "/Game/BR/Map");
    }

    #[test]
    fn settings_round_trip() {
        let mut cfg = Config::default();
        cfg.assets.levels.actor_mode = ActorMode::StaticMeshesOnly;
        cfg.assets.blacklist.types.push("SoundWave".into());
        let json = serde_json::to_string(&cfg).unwrap();
        let back: Config = serde_json::from_str(&json).unwrap();
        assert_eq!(back, cfg);
        // Old configs without the new sections still load with defaults.
        let old: Config = serde_json::from_str(r#"{"assets":{"generic":{"save_assets_on_import":false}}}"#).unwrap();
        assert!(!old.assets.generic.save_assets_on_import);
        assert!(old.assets.meshes.import_collision);
        assert_eq!(old.refraction.port, 47311);
    }
}
