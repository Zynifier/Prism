//! Local server for the Refraction editor plugin.
//!
//! Prism listens on 127.0.0.1 and writes `<data dir>/refraction.json`
//! (`{port, token, pid}`). Refraction reads that file and sends the token in
//! `X-Prism-Token` on every request, so other local processes and web pages
//! cannot use the server. Requests that carry an `Origin` header (browsers) are
//! refused outright.
//!
//! Routes (HTTP/1.1, keep-alive):
//!
//! * `GET  /v1/hello?project=&engine=` registers the editor and returns app info.
//! * `GET  /v1/settings` returns the import settings, redirects and profile.
//! * `POST /v1/request` forwards a JSON request to the bridge and returns its
//!   PRB1 frame (`package`, `resolve`, `texture`, `static_mesh`, ...).
//! * `GET  /v1/jobs/next` long-polls for an import queued with "Export to UE".
//! * `POST /v1/jobs/progress` reports import progress back to Prism.
//!
//! Each connection gets its own thread. Refraction opens a handful of
//! keep-alive connections and fetches packages in parallel, so bridge work runs
//! on several cores at once.

use std::collections::{HashMap, VecDeque};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, RwLock};
use std::time::{Duration, Instant};

use serde_json::{Value, json};

use crate::bridge::Bridge;
use crate::game::GameContext;
use crate::config::data_dir;
use crate::jobs::{ExportJob, JobHandle, JobState};

/// Bumped when the wire format changes in a way Refraction must know about.
pub const PROTOCOL: u32 = 1;
const MAX_BODY: usize = 64 * 1024 * 1024;
const LONG_POLL: Duration = Duration::from_secs(20);
/// An editor that has not polled for this long is considered gone.
const CLIENT_TIMEOUT: Duration = Duration::from_secs(45);

#[derive(Clone, Debug)]
pub struct ClientInfo {
    pub project: String,
    pub engine: String,
    pub last_seen: Instant,
}

struct QueuedJob {
    id: u64,
    body: Value,
}

struct State {
    token: String,
    bridge: Option<Arc<Bridge>>,
    settings: RwLock<Value>,
    loaded: AtomicBool,
    game: RwLock<Option<Arc<GameContext>>>,
    queue: Mutex<VecDeque<QueuedJob>>,
    queue_cv: Condvar,
    jobs: Mutex<HashMap<u64, JobHandle>>,
    client: Mutex<Option<ClientInfo>>,
    next_job: AtomicU64,
    ctx: egui::Context,
}

pub struct Server {
    state: Arc<State>,
    pub port: u16,
}

pub fn discovery_path() -> std::path::PathBuf {
    data_dir().join("refraction.json")
}

fn new_token() -> String {
    use std::collections::hash_map::RandomState;
    use std::hash::{BuildHasher, Hasher};
    let mut out = String::new();
    for i in 0..2u64 {
        let mut h = RandomState::new().build_hasher();
        h.write_u64(i);
        h.write_u128(std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0));
        h.write_u32(std::process::id());
        out.push_str(&format!("{:016x}", h.finish()));
    }
    out
}

impl Server {
    /// Binds the first free port at or after `port` and starts accepting.
    pub fn start(port: u16, bridge: Option<Arc<Bridge>>, ctx: egui::Context) -> Result<Self, String> {
        let mut last_err = String::new();
        let mut listener = None;
        for p in port..port.saturating_add(16) {
            match TcpListener::bind(("127.0.0.1", p)) {
                Ok(l) => {
                    listener = Some(l);
                    break;
                }
                Err(e) => last_err = e.to_string(),
            }
        }
        let listener = listener.ok_or_else(|| format!("No free port from {port}: {last_err}"))?;
        let port = listener.local_addr().map(|a| a.port()).unwrap_or(port);

        let state = Arc::new(State {
            token: new_token(),
            bridge,
            settings: RwLock::new(Value::Null),
            loaded: AtomicBool::new(false),
            game: RwLock::new(None),
            queue: Mutex::new(VecDeque::new()),
            queue_cv: Condvar::new(),
            jobs: Mutex::new(HashMap::new()),
            client: Mutex::new(None),
            next_job: AtomicU64::new(1),
            ctx,
        });

        let discovery = json!({ "port": port, "token": state.token, "pid": std::process::id(), "protocol": PROTOCOL });
        let path = discovery_path();
        if let Some(dir) = path.parent() {
            let _ = std::fs::create_dir_all(dir);
        }
        std::fs::write(&path, discovery.to_string()).map_err(|e| format!("Could not write {}: {e}", path.display()))?;

        let st = state.clone();
        std::thread::Builder::new()
            .name("refraction-accept".into())
            .spawn(move || {
                for stream in listener.incoming().flatten() {
                    let st = st.clone();
                    let _ = std::thread::Builder::new().name("refraction-conn".into()).spawn(move || serve(st, stream));
                }
            })
            .map_err(|e| e.to_string())?;

        Ok(Self { state, port })
    }

