//! Background work: loading games, reading asset info/JSON, searching, exporting.
//!
//! Every bridge call runs on a worker thread so the UI never blocks. Results come
//! back over an mpsc channel and are drained once per frame.

use std::collections::HashSet;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{Receiver, Sender, channel};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Instant;

use serde_json::{Value, json};

use crate::bridge::Bridge;
use crate::config::{AssetSettings, Profile, Redirects, data_dir, now_secs, to_ue_package_path};
use crate::index::FileIndex;

/// Native codec initialization (Oodle / zlib-ng) happens once per process.
static NATIVES: OnceLock<Result<Option<String>, String>> = OnceLock::new();

/// Editor mappings for the profile's build, when it has any (see `editor_mappings`).
fn prepare_editor_mappings(profile: &Profile, stage: &dyn Fn(&str)) -> Result<Option<crate::editor_mappings::Prepared>, String> {
    if profile.mappings_path.trim().is_empty() {
        return Ok(None);
    }
    crate::editor_mappings::prepare(
        Path::new(profile.mappings_path.trim()),
        Path::new(profile.game_dir.trim()),
        profile.engine_version(),
        &data_dir().join("mappings"),
        &format!("profile-{}", profile.id),
        stage,
    )
}

fn natives(bridge: &Bridge) -> &'static Result<Option<String>, String> {
    NATIVES.get_or_init(|| {
        let codecs = crate::codecs::prepare(&data_dir().join("natives"));
        let mut problems = codecs.problems;
        match bridge.init_natives(codecs.oodle.as_deref(), codecs.zlib.as_deref()) {
            Ok(None) => {}
            Ok(Some(warning)) => problems.push(warning),
            Err(e) => return Err(e),
        }
        Ok((!problems.is_empty()).then(|| problems.join("; ")))
    })
}

/// Mounts a profile's game: codecs, editor mappings, game plugins, the bridge, the file index
/// and the mappings. Used by the app and by the headless modes alike.
pub fn load_game(b: &Bridge, profile: &Profile, stage: &dyn Fn(&str)) -> Result<LoadedGame, String> {
    let started = Instant::now();
    stage("Preparing codecs");
    let _ = natives(b);
    stage("Preparing editor mappings");
    let editor = prepare_editor_mappings(profile, stage);
    let mut config: Value = serde_json::from_str(&profile.bridge_config()).unwrap_or_default();
    if let Ok(Some(e)) = &editor {
        config["editorMappingsPath"] = json!(e.merged_path.to_string_lossy());
        config["editorCustomVersions"] =
            json!(e.custom_versions.iter().map(|(guid, version)| json!({ "guid": guid, "version": version })).collect::<Vec<_>>());
    }
    let (plugins, plugin_errors) = crate::plugins::load_all();
    let project = crate::plugins::project_from_game_dir(&profile.game_dir);
    let (on, fixes) = crate::plugins::resolve(&plugins, profile, project.as_deref());
    let plugin_summary = json!({
        "on": on.iter().map(|p| json!({ "id": p.id, "name": p.name })).collect::<Vec<_>>(),
        "errors": plugin_errors,
    });
    config["fixes"] = fixes;
    stage("Mounting containers");
    let mut summary = b.load(&config.to_string())?;
    summary["editorMappings"] = match &editor {
        Ok(Some(e)) => json!({ "source": e.source.label(), "note": e.note }),
        Ok(None) => Value::Null,
        Err(e) => json!({ "error": e }),
    };
    summary["plugins"] = plugin_summary;
    stage("Indexing files");
    let listing = b.list_files()?;
    let index = Arc::new(FileIndex::build(listing));
    stage("Reading mappings");
    let mappings = match profile.mappings_path.trim() {
        "" => None,
        path => Some(Arc::new(crate::usmap::Mappings::load(Path::new(path))?)),
    };
    let game = Arc::new(crate::game::GameContext::new(index.clone(), &summary, mappings));
    Ok(LoadedGame { summary, index, game, seconds: started.elapsed().as_secs_f32() })
}

pub struct LoadedGame {
    pub summary: Value,
    pub index: Arc<FileIndex>,
    pub game: Arc<crate::game::GameContext>,
    pub seconds: f32,
}

pub enum Msg {
    Natives(Result<Option<String>, String>),
    Versions(Vec<String>),
    LoadStage { generation: u64, stage: String },
    Loaded { generation: u64, result: Result<LoadedGame, String> },
    Info { generation: u64, file: u32, result: Result<Value, String> },
    Json { viewer: u64, result: Result<String, String> },
    Search { generation: u64, query: String, ids: Vec<u32>, truncated: bool },
}

