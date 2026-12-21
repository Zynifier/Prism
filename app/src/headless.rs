//! Headless modes, for testing a whole game and for batch imports without the window.
//!
//! * `prism --scan --profile <name> [--filter <path prefix>] [--threads N] [--no-decode] [--out <dir>]`
//!   reads every package of the game the way an import would (see the bridge's `scan`
//!   request) and writes `scan.jsonl` (one line per package) and `scan-summary.txt` (failures
//!   grouped by message, slowest packages) to the output folder. Material graphs are decompiled
//!   here (Rust) after the bridge's scan; `--compare-materials` also runs the bridge's own C#
//!   decompiler and writes every graph that differs to `<out>/compare/`.
//! * `prism --serve --profile <name>` loads the profile and runs the Refraction server until
//!   stopped, so `UnrealEditor-Cmd -run=RefractionImport` can import without the app's window.

use std::collections::BTreeMap;
use std::io::Write;
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;

use serde_json::{Value, json};

use crate::bridge::Bridge;
use crate::config::Config;

fn arg(args: &[String], name: &str) -> Option<String> {
    args.iter().position(|a| a == name).and_then(|i| args.get(i + 1).cloned())
}

/// Runs a headless mode when the command line asks for one; returns its exit code.
pub fn run(args: &[String]) -> Option<i32> {
    let scan = args.iter().any(|a| a == "--scan");
    let serve = args.iter().any(|a| a == "--serve");
    if !scan && !serve {
        return None;
    }
    Some(match start(args, scan) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("prism: {e}");
            1
        }
    })
}

fn start(args: &[String], scan: bool) -> Result<(), String> {
    let cfg = Config::load();
    let name = arg(args, "--profile").ok_or("pass --profile <name>")?;
    let profile = cfg.profiles.iter().find(|p| p.name.eq_ignore_ascii_case(&name)).cloned()
        .ok_or_else(|| format!("no profile named \"{name}\""))?;
    let bridge = Arc::new(Bridge::locate()?);
    eprintln!("prism: loading {} ({})", profile.name, profile.version);
    let loaded = crate::jobs::load_game(&bridge, &profile, &|s| eprintln!("prism: {s}"))?;
    eprintln!(
        "prism: {} files in {} containers, {:.1}s; game plugins: {}",
        loaded.index.files.len(),
        loaded.summary["mountedVfs"],
        loaded.seconds,
        loaded.summary["plugins"]["on"].as_array().map(|a| a.iter().filter_map(|p| p["id"].as_str()).collect::<Vec<_>>().join(", ")).unwrap_or_default()
    );
    if scan { run_scan(args, &bridge, &loaded) } else { run_serve(&cfg, &profile.name, bridge, loaded) }
}

fn run_serve(cfg: &Config, profile: &str, bridge: Arc<Bridge>, loaded: crate::jobs::LoadedGame) -> Result<(), String> {
    let server = crate::server::Server::start(cfg.refraction.port, Some(bridge), egui::Context::default())?;
    server.set_settings(json!({
        "profile": profile,
        "assets": cfg.assets,
        "redirects": cfg.redirects.for_profile(profile),
    }));
    server.set_game(Some(loaded.game.clone()));
    eprintln!("prism: serving Refraction on 127.0.0.1:{}", server.port);
    loop {
        std::thread::sleep(std::time::Duration::from_secs(3600));
    }
}

/// A failure message with the asset's own names taken out, so one cause groups together.
fn normalize(message: &str) -> String {
    let mut out = String::with_capacity(message.len());
    let mut chars = message.chars().peekable();
    while let Some(c) = chars.next() {
        if c.is_ascii_digit() {
            while chars.peek().is_some_and(|c| c.is_ascii_digit()) {
                chars.next();
            }
            out.push('#');
        } else {
            out.push(c);
        }
    }
    // "<Name> has no readable geometry" and the like: drop a leading asset name.
    match out.split_once(' ') {
        Some((first, rest)) if !first.ends_with(':') && first.chars().any(|c| c == '_' || c.is_ascii_uppercase()) && rest.starts_with("has ") => {
            format!("<asset> {rest}")
        }
        _ => out,
    }
}

#[derive(Default)]
struct Totals {
    packages: usize,
    package_errors: usize,
    read_failures: usize,
    exports: usize,
    /// op -> (ok, failed, total ms)
    ops: BTreeMap<String, (usize, usize, f64)>,
    /// normalized message -> (count, examples)
    errors: BTreeMap<String, (usize, Vec<String>)>,
    slowest: Vec<(f64, String)>,
}