    pub fn set_settings(&self, settings: Value) {
        *self.state.settings.write().unwrap() = settings;
    }

    /// The loaded game, or none. Requests are refused while nothing is loaded.
    pub fn set_game(&self, game: Option<Arc<GameContext>>) {
        let mut current = self.state.game.write().unwrap();
        let same = match (&*current, &game) {
            (Some(a), Some(b)) => Arc::ptr_eq(a, b),
            (None, None) => true,
            _ => false,
        };
        if !same {
            self.state.loaded.store(game.is_some(), Ordering::Relaxed);
            *current = game;
        }
    }

    /// The connected editor, if it polled recently.
    pub fn client(&self) -> Option<ClientInfo> {
        let c = self.state.client.lock().unwrap();
        c.as_ref().filter(|c| c.last_seen.elapsed() < CLIENT_TIMEOUT).cloned()
    }

    /// Queues an import for the editor and returns a job handle that the editor's
    /// progress reports keep up to date.
    pub fn queue_import(&self, name: &str, profile: &str, paths: Vec<String>, depth: u32) -> JobHandle {
        let id = self.state.next_job.fetch_add(1, Ordering::Relaxed);
        let mut job = ExportJob::remote(name, profile, paths.len());
        job.current = "Waiting for the editor".into();
        let handle: JobHandle = Arc::new(Mutex::new(job));
        self.state.jobs.lock().unwrap().insert(id, handle.clone());
        let body = json!({ "id": id, "name": name, "paths": paths, "depth": depth });
        self.state.queue.lock().unwrap().push_back(QueuedJob { id, body });
        self.state.queue_cv.notify_all();
        handle
    }
}

impl Drop for Server {
    fn drop(&mut self) {
        // Only remove the discovery file if it is still ours.
        let path = discovery_path();
        if let Ok(text) = std::fs::read_to_string(&path) {
            if text.contains(&self.state.token) {
                let _ = std::fs::remove_file(path);
            }
        }
    }
}

// ------------------------------------------------------------------ http

struct Request {
    method: String,
    path: String,
    query: HashMap<String, String>,
    headers: HashMap<String, String>,
    body: Vec<u8>,
}

struct Response {
    status: u16,
    content_type: &'static str,
    body: Vec<u8>,
}

impl Response {
    fn json(v: Value) -> Self {
        Self { status: 200, content_type: "application/json", body: v.to_string().into_bytes() }
    }
    fn bytes(b: Vec<u8>) -> Self {
        Self { status: 200, content_type: "application/octet-stream", body: b }
    }
    fn error(status: u16, msg: &str) -> Self {
        Self { status, content_type: "application/json", body: json!({ "error": msg }).to_string().into_bytes() }
    }
    fn empty(status: u16) -> Self {
        Self { status, content_type: "text/plain", body: Vec::new() }
    }
}

fn reason(status: u16) -> &'static str {
    match status {
        200 => "OK",
        204 => "No Content",
        400 => "Bad Request",
        401 => "Unauthorized",
        403 => "Forbidden",
        404 => "Not Found",
        409 => "Conflict",
        413 => "Payload Too Large",
        _ => "Internal Server Error",
    }
}

fn percent_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        match b[i] {
            b'+' => out.push(b' '),
            b'%' if i + 2 < b.len() => {
                if let Ok(v) = u8::from_str_radix(&s[i + 1..i + 3], 16) {
                    out.push(v);
                    i += 3;
                    continue;
                }
                out.push(b'%');
            }
            c => out.push(c),
        }
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