pub struct Worker {
    bridge: Option<Arc<Bridge>>,
    tx: Sender<Msg>,
    pub rx: Receiver<Msg>,
    ctx: egui::Context,
}

impl Worker {
    pub fn new(bridge: Option<Arc<Bridge>>, ctx: egui::Context) -> Self {
        let (tx, rx) = channel();
        Self { bridge, tx, rx, ctx }
    }

    pub fn bridge(&self) -> Option<&Arc<Bridge>> {
        self.bridge.as_ref()
    }

    fn spawn(&self, f: impl FnOnce(&Bridge, &dyn Fn(Msg)) + Send + 'static) {
        let Some(bridge) = self.bridge.clone() else { return };
        let tx = self.tx.clone();
        let ctx = self.ctx.clone();
        std::thread::spawn(move || {
            let send = |m: Msg| {
                let _ = tx.send(m);
                ctx.request_repaint();
            };
            f(&bridge, &send);
        });
    }

    /// Warms up codecs and fetches the version list at startup.
    pub fn startup(&self) {
        self.spawn(|b, send| {
            send(Msg::Versions(b.list_versions()));
            send(Msg::Natives(natives(b).clone()));
        });
    }

    pub fn load(&self, profile: Profile, generation: u64) {
        self.spawn(move |b, send| {
            let stage = |s: &str| send(Msg::LoadStage { generation, stage: s.to_string() });
            let result = load_game(b, &profile, &stage);
            send(Msg::Loaded { generation, result });
        });
    }

    pub fn unload(&self) {
        self.spawn(|b, _| b.unload());
    }

    pub fn asset_info(&self, generation: u64, file: u32, path: String) {
        self.spawn(move |b, send| {
            let result = b.asset_info(&path).map(|mut info| {
                if info["mainType"].is_null() {
                    let ext = path.rsplit_once('.').map_or("", |(_, e)| e);
                    info["mainType"] = json!(crate::export::describe_type(ext));
                }
                info
            });
            send(Msg::Info { generation, file, result })
        });
    }

    pub fn asset_json(&self, viewer: u64, game: Arc<crate::game::GameContext>, path: String) {
        self.spawn(move |b, send| send(Msg::Json { viewer, result: crate::export::asset_json(&game, b, &path) }));
    }

    pub fn search(&self, generation: u64, index: Arc<FileIndex>, query: String) {
        let tx = self.tx.clone();
        let ctx = self.ctx.clone();
        std::thread::spawn(move || {
            let (ids, truncated) = index.search(&query, 50_000);
            let _ = tx.send(Msg::Search { generation, query, ids, truncated });
            ctx.request_repaint();
        });
    }

    pub fn export(&self, request: ExportRequest) -> Option<JobHandle> {
        let bridge = self.bridge.clone()?;
        let job = Arc::new(Mutex::new(ExportJob::new(&request)));
        let handle = job.clone();
        let ctx = self.ctx.clone();
        std::thread::spawn(move || {
            let outcome = run_export(&bridge, &request, &job, &ctx);
            let mut j = job.lock().unwrap();
            j.finished = Some(Instant::now());
            j.current.clear();
            j.state = match outcome {
                Ok(manifest) => {
                    j.manifest = Some(manifest);
                    if j.failed.is_empty() { JobState::Done } else { JobState::Failed(format!("{} item(s) failed", j.failed.len())) }
                }
                Err(e) => JobState::Failed(e),
            };
            if request.assets.generic.open_folder_after_export && matches!(j.state, JobState::Done) {
                open_in_file_manager(&j.out_dir);
            }
            ctx.request_repaint();
        });
        Some(handle)
    }
}

// ------------------------------------------------------------------ export jobs

pub struct ExportRequest {
    pub name: String,
    pub profile_name: String,
    pub paths: Vec<String>,
    pub assets: AssetSettings,
    pub redirects: Redirects,
    pub game: Arc<crate::game::GameContext>,
}

#[derive(Clone, Debug, PartialEq)]
pub enum JobState {
    Running,
    Done,
    Failed(String),
}