impl Totals {
    fn error(&mut self, kind: &str, message: &str, path: &str) {
        let e = self.errors.entry(format!("[{kind}] {}", normalize(message))).or_default();
        e.0 += 1;
        if e.1.len() < 5 {
            e.1.push(path.to_string());
        }
    }

    fn add(&mut self, path: &str, h: &Value, ms: f64) {
        self.packages += 1;
        self.exports += h["exports"].as_array().map_or(0, |a| a.len());
        if let Some(e) = h["error"].as_str() {
            self.package_errors += 1;
            self.error("package", e, path);
        }
        for e in h["exports"].as_array().into_iter().flatten().filter_map(|e| e["error"].as_str()) {
            self.error("export", e, path);
        }
        for f in h["readFailures"].as_array().into_iter().flatten() {
            self.read_failures += 1;
            let what = if f["inProperties"].as_bool() == Some(true) { "properties" } else { "native data" };
            let msg = format!("{} {what}: {}", f["type"].as_str().unwrap_or(""), f["error"].as_str().unwrap_or(""));
            self.error("read", &msg, path);
        }
        for d in h["decodes"].as_array().into_iter().flatten() {
            let op = d["op"].as_str().unwrap_or("?").to_string();
            let ok = d["ok"].as_bool() == Some(true);
            let entry = self.ops.entry(op.clone()).or_default();
            if ok { entry.0 += 1 } else { entry.1 += 1 }
            entry.2 += d["ms"].as_f64().unwrap_or(0.0);
            if !ok {
                self.error(&op, d["error"].as_str().unwrap_or(""), &format!("{path}.{}", d["export"].as_str().unwrap_or("")));
            }
        }
        self.slowest.push((ms, path.to_string()));
        if self.slowest.len() > 200 {
            self.slowest.sort_by(|a, b| b.0.total_cmp(&a.0));
            self.slowest.truncate(50);
        }
    }

    fn report(&mut self, seconds: f64) -> String {
        let mut s = String::new();
        use std::fmt::Write;
        let _ = writeln!(s, "Packages: {} in {seconds:.1}s ({:.0}/s)", self.packages, self.packages as f64 / seconds.max(0.001));
        let _ = writeln!(s, "Exports: {}", self.exports);
        let _ = writeln!(s, "Packages that failed to read: {}", self.package_errors);
        let _ = writeln!(s, "Read failures (data lost while reading): {}", self.read_failures);
        let _ = writeln!(s, "\nDecoders:");
        for (op, (ok, failed, ms)) in &self.ops {
            let _ = writeln!(s, "  {op:<14} {ok:>7} ok {failed:>6} failed  avg {:.1} ms", ms / (*ok + *failed).max(1) as f64);
        }
        let _ = writeln!(s, "\nFailures by cause (most common first):");
        let mut errors: Vec<_> = self.errors.iter().collect();
        errors.sort_by(|a, b| b.1.0.cmp(&a.1.0));
        for (msg, (count, examples)) in errors {
            let _ = writeln!(s, "  {count:>6}  {msg}");
            for e in examples {
                let _ = writeln!(s, "            e.g. {e}");
            }
        }
        self.slowest.sort_by(|a, b| b.0.total_cmp(&a.0));
        let _ = writeln!(s, "\nSlowest packages:");
        for (ms, path) in self.slowest.iter().take(25) {
            let _ = writeln!(s, "  {ms:>9.0} ms  {path}");
        }
        s
    }
}