/// Reads one request. Ok(None) means the client closed the connection.
fn read_request(reader: &mut BufReader<TcpStream>) -> std::io::Result<Option<Request>> {
    let mut line = String::new();
    if reader.read_line(&mut line)? == 0 {
        return Ok(None);
    }
    let mut parts = line.split_whitespace();
    let method = parts.next().unwrap_or("").to_string();
    let target = parts.next().unwrap_or("/").to_string();

    let mut headers = HashMap::new();
    loop {
        let mut h = String::new();
        if reader.read_line(&mut h)? == 0 {
            return Ok(None);
        }
        let h = h.trim_end();
        if h.is_empty() {
            break;
        }
        if let Some((k, v)) = h.split_once(':') {
            headers.insert(k.trim().to_ascii_lowercase(), v.trim().to_string());
        }
    }

    let len: usize = headers.get("content-length").and_then(|v| v.parse().ok()).unwrap_or(0);
    if len > MAX_BODY {
        return Err(std::io::Error::new(std::io::ErrorKind::InvalidData, "body too large"));
    }
    let mut body = vec![0; len];
    reader.read_exact(&mut body)?;

    let (path, qs) = target.split_once('?').unwrap_or((&target, ""));
    let query = qs
        .split('&')
        .filter(|s| !s.is_empty())
        .map(|kv| {
            let (k, v) = kv.split_once('=').unwrap_or((kv, ""));
            (percent_decode(k), percent_decode(v))
        })
        .collect();
    Ok(Some(Request { method, path: path.to_string(), query, headers, body }))
}

fn write_response(stream: &mut TcpStream, r: &Response, keep_alive: bool) -> std::io::Result<()> {
    let head = format!(
        "HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: {}\r\n\r\n",
        r.status,
        reason(r.status),
        r.content_type,
        r.body.len(),
        if keep_alive { "keep-alive" } else { "close" }
    );
    stream.write_all(head.as_bytes())?;
    stream.write_all(&r.body)?;
    stream.flush()
}

fn serve(state: Arc<State>, stream: TcpStream) {
    let _ = stream.set_nodelay(true);
    let _ = stream.set_read_timeout(Some(Duration::from_secs(300)));
    let Ok(mut writer) = stream.try_clone() else { return };
    let mut reader = BufReader::with_capacity(64 * 1024, stream);
    while let Ok(Some(req)) = read_request(&mut reader) {
        let keep_alive = !req.headers.get("connection").is_some_and(|v| v.eq_ignore_ascii_case("close"));
        let resp = handle(&state, &req);
        if write_response(&mut writer, &resp, keep_alive).is_err() || !keep_alive {
            break;
        }
    }
}

fn handle(state: &State, req: &Request) -> Response {
    // Browsers always send Origin on cross-site requests; Refraction never does.
    if req.headers.contains_key("origin") {
        return Response::error(403, "Browser requests are not allowed");
    }
    if req.headers.get("x-prism-token").map(String::as_str) != Some(state.token.as_str()) {
        return Response::error(401, "Missing or wrong X-Prism-Token");
    }
    route(state, req)
}

fn touch_client(state: &State, req: &Request) {
    let mut c = state.client.lock().unwrap();
    let project = req.query.get("project").cloned().or_else(|| c.as_ref().map(|c| c.project.clone())).unwrap_or_default();
    let engine = req.query.get("engine").cloned().or_else(|| c.as_ref().map(|c| c.engine.clone())).unwrap_or_default();
    let fresh = c.is_none();
    *c = Some(ClientInfo { project, engine, last_seen: Instant::now() });
    if fresh {
        state.ctx.request_repaint();
    }
}

