//! Editor mappings: the property layouts the editor itself uses.
//!
//! A cooked package is read with the game's mappings, which leave out every
//! editor-only property. The editor-only `.o` companions beside cooked
//! packages (UEFN builds ship them) were written by the editor and number
//! their properties through the whole class, so they need the editor's
//! layout. That layout comes from, in order:
//!
//! 1. `<mappings>.editor.usmap` placed by hand (no `.source.json` stamp);
//! 2. the same file generated from the editor binaries a UEFN build ships
//!    (`Binaries/Win64/UnrealEditor*`), read statically and never run, and
//!    stamped so it is reused until the binaries change;
//! 3. an engine schema dumped by Refraction's `RefractionSchemaDump`
//!    commandlet (`EngineSchema-<major>.<minor>.json` beside the mappings).
//!
//! The file layout and stamp match Mirror's, so a file made by either tool is
//! reused by the other.

mod pe;
mod reflection;
mod schema;
mod x64;

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::time::{Instant, UNIX_EPOCH};

use pe::PeImage;
use reflection::ReflectionReader;
use serde::{Deserialize, Serialize};

use crate::usmap::{Mappings, Prop, Schema};

/// Bumped when what the reader produces changes, so old files are rebuilt.
const GENERATOR: &str = "uefn-reflection-1";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Source {
    HandMade,
    Generated,
    EngineSchema,
}

impl Source {
    pub fn label(self) -> &'static str {
        match self {
            Source::HandMade => "hand-made",
            Source::Generated => "generated from the UEFN editor",
            Source::EngineSchema => "engine schema",
        }
    }
}

/// Editor mappings ready for the bridge.
#[derive(Clone, Debug)]
pub struct Prepared {
    /// Editor layout plus every type only the game's mappings have.
    pub merged_path: PathBuf,
    pub source: Source,
    /// Custom versions the editor mappings carry, for versions the game lacks.
    pub custom_versions: Vec<(String, i32)>,
    pub note: String,
}

pub fn editor_file_for(mappings: &Path) -> PathBuf {
    mappings.with_extension("editor.usmap")
}

fn stamp_path(editor_file: &Path) -> PathBuf {
    let mut s = editor_file.as_os_str().to_owned();
    s.push(".source.json");
    PathBuf::from(s)
}

#[derive(Serialize, Deserialize, PartialEq, Debug)]
#[serde(rename_all = "PascalCase")]
struct StampedImage {
    name: String,
    length: u64,
    last_write_utc_ticks: i64,
    time_date_stamp: u32,
}

#[derive(Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
struct Stamp {
    generator: String,
    images: Vec<StampedImage>,
}

/// The editor binaries a build ships beside its game:
/// `<Project>/Binaries/Win64/UnrealEditor*.{dll,exe}` over 32 MiB, found by
/// walking up at most four folders from the game directory (`Content/Paks`).
pub fn find_editor_images(game_dir: &Path) -> Vec<PathBuf> {
    let mut dir = Some(game_dir);
    for _ in 0..4 {
        let Some(d) = dir else { break };
        let binaries = d.join("Binaries").join("Win64");
        if let Ok(entries) = std::fs::read_dir(&binaries) {
            let mut images: Vec<PathBuf> = entries
                .filter_map(|e| e.ok())
                .map(|e| e.path())
                .filter(|p| {
                    let name = p.file_name().map(|n| n.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
                    name.starts_with("unrealeditor") && (name.ends_with(".dll") || name.ends_with(".exe"))
                })
                .filter(|p| p.metadata().is_ok_and(|m| m.len() > 32 * 1024 * 1024))
                .collect();
            if !images.is_empty() {
                images.sort_by_key(|p| p.to_string_lossy().to_ascii_lowercase());
                return images;
            }
        }
        dir = d.parent();
    }
    Vec::new()
}

fn describe(path: &Path) -> StampedImage {
    let meta = std::fs::metadata(path).ok();
    // .NET ticks: 100 ns since 0001-01-01, as Mirror stamps them.
    let ticks = meta
        .as_ref()
        .and_then(|m| m.modified().ok())
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| (d.as_nanos() / 100) as i64 + 621_355_968_000_000_000)
        .unwrap_or(0);
    let time_date_stamp = (|| -> Option<u32> {
        use std::io::{Read, Seek, SeekFrom};
        let mut f = std::fs::File::open(path).ok()?;
        let mut b = [0u8; 4];
        f.seek(SeekFrom::Start(0x3C)).ok()?;
        f.read_exact(&mut b).ok()?;
        f.seek(SeekFrom::Start(u32::from_le_bytes(b) as u64 + 8)).ok()?;
        f.read_exact(&mut b).ok()?;
        Some(u32::from_le_bytes(b))
    })()
    .unwrap_or(0);
    StampedImage {
        name: path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default(),
        length: meta.map(|m| m.len()).unwrap_or(0),
        last_write_utc_ticks: ticks,
        time_date_stamp,
    }
}