fn run_scan(args: &[String], bridge: &Arc<Bridge>, loaded: &crate::jobs::LoadedGame) -> Result<(), String> {
    let filter = arg(args, "--filter").map(|f| f.to_ascii_lowercase());
    let decode = !args.iter().any(|a| a == "--no-decode");
    let compare = args.iter().any(|a| a == "--compare-materials");
    let threads = arg(args, "--threads").and_then(|t| t.parse().ok())
        .unwrap_or_else(|| std::thread::available_parallelism().map_or(4, |n| n.get()));
    let out = PathBuf::from(arg(args, "--out").unwrap_or_else(|| "prism-scan".into()));
    std::fs::create_dir_all(&out).map_err(|e| format!("{}: {e}", out.display()))?;

    let game = &loaded.game;
    let index = &loaded.index;
    let packages: Vec<u32> = (0..index.files.len() as u32)
        .filter(|&id| !index.files[id as usize].hidden && game.is_package(id))
        .filter(|&id| filter.as_ref().is_none_or(|f| index.path(id).to_ascii_lowercase().starts_with(f.as_str())))
        .collect();
    eprintln!("prism: scanning {} packages on {threads} threads", packages.len());

    let lines = Mutex::new(std::io::BufWriter::new(
        std::fs::File::create(out.join("scan.jsonl")).map_err(|e| e.to_string())?,
    ));
    let totals = Mutex::new(Totals::default());
    let next = AtomicUsize::new(0);
    let started = Instant::now();
    std::thread::scope(|scope| {
        for _ in 0..threads.max(1) {
            scope.spawn(|| loop {
                let i = next.fetch_add(1, Ordering::Relaxed);
                let Some(&id) = packages.get(i) else { break };
                let path = index.path(id);
                let t = Instant::now();
                let req = json!({ "op": "scan", "path": path, "decode": decode }).to_string();
                let header = match bridge.request(&req) {
                    Ok(frame) => crate::game::parse_frame(&frame).map(|(h, _)| h).unwrap_or_else(|| json!({ "error": "bad frame" })),
                    Err(e) => json!({ "error": e }),
                };
                let mut header = header;
                decode_materials(bridge, path, &mut header, compare.then_some(&out));
                let ms = t.elapsed().as_secs_f64() * 1000.0;
                let mut line = header.clone();
                line["path"] = json!(path);
                line["ms"] = json!(ms);
                if let Ok(mut w) = lines.lock() {
                    let _ = writeln!(w, "{line}");
                }
                totals.lock().unwrap().add(path, &header, ms);
                if (i + 1) % 500 == 0 {
                    eprintln!("prism: {}/{} ({:.0}s)", i + 1, packages.len(), started.elapsed().as_secs_f64());
                }
            });
        }
    });
    let _ = lines.lock().unwrap().flush();
    let report = totals.lock().unwrap().report(started.elapsed().as_secs_f64());
    std::fs::write(out.join("scan-summary.txt"), &report).map_err(|e| e.to_string())?;
    println!("{report}");
    Ok(())
}

/// A graph as what each pin computes, with node order and layout left out: every pin's subtree
/// as one structural hash, plus the node count and the notes. Hashes, not strings: a subtree
/// string repeats every shared node at each use, which grows exponentially on large graphs.
fn canonical(graph: &Value) -> Value {
    use std::hash::{Hash, Hasher};
    let Some(nodes) = graph["nodes"].as_array() else { return graph.clone() };
    fn key(nodes: &[Value], n: usize, memo: &mut Vec<Option<u64>>, depth: usize) -> u64 {
        if let Some(k) = memo[n] {
            return k;
        }
        let mut node = nodes[n].clone();
        let mut h = std::collections::hash_map::DefaultHasher::new();
        if let Some(obj) = node.as_object_mut() {
            obj.remove("pos");
            if let Some(Value::Object(ins)) = obj.remove("in") {
                let mut names: Vec<_> = ins.keys().cloned().collect();
                names.sort();
                for name in names {
                    let l = &ins[&name];
                    let target = l[0].as_u64().unwrap_or(0) as usize;
                    let sub = if target < nodes.len() && depth < 512 { key(nodes, target, memo, depth + 1) } else { 0 };
                    (name.as_str(), sub, l[1].to_string(), l[2].to_string()).hash(&mut h);
                }
            }
        }
        node.to_string().hash(&mut h);
        let k = h.finish();
        memo[n] = Some(k);
        k
    }
    let mut memo = vec![None; nodes.len()];
    let mut out = serde_json::Map::new();
    for (pin, l) in graph["pins"].as_object().into_iter().flatten() {
        let target = l[0].as_u64().unwrap_or(0) as usize;
        let k = if target < nodes.len() { key(nodes, target, &mut memo, 0) } else { 0 };
        out.insert(pin.clone(), json!(format!("{k:016x}#{}#{}", l[1], l[2])));
    }
    json!({ "pins": out, "nodes": nodes.len(), "notes": graph["notes"], "switches": graph["switches"], "tangentSpaceNormal": graph["tangentSpaceNormal"] })
}