fn route(state: &State, req: &Request) -> Response {
    match (req.method.as_str(), req.path.as_str()) {
        ("GET", "/v1/hello") => {
            touch_client(state, req);
            let settings = state.settings.read().unwrap();
            Response::json(json!({
                "app": "Prism",
                "version": env!("CARGO_PKG_VERSION"),
                "protocol": PROTOCOL,
                "loaded": state.loaded.load(Ordering::Relaxed),
                "profile": settings.get("profile").cloned().unwrap_or(Value::Null),
            }))
        }
        ("GET", "/v1/settings") => Response::json(state.settings.read().unwrap().clone()),
        ("POST", "/v1/request") => {
            let Some(bridge) = &state.bridge else { return Response::error(500, "The CUE4Parse bridge is not available") };
            if !state.loaded.load(Ordering::Relaxed) {
                return Response::error(409, "No profile is loaded in Prism");
            }
            let Ok(body) = std::str::from_utf8(&req.body) else { return Response::error(400, "Body is not UTF-8") };
            let Some(game) = state.game.read().unwrap().clone() else { return Response::error(409, "No profile is loaded in Prism") };
            match answer(&game, bridge, body) {
                Ok(frame) => Response::bytes(frame),
                Err(e) => Response::error(500, &e),
            }
        }
        ("GET", "/v1/jobs/next") => {
            touch_client(state, req);
            let deadline = Instant::now() + LONG_POLL;
            let mut q = state.queue.lock().unwrap();
            loop {
                if let Some(job) = q.pop_front() {
                    drop(q);
                    if let Some(h) = state.jobs.lock().unwrap().get(&job.id) {
                        h.lock().unwrap().current = "Resolving references".into();
                    }
                    state.ctx.request_repaint();
                    return Response::json(job.body);
                }
                let now = Instant::now();
                if now >= deadline {
                    return Response::empty(204);
                }
                q = state.queue_cv.wait_timeout(q, deadline - now).unwrap().0;
            }
        }
        ("POST", "/v1/jobs/progress") => {
            let Ok(v) = serde_json::from_slice::<Value>(&req.body) else { return Response::error(400, "Invalid JSON") };
            touch_client(state, req);
            apply_progress(state, &v);
            Response::json(json!({ "ok": true }))
        }
        _ => Response::error(404, "Unknown route"),
    }
}

/// Progress body: `{ id, total, done, current, failed: [[path, error]], finished, error }`.
/// One importer request. What needs no package parsing is answered from Prism's own index and
/// mappings; the rest goes to the bridge, with a package's editor companion merged in here.
fn answer(game: &GameContext, bridge: &Bridge, body: &str) -> Result<Vec<u8>, String> {
    let req: Value = serde_json::from_str(body).map_err(|e| format!("Invalid request: {e}"))?;
    let header = match req["op"].as_str().unwrap_or("") {
        "folder" => game.folder(&req),
        "class" => game.class_chain(&req),
        "schema" => game.schema(&req),
        "resolve" => game.resolve(&req, |file| crate::export::package_refs_and_parents(game, bridge, file)),
        "material_graph" => return crate::material::material_graph(bridge, &req),
        _ => return bridge.request(body).and_then(crate::companion::merge_frame),
    };
    Ok(crate::game::header_frame(&header))
}

fn apply_progress(state: &State, v: &Value) {
    let Some(id) = v.get("id").and_then(Value::as_u64) else { return };
    let Some(handle) = state.jobs.lock().unwrap().get(&id).cloned() else { return };
    let mut j = handle.lock().unwrap();
    if let Some(t) = v.get("total").and_then(Value::as_u64) {
        j.total = t as usize;
    }
    if let Some(d) = v.get("done").and_then(Value::as_u64) {
        j.done = d as usize;
    }
    if let Some(c) = v.get("current").and_then(Value::as_str) {
        j.current = c.to_string();
    }
    if let Some(failed) = v.get("failed").and_then(Value::as_array) {
        for f in failed {
            let path = f.get(0).and_then(Value::as_str).unwrap_or_default().to_string();
            let err = f.get(1).and_then(Value::as_str).unwrap_or_default().to_string();
            j.failed.push((path, err));
        }
    }
    if let Some(issues) = v.get("issues").and_then(Value::as_array) {
        for f in issues {
            let asset = f.get(0).and_then(Value::as_str).unwrap_or_default().to_string();
            let msg = f.get(1).and_then(Value::as_str).unwrap_or_default().to_string();
            j.issues.push((asset, msg));
        }
    }
    if let Some(n) = v.get("unplaced").and_then(Value::as_u64) {
        j.files_written = n as usize;
    }
    if v.get("finished").and_then(Value::as_bool).unwrap_or(false) {
        j.finished = Some(Instant::now());
        j.current.clear();
        j.state = match v.get("error").and_then(Value::as_str) {
            Some(e) if !e.is_empty() => JobState::Failed(e.to_string()),
            _ if !j.failed.is_empty() => JobState::Failed(format!("{} asset(s) failed", j.failed.len())),
            _ => JobState::Done,
        };
        j.log_file = write_import_log(&j);
    }
    drop(j);
    state.ctx.request_repaint();
}

