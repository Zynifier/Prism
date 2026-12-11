//! The native decompression libraries CUE4Parse uses: Oodle (most UE 4.27+ and
//! UE 5 games) and zlib-ng. Downloaded once into Prism's data folder; the
//! bridge is only handed the paths.

use std::path::{Path, PathBuf};

/// OodleUE release 2026-06-04-1357 (Oodle 2.9.16), as CUE4Parse pins it.
const OODLE_RELEASE: &str = "https://github.com/WorkingRobot/OodleUE/releases/download/2026-06-04-1357";
const ZLIB_NG_URL: &str = "https://github.com/NotOfficer/Zlib-ng.NET/releases/download/1.0.0/zlib-ng2.dll";
const DOWNLOAD_LIMIT: u64 = 256 * 1024 * 1024;

pub struct Codecs {
    pub oodle: Option<PathBuf>,
    pub zlib: Option<PathBuf>,
    /// What could not be prepared, one entry per codec.
    pub problems: Vec<String>,
}

/// (library file name, release archive, entry in the archive) for this platform.
fn oodle_package() -> Option<(&'static str, &'static str, &'static str)> {
    if cfg!(target_os = "windows") {
        Some(("oodle-data-shared.dll", "clang-cl-x64-release.zip", "bin/oodle-data-shared.dll"))
    } else if cfg!(target_os = "linux") {
        Some(("liboodle-data-shared.so", "gcc-x64-release.zip", "lib/liboodle-data-shared.so"))
    } else {
        None
    }
}

fn download(url: &str) -> Result<Vec<u8>, String> {
    let mut response = ureq::get(url).call().map_err(|e| format!("{url}: {e}"))?;
    response.body_mut().with_config().limit(DOWNLOAD_LIMIT).read_to_vec().map_err(|e| format!("{url}: {e}"))
}

/// Writes through a temporary file so an interrupted download never looks complete.
fn write_atomic(path: &Path, bytes: &[u8]) -> Result<(), String> {
    let partial = path.with_extension("partial");
    std::fs::write(&partial, bytes).map_err(|e| format!("{}: {e}", partial.display()))?;
    std::fs::rename(&partial, path).map_err(|e| format!("{}: {e}", path.display()))
}

fn extract(archive: &[u8], entry: &str) -> Result<Vec<u8>, String> {
    use std::io::Read;
    let mut zip = zip::ZipArchive::new(std::io::Cursor::new(archive)).map_err(|e| e.to_string())?;
    let mut file = zip.by_name(entry).map_err(|_| format!("{entry} is not in the Oodle archive"))?;
    let mut out = Vec::with_capacity(file.size() as usize);
    file.read_to_end(&mut out).map_err(|e| e.to_string())?;
    Ok(out)
}

fn prepare_oodle(dir: &Path) -> Result<PathBuf, String> {
    let (name, archive, entry) = oodle_package().ok_or("no prebuilt Oodle library for this platform")?;
    let path = dir.join(name);
    if !path.is_file() {
        let zip = download(&format!("{OODLE_RELEASE}/{archive}"))?;
        write_atomic(&path, &extract(&zip, entry)?)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o755));
        }
    }
    Ok(path)
}

fn prepare_zlib(dir: &Path) -> Result<PathBuf, String> {
    if !cfg!(target_os = "windows") {
        return Err("no prebuilt zlib-ng library for this platform".into());
    }
    let path = dir.join("zlib-ng2.dll");
    if !path.is_file() {
        write_atomic(&path, &download(ZLIB_NG_URL)?)?;
    }
    Ok(path)
}

/// Makes sure both libraries are in `dir`, downloading what is missing.
pub fn prepare(dir: &Path) -> Codecs {
    let mut problems = Vec::new();
    if let Err(e) = std::fs::create_dir_all(dir) {
        problems.push(format!("{}: {e}", dir.display()));
    }
    let oodle = prepare_oodle(dir).map_err(|e| problems.push(format!("Oodle: {e}"))).ok();
    let zlib = prepare_zlib(dir).map_err(|e| problems.push(format!("zlib-ng: {e}"))).ok();
    Codecs { oodle, zlib, problems }
}

#[cfg(test)]
mod tests {
    /// Downloads both libraries into a fresh folder: `cargo test -- --ignored downloads_codecs`.
    #[test]
    #[cfg(target_os = "windows")]
    #[ignore = "network"]
    fn downloads_codecs() {
        let dir = std::env::temp_dir().join(format!("prism-codecs-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let codecs = super::prepare(&dir);
        assert!(codecs.problems.is_empty(), "{:?}", codecs.problems);
        for path in [codecs.oodle.unwrap(), codecs.zlib.unwrap()] {
            assert!(std::fs::metadata(&path).unwrap().len() > 100_000, "{}", path.display());
        }
        let _ = std::fs::remove_dir_all(&dir);
    }
}