/// Runs the material decodes the bridge's scan deferred, in Rust, filling in their outcome. With
/// `compare`, also asks the bridge's C# decompiler and records a mismatch as a failure.
fn decode_materials(bridge: &Bridge, path: &str, header: &mut Value, compare: Option<&PathBuf>) {
    let Some(decodes) = header.get_mut("decodes").and_then(Value::as_array_mut) else { return };
    for d in decodes.iter_mut().filter(|d| d["deferred"].as_bool() == Some(true)) {
        let export = d["export"].as_str().unwrap_or_default().to_string();
        let req = json!({ "op": "material_graph", "path": path, "export": export });
        let t = Instant::now();
        let result = crate::material::material_graph(bridge, &req)
            .and_then(|f| crate::game::parse_frame(&f).map(|(h, _)| h).ok_or_else(|| "bad frame".to_string()));
        d["ms"] = json!(t.elapsed().as_secs_f64() * 1000.0);
        let obj = d.as_object_mut().unwrap();
        obj.remove("deferred");
        let rust = match result {
            Ok(h) => h,
            Err(e) => {
                obj.insert("ok".into(), json!(false));
                obj.insert("error".into(), json!(e));
                continue;
            }
        };
        for k in ["sourceMs", "decompileMs"] {
            obj.insert(k.into(), rust[k].clone());
        }
        match rust["error"].as_str() {
            Some(e) => {
                obj.insert("ok".into(), json!(false));
                obj.insert("error".into(), json!(e));
            }
            None => {
                obj.insert("ok".into(), json!(true));
            }
        }
        let Some(out) = compare else { continue };
        let t = Instant::now();
        let cs = bridge
            .request(&req.to_string())
            .ok()
            .and_then(|f| crate::game::parse_frame(&f).map(|(h, _)| h))
            .unwrap_or_else(|| json!({ "error": "C# request failed" }));
        obj.insert("csMs".into(), json!(t.elapsed().as_secs_f64() * 1000.0));
        let same = canonical(&cs["graph"]) == canonical(&rust["graph"]) && cs["error"].is_null() == rust["error"].is_null();
        if !same {
            obj.insert("ok".into(), json!(false));
            let what = if cs["graph"].is_null() != rust["graph"].is_null() {
                format!("Rust and C# disagree on success (C#: {}, Rust: {})", cs["error"].as_str().unwrap_or("ok"), rust["error"].as_str().unwrap_or("ok"))
            } else {
                format!(
                    "graphs differ (C# {} nodes, Rust {} nodes)",
                    cs["graph"]["nodes"].as_array().map_or(0, |a| a.len()),
                    rust["graph"]["nodes"].as_array().map_or(0, |a| a.len())
                )
            };
            obj.insert("error".into(), json!(what));
            let dir = out.join("compare");
            let _ = std::fs::create_dir_all(&dir);
            let stem: String = format!("{path}.{export}").chars().map(|c| if c.is_alphanumeric() || c == '.' || c == '_' { c } else { '_' }).collect();
            let _ = std::fs::write(dir.join(format!("{stem}.cs.json")), serde_json::to_string_pretty(&cs).unwrap_or_default());
            let _ = std::fs::write(dir.join(format!("{stem}.rs.json")), serde_json::to_string_pretty(&rust).unwrap_or_default());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{canonical, normalize};
    use serde_json::json;

    #[test]
    fn groups_messages() {
        assert_eq!(normalize("SK_Pistol_1 has no readable geometry (0 LOD model(s))"), "<asset> has no readable geometry (# LOD model(s))");
        assert_eq!(normalize("Invalid bool value (1065353216)"), "Invalid bool value (#)");
    }

    #[test]
    fn canonical_ignores_order_and_handles_shared_nodes() {
        // 64 Add nodes, each using the previous one twice: a subtree string would be 2^64 long.
        let mut nodes = vec![json!({ "class": "Constant", "props": { "R": "1" }, "pos": [0, 0] })];
        for i in 0..64 {
            nodes.push(json!({ "class": "Add", "in": { "A": [i, 0, ""], "B": [i, 0, ""] }, "pos": [i, 0] }));
        }
        let a = json!({ "nodes": nodes, "pins": { "BaseColor": [64, 0, ""] } });
        // Same graph with the node list reversed and the links remapped.
        let n = nodes.len();
        let remap = |i: usize| n - 1 - i;
        let mut rev: Vec<_> = nodes.iter().rev().cloned().collect();
        for node in rev.iter_mut() {
            if let Some(ins) = node["in"].as_object_mut() {
                for l in ins.values_mut() {
                    l[0] = json!(remap(l[0].as_u64().unwrap() as usize));
                }
            }
            node["pos"] = json!([9, 9]);
        }
        let b = json!({ "nodes": rev, "pins": { "BaseColor": [remap(64), 0, ""] } });
        assert_eq!(canonical(&a), canonical(&b));
        let mut c = b.clone();
        c["nodes"][n - 1]["props"]["R"] = json!("2");
        assert_ne!(canonical(&a), canonical(&c));
    }
}