fn is_current(editor_file: &Path, images: &[PathBuf]) -> bool {
    let Ok(text) = std::fs::read_to_string(stamp_path(editor_file)) else { return false };
    let Ok(stamp) = serde_json::from_str::<Stamp>(text.trim_start_matches('\u{feff}')) else { return false };
    editor_file.is_file() && stamp.generator == GENERATOR && stamp.images == images.iter().map(|p| describe(p)).collect::<Vec<_>>()
}

pub fn is_hand_made(editor_file: &Path) -> bool {
    editor_file.is_file() && !stamp_path(editor_file).is_file()
}

/// Reads the reflected types out of the editor binaries into `editor_file`.
pub fn build(images: &[PathBuf], editor_file: &Path, log: &mut Vec<String>) -> Result<(usize, usize), String> {
    let started = Instant::now();
    let mut pes = images.iter().map(|p| PeImage::open(p)).collect::<Result<Vec<_>, _>>()?;
    let mut readers: Vec<ReflectionReader> = (0..pes.len()).map(ReflectionReader::new).collect();

    for (i, reader) in readers.iter_mut().enumerate() {
        reader.find_registrations(&pes[i]);
        reader.emulate_startup_tables(&mut pes[i]);
        reader.index_functions(&pes[i]);
    }

    // Function tables of every image, for references from one image into another.
    let tables: Vec<[HashMap<u64, String>; 3]> =
        readers.iter().map(|r| [r.struct_functions.clone(), r.enum_functions.clone(), r.class_functions.clone()]).collect();
    let name_of = |image: usize, address: u64| -> Option<String> {
        let pe = &pes[image];
        let function = pe.follow_jumps(address);
        for table in &tables[image] {
            if let Some(n) = table.get(&function) {
                return Some(n.clone());
            }
            if let Some(n) = pe.function_at(function).and_then(|(start, _)| table.get(&start)) {
                return Some(n.clone());
            }
        }
        None
    };

    let mut types: HashMap<String, reflection::TypeEntry> = HashMap::new();
    let mut enums: HashMap<String, Vec<(i64, String)>> = HashMap::new();
    let mut unresolved = 0usize;
    for (i, reader) in readers.iter_mut().enumerate() {
        // An import of one image is an export of another: the type the exporting image registers there.
        let resolve = |slot: u64| -> Option<String> {
            let symbol = pes[i].imports.get(&slot)?;
            let (dll, name) = symbol.split_once('!')?;
            let j = pes.iter().position(|p| p.file_name().eq_ignore_ascii_case(dll))?;
            let address = *pes[j].exports.get(name)?;
            name_of(j, address)
        };
        reader.read_types(&pes[i], &resolve);
        for (name, entry) in reader.types.drain() {
            types.entry(name).or_insert(entry);
        }
        for (name, members) in reader.enums.drain() {
            enums.entry(name).or_insert(members);
        }
        unresolved += reader.unresolved.len();
        log.append(&mut reader.log);
        if !reader.unresolved.is_empty() {
            let sample: Vec<&String> = reader.unresolved.iter().take(8).collect();
            log.push(format!("{} reference(s) left unresolved, e.g. {:?}", reader.unresolved.len(), sample));
        }
    }

    if types.is_empty() {
        return Err("no reflected types were found in the editor binaries".into());
    }
    // An editor laid out in a way the reader doesn't know still yields types, but
    // a usmap full of placeholders reads worse than the game's own mappings.
    if unresolved > 100.max(types.len() / 100) {
        return Err(format!(
            "{unresolved} of the references between {} types could not be resolved; this editor's layout isn't one Prism knows",
            types.len()
        ));
    }

    let mut out = Mappings::default();
    for (name, members) in enums {
        out.enums.insert(name, members);
    }
    for (name, entry) in types {
        let mut index = 0u16;
        let mut props = Vec::with_capacity(entry.fields.len());
        for f in entry.fields {
            props.push(Prop { index, array_dim: f.array_dim, name: f.name, ty: f.ty });
            index = index.saturating_add(f.array_dim as u16);
        }
        out.schemas.insert(name.clone(), Schema { name, super_name: entry.super_name, prop_count: index, props });
    }
    if let Some(dir) = editor_file.parent() {
        std::fs::create_dir_all(dir).map_err(|e| format!("Cannot create {}: {e}", dir.display()))?;
    }
    out.write(editor_file)?;
    let stamp = Stamp { generator: GENERATOR.into(), images: images.iter().map(|p| describe(p)).collect() };
    std::fs::write(stamp_path(editor_file), serde_json::to_string_pretty(&stamp).unwrap())
        .map_err(|e| format!("Cannot write {}: {e}", stamp_path(editor_file).display()))?;
    log.push(format!("built editor mappings in {:.1}s: {} types, {} enums", started.elapsed().as_secs_f32(), out.schemas.len(), out.enums.len()));
    Ok((out.schemas.len(), out.enums.len()))
}