pub struct ExportJob {
    pub name: String,
    pub profile: String,
    pub total: usize,
    pub done: usize,
    pub current: String,
    pub state: JobState,
    pub started: Instant,
    pub finished: Option<Instant>,
    pub out_dir: PathBuf,
    pub manifest: Option<PathBuf>,
    pub files_written: usize,
    pub failed: Vec<(String, String)>,
    /// Import warnings by asset, `(asset package, message)`, reported by Refraction as it goes.
    pub issues: Vec<(String, String)>,
    /// The import log written when the job finished.
    pub log_file: Option<PathBuf>,
    /// Imported by Refraction in the editor rather than written to disk.
    pub remote: bool,
}

impl ExportJob {
    fn new(req: &ExportRequest) -> Self {
        Self {
            name: req.name.clone(),
            profile: req.profile_name.clone(),
            total: req.paths.len(),
            done: 0,
            current: String::new(),
            state: JobState::Running,
            started: Instant::now(),
            finished: None,
            out_dir: profile_export_dir(&req.assets.generic.export_dir, &req.profile_name),
            manifest: None,
            files_written: 0,
            failed: Vec::new(),
            issues: Vec::new(),
            log_file: None,
            remote: false,
        }
    }

    /// A job that Refraction runs; its progress arrives over the local server.
    pub fn remote(name: &str, profile: &str, total: usize) -> Self {
        Self {
            name: name.to_string(),
            profile: profile.to_string(),
            total,
            done: 0,
            current: String::new(),
            state: JobState::Running,
            started: Instant::now(),
            finished: None,
            out_dir: PathBuf::new(),
            manifest: None,
            files_written: 0,
            failed: Vec::new(),
            issues: Vec::new(),
            log_file: None,
            remote: true,
        }
    }

    /// Assets with at least one warning, and assets that failed.
    pub fn issue_assets(&self) -> (usize, usize) {
        let warned: HashSet<&str> = self.issues.iter().map(|(a, _)| a.as_str()).collect();
        let failed: HashSet<&str> = self.failed.iter().map(|(a, _)| a.as_str()).collect();
        (warned.difference(&failed).count(), failed.len())
    }

    /// Plain-text import log: failures first, then warnings grouped by asset.
    pub fn log_text(&self) -> String {
        let mut out = format!("{}  ·  {}\n{} asset(s) imported, {} failed, {} warning(s)\n", self.name, self.profile, self.done, self.failed.len(), self.issues.len());
        if !self.failed.is_empty() {
            out.push_str("\nFAILED\n");
            for (asset, err) in &self.failed {
                out.push_str(&format!("  {asset}\n      {err}\n"));
            }
        }
        if !self.issues.is_empty() {
            out.push_str("\nWARNINGS\n");
            for (asset, messages) in group_issues(&self.issues) {
                out.push_str(&format!("  {}\n", if asset.is_empty() { "(whole import)" } else { asset }));
                for m in messages {
                    out.push_str(&format!("      {m}\n"));
                }
            }
        }
        out
    }

    pub fn progress(&self) -> f32 {
        if self.total == 0 { 1.0 } else { self.done as f32 / self.total as f32 }
    }
}

pub type JobHandle = Arc<Mutex<ExportJob>>;

/// Issues grouped by asset, assets in the order they first reported something.
pub fn group_issues(issues: &[(String, String)]) -> Vec<(&str, Vec<&str>)> {
    let mut order: Vec<(&str, Vec<&str>)> = Vec::new();
    let mut at: std::collections::HashMap<&str, usize> = std::collections::HashMap::new();
    for (asset, msg) in issues {
        let i = *at.entry(asset.as_str()).or_insert_with(|| {
            order.push((asset.as_str(), Vec::new()));
            order.len() - 1
        });
        order[i].1.push(msg.as_str());
    }
    order
}

pub fn profile_export_dir(root: &str, profile: &str) -> PathBuf {
    let safe: String = profile
        .chars()
        .map(|c| if c.is_alphanumeric() || c == '-' || c == '_' || c == ' ' { c } else { '_' })
        .collect();
    let safe = safe.trim();
    PathBuf::from(root).join(if safe.is_empty() { "Profile" } else { safe })
}

/// Redirected Unreal target path for a container path, e.g. "/Game/BR/Map".
pub fn target_path(redirects: &Redirects, container_path: &str) -> String {
    redirects.redirect_path(&to_ue_package_path(container_path))
}