/// Saves a finished import's log under `<data dir>/import-logs`, keeping the newest 50.
fn write_import_log(j: &ExportJob) -> Option<std::path::PathBuf> {
    let dir = data_dir().join("import-logs");
    std::fs::create_dir_all(&dir).ok()?;
    let stamp = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let safe: String = j.name.chars().map(|c| if c.is_alphanumeric() || c == '-' || c == '_' { c } else { '_' }).take(60).collect();
    let path = dir.join(format!("{stamp}-{safe}.log"));
    std::fs::write(&path, j.log_text()).ok()?;
    if let Ok(entries) = std::fs::read_dir(&dir) {
        let mut logs: Vec<_> = entries.flatten().map(|e| e.path()).filter(|p| p.extension().is_some_and(|e| e == "log")).collect();
        logs.sort();
        let excess = logs.len().saturating_sub(50);
        for old in &logs[..excess] {
            let _ = std::fs::remove_file(old);
        }
    }
    Some(path)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn roundtrip(raw: &str) -> Request {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let raw = raw.to_string();
        let t = std::thread::spawn(move || {
            let mut s = TcpStream::connect(addr).unwrap();
            s.write_all(raw.as_bytes()).unwrap();
        });
        let (stream, _) = listener.accept().unwrap();
        let mut reader = BufReader::new(stream);
        let req = read_request(&mut reader).unwrap().unwrap();
        t.join().unwrap();
        req
    }

    #[test]
    fn parses_requests() {
        let req = roundtrip("POST /v1/request?project=My%20Game&engine=5.4 HTTP/1.1\r\nX-Prism-Token: abc\r\nContent-Length: 4\r\n\r\nbody");
        assert_eq!(req.method, "POST");
        assert_eq!(req.path, "/v1/request");
        assert_eq!(req.query["project"], "My Game");
        assert_eq!(req.headers["x-prism-token"], "abc");
        assert_eq!(req.body, b"body");
    }

    #[test]
    fn decodes_percent() {
        assert_eq!(percent_decode("a%2Fb+c"), "a/b c");
        assert_eq!(percent_decode("100%"), "100%");
    }

    #[test]
    fn auth_and_routes() {
        let ctx = egui::Context::default();
        let state = State {
            token: "t".into(),
            bridge: None,
            settings: RwLock::new(Value::Null),
            game: RwLock::new(None),
            loaded: AtomicBool::new(false),
            queue: Mutex::new(VecDeque::new()),
            queue_cv: Condvar::new(),
            jobs: Mutex::new(HashMap::new()),
            client: Mutex::new(None),
            next_job: AtomicU64::new(1),
            ctx,
        };
        let mut req = Request { method: "GET".into(), path: "/v1/settings".into(), query: HashMap::new(), headers: HashMap::new(), body: vec![] };
        assert_eq!(handle(&state, &req).status, 401);
        req.headers.insert("x-prism-token".into(), "t".into());
        assert_eq!(handle(&state, &req).status, 200);
        req.headers.insert("origin".into(), "http://evil".into());
        assert_eq!(handle(&state, &req).status, 403);
        req.headers.remove("origin");
        req.method = "POST".into();
        req.path = "/v1/request".into();
        assert_eq!(handle(&state, &req).status, 500); // no bridge in tests

        // Progress updates the queued job.
        let handle_job: JobHandle = Arc::new(Mutex::new(ExportJob::remote("x", "P", 1)));
        state.jobs.lock().unwrap().insert(7, handle_job.clone());
        apply_progress(&state, &json!({ "id": 7, "total": 3, "done": 3, "finished": true }));
        let j = handle_job.lock().unwrap();
        assert_eq!(j.total, 3);
        assert_eq!(j.state, JobState::Done);
    }
}
