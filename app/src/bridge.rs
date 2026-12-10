//! Safe wrapper around the NativeAOT-compiled CUE4Parse bridge (`prism_bridge`).
//!
//! The bridge is loaded at runtime so Prism can start (and show a helpful
//! message) even when the library is missing. All functions are thread-safe on
//! the C# side, so `Bridge` is shared between worker threads behind an `Arc`.

use std::ffi::{CStr, CString, c_char, c_int};
use std::path::{Path, PathBuf};

use libloading::Library;

type FnStr = unsafe extern "C" fn() -> *mut c_char;
type FnStrArg = unsafe extern "C" fn(*const c_char) -> *mut c_char;
type FnIntArg = unsafe extern "C" fn(*const c_char) -> c_int;
type FnFree = unsafe extern "C" fn(*mut c_char);
type FnVoid = unsafe extern "C" fn();
type FnRequest = unsafe extern "C" fn(*const c_char, *mut i64) -> *mut u8;
type FnFreeBuf = unsafe extern "C" fn(*mut u8);

pub struct Bridge {
    // Keep the library alive for as long as the function pointers exist.
    _lib: Library,
    free: FnFree,
    last_error: FnStr,
    version: FnStr,
    list_versions: FnStr,
    init_natives: FnIntArg,
    load: FnStrArg,
    unload: FnVoid,
    list_files: FnStr,
    asset_info: FnStrArg,
    asset_json: FnStrArg,
    export: FnStrArg,
    request: FnRequest,
    free_buf: FnFreeBuf,
}

// SAFETY: the bridge exports are plain C functions that are safe to call from any thread.
unsafe impl Send for Bridge {}
unsafe impl Sync for Bridge {}

pub type BridgeResult<T> = Result<T, String>;

#[cfg(target_os = "windows")]
const LIB_NAMES: &[&str] = &["prism_bridge.dll"];
#[cfg(target_os = "macos")]
const LIB_NAMES: &[&str] = &["prism_bridge.dylib", "libprism_bridge.dylib"];
#[cfg(all(unix, not(target_os = "macos")))]
const LIB_NAMES: &[&str] = &["prism_bridge.so", "libprism_bridge.so"];