fn run_export(bridge: &Bridge, req: &ExportRequest, job: &JobHandle, ctx: &egui::Context) -> Result<PathBuf, String> {
    let generic = &req.assets.generic;
    let out_dir = job.lock().unwrap().out_dir.clone();
    std::fs::create_dir_all(&out_dir).map_err(|e| format!("Cannot create {}: {e}", out_dir.display()))?;

    let mut queue: std::collections::VecDeque<(String, u32)> = req.paths.iter().map(|p| (p.clone(), 0)).collect();
    let mut seen: HashSet<String> = req.paths.iter().map(|p| p.to_ascii_lowercase()).collect();
    let mut items = Vec::new();

    while let Some((path, depth)) = queue.pop_front() {
        {
            let mut j = job.lock().unwrap();
            j.current = path.clone();
        }
        ctx.request_repaint();

        let ue_path = to_ue_package_path(&path);
        let target = req.redirects.redirect_path(&ue_path);
        let ext = path.rsplit_once('.').map(|(_, e)| e).unwrap_or("");
        let rel = target.trim_start_matches('/');
        let exists = out_dir.join("raw").join(format!("{rel}.{ext}")).is_file() || out_dir.join("json").join(format!("{rel}.json")).is_file();

        let mut entry = json!({
            "source": path,
            "uePath": ue_path,
            "targetPath": target,
            "depth": depth,
        });

        if exists && !generic.overwrite_existing {
            entry["skipped"] = json!("exists");
        } else {
            match crate::export::export_one(&req.game, bridge, &path, &out_dir, rel, generic.import_references) {
                Ok(exported) => {
                    let mut j = job.lock().unwrap();
                    j.files_written += exported.files.len();
                    for r in &exported.references {
                        if seen.insert(r.to_ascii_lowercase()) {
                            queue.push_back((r.clone(), depth + 1));
                            j.total += 1;
                        }
                    }
                    entry["files"] = json!(exported.files);
                    entry["references"] = json!(exported.references);
                }
                Err(e) => {
                    entry["error"] = json!(e);
                    job.lock().unwrap().failed.push((path.clone(), e));
                }
            }
        }
        items.push(entry);
        job.lock().unwrap().done += 1;
        ctx.request_repaint();
    }

    // The manifest is the hand-off to the Unreal-side importer (part 2).
    let manifest = json!({
        "format": "prism.export",
        "version": 1,
        "createdAt": now_secs(),
        "name": req.name,
        "profile": req.profile_name,
        "root": out_dir.to_string_lossy(),
        "settings": req.assets,
        "redirects": {
            "properties": req.redirects.properties.iter().filter(|r| r.enabled).collect::<Vec<_>>(),
            "classes": req.redirects.classes.iter().filter(|r| r.enabled).collect::<Vec<_>>(),
        },
        "items": items,
    });
    let dir = out_dir.join(".prism").join("jobs");
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let stem: String = req.name.chars().map(|c| if c.is_alphanumeric() || c == '-' || c == '_' { c } else { '_' }).take(60).collect();
    let path = dir.join(format!("{}-{stem}.json", now_millis()));
    std::fs::write(&path, serde_json::to_vec_pretty(&manifest).unwrap_or_default()).map_err(|e| e.to_string())?;
    // Convenience pointer for importers that just want the newest job.
    let _ = std::fs::write(out_dir.join(".prism").join("latest.txt"), path.to_string_lossy().as_bytes());
    Ok(path)
}

fn now_millis() -> u128 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_millis()).unwrap_or(0)
}

pub fn open_in_file_manager(path: &Path) {
    #[cfg(target_os = "windows")]
    let cmd = "explorer";
    #[cfg(target_os = "macos")]
    let cmd = "open";
    #[cfg(all(unix, not(target_os = "macos")))]
    let cmd = "xdg-open";
    let _ = std::process::Command::new(cmd).arg(path).spawn();
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn export_dir_is_sanitized() {
        let p = profile_export_dir("/x", "My:Game/1");
        assert!(p.ends_with("My_Game_1"));
    }

    #[test]
    fn import_log_groups_by_asset() {
        let mut j = ExportJob::remote("Test", "Profile", 3);
        j.failed.push(("/Game/B".into(), "Fetch failed".into()));
        j.issues.push(("/Game/A".into(), "first".into()));
        j.issues.push(("/Game/B".into(), "other".into()));
        j.issues.push(("/Game/A".into(), "second".into()));
        let groups = group_issues(&j.issues);
        assert_eq!(groups, vec![("/Game/A", vec!["first", "second"]), ("/Game/B", vec!["other"])]);
        // B failed, so only A counts as warned.
        assert_eq!(j.issue_assets(), (1, 1));
        let text = j.log_text();
        assert!(text.contains("FAILED\n  /Game/B\n      Fetch failed"));
        assert!(text.contains("  /Game/A\n      first\n      second\n"));
    }
}