/// Finds or makes the editor mappings for a profile and writes the merged copy
/// the bridge reads. `None` when the build has no editor layout to offer.
pub fn prepare(
    mappings_path: &Path,
    game_dir: &Path,
    engine: Option<(u32, u32)>,
    cache_dir: &Path,
    cache_name: &str,
    status: &dyn Fn(&str),
) -> Result<Option<Prepared>, String> {
    if !mappings_path.is_file() {
        return Ok(None);
    }
    let editor_file = editor_file_for(mappings_path);
    let mut log = Vec::new();
    let schema_file = engine.and_then(|(major, minor)| schema::locate(mappings_path, major, minor));

    let mut editor = None;
    let mut source = Source::HandMade;
    if is_hand_made(&editor_file) {
        editor = Some(Mappings::load(&editor_file)?);
    } else if !(schema_file.is_some() && !editor_file.is_file()) {
        let images = find_editor_images(game_dir);
        if !images.is_empty() {
            source = Source::Generated;
            if !is_current(&editor_file, &images) {
                status("Building editor mappings from UEFN");
                // A build that fails leaves the game's mappings in charge, so it is not fatal.
                if let Err(e) = build(&images, &editor_file, &mut log) {
                    log.push(e);
                }
            }
            if is_current(&editor_file, &images) {
                editor = Some(Mappings::load(&editor_file)?);
            }
        }
    }

    let cooked = Mappings::load(mappings_path)?;
    let mut merged = match editor {
        Some(e) => e,
        None => {
            let (Some(file), Some((major, minor))) = (schema_file, engine) else {
                return if log.is_empty() { Ok(None) } else { Err(log.join("; ")) };
            };
            source = Source::EngineSchema;
            let mut copy = cooked.clone();
            log.push(schema::apply(&mut copy, &file, major, minor)?);
            copy
        }
    };
    let custom_versions = merged
        .versioning
        .as_ref()
        .map(|v| v.custom.iter().map(|c| (c.guid_string(), c.version)).collect())
        .unwrap_or_default();
    // A type the editor binaries didn't describe reads the way the game wrote it rather than not at all.
    let filled = merged.fill_from(&cooked);
    merged.versioning = None;
    log.push(format!("{filled} type(s) only the game mappings have"));

    std::fs::create_dir_all(cache_dir).map_err(|e| format!("Cannot create {}: {e}", cache_dir.display()))?;
    let merged_path = cache_dir.join(format!("{cache_name}.editor.usmap"));
    merged.write(&merged_path)?;
    Ok(Some(Prepared { merged_path, source, custom_versions, note: log.join("; ") }))
}

#[cfg(test)]
mod tests {
    /// Builds editor mappings from a real UEFN editor when one is configured on this machine:
    /// PRISM_TEST_UEFN=<Content/Paks dir>, PRISM_TEST_OUT=<output .usmap>.
    #[test]
    fn builds_from_local_uefn() {
        let (Ok(game), Ok(out)) = (std::env::var("PRISM_TEST_UEFN"), std::env::var("PRISM_TEST_OUT")) else { return };
        let images = super::find_editor_images(std::path::Path::new(&game));
        assert!(!images.is_empty(), "no editor binaries found");
        let mut log = Vec::new();
        let result = super::build(&images, std::path::Path::new(&out), &mut log);
        for line in &log {
            eprintln!("{line}");
        }
        let (types, enums) = result.unwrap();
        assert!(types > 10_000 && enums > 1_000, "{types} types, {enums} enums");
    }
}