impl Bridge {
    /// Looks for the bridge library next to the executable, in `PRISM_BRIDGE`
    /// (a file or directory), and in the macOS bundle `Frameworks` folder.
    pub fn locate() -> BridgeResult<Self> {
        let mut candidates: Vec<PathBuf> = Vec::new();
        if let Ok(env) = std::env::var("PRISM_BRIDGE") {
            let p = PathBuf::from(env);
            if p.is_file() {
                candidates.push(p);
            } else {
                candidates.extend(LIB_NAMES.iter().map(|n| p.join(n)));
            }
        }
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                candidates.extend(LIB_NAMES.iter().map(|n| dir.join(n)));
                candidates.extend(LIB_NAMES.iter().map(|n| dir.join("bridge").join(n)));
                candidates.extend(LIB_NAMES.iter().map(|n| dir.join("../Frameworks").join(n)));
            }
        }
        for c in &candidates {
            if c.is_file() {
                return Self::open(c);
            }
        }
        Err(format!(
            "Could not find the CUE4Parse bridge ({}). Build it with the build script, or set PRISM_BRIDGE.",
            LIB_NAMES[0]
        ))
    }

    fn open(path: &Path) -> BridgeResult<Self> {
        unsafe {
            let lib = Library::new(path).map_err(|e| format!("Failed to load {}: {e}", path.display()))?;
            macro_rules! sym {
                ($name:literal, $ty:ty) => {{
                    let s: libloading::Symbol<$ty> = lib
                        .get(concat!($name, "\0").as_bytes())
                        .map_err(|e| format!("Bridge is missing `{}`: {e}", $name))?;
                    *s
                }};
            }
            let free = sym!("prism_free", FnFree);
            let last_error = sym!("prism_last_error", FnStr);
            let version = sym!("prism_bridge_version", FnStr);
            let list_versions = sym!("prism_list_versions", FnStr);
            let init_natives = sym!("prism_init_natives", FnIntArg);
            let load = sym!("prism_load", FnStrArg);
            let unload = sym!("prism_unload", FnVoid);
            let list_files = sym!("prism_list_files", FnStr);
            let asset_info = sym!("prism_asset_info", FnStrArg);
            let asset_json = sym!("prism_asset_json", FnStrArg);
            let export = sym!("prism_export", FnStrArg);
            let request = sym!("prism_request", FnRequest);
            let free_buf = sym!("prism_free_buf", FnFreeBuf);
            Ok(Self {
                _lib: lib,
                free,
                last_error,
                version,
                list_versions,
                init_natives,
                load,
                unload,
                list_files,
                asset_info,
                asset_json,
                export,
                request,
                free_buf,
            })
        }
    }

    /// Takes ownership of a bridge-allocated string.
    fn take(&self, ptr: *mut c_char) -> BridgeResult<String> {
        if ptr.is_null() {
            return Err(self.error());
        }
        unsafe {
            let s = CStr::from_ptr(ptr).to_string_lossy().into_owned();
            (self.free)(ptr);
            Ok(s)
        }
    }

    fn error(&self) -> String {
        unsafe {
            let p = (self.last_error)();
            if p.is_null() {
                return "Unknown bridge error".into();
            }
            let s = CStr::from_ptr(p).to_string_lossy().into_owned();
            (self.free)(p);
            if s.is_empty() { "Unknown bridge error".into() } else { s }
        }
    }

    fn call_str(&self, f: FnStrArg, arg: &str) -> BridgeResult<String> {
        let c = CString::new(arg).map_err(|_| "Argument contains a NUL byte".to_string())?;
        self.take(unsafe { f(c.as_ptr()) })
    }

    pub fn version(&self) -> String {
        self.take(unsafe { (self.version)() }).unwrap_or_default()
    }

    pub fn list_versions(&self) -> Vec<String> {
        self.take(unsafe { (self.list_versions)() })
            .map(|s| s.lines().map(str::to_owned).collect())
            .unwrap_or_default()
    }

    /// Ok(None) = all codecs ready; Ok(Some(msg)) = partially ready (warning).
    pub fn init_natives(&self, dir: &Path) -> BridgeResult<Option<String>> {
        let c = CString::new(dir.to_string_lossy().as_bytes()).map_err(|_| "Invalid path".to_string())?;
        match unsafe { (self.init_natives)(c.as_ptr()) } {
            0 => Ok(None),
            2 => Ok(Some(self.error())),
            _ => Err(self.error()),
        }
    }

    pub fn load(&self, config_json: &str) -> BridgeResult<serde_json::Value> {
        let s = self.call_str(self.load, config_json)?;
        serde_json::from_str(&s).map_err(|e| e.to_string())
    }

    pub fn unload(&self) {
        unsafe { (self.unload)() }
    }

    /// Raw "path\tsize\n" listing of every file inside the mounted containers.
    pub fn list_files(&self) -> BridgeResult<String> {
        self.take(unsafe { (self.list_files)() })
    }

    pub fn asset_info(&self, path: &str) -> BridgeResult<serde_json::Value> {
        let s = self.call_str(self.asset_info, path)?;
        serde_json::from_str(&s).map_err(|e| e.to_string())
    }

    pub fn asset_json(&self, path: &str) -> BridgeResult<String> {
        self.call_str(self.asset_json, path)
    }

    pub fn export(&self, request_json: &str) -> BridgeResult<serde_json::Value> {
        let s = self.call_str(self.export, request_json)?;
        serde_json::from_str(&s).map_err(|e| e.to_string())
    }
}

impl Bridge {
    /// Runs one importer request (`{"op": ..}`) and returns its PRB1 frame.
    pub fn request(&self, request_json: &str) -> BridgeResult<Vec<u8>> {
        let c = CString::new(request_json).map_err(|_| "Argument contains a NUL byte".to_string())?;
        let mut len: i64 = 0;
        let ptr = unsafe { (self.request)(c.as_ptr(), &mut len) };
        if ptr.is_null() {
            return Err(self.error());
        }
        // SAFETY: the bridge returned `len` initialized bytes at `ptr`, owned by us until freed.
        let out = unsafe { std::slice::from_raw_parts(ptr, len.max(0) as usize).to_vec() };
        unsafe { (self.free_buf)(ptr) };
        Ok(out)
    }
}

