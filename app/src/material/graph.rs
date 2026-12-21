//! Turns a decompiled material (the per-pin DAG of DXBC instructions, plus the uniform expression
//! trees behind the constant buffer reads) into a graph of Unreal material expressions that
//! Refraction creates one to one.
//!
//! ```text
//! {
//!   "nodes": [ { "class": "Multiply", "props": { "ConstB": "2" }, "in": { "A": [node, output, "mask"] },
//!                "custom": ["A", "B"], "texture": { "index": k, "kind": "2D", "param": "Name", "sampler": "Normal" },
//!                "pos": [x, y] } ],
//!   "pins": { "BaseColor": [node, output, "mask"], ... },
//!   "tangentSpaceNormal": true,
//!   "notes": [ "..." ]
//! }
//! ```
//! "class" drops the MaterialExpression prefix. Props are property text as the editor imports
//! it. A "texture.index" indexes the material's referenced textures.
//!
//! What the pixel shader computes includes the engine's own code around the material: GBuffer
//! encoding of the normal, the tangent-to-world transform, normal map unpacking and the clamp on
//! emissive. Those are recognized and taken off, so the pins get what the material itself fed
//! them. Instructions with no expression of their own become Custom expressions with the same
//! HLSL, so the result always compiles to the same math.

use std::collections::{HashMap, HashSet};
use std::hash::{Hash, Hasher};

use serde_json::{Map, Value, json};

use super::dxbc::{Arg, Node, NodeId, Source, SourceKind, Wiring};
use super::legacy::{ExpressionSet, Expr};

/// An expression output, the channels taken from it and how many components that leaves.
#[derive(Clone, Debug, PartialEq)]
struct Val {
    node: usize,
    output: i32,
    mask: String,
    width: i32,
}

impl Val {
    fn new(node: usize, output: i32, mask: &str, width: i32) -> Self {
        Self { node, output, mask: mask.to_string(), width }
    }
    fn link(&self) -> Value {
        json!([self.node, self.output, self.mask])
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Outputs {
    Plain,
    /// RGB on output 0, then R, G, B, A.
    Rgba5,
}

const CHANNELS: &[u8; 4] = b"rgba";

/// Formats a float the way .NET's round-trip format does, as the editor's importer reads it:
/// the shortest digits that read back to the same float (an exact tie between two such digit
/// strings goes to the even one), in scientific notation when the decimal exponent is 9 or
/// more or below -4.
pub fn fmt_f32(f: f32) -> String {
    if f.is_nan() {
        return "NaN".into();
    }
    if f.is_infinite() {
        return if f > 0.0 { "Infinity".into() } else { "-Infinity".into() };
    }
    if f == 0.0 {
        return if f.is_sign_negative() { "-0".into() } else { "0".into() };
    }
    let (digits, exp) = shortest_digits(f.abs());
    let sign = if f < 0.0 { "-" } else { "" };
    if !(-4..9).contains(&exp) {
        let mantissa = if digits.len() > 1 { format!("{}.{}", &digits[..1], &digits[1..]) } else { digits };
        return format!("{sign}{mantissa}E{}{:02}", if exp < 0 { '-' } else { '+' }, exp.abs());
    }
    let n = digits.len() as i32;
    let body = if exp < 0 {
        format!("0.{}{}", "0".repeat((-exp - 1) as usize), digits)
    } else if exp + 1 >= n {
        format!("{}{}", digits, "0".repeat((exp + 1 - n) as usize))
    } else {
        format!("{}.{}", &digits[..(exp + 1) as usize], &digits[(exp + 1) as usize..])
    };
    format!("{sign}{body}")
}

/// The shortest round-trip decimal digits of a positive float and the exponent of the first
/// one. Rust rounds an exact tie up; .NET takes the even digit, so a tie ending in an odd digit
/// is moved down when that still reads back to the same float.
fn shortest_digits(a: f32) -> (String, i32) {
    let s = format!("{a:e}");
    let (m, e) = s.split_once('e').unwrap();
    let exp: i32 = e.parse().unwrap_or(0);
    let mut digits: String = m.chars().filter(|c| c.is_ascii_digit()).collect();
    let last = digits.as_bytes()[digits.len() - 1] - b'0';
    if digits.len() > 1 && last % 2 == 1 {
        let mut down = digits.clone();
        down.pop();
        down.push((b'0' + last - 1) as char);
        let parse = |d: &str| format!("{}.{}e{exp}", &d[..1], &d[1..]).parse::<f64>().unwrap_or(f64::NAN);
        let exact = a as f64;
        let (up_v, down_v) = (parse(&digits), parse(&down));
        let tie = ((up_v - exact) - (exact - down_v)).abs() <= exact * 1e-15;
        if tie && down_v as f32 == a {
            digits = down;
        }
    }
    (digits, exp)
}

fn pin_property(pin: &str) -> Option<&'static str> {
    Some(match pin {
        "Base Color" => "BaseColor",
        "Metallic" => "Metallic",
        "Specular" => "Specular",
        "Roughness" => "Roughness",
        "Emissive Color" => "EmissiveColor",
        "Normal" => "Normal",
        "Opacity" => "Opacity",
        "Opacity Mask" => "OpacityMask",
        "Ambient Occlusion" => "AmbientOcclusion",
        "World Position Offset" => "WorldPositionOffset",
        "Subsurface Color" => "SubsurfaceColor",
        "Custom Data 0" => "ClearCoat",
        "Custom Data 1" => "ClearCoatRoughness",
        "Pixel Depth Offset" => "PixelDepthOffset",
        "Refraction" => "Refraction",
        _ => return None,
    })
}

/// Values a pin has when nothing is connected: a pin reading only that is left unconnected.
fn pin_default(prop: &str) -> Option<f32> {
    Some(match prop {
        "Metallic" => 0.0,
        "Specular" => 0.5,
        "Roughness" => 0.5,
        "AmbientOcclusion" => 1.0,
        "EmissiveColor" => 0.0,
        "Opacity" => 1.0,
        "BaseColor" => 0.0,
        _ => return None,
    })
}

fn pin_width(prop: &str) -> i32 {
    match prop {
        "BaseColor" | "EmissiveColor" | "Normal" | "WorldPositionOffset" | "SubsurfaceColor" => 3,
        _ => 1,
    }
}

fn lane(c: char) -> i32 {
    match c {
        'x' | 'r' => 0,
        'y' | 'g' => 1,
        'z' | 'b' => 2,
        'w' | 'a' => 3,
        _ => 0,
    }
}

fn is_increasing(a: &[i32]) -> bool {
    a.windows(2).all(|w| w[1] > w[0])
}

pub fn build(set: &ExpressionSet, wiring: Wiring) -> Value {
    let mut b = GraphBuilder {
        set,
        view_slot: view_slot(&wiring),
        w: wiring,
        nodes: Vec::new(),
        notes: Vec::new(),
        values: HashMap::new(),
        shared: HashMap::new(),
        depth: HashMap::new(),
        by_key: HashMap::new(),
        consts: HashMap::new(),
        outputs: HashMap::new(),
        widths: HashMap::new(),
        users: HashMap::new(),
        uniforms: HashMap::new(),
        keys: HashMap::new(),
        customized: Vec::new(),
    };
    b.run()
}

struct GraphBuilder<'a> {
    set: &'a ExpressionSet,
    /// Constant buffer slot of the View buffer.
    view_slot: i32,
    w: Wiring,
    nodes: Vec<Map<String, Value>>,
    notes: Vec<String>,
    values: HashMap<NodeId, Val>,
    shared: HashMap<String, usize>,
    depth: HashMap<usize, i32>,
    by_key: HashMap<String, Val>,
    consts: HashMap<usize, Vec<f32>>,
    outputs: HashMap<usize, Outputs>,
    widths: HashMap<usize, i32>,
    users: HashMap<NodeId, Vec<NodeId>>,
    uniforms: HashMap<*const Expr, Val>,
    keys: HashMap<NodeId, String>,
    /// Customized UV pins the vertex shader computes, by UV index.
    customized: Vec<(i32, Val)>,
}

/// Where the vertex shader got one interpolated texture coordinate component.
#[derive(Clone, Copy)]
enum VertexUv {
    /// Copied from a mesh UV channel's lane.
    Mesh(i32, i32),
    /// Computed: a vertex shader node and its component.
    Computed(NodeId, i32),
}

impl GraphBuilder<'_> {
    fn n(&self, id: NodeId) -> &Node {
        self.w.node(id)
    }

    /// True when a node only ever yields comparison results, which the graph keeps as 1 or 0.
    fn is_mask(&self, id: NodeId) -> bool {
        let n = self.n(id);
        match n.op.as_str() {
            "lt" | "ge" | "eq" | "ne" | "ilt" | "ult" | "ige" | "uge" | "ieq" | "ine" => true,
            "and" | "or" | "mask" | "append" => !n.args.is_empty() && n.args.iter().all(|a| self.is_mask(a.node)),
            "movc" => n.args.len() == 3 && self.is_mask(n.args[1].node) && self.is_mask(n.args[2].node),
            _ => false,
        }
    }

    fn run(&mut self) -> Value {
        let mut pins = Map::new();
        let mut tangent_space = true;
        let roots: Vec<NodeId> = self.w.pins.iter().map(|(_, n)| *n).collect();
        self.index_users(&roots);
        for (pin_name, root) in self.w.pins.clone() {
            let Some(prop) = pin_property(&pin_name) else { continue };
            let mut node = root;
            let comps = pin_width(prop);
            match prop {
                "Normal" => {
                    let (peeled, tangent) = self.peel_normal(node);
                    node = peeled;
                    tangent_space = tangent;
                }
                "EmissiveColor" => node = self.peel_max_zero(node),
                _ => {}
            }
            if self.is_default(node, prop) {
                continue;
            }
            let mut v = self.value_of(node);
            // A pin that takes fewer channels than the value has gets the leading ones.
            if v.width > comps {
                v = self.select(v, &(0..comps).collect::<Vec<_>>());
            }
            v = self.materialize(v);
            pins.insert(prop.to_string(), v.link());
            self.set_depth(v.node, 1);
        }
        for (index, v) in std::mem::take(&mut self.customized) {
            let v = self.materialize(v);
            pins.insert(format!("CustomizedUV{index}"), v.link());
            self.set_depth(v.node, 1);
        }
        self.compact(&mut pins);
        self.layout();
        let mut seen = HashSet::new();
        let notes: Vec<Value> = self.notes.iter().filter(|n| seen.insert(n.as_str())).map(|n| json!(n)).collect();
        json!({
            "nodes": self.nodes.iter().map(|n| Value::Object(n.clone())).collect::<Vec<_>>(),
            "pins": pins,
            "tangentSpaceNormal": tangent_space,
            "shader": self.w.shader_type,
            "vertexFactories": self.w.vertex_factories,
            "notes": notes,
        })
    }

    fn is_default(&self, node: NodeId, prop: &str) -> bool {
        let n = self.n(node);
        n.op == "imm"
            && pin_default(prop).is_some_and(|d| n.constants.as_ref().is_some_and(|k| !k.is_empty() && k.iter().all(|v| (v - d).abs() < 1e-6)))
    }

    // -------------------------------------------------------------- engine code around the pins

    /// An immediate argument whose lanes read for the first `width` destination lanes are all `v`.
    fn is_imm(&self, a: &Arg, v: f32, width: usize) -> bool {
        let n = self.n(a.node);
        let Some(k) = n.constants.as_ref().filter(|k| n.op == "imm" && !k.is_empty()) else { return false };
        if a.negate {
            return false;
        }
        let lanes: Vec<usize> = if !a.swizzle.is_empty() {
            a.swizzle.chars().map(|c| lane(c) as usize).collect()
        } else {
            (0..width.min(k.len())).collect()
        };
        lanes.iter().all(|&l| (k[l.min(k.len() - 1)] - v).abs() < 1e-5)
    }

    fn peel_max_zero(&self, id: NodeId) -> NodeId {
        let n = self.n(id);
        if n.op == "max" && n.args.len() == 2 && self.is_imm(&n.args[1], 0.0, 3) && n.args[0].swizzle.is_empty() {
            return n.args[0].node;
        }
        id
    }

    /// The material's normal from the GBuffer value: EncodeNormal, normalize, tangent-to-world, normalize.
    fn peel_normal(&mut self, mut id: NodeId) -> (NodeId, bool) {
        let n = self.n(id);
        // GBufferA.xyz = N * 0.5 + 0.5
        if n.op == "mad" && n.args.len() == 3 && self.is_imm(&n.args[1], 0.5, 3) && self.is_imm(&n.args[2], 0.5, 3) && n.args[0].swizzle.is_empty() {
            id = n.args[0].node;
        }
        id = self.peel_normalize(id);
        if let Some(tangent) = self.tangent_from_world(id) {
            let t = self.peel_normalize(tangent);
            return (self.peel_normal_unpack(t), true);
        }
        (id, false)
    }

    /// A normal map read: (xy * 2 - 1, sqrt(1 - dot(xy, xy))) over a texture sample is that
    /// texture sampled with the normal sampler, which unpacks the same way.
    fn peel_normal_unpack(&mut self, id: NodeId) -> NodeId {
        let n = self.n(id);
        if n.op != "append" || n.args.len() != 3 {
            return id;
        }
        let (x, y) = (&n.args[0], &n.args[1]);
        if x.node != y.node || (!x.swizzle.is_empty() && x.swizzle != "x") || (!y.swizzle.is_empty() && y.swizzle != "y") {
            return id;
        }
        let m_id = x.node;
        let m = self.n(m_id);
        if m.op != "mad" || m.args.len() != 3 || !self.is_imm(&m.args[1], 2.0, 2) || !self.is_imm(&m.args[2], -1.0, 2) || self.n(m.args[0].node).op != "sample" {
            return id;
        }
        let s = &m.args[0].swizzle;
        if !s.is_empty() && !s.starts_with("xy") && !s.starts_with("rg") {
            return id;
        }
        if !self.only_reads(n.args[2].node, m_id, 0) {
            return id;
        }
        let sample = m.args[0].node;
        self.w.nodes.push(Node { op: "normalsample".into(), args: vec![Arg { node: sample, ..Default::default() }], ..Default::default() });
        self.w.nodes.len() - 1
    }

    fn only_reads(&self, id: NodeId, leaf: NodeId, depth: usize) -> bool {
        if id == leaf {
            return true;
        }
        if depth > 10 {
            return false;
        }
        let n = self.n(id);
        if n.op == "imm" {
            return true;
        }
        !n.args.is_empty() && n.args.iter().all(|a| self.only_reads(a.node, leaf, depth + 1))
    }

    /// A key equal for nodes computing the same thing from the same leaves.
    fn key(&mut self, id: NodeId, depth: usize) -> String {
        if let Some(k) = self.keys.get(&id) {
            return k.clone();
        }
        if depth > 64 {
            return format!("#{id}");
        }
        let n = self.n(id).clone();
        let mut s = String::new();
        s.push_str(&n.op);
        if n.saturate {
            s.push('!');
        }
        s.push('(');
        if let Some(c) = &n.constants {
            s.push_str(&c.iter().map(|v| fmt_f32(*v)).collect::<Vec<_>>().join(","));
        }
        if let Some(src) = n.source {
            s.push_str(&format!("{src:?}"));
        }
        // An engine constant's row is only in its detail: without it, every such row is one node.
        if matches!(n.op.as_str(), "input" | "opaque" | "sample" | "cbrow") {
            s.push_str(&n.detail);
        }
        if let Some(m) = n.channel_map {
            s.extend(m.iter().map(|c| c.to_string()));
        }
        if let Some(l) = &n.lanes {
            s.push('@');
            s.extend(l.iter().map(|c| c.to_string()));
        }
        for a in &n.args {
            if a.negate {
                s.push('-');
            }
            if a.absolute {
                s.push('|');
            }
            let k = self.key(a.node, depth + 1);
            s.push_str(&k);
            s.push('.');
            s.push_str(&a.swizzle);
            s.push(';');
        }
        s.push(')');
        if s.len() > 4096 {
            let mut h = std::collections::hash_map::DefaultHasher::new();
            s.hash(&mut h);
            s = format!("h{}:{}", h.finish(), s.len());
        }
        self.keys.insert(id, s.clone());
        s
    }

    fn same(&mut self, a: &Arg, b: &Arg) -> bool {
        a.swizzle == b.swizzle && a.negate == b.negate && a.absolute == b.absolute && (a.node == b.node || self.key(a.node, 0) == self.key(b.node, 0))
    }

    /// x * rsqrt(dot(x, x)) is x: the editor normalizes the normal itself.
    fn peel_normalize(&mut self, id: NodeId) -> NodeId {
        let n = self.n(id).clone();
        if n.op != "mul" || n.args.len() != 2 {
            return id;
        }
        for (r, x) in [(&n.args[0], &n.args[1]), (&n.args[1], &n.args[0])] {
            let rn = self.n(r.node).clone();
            if rn.op != "rsq" || rn.args.len() != 1 {
                continue;
            }
            let dot = self.n(rn.args[0].node).clone();
            if dot.op != "dp3" || dot.args.len() != 2 {
                continue;
            }
            if self.same(&dot.args[0], x) && self.same(&dot.args[1], x) && x.swizzle.is_empty() {
                return x.node;
            }
        }
        id
    }

    /// The tangent-space vector T of a world normal written as
    /// T.x * TangentX + T.y * Binormal + T.z * Normal, the basis coming from the interpolated
    /// tangent frame (TEXCOORD10 / TEXCOORD11).
    fn tangent_from_world(&self, id: NodeId) -> Option<NodeId> {
        let mut terms: Vec<(Arg, Arg)> = Vec::new();
        fn products(b: &GraphBuilder, x: NodeId, depth: usize, terms: &mut Vec<(Arg, Arg)>) {
            if depth > 8 {
                return;
            }
            let n = b.n(x);
            if n.op == "mad" && n.args.len() == 3 {
                terms.push((n.args[0].clone(), n.args[1].clone()));
                if n.args[2].swizzle.is_empty() && !n.args[2].negate {
                    products(b, n.args[2].node, depth + 1, terms);
                } else {
                    terms.push((n.args[2].clone(), n.args[2].clone()));
                }
            } else if n.op == "mul" && n.args.len() == 2 {
                terms.push((n.args[0].clone(), n.args[1].clone()));
            } else if n.op == "add" && n.args.len() == 2 {
                products(b, n.args[0].node, depth + 1, terms);
                products(b, n.args[1].node, depth + 1, terms);
            }
        }
        products(self, id, 0, &mut terms);
        if terms.len() != 3 {
            return None;
        }
        let mut t: Option<NodeId> = None;
        let mut found = HashSet::new();
        for (a, b) in &terms {
            for (s, basis) in [(a, b), (b, a)] {
                let distinct: HashSet<char> = s.swizzle.chars().collect();
                if s.swizzle.is_empty() || distinct.len() != 1 || !self.only_frame(basis.node, 0) {
                    continue;
                }
                if t.is_some_and(|t| t != s.node) {
                    return None;
                }
                t = Some(s.node);
                found.insert("xyzw".find(s.swizzle.chars().next().unwrap()).map_or(-1, |i| i as i32));
                break;
            }
        }
        let t = t?;
        (found == HashSet::from([0, 1, 2])).then_some(t)
    }

    fn only_frame(&self, id: NodeId, depth: usize) -> bool {
        if depth > 12 {
            return false;
        }
        let n = self.n(id);
        if n.op == "input" {
            return n.detail.starts_with("TEXCOORD10") || n.detail.starts_with("TEXCOORD11");
        }
        // A landscape's frame is read from its heightmap (an engine texture) and turned by the
        // primitive's transform.
        if self.w.landscape && n.source.is_none() && (n.op == "sample" || n.op == "cbrow") {
            return true;
        }
        if n.op == "imm" {
            return true;
        }
        !n.args.is_empty() && n.args.iter().all(|a| self.only_frame(a.node, depth + 1))
    }

    // -------------------------------------------------------------- DAG values

    /// The lanes a node's value has, in order.
    fn lanes_of(&self, id: NodeId) -> Vec<i32> {
        let n = self.n(id);
        if let Some(l) = n.lanes.as_ref().filter(|l| !l.is_empty()) {
            return l.clone();
        }
        match n.op.as_str() {
            "imm" => (0..n.constants.as_ref().map_or(1, |c| c.len().max(1)) as i32).collect(),
            "dp2" | "dp3" | "dp4" | "mask" => vec![0],
            "cbrow" if matches!(n.source, Some(Source { kind: SourceKind::Scalar, .. })) => vec![0],
            "append" => (0..n.args.len().max(1) as i32).collect(),
            _ => vec![0, 1, 2, 3],
        }
    }

    /// The components of an argument's node read for destination lanes `dest`, as positions in
    /// that node's value.
    fn arg_components(&self, a: &Arg, dest: &[i32]) -> Vec<i32> {
        let mut lanes: Vec<i32> = if !a.swizzle.is_empty() {
            let l: Vec<i32> = a.swizzle.chars().map(lane).collect();
            if l.len() < dest.len() { (0..dest.len()).map(|i| l[i.min(l.len() - 1)]).collect() } else { l }
        } else {
            dest.to_vec()
        };
        if self.n(a.node).op == "sample" {
            return lanes; // channels of the texture
        }
        let own = self.lanes_of(a.node);
        if own.len() == 1 {
            return lanes.iter().map(|_| 0).collect();
        }
        for l in lanes.iter_mut() {
            *l = own.iter().position(|o| o == l).map_or((*l).min(own.len() as i32 - 1), |i| i as i32);
        }
        lanes
    }

    fn arg(&mut self, a: &Arg, dest: &[i32]) -> Val {
        let op = self.n(a.node).op.clone();
        let mut v = if op == "sample" {
            let c = self.arg_components(a, dest);
            self.sample_channels(a.node, &c)
        } else if op == "input" {
            let c = self.arg_components(a, dest);
            self.input_value(a.node, &c)
        } else {
            let whole = self.value_of(a.node);
            let comps = self.arg_components(a, dest);
            if whole.width == 1 { whole } else { self.select(whole, &comps) }
        };
        if a.absolute {
            v = self.op("Abs", &[("Input", v)]);
        }
        if a.negate {
            let k = self.constant(&[-1.0]);
            v = self.op("Multiply", &[("A", v), ("B", k)]);
        }
        v
    }

    fn value_of(&mut self, id: NodeId) -> Val {
        if let Some(v) = self.values.get(&id) {
            return v.clone();
        }
        let key = self.key(id, 0);
        if let Some(v) = self.by_key.get(&key).cloned() {
            self.values.insert(id, v.clone());
            return v;
        }
        let mut v = self.convert(id);
        if self.n(id).saturate {
            v = self.op("Saturate", &[("Input", v)]);
        }
        self.values.insert(id, v.clone());
        self.by_key.insert(key, v.clone());
        v
    }

    fn convert(&mut self, id: NodeId) -> Val {
        let n = self.n(id).clone();
        let dest = self.lanes_of(id);
        let a = |b: &mut Self, i: usize| b.arg(&n.args[i], &dest);
        let d = |b: &mut Self, i: usize, width: i32| b.arg(&n.args[i], &(0..width).collect::<Vec<_>>());
        let w = dest.len() as i32;
        macro_rules! op1 {
            ($cls:expr, $input:expr) => {{
                let x = a(self, 0);
                return self.op($cls, &[($input, x)]);
            }};
        }
        macro_rules! op2 {
            ($cls:expr) => {{
                let x = a(self, 0);
                let y = a(self, 1);
                return self.op($cls, &[("A", x), ("B", y)]);
            }};
        }
        macro_rules! custom2 {
            ($code:expr) => {{
                let x = a(self, 0);
                let y = a(self, 1);
                return self.custom($code, w, &[("a", x), ("b", y)]);
            }};
        }
        match n.op.as_str() {
            "imm" => return self.constant(n.constants.as_deref().unwrap_or(&[0.0])),
            "input" => return self.input_value(id, &dest),
            "cbrow" => return self.cb_row(id),
            "sample" => return self.sample_channels(id, &[0, 1, 2, 3]),
            "normalsample" => {
                let sample = n.args[0].node;
                let v = self.sample_channels(sample, &[0, 1, 2]);
                let key = format!("sample:{}", self.key(sample, 0));
                if let Some(&nid) = self.shared.get(&key) {
                    if let Some(Value::Object(t)) = self.nodes[nid].get_mut("texture") {
                        t.insert("sampler".into(), json!("Normal"));
                    }
                }
                return v;
            }
            "append" => {
                let unpacked = self.peel_normal_unpack(id);
                if unpacked != id && self.n(unpacked).op == "normalsample" {
                    return self.value_of(unpacked);
                }
                let parts: Vec<Val> = n.args.iter().enumerate().map(|(i, arg)| self.arg(arg, &[(i as i32).min(3)])).collect();
                return self.append(parts);
            }
            "mask" => {
                return match n.args.first() {
                    Some(arg) => {
                        let comps: Vec<i32> = if arg.swizzle.is_empty() { vec![0] } else { arg.swizzle.chars().map(lane).collect() };
                        self.arg(arg, &comps)
                    }
                    None => self.constant(&[0.0]),
                };
            }
            "mov" => return a(self, 0),
            "add" => op2!("Add"),
            "mul" => op2!("Multiply"),
            "div" => op2!("Divide"),
            "mad" | "imad" | "umad" => {
                let x = a(self, 0);
                let y = a(self, 1);
                let z = a(self, 2);
                let m = self.op("Multiply", &[("A", x), ("B", y)]);
                return self.op("Add", &[("A", m), ("B", z)]);
            }
            "min" => op2!("Min"),
            "max" => op2!("Max"),
            "dp4" if self.layer_weight(&n).is_some() => {
                let layer = self.layer_weight(&n).unwrap();
                return self.shared_with(&format!("layer:{layer}"), |b| {
                    b.node("LandscapeLayerSample", Some(json!({ "ParameterName": layer })), 1, Outputs::Plain)
                });
            }
            "dp2" | "dp3" | "dp4" => {
                let width = match n.op.as_str() { "dp2" => 2, "dp3" => 3, _ => 4 };
                let x = d(self, 0, width);
                let y = d(self, 1, width);
                return self.op("DotProduct", &[("A", x), ("B", y)]);
            }
            "sqrt" => op1!("SquareRoot", "Input"),
            "rsq" => {
                let x = a(self, 0);
                let s = self.op("SquareRoot", &[("Input", x)]);
                let one = self.constant(&[1.0]);
                return self.op("Divide", &[("A", one), ("B", s)]);
            }
            "rcp" => {
                let x = a(self, 0);
                let one = self.constant(&[1.0]);
                return self.op("Divide", &[("A", one), ("B", x)]);
            }
            "frc" => op1!("Frac", "Input"),
            "round_ni" => op1!("Floor", "Input"),
            "round_pi" => op1!("Ceil", "Input"),
            "round_z" => op1!("Truncate", "Input"),
            "round_ne" => op1!("Round", "Input"),
            "log" => {
                // log2(0) is -inf, and the editor folds constant inputs into an "-inf" literal that
                // shaders cannot parse: the smallest normal float gives the same results (exp2 of it is 0).
                let x = a(self, 0);
                let tiny = self.constant(&[f32::MIN_POSITIVE]);
                let m = self.op("Max", &[("A", x), ("B", tiny)]);
                return self.op("Logarithm2", &[("X", m)]);
            }
            "exp" => {
                let x = a(self, 0);
                let two = self.constant(&[2.0]);
                return self.op("Power", &[("Base", two), ("Exponent", x)]);
            }
            "deriv_rtx" | "deriv_rtx_coarse" | "deriv_rtx_fine" => op1!("DDX", "Value"),
            "deriv_rty" | "deriv_rty_coarse" | "deriv_rty_fine" => op1!("DDY", "Value"),
            "lt" => custom2!("a < b"),
            "ge" => custom2!("a >= b"),
            "eq" => custom2!("a == b"),
            "ne" => custom2!("a != b"),
            "and" => {
                // A comparison mask ANDed with a float constant selects that constant.
                if n.args.len() == 2 && self.n(n.args[1].node).op == "imm" {
                    op2!("Multiply");
                }
                if n.args.len() == 2 && self.n(n.args[0].node).op == "imm" {
                    let x = a(self, 1);
                    let y = a(self, 0);
                    return self.op("Multiply", &[("A", x), ("B", y)]);
                }
                // The graph's comparisons give 1 or 0, not all-ones masks: ANDing one with a value
                // selects the value, which is a product; bitwise AND of 1.0's bits would garble it.
                if n.args.iter().any(|x| self.is_mask(x.node)) {
                    op2!("Multiply");
                }
                custom2!("asfloat(asuint(a) & asuint(b))");
            }
            "movc" => {
                let c = a(self, 0);
                let x = a(self, 1);
                let y = a(self, 2);
                return self.custom("c != 0 ? a : b", w, &[("c", c), ("a", x), ("b", y)]);
            }
            "itof" | "utof" | "ftoi" | "ftou" => op1!("Truncate", "Input"),
            // Integer instructions: the graph keeps integers as whole floats (see itof/ftoi above).
            "iadd" => op2!("Add"),
            "imul" | "umul" => op2!("Multiply"),
            "imin" | "umin" => op2!("Min"),
            "imax" | "umax" => op2!("Max"),
            "udiv" => custom2!("floor(a / b)"),
            "ilt" | "ult" => custom2!("a < b"),
            "ige" | "uge" => custom2!("a >= b"),
            "ieq" => custom2!("a == b"),
            "ine" => custom2!("a != b"),
            "ishl" => custom2!("a * exp2(b)"),
            "ishr" | "ushr" => custom2!("floor(a / exp2(b))"),
            "or" if n.args.iter().all(|x| self.is_mask(x.node)) => op2!("Max"),
            "or" => custom2!("asfloat(asuint(a) | asuint(b))"),
            "xor" => custom2!("asfloat(asuint(a) ^ asuint(b))"),
            "sincos" | "sin" => {
                let x = a(self, 0);
                return self.op_prop("Sine", Some(("Period", "6.283185")), &[("Input", x)]);
            }
            "cos" => {
                let x = a(self, 0);
                return self.op_prop("Cosine", Some(("Period", "6.283185")), &[("Input", x)]);
            }
            "phi" => {
                if n.args.len() >= 3 {
                    let c = a(self, 0);
                    let x = a(self, 1);
                    let y = a(self, 2);
                    return self.custom("c != 0 ? a : b", w, &[("c", c), ("a", x), ("b", y)]);
                }
                if !n.args.is_empty() {
                    return a(self, 0);
                }
            }
            "discard" => {
                if !n.args.is_empty() {
                    return a(self, 0);
                }
            }
            _ => {}
        }
        if !n.args.is_empty() {
            // Anything else: the instruction as HLSL over its arguments.
            let names: Vec<String> = (0..n.args.len()).map(|i| ((b'a' + i as u8) as char).to_string()).collect();
            self.notes.push(format!("{} has no expression; a Custom expression computes it", n.op));
            let inputs: Vec<(String, Val)> = n.args.iter().enumerate().map(|(i, arg)| (names[i].clone(), self.arg(arg, &dest))).collect();
            let refs: Vec<(&str, Val)> = inputs.iter().map(|(k, v)| (k.as_str(), v.clone())).collect();
            let code = match (n.op.as_str(), n.args.len()) {
                // ubfe width, offset, value / bfi width, offset, insert, base
                ("ubfe", 3) => "float((uint(c) >> uint(b)) & ((1u << uint(a)) - 1u))".to_string(),
                ("bfi", 4) => "float(((uint(c) << uint(b)) & (((1u << uint(a)) - 1u) << uint(b))) | (uint(d) & ~(((1u << uint(a)) - 1u) << uint(b))))".to_string(),
                ("ineg", 1) => "-a".to_string(),
                _ => format!("{}({})", n.op, names.join(", ")),
            };
            return self.custom(&code, w, &refs);
        }
        self.notes.push(format!("{} {}: not recoverable, 0 used", n.op, n.detail));
        self.constant(&[0.0])
    }

    // -------------------------------------------------------------- leaves

    /// The landscape layer a weight is read for: the engine compiles one as
    /// dot(sample(Weightmap<N>), LayerMask_<Layer>), the mask picking the layer's channel.
    fn layer_weight(&self, n: &Node) -> Option<String> {
        let [a, b] = n.args.as_slice() else { return None };
        let weightmap = |a: &Arg| match self.n(a.node).source {
            Some(Source { kind: SourceKind::Texture, index, slot: 0 }) if self.n(a.node).op == "sample" => {
                self.set.textures_2d.get(index as usize)?.parameter_name.as_deref()?.strip_prefix("Weightmap")?.parse::<u32>().ok()
            }
            _ => None,
        };
        let mask = |a: &Arg| match self.n(a.node).source {
            Some(Source { kind: SourceKind::Vector, index, .. }) => {
                self.set.vectors.get(index as usize)?.parameter_name.as_deref()?.strip_prefix("LayerMask_").map(String::from)
            }
            _ => None,
        };
        [(a, b), (b, a)].into_iter().find_map(|(w, m)| weightmap(w).and(mask(m)))
    }

    /// The landscape vertex factory's interpolants as the UV channels the engine gives landscape
    /// materials: TEXCOORD0 is the layer position (channels 0, 1 and 2 are its xy, xz and yz),
    /// TEXCOORD1.xy the weightmap UV (channel 3).
    fn landscape_uvs(&mut self, slot: i32, comps: &[i32]) -> Option<Val> {
        let channels: &[(i32, [i32; 2])] = match slot {
            0 => &[(0, [0, 1]), (1, [0, 2]), (2, [1, 2])],
            1 => &[(3, [0, 1])],
            _ => return None,
        };
        let pick = |comps: &[i32]| {
            channels.iter().find_map(|(channel, lanes)| {
                let at: Option<Vec<i32>> = comps.iter().map(|c| lanes.iter().position(|l| l == c).map(|p| p as i32)).collect();
                at.map(|at| (*channel, at))
            })
        };
        if let Some((channel, lanes)) = pick(comps) {
            let uv = self.uv(channel);
            return Some(self.select(uv, &lanes));
        }
        let parts: Option<Vec<Val>> = comps
            .iter()
            .map(|c| {
                let (channel, lanes) = pick(&[*c])?;
                let uv = self.uv(channel);
                Some(self.select(uv, &lanes))
            })
            .collect();
        Some(self.append(parts?))
    }

    fn uv(&mut self, channel: i32) -> Val {
        self.shared_with(&format!("uv{channel}"), |b| b.node("TextureCoordinate", Some(json!({ "CoordinateIndex": channel.to_string() })), 2, Outputs::Plain))
    }

    /// Packed UV interpolants as the mesh UVs they usually are: xy of TEXCOORDk is channel 2k,
    /// zw channel 2k + 1.
    fn packed_uvs(&mut self, slot: i32, comps: &[i32]) -> Val {
        // Packed UVs: xy is channel 2k, zw channel 2k + 1.
        if comps.iter().all(|&c| c < 2) {
            let uv = self.uv(slot * 2);
            return self.select(uv, comps);
        }
        if comps.iter().all(|&c| c >= 2) {
            let uv = self.uv(slot * 2 + 1);
            return self.select(uv, &comps.iter().map(|c| c - 2).collect::<Vec<_>>());
        }
        let parts: Vec<Val> = comps
            .iter()
            .map(|&c| {
                let uv = self.uv(slot * 2 + c / 2);
                self.select(uv, &[c % 2])
            })
            .collect();
        self.append(parts)
    }

    /// The interpolated UVs as the vertex shader wrote them, when that is not simply the mesh
    /// UV channel the slot is named after: another channel, a customized UV or a vertex
    /// interpolator. None when the plain mapping holds.
    fn interpolated_uvs(&mut self, slot: i32, comps: &[i32]) -> Option<Val> {
        let sources: Vec<Option<VertexUv>> = comps.iter().map(|&c| self.vertex_uv(slot, c)).collect();
        let plain = sources.iter().zip(comps).all(|(s, &c)| match s {
            None => true,
            Some(VertexUv::Mesh(channel, lane)) => *channel == slot * 2 + c / 2 && *lane == c % 2,
            Some(VertexUv::Computed(..)) => false,
        });
        if plain {
            return None;
        }
        let parts: Vec<Val> = comps
            .iter()
            .zip(sources)
            .map(|(&c, source)| match source {
                Some(VertexUv::Mesh(channel, lane)) => {
                    let uv = self.uv(channel);
                    self.select(uv, &[lane])
                }
                Some(VertexUv::Computed(..)) => {
                    let pair = self.interpolator(slot, c / 2);
                    self.select(pair, &[c % 2])
                }
                None => {
                    let uv = self.uv(slot * 2 + c / 2);
                    self.select(uv, &[c % 2])
                }
            })
            .collect();
        Some(if parts.len() == 1 { parts.into_iter().next().unwrap() } else { self.append(parts) })
    }

    /// One computed UV pair (half `half` of TEXCOORD`slot`): a customized UV when its index is
    /// one of the material's customized UVs (the pixel shader then reads that UV channel), a
    /// vertex interpolator otherwise.
    fn interpolator(&mut self, slot: i32, half: i32) -> Val {
        let index = slot * 2 + half;
        let key = format!("interp{index}");
        if let Some(&id) = self.shared.get(&key) {
            return Val::new(id, 0, "", self.widths[&id]);
        }
        let lanes: Vec<Val> = (0..2)
            .map(|l| match self.vertex_uv(slot, half * 2 + l) {
                Some(VertexUv::Mesh(channel, lane)) => {
                    let uv = self.uv(channel);
                    self.select(uv, &[lane])
                }
                Some(VertexUv::Computed(node, comp)) => {
                    let arg = Arg { node, swizzle: (b"xyzw"[comp.clamp(0, 3) as usize] as char).to_string(), ..Default::default() };
                    self.arg(&arg, &[0])
                }
                None => self.constant(&[0.0]),
            })
            .collect();
        let pair = self.append(lanes);
        if index < self.w.customized_uvs {
            if !self.customized.iter().any(|(i, _)| *i == index) {
                self.customized.push((index, pair));
            }
            return self.uv(index);
        }
        let v = self.op("VertexInterpolator", &[("Input", pair)]);
        let v = Val::new(v.node, v.output, &v.mask, 2);
        if v.output == 0 && v.mask.is_empty() {
            self.shared.insert(key, v.node);
            self.widths.insert(v.node, 2);
        }
        v
    }

    /// Where the vertex shader got component `comp` of TEXCOORD`slot`: a mesh UV lane copied
    /// through any moves, or the node that computed it.
    fn vertex_uv(&self, slot: i32, comp: i32) -> Option<VertexUv> {
        let &(start, start_comp) = self.w.vertex_outputs.get(&(format!("TEXCOORD{slot}"), comp))?;
        let (mut node, mut c) = (start, start_comp);
        for _ in 0..32 {
            let n = self.n(node);
            if n.op == "input" {
                let semantic = n.detail.split(' ').next().unwrap_or("");
                if let Some((channel, lane)) = self.mesh_uv(semantic, c) {
                    return Some(VertexUv::Mesh(channel, lane));
                }
                break;
            }
            if n.op != "mov" || n.saturate || n.args.len() != 1 || n.args[0].negate || n.args[0].absolute {
                break;
            }
            let lanes = n.lanes.clone().unwrap_or_else(|| vec![0, 1, 2, 3]);
            let Some(i) = lanes.iter().position(|&l| l == c) else { break };
            let a = &n.args[0];
            if !a.swizzle.is_empty() {
                let Some(letter) = a.swizzle.chars().nth(i) else { break };
                c = lane(letter);
            }
            node = a.node;
        }
        Some(VertexUv::Computed(start, start_comp))
    }

    /// The mesh UV channel and lane a vertex shader input component holds, by vertex factory.
    fn mesh_uv(&self, semantic: &str, comp: i32) -> Option<(i32, i32)> {
        let k: i32 = semantic.strip_prefix("ATTRIBUTE")?.parse().ok()?;
        if self.w.vertex_factory == "FLocalVertexFactory" {
            // float4 PackedTexCoords4[] : ATTRIBUTE4..: xy channel 2k, zw channel 2k + 1
            (4..=7).contains(&k).then(|| ((k - 4) * 2 + comp / 2, comp % 2))
        } else {
            // float2 TexCoords[] : ATTRIBUTE5..
            ((5..=12).contains(&k) && comp < 2).then(|| (k - 5, comp))
        }
    }

    /// A vertex shader input read by an expression the vertex shader computed.
    fn vertex_input(&mut self, semantic: &str, comps: &[i32]) -> Option<Val> {
        if !semantic.starts_with("ATTRIBUTE") {
            return None;
        }
        let color = if self.w.vertex_factory == "FLocalVertexFactory" { "ATTRIBUTE3" } else { "ATTRIBUTE13" };
        if semantic == color {
            let c = self.shared_with("vertexcolor", |b| b.node("VertexColor", None, 4, Outputs::Rgba5));
            return Some(self.rgba_select(c, comps));
        }
        let parts: Option<Vec<Val>> = comps
            .iter()
            .map(|&c| {
                let (channel, lane) = self.mesh_uv(semantic, c)?;
                let uv = self.uv(channel);
                Some(self.select(uv, &[lane]))
            })
            .collect();
        let parts = parts?;
        Some(if parts.len() == 1 { parts.into_iter().next().unwrap() } else { self.append(parts) })
    }

    fn input_value(&mut self, id: NodeId, comps: &[i32]) -> Val {
        let detail = self.n(id).detail.clone();
        let semantic = detail.split(' ').next().unwrap_or("").to_string();
        if let Some(v) = self.vertex_input(&semantic, comps) {
            return v;
        }
        if let Some(slot) = semantic.strip_prefix("TEXCOORD").and_then(|s| s.parse::<i32>().ok()) {
            match slot {
                ..=3 if self.w.landscape => {
                    if let Some(v) = self.landscape_uvs(slot, comps) {
                        return v;
                    }
                }
                ..=3 if !self.w.vertex_outputs.is_empty() => {
                    if let Some(v) = self.interpolated_uvs(slot, comps) {
                        return v;
                    }
                    return self.packed_uvs(slot, comps);
                }
                ..=3 => return self.packed_uvs(slot, comps),
                8 | 9 => {
                    // PixelPosition (position, clip w); 9 excludes WPO
                    // Both are in translated world space; the shader itself takes PreViewTranslation off
                    // (view_row 62) where the material wants the absolute position.
                    let offset = if slot == 9 { "WPT_CameraRelativeNoOffsets" } else { "WPT_CameraRelative" };
                    let props = Some(json!({ "WorldPositionShaderOffset": offset }));
                    let world = self.shared_with(&format!("world{slot}"), |b| b.node("WorldPosition", props, 3, Outputs::Plain));
                    if comps.iter().all(|&c| c < 3) {
                        return self.select(world, comps);
                    }
                    let depth = self.shared_with("pixeldepth", |b| b.node("PixelDepth", None, 1, Outputs::Plain));
                    let parts: Vec<Val> = comps.iter().map(|&c| if c < 3 { self.select(world.clone(), &[c]) } else { depth.clone() }).collect();
                    return self.append(parts);
                }
                7 => {
                    // Translucent vertex fog (rgb added, a scales): none, so pins get the material's own color.
                    let k: Vec<f32> = comps.iter().map(|&c| if c == 3 { 1.0 } else { 0.0 }).collect();
                    return self.constant(&k);
                }
                10 | 11 => {
                    let (key, cls) = if slot == 10 { ("tangent", "VertexTangentWS") } else { ("normal", "VertexNormalWS") };
                    let t = self.shared_with(key, |b| b.node(cls, None, 3, Outputs::Plain));
                    if comps.iter().all(|&c| c < 3) {
                        return self.select(t, comps);
                    }
                    let parts: Vec<Val> = comps.iter().map(|&c| if c < 3 { self.select(t.clone(), &[c]) } else { self.constant(&[1.0]) }).collect();
                    return self.append(parts);
                }
                _ => {}
            }
        }
        if semantic.starts_with("PARTICLE_") {
            let name = semantic.trim_end_matches(['0', '1', '2', '3']).to_string();
            let lanes = |b: &mut Self, f: &dyn Fn(&mut Self, i32) -> Val| -> Val {
                if comps.len() == 1 {
                    f(b, comps[0])
                } else {
                    let parts = comps.iter().map(|&c| f(b, c)).collect();
                    b.append(parts)
                }
            };
            match name.as_str() {
                "PARTICLE_POSITION" => {
                    return lanes(self, &|b, c| {
                        if c < 3 {
                            let p = b.shared_with("ppos", |b| b.node("ParticlePositionWS", None, 3, Outputs::Plain));
                            b.select(p, &[c])
                        } else {
                            b.shared_with("pradius", |b| b.node("ParticleRadius", None, 1, Outputs::Plain))
                        }
                    });
                }
                "PARTICLE_TIME" => {
                    return lanes(self, &|b, c| {
                        if c == 0 {
                            b.shared_with("ptime", |b| b.node("ParticleRelativeTime", None, 1, Outputs::Plain))
                        } else {
                            b.shared_with("prandom", |b| b.node("ParticleRandom", None, 1, Outputs::Plain))
                        }
                    });
                }
                "PARTICLE_VELOCITY" => {
                    return lanes(self, &|b, c| {
                        if c < 3 {
                            let p = b.shared_with("pdir", |b| b.node("ParticleDirection", None, 3, Outputs::Plain));
                            b.select(p, &[c])
                        } else {
                            b.shared_with("pspeed", |b| b.node("ParticleSpeed", None, 1, Outputs::Plain))
                        }
                    });
                }
                "PARTICLE_SUBUVS" => {
                    let v = self.shared_with("psubuv", |b| {
                        // The expression, not Custom code: it is what turns the material's SubUV inputs on.
                        let id = b.add_node("ParticleSubUVProperties", None, 2, Outputs::Plain);
                        b.append(vec![Val::new(id, 0, "", 2), Val::new(id, 1, "", 2)])
                    });
                    return self.select(v, comps);
                }
                "PARTICLE_LIGHTING_OFFSET" => {
                    let v = self.shared_with("plight", |b| b.custom("return float4(0, 0, 0, 0);", 4, &[]));
                    return self.select(v, comps);
                }
                _ => {}
            }
        }
        if semantic.starts_with("COLOR") {
            let v = self.shared_with("vertexcolor", |b| b.node("VertexColor", None, 4, Outputs::Rgba5));
            return self.rgba_select(v, comps);
        }
        if semantic.eq_ignore_ascii_case("SV_POSITION") || semantic.starts_with("SV_Position") {
            let v = self.shared_with("svposition", |b| b.custom("Parameters.SvPosition", 4, &[]));
            return self.select(v, comps);
        }
        if semantic.to_ascii_lowercase().starts_with("sv_isfrontface") {
            return self.shared_with("twosidedsign", |b| b.node("TwoSidedSign", None, 1, Outputs::Plain));
        }
        self.notes.push(format!("interpolant {detail}: not recoverable, 0 used"));
        self.constant(&vec![0.0; comps.len()])
    }

    fn cb_row(&mut self, id: NodeId) -> Val {
        let n = self.n(id).clone();
        let set = self.set;
        if let Some(Source { kind: SourceKind::Vector, index, .. }) = n.source {
            if let Some(e) = set.vectors.get(index as usize) {
                return self.shared_with(&format!("vec{index}"), |b| b.uniform(e, 4));
            }
        }
        if let Some(Source { kind: SourceKind::Scalar, index, .. }) = n.source {
            if let Some(e) = set.scalars.get(index as usize) {
                return self.shared_with(&format!("scalar{index}"), |b| b.uniform(e, 1));
            }
        }
        if let Some((slot, row)) = cb_slot_row(&n.detail) {
            if slot == self.view_slot {
                if let Some(v) = self.view_row(row) {
                    return v;
                }
            } else if self.w.landscape && (LANDSCAPE_TO_WORLD..LANDSCAPE_TO_WORLD + 3).contains(&row) {
                // The normals this turns to world space already are (see landscape_heightmap).
                let mut k = [0.0; 4];
                k[(row - LANDSCAPE_TO_WORLD) as usize] = 1.0;
                return self.constant(&k);
            }
        }
        self.notes.push(format!("engine constant {}: not recoverable, 0 used", n.detail));
        self.constant(&[0.0, 0.0, 0.0, 0.0])
    }

    /// A row of UE 4.16's View uniform buffer (cb0 of the base pass pixel shader), as four lanes.
    fn view_row(&mut self, row: i32) -> Option<Val> {
        let matrix = match row {
            r if r < 4 => Some(format!("View.TranslatedWorldToClip[{r}]")),
            r if r < 8 => None,
            r if r < 12 => Some(format!("View.TranslatedWorldToView[{}]", r - 8)),
            r if r < 16 => Some(format!("View.ViewToTranslatedWorld[{}]", r - 12)),
            r if r < 20 => Some(format!("View.TranslatedWorldToCameraView[{}]", r - 16)),
            r if r < 24 => Some(format!("View.CameraViewToTranslatedWorld[{}]", r - 20)),
            r if r < 28 => Some(format!("View.ViewToClip[{}]", r - 24)),
            r if r < 32 => Some(format!("View.ViewToClipNoAA[{}]", r - 28)),
            r if r < 36 => Some(format!("View.ClipToView[{}]", r - 32)),
            r if r < 40 => Some(format!("View.ClipToTranslatedWorld[{}]", r - 36)),
            r if r < 44 => Some(format!("View.SVPositionToTranslatedWorld[{}]", r - 40)),
            r if r < 48 => None,
            r if r < 52 => Some(format!("View.ScreenToTranslatedWorld[{}]", r - 48)),
            _ => None,
        };
        if let Some(m) = matrix {
            let code = format!("return {m};");
            return Some(self.shared_with(&format!("view:{m}"), |b| b.custom(&code, 4, &[])));
        }
        let read = |b: &mut Self, member: &str, width: i32| {
            let code = format!("return View.{member};");
            b.shared_with(&format!("view:{member}"), |b| b.custom(&code, width, &[]))
        };
        let pad = |b: &mut Self, v: Val| {
            if v.width >= 4 {
                v
            } else {
                let k = b.constant(&vec![0.0; (4 - v.width) as usize]);
                b.append(vec![v, k])
            }
        };
        Some(match row {
            52 => { let v = read(self, "ViewForward", 3); pad(self, v) }
            53 => { let v = read(self, "ViewUp", 3); pad(self, v) }
            54 => { let v = read(self, "ViewRight", 3); pad(self, v) }
            57 => read(self, "InvDeviceZToWorldZTransform", 4),
            58 => read(self, "ScreenPositionScaleBias", 4),
            // 4.16: WorldCameraOrigin, TranslatedWorldCameraOrigin, WorldViewOrigin, PreViewTranslation.
            // UE5 translates world space by PreViewTranslation, so the translated rows must match it.
            59 | 61 => {
                let c = self.shared_with("camera", |b| b.node("CameraPositionWS", None, 3, Outputs::Plain));
                pad(self, c)
            }
            60 => { let v = read(self, "TranslatedWorldCameraOrigin", 3); pad(self, v) }
            62 => {
                let v = self.shared_with("view:PreViewTranslation", |b| b.custom("return DFHackToFloat(PrimaryView.PreViewTranslation);", 3, &[]));
                pad(self, v)
            }
            120 => read(self, "ViewRectMin", 4),
            121 => read(self, "ViewSizeAndInvSize", 4),
            122 => read(self, "BufferSizeAndInvSize", 4),
            125..=127 => self.constant(&[0.0, 0.0, 0.0, 1.0]),
            128 => self.constant(&[0.0, 1.0, 0.0, 0.0]),
            131 => {
                let time = self.shared_with("time", |b| b.node("Time", None, 1, Outputs::Plain));
                let real = self.shared_with("realtime", |b| b.node("Time", Some(json!({ "bIgnorePause": "True" })), 1, Outputs::Plain));
                let zero = self.constant(&[0.0, 0.0]);
                self.append(vec![zero, time, real])
            }
            134 => {
                self.notes.push("cb0[134] read as the atmospheric sun light color".into());
                let v = self.shared_with("sunColor", |b| b.node("AtmosphericLightColor", None, 3, Outputs::Plain));
                pad(self, v)
            }
            135 => {
                self.notes.push("cb0[135] read as the atmospheric sun light direction".into());
                let v = self.shared_with("sunVector", |b| b.node("AtmosphericLightVector", None, 3, Outputs::Plain));
                pad(self, v)
            }
            _ => return None,
        })
    }

    /// Texture channels of a sample. Sampler outputs are RGB on 0, then R, G, B, A.
    fn sample_channels(&mut self, id: NodeId, channels: &[i32]) -> Val {
        let n = self.n(id).clone();
        let map = n.channel_map.unwrap_or([0, 1, 2, 3]);
        let mapped: Vec<i32> = channels.iter().map(|&c| map[c.clamp(0, 3) as usize]).collect();
        if !matches!(n.source, Some(Source { kind: SourceKind::Texture, .. })) {
            if self.w.landscape {
                let v = self.landscape_heightmap();
                return self.select(v, &mapped);
            }
            if let Some(scene) = self.scene_texture(id) {
                return self.select(scene, &mapped);
            }
        }
        let key = format!("sample:{}", self.key(id, 0));
        let sample = self.shared_with(&key, |b| b.make_sample(id));
        self.rgba_select(sample, &mapped)
    }

    /// The engine texture a landscape's pixel shader reads is its heightmap, for the normal packed
    /// in blue and alpha (n.xy * 0.5 + 0.5). The editor gives that normal, already in world space.
    fn landscape_heightmap(&mut self) -> Val {
        let normal = self.shared_with("normal", |b| b.node("VertexNormalWS", None, 3, Outputs::Plain));
        self.shared_with("landscapeheight", |b| b.custom("return float4(0, 0, N.xy * 0.5 + 0.5);", 4, &[("N", normal)]))
    }

    /// An engine texture read at a screen position: scene depth when what it reads goes through
    /// the device-Z-to-depth constants (cb0[57]), scene color otherwise.
    fn scene_texture(&mut self, id: NodeId) -> Option<Val> {
        let n = self.n(id).clone();
        let first = n.args.first()?.clone();
        let key = format!("scene:{}", self.key(id, 0));
        if let Some(&nid) = self.shared.get(&key) {
            return Some(Val::new(nid, 0, "", 4));
        }
        let uv = self.arg(&first, &[0, 1]);
        let depth = self.feeds_depth_conversion(id);
        self.notes.push(if depth { "an engine texture read as scene depth" } else { "an engine texture read as scene color" }.into());
        Some(self.shared_with(&key, |b| {
            if depth {
                b.custom("float D = LookupDeviceZ(UV); return float4(D, D, D, D);", 4, &[("UV", uv.clone())])
            } else {
                b.custom("return float4(DecodeSceneColorForMaterialNode(UV), 1);", 4, &[("UV", uv.clone())])
            }
        }))
    }

    fn feeds_depth_conversion(&self, sample: NodeId) -> bool {
        let mut frontier = vec![sample];
        let mut seen = HashSet::from([sample]);
        for _ in 0..4 {
            if frontier.is_empty() {
                break;
            }
            let mut next = Vec::new();
            for f in &frontier {
                for &u in self.users.get(f).into_iter().flatten() {
                    if self.n(u).args.iter().any(|a| {
                        let c = self.n(a.node);
                        c.op == "cbrow" && c.source.is_none() && cb_slot_row(&c.detail) == Some((self.view_slot, 57))
                    }) {
                        return true;
                    }
                    if seen.insert(u) {
                        next.push(u);
                    }
                }
            }
            frontier = next;
        }
        false
    }

    fn index_users(&mut self, roots: &[NodeId]) {
        let mut stack: Vec<NodeId> = roots.to_vec();
        let mut seen = HashSet::new();
        while let Some(n) = stack.pop() {
            if !seen.insert(n) {
                continue;
            }
            for a in &self.w.nodes[n].args {
                self.users.entry(a.node).or_default().push(n);
                stack.push(a.node);
            }
        }
    }

    fn make_sample(&mut self, id: NodeId) -> Val {
        let n = self.n(id).clone();
        let mut tex = Map::new();
        let mut cls = "TextureSample";
        let mut kind = "2D";
        if let Some(Source { kind: SourceKind::Texture, index, slot }) = n.source {
            let list = match slot {
                1 => &self.set.textures_cube,
                3 => &self.set.textures_volume,
                _ => &self.set.textures_2d,
            };
            kind = match slot { 1 => "Cube", 3 => "Volume", _ => "2D" };
            tex.insert("kind".into(), json!(kind));
            if let Some(e) = list.get(index as usize) {
                tex.insert("index".into(), json!(e.texture_index));
                if let Some(p) = &e.parameter_name {
                    tex.insert("param".into(), json!(p));
                    cls = match kind { "Cube" => "TextureSampleParameterCube", "Volume" => "TextureSampleParameterVolume", _ => "TextureSampleParameter2D" };
                }
            }
        } else {
            self.notes.push(format!("{}: an engine texture; a default texture stands in", n.detail));
        }
        let nid = self.add_node(cls, None, 4, Outputs::Rgba5);
        self.nodes[nid].insert("texture".into(), Value::Object(tex));
        if let Some(uv) = n.args.first() {
            let coords = if kind == "Cube" || kind == "Volume" { 3 } else { 2 };
            let v = self.arg(uv, &(0..coords).collect::<Vec<_>>());
            // The default UV channel needs no wire.
            let uv0 = self.shared.get("uv0").copied();
            if !(Some(v.node) == uv0 && (v.mask.is_empty() || v.mask == "rg")) {
                self.link(nid, "Coordinates", v);
            }
        }
        if matches!(n.detail.as_str(), "sample_l" | "sample_b" | "sample_d") {
            self.notes.push(format!("{}: sampled with an explicit mip; the default mip is used", n.detail));
        }
        Val::new(nid, 0, "", 4)
    }

    // -------------------------------------------------------------- uniform expressions

    fn uniform_child(&mut self, e: &Expr, slot: &str, width: i32) -> Val {
        match e.operand(slot) {
            Some(child) => self.uniform_cached(child, width),
            None => self.constant(&[0.0]),
        }
    }

    fn uniform(&mut self, e: &Expr, width: i32) -> Val {
        match e.type_name.as_str() {
            "FMaterialUniformExpressionConstant" => {
                let c = e.constant.unwrap_or_default();
                return self.constant(&c[..width.clamp(1, 4) as usize]);
            }
            "FMaterialUniformExpressionVectorParameter" => {
                let name = e.parameter_name.clone().unwrap_or_default();
                let d = e.vector_default.unwrap_or_default();
                let p = self.shared_with(&format!("vparam:{name}"), |b| {
                    let props = json!({
                        "ParameterName": name,
                        "DefaultValue": format!("(R={},G={},B={},A={})", fmt_f32(d[0]), fmt_f32(d[1]), fmt_f32(d[2]), fmt_f32(d[3])),
                    });
                    let id = b.add_node("VectorParameter", Some(props), 4, Outputs::Rgba5);
                    Val::new(id, 0, "", 4)
                });
                return if width >= 4 { p } else { self.rgba_select(p, &(0..width.max(1)).collect::<Vec<_>>()) };
            }
            "FMaterialUniformExpressionScalarParameter" => {
                let name = e.parameter_name.clone().unwrap_or_default();
                let d = e.scalar_default.unwrap_or(0.0);
                return self.shared_with(&format!("sparam:{name}"), |b| {
                    b.node("ScalarParameter", Some(json!({ "ParameterName": name, "DefaultValue": fmt_f32(d) })), 1, Outputs::Plain)
                });
            }
            "FMaterialUniformExpressionTime" => return self.shared_with("time", |b| b.node("Time", None, 1, Outputs::Plain)),
            "FMaterialUniformExpressionRealTime" => {
                return self.shared_with("realtime", |b| b.node("Time", Some(json!({ "bIgnorePause": "True" })), 1, Outputs::Plain));
            }
            _ => {}
        }
        let op = e.op_name.clone().unwrap_or_default();
        macro_rules! un {
            ($cls:expr, $input:expr, $slot:expr) => {{
                let x = self.uniform_child(e, $slot, width);
                return self.op($cls, &[($input, x)]);
            }};
        }
        macro_rules! bin {
            ($cls:expr) => {{
                let x = self.uniform_child(e, "A", width);
                let y = self.uniform_child(e, "B", width);
                return self.op($cls, &[("A", x), ("B", y)]);
            }};
        }
        macro_rules! periodic {
            ($cls:expr) => {{
                let x = self.uniform_child(e, "X", width);
                return self.op_prop($cls, Some(("Period", "6.283185")), &[("Input", x)]);
            }};
        }
        match op.as_str() {
            "Add" => bin!("Add"),
            "Sub" => bin!("Subtract"),
            "Mul" => bin!("Multiply"),
            "Div" => bin!("Divide"),
            "Dot" => bin!("DotProduct"),
            "Cross" => {
                let x = self.uniform_child(e, "A", 3);
                let y = self.uniform_child(e, "B", 3);
                return self.op("CrossProduct", &[("A", x), ("B", y)]);
            }
            "Sin" => periodic!("Sine"),
            "Cos" => periodic!("Cosine"),
            "Tan" => periodic!("Tangent"),
            "Asin" => un!("Arcsine", "Input", "X"),
            "Acos" => un!("Arccosine", "Input", "X"),
            "Atan" => un!("Arctangent", "Input", "X"),
            "Atan2" => {
                let y = self.uniform_child(e, "X", width);
                let x = self.uniform_child(e, "Y", width);
                return self.op("Arctangent2", &[("Y", y), ("X", x)]);
            }
            "Sqrt" => un!("SquareRoot", "Input", "X"),
            "Length" => {
                let x = self.uniform_child(e, "X", 4);
                return self.op("Length", &[("Input", x)]);
            }
            "Log2" => un!("Logarithm2", "X", "X"),
            "Log10" => un!("Logarithm10", "X", "X"),
            "Periodic" | "Frac" => un!("Frac", "Input", "X"),
            "Min" => bin!("Min"),
            "Max" => bin!("Max"),
            "Clamp" => {
                let i = self.uniform_child(e, "Input", width);
                let lo = self.uniform_child(e, "Min", width);
                let hi = self.uniform_child(e, "Max", width);
                return self.op("Clamp", &[("Input", i), ("Min", lo), ("Max", hi)]);
            }
            "Saturate" => un!("Saturate", "Input", "Input"),
            "Floor" => un!("Floor", "Input", "X"),
            "Ceil" => un!("Ceil", "Input", "X"),
            "Round" => un!("Round", "Input", "X"),
            "Truncate" => un!("Truncate", "Input", "X"),
            "Sign" => un!("Sign", "Input", "X"),
            "Fmod" => bin!("Fmod"),
            "Abs" => un!("Abs", "Input", "X"),
            "Swizzle" => {
                let x = self.uniform_child(e, "X", 4);
                if e.swizzle.is_empty() {
                    return x;
                }
                let comps: Vec<i32> = e.swizzle.iter().map(|&c| c.min(x.width - 1)).collect();
                return self.select(x, &comps);
            }
            "Append" => {
                let na = e.num_components_a;
                let mut a = self.uniform_child(e, "A", na.max(1));
                if a.width > na && na > 0 {
                    a = self.select(a, &(0..na).collect::<Vec<_>>());
                }
                let b = self.uniform_child(e, "B", (width - na).max(1));
                return self.append(vec![a, b]);
            }
            "TextureProperty" => {
                self.notes.push("texture size of a texture: a TextureProperty expression needs its texture object; 1 used".into());
                return self.constant(&[1.0, 1.0]);
            }
            _ => {}
        }
        self.notes.push(format!("uniform {}: no expression, 0 used", e.type_name));
        self.constant(&[0.0])
    }

    fn uniform_cached(&mut self, e: &Expr, width: i32) -> Val {
        let key = e as *const Expr;
        if let Some(v) = self.uniforms.get(&key) {
            return v.clone();
        }
        let v = self.uniform(e, width);
        self.uniforms.insert(key, v.clone());
        v
    }

    // -------------------------------------------------------------- graph helpers

    fn add_node(&mut self, cls: &str, props: Option<Value>, width: i32, outputs: Outputs) -> usize {
        let mut o = Map::new();
        o.insert("class".into(), json!(cls));
        if let Some(Value::Object(p)) = props {
            if !p.is_empty() {
                o.insert("props".into(), Value::Object(p));
            }
        }
        self.nodes.push(o);
        let id = self.nodes.len() - 1;
        self.widths.insert(id, width);
        self.outputs.insert(id, outputs);
        id
    }

    fn node(&mut self, cls: &str, props: Option<Value>, width: i32, outputs: Outputs) -> Val {
        let id = self.add_node(cls, props, width, outputs);
        Val::new(id, 0, "", width)
    }

    fn shared_with(&mut self, key: &str, make: impl FnOnce(&mut Self) -> Val) -> Val {
        if let Some(&id) = self.shared.get(key) {
            return Val::new(id, 0, "", self.widths[&id]);
        }
        let v = make(self);
        // Only a plain whole output can be shared by node id.
        if v.output == 0 && v.mask.is_empty() {
            self.shared.insert(key.to_string(), v.node);
        }
        v
    }

    fn link(&mut self, node: usize, input: &str, v: Val) {
        let v = self.materialize(v);
        let inputs = self.nodes[node].entry("in").or_insert_with(|| Value::Object(Map::new()));
        if let Value::Object(m) = inputs {
            m.insert(input.to_string(), v.link());
        }
    }

    fn op(&mut self, cls: &str, inputs: &[(&str, Val)]) -> Val {
        self.op_prop(cls, None, inputs)
    }

    fn op_prop(&mut self, cls: &str, prop: Option<(&str, &str)>, inputs: &[(&str, Val)]) -> Val {
        let mut inputs: Vec<(String, Val)> = inputs.iter().map(|(k, v)| (k.to_string(), v.clone())).collect();
        // x + 0, x * 1, x / 1 are x when x is at least as wide as the constant.
        if inputs.len() == 2 && prop.is_none() {
            let (a, b) = (inputs[0].1.clone(), inputs[1].1.clone());
            if (cls == "Add" || cls == "Subtract") && self.is_const(&b, 0.0) {
                return a;
            }
            if cls == "Add" && self.is_const(&a, 0.0) {
                return b;
            }
            if (cls == "Multiply" || cls == "Divide") && self.is_const(&b, 1.0) {
                return a;
            }
            if cls == "Multiply" && self.is_const(&a, 1.0) {
                return b;
            }
            if let (Some(ka), Some(kb)) = (self.const_of(&a), self.const_of(&b)) {
                if let Some(folded) = fold(cls, &ka, &kb) {
                    return self.constant(&folded);
                }
            }
        }
        // Arithmetic needs equal widths or a scalar: the instruction only kept the lanes the narrower side has.
        if matches!(cls, "Add" | "Subtract" | "Multiply" | "Divide" | "Min" | "Max" | "DotProduct" | "Fmod" | "Clamp" | "CrossProduct") {
            let widths: Vec<i32> = inputs.iter().map(|i| i.1.width).filter(|&w| w > 1).collect();
            if !widths.is_empty() {
                let narrow = if cls == "CrossProduct" { 3 } else { *widths.iter().min().unwrap() };
                for i in inputs.iter_mut() {
                    if i.1.width > narrow {
                        i.1 = self.select(i.1.clone(), &(0..narrow).collect::<Vec<_>>());
                    }
                }
            }
        }
        if inputs.len() == 1 && prop.is_none() {
            if let Some(k) = self.const_of(&inputs[0].1) {
                if let Some(f) = fold1(cls, &k) {
                    return self.constant(&f);
                }
            }
        }
        let width = match cls {
            "DotProduct" | "Length" => 1,
            "CrossProduct" => 3,
            _ => inputs.iter().map(|i| i.1.width).max().unwrap_or(1),
        };
        let props = prop.map(|(k, v)| {
            let mut m = Map::new();
            m.insert(k.to_string(), json!(v));
            Value::Object(m)
        });
        let id = self.add_node(cls, props, width, Outputs::Plain);
        for (name, v) in inputs {
            self.link(id, &name, v);
        }
        Val::new(id, 0, "", width)
    }

    fn constant(&mut self, k: &[f32]) -> Val {
        let key = format!("k:{}", k.iter().map(|v| fmt_f32(*v)).collect::<Vec<_>>().join(","));
        // Shader code has no literal for infinity (the translator prints "inf"): use the largest float.
        let f = |i: usize| fmt_f32(k[i].clamp(-f32::MAX, f32::MAX));
        let made = self.shared_with(&key, |b| match k.len() {
            1 => b.node("Constant", Some(json!({ "R": f(0) })), 1, Outputs::Plain),
            2 => b.node("Constant2Vector", Some(json!({ "R": f(0), "G": f(1) })), 2, Outputs::Plain),
            3 => b.node("Constant3Vector", Some(json!({ "Constant": format!("(R={},G={},B={},A=0)", f(0), f(1), f(2)) })), 3, Outputs::Plain),
            _ => b.node("Constant4Vector", Some(json!({ "Constant": format!("(R={},G={},B={},A={})", f(0), f(1), f(2), f(3)) })), 4, Outputs::Plain),
        });
        self.consts.insert(made.node, k.to_vec());
        made
    }

    /// The value of a constant input, by channel, when it is one.
    fn const_of(&self, v: &Val) -> Option<Vec<f32>> {
        let k = self.consts.get(&v.node)?;
        if v.output != 0 {
            return None;
        }
        if v.mask.is_empty() {
            return Some(k.clone());
        }
        Some(v.mask.chars().map(|c| k[(CHANNELS.iter().position(|&x| x as char == c).unwrap_or(0)).min(k.len() - 1)]).collect())
    }

    fn is_const(&self, v: &Val, x: f32) -> bool {
        self.const_of(v).is_some_and(|k| k.iter().all(|c| (c - x).abs() < 1e-7))
    }

    fn custom(&mut self, code: &str, width: i32, inputs: &[(&str, Val)]) -> Val {
        let width = width.clamp(1, 4);
        let ty = match width { 1 => "CMOT_Float1", 2 => "CMOT_Float2", 3 => "CMOT_Float3", _ => "CMOT_Float4" };
        let cast = if width == 1 { "float".to_string() } else { format!("float{width}") };
        // Statements (ending in `;`) go in as they are; an expression is wrapped in a return.
        let full = if code.trim_end().ends_with(';') { code.to_string() } else { format!("return ({cast})({code});") };
        let description: String = code.chars().take(40).collect();
        let id = self.add_node("Custom", Some(json!({ "Code": full, "OutputType": ty, "Description": description })), width, Outputs::Plain);
        self.nodes[id].insert("custom".into(), json!(inputs.iter().map(|i| i.0).collect::<Vec<_>>()));
        for (name, v) in inputs {
            self.link(id, name, v.clone());
        }
        Val::new(id, 0, "", width)
    }

    fn append(&mut self, parts: Vec<Val>) -> Val {
        if parts.is_empty() {
            return self.constant(&[0.0]);
        }
        // The editor sizes an operator's result from its inputs, which can be wider than the
        // components this value carries: mask each part to its own width so the sum fits.
        let parts: Vec<Val> = parts
            .into_iter()
            .map(|mut p| {
                if p.mask.is_empty() && p.width < 4 && self.outputs.get(&p.node) != Some(&Outputs::Rgba5) {
                    p.mask = String::from_utf8_lossy(&CHANNELS[..p.width.max(1) as usize]).into_owned();
                }
                p
            })
            .collect();
        let mut iter = parts.into_iter();
        let mut acc = iter.next().unwrap();
        for mut p in iter {
            // A vector holds four components: a part past them is cut to the room that is left.
            let room = 4 - acc.width;
            if room <= 0 {
                break;
            }
            if p.width > room {
                p.mask = if p.mask.is_empty() { String::from_utf8_lossy(&CHANNELS[..room as usize]).into_owned() } else { p.mask.chars().take(room as usize).collect() };
                p.width = room;
            }
            let w = acc.width + p.width;
            let id = self.add_node("AppendVector", None, w, Outputs::Plain);
            self.link(id, "A", acc);
            self.link(id, "B", p);
            acc = Val::new(id, 0, "", w);
        }
        acc
    }

    /// Components `comps` (positions in v) of a value, by input masks where they are in order,
    /// else appended.
    fn select(&mut self, v: Val, comps: &[i32]) -> Val {
        if comps.is_empty() {
            return v;
        }
        if self.outputs.get(&v.node) == Some(&Outputs::Rgba5) && v.output == 0 && v.mask.is_empty() {
            return self.rgba_select(v, comps);
        }
        if v.width == 1 {
            return v;
        }
        if let Some(k) = self.const_of(&v) {
            let picked: Vec<f32> = comps.iter().map(|&c| k[c.clamp(0, k.len() as i32 - 1) as usize]).collect();
            return self.constant(&picked);
        }
        let base: Vec<i32> = if v.mask.is_empty() {
            (0..v.width).collect()
        } else {
            v.mask.chars().map(|c| CHANNELS.iter().position(|&x| x as char == c).map_or(-1, |i| i as i32)).collect()
        };
        let picked: Vec<i32> = comps.iter().map(|&c| base[c.clamp(0, base.len() as i32 - 1) as usize]).collect();
        if picked == base {
            return v;
        }
        let ch = |c: i32| (CHANNELS[c.clamp(0, 3) as usize] as char).to_string();
        let distinct: HashSet<i32> = picked.iter().copied().collect();
        if distinct.len() == 1 {
            return Val { mask: ch(picked[0]), width: 1, ..v };
        }
        if is_increasing(&picked) {
            return Val { mask: picked.iter().map(|&c| ch(c)).collect(), width: picked.len() as i32, ..v };
        }
        let parts = picked.iter().map(|&c| Val { mask: ch(c), width: 1, ..v.clone() }).collect();
        self.append(parts)
    }

    /// A whole four-channel node whose output 0 is only RGB, as RGB with A appended.
    fn materialize(&mut self, v: Val) -> Val {
        if v.width == 4 && v.output == 0 && v.mask.is_empty() && self.outputs.get(&v.node) == Some(&Outputs::Rgba5) {
            return self.rgba_select(v, &[0, 1, 2, 3]);
        }
        v
    }

    /// Channels of a node with RGB on output 0 and R, G, B, A on outputs 1 to 4.
    fn rgba_select(&mut self, v: Val, channels: &[i32]) -> Val {
        if channels.len() == 1 {
            return Val::new(v.node, channels[0] + 1, "", 1);
        }
        if channels.iter().all(|&c| c < 3) && is_increasing(channels) {
            if channels == [0, 1, 2] {
                return Val::new(v.node, 0, "", 3);
            }
            let mask: String = channels.iter().map(|&c| CHANNELS[c as usize] as char).collect();
            return Val::new(v.node, 0, &mask, channels.len() as i32);
        }
        if channels == [0, 1, 2, 3] {
            return self.append(vec![Val::new(v.node, 0, "", 3), Val::new(v.node, 4, "", 1)]);
        }
        let parts = channels.iter().map(|&c| Val::new(v.node, c + 1, "", 1)).collect();
        self.append(parts)
    }

    // -------------------------------------------------------------- layout

    fn inputs_of(&self, n: usize) -> Vec<usize> {
        match self.nodes[n].get("in") {
            Some(Value::Object(m)) => m.values().filter_map(|l| l[0].as_u64()).map(|x| x as usize).collect(),
            _ => Vec::new(),
        }
    }

    fn set_depth(&mut self, node: usize, depth: i32) {
        let mut stack = vec![(node, depth)];
        while let Some((n, d)) = stack.pop() {
            if self.depth.get(&n).is_some_and(|&k| k >= d) {
                continue;
            }
            self.depth.insert(n, d);
            if d > 200 {
                continue;
            }
            for i in self.inputs_of(n) {
                stack.push((i, d + 1));
            }
        }
    }

    /// Drops expressions no pin reaches and renumbers the rest.
    fn compact(&mut self, pins: &mut Map<String, Value>) {
        let mut live = HashSet::new();
        let mut stack: Vec<usize> = pins.values().filter_map(|p| p[0].as_u64()).map(|x| x as usize).collect();
        while let Some(n) = stack.pop() {
            if live.insert(n) {
                stack.extend(self.inputs_of(n));
            }
        }
        let mut map = HashMap::new();
        let mut kept = Vec::new();
        let mut depth = HashMap::new();
        for (i, node) in self.nodes.iter().enumerate() {
            if !live.contains(&i) {
                continue;
            }
            map.insert(i, kept.len());
            if let Some(&d) = self.depth.get(&i) {
                depth.insert(kept.len(), d);
            }
            kept.push(node.clone());
        }
        for n in kept.iter_mut() {
            if let Some(Value::Object(inputs)) = n.get_mut("in") {
                for link in inputs.values_mut() {
                    let old = link[0].as_u64().unwrap() as usize;
                    link[0] = json!(map[&old]);
                }
            }
        }
        for p in pins.values_mut() {
            let old = p[0].as_u64().unwrap() as usize;
            p[0] = json!(map[&old]);
        }
        self.nodes = kept;
        self.depth = depth;
    }

    /// Columns by distance from the output, rows in order of creation within a column.
    fn layout(&mut self) {
        let mut rows: HashMap<i32, i32> = HashMap::new();
        for i in 0..self.nodes.len() {
            let d = self.depth.get(&i).copied().unwrap_or(1);
            let row = rows.entry(d).or_insert(0);
            self.nodes[i].insert("pos".into(), json!([-320 * d, *row * 180]));
            *row += 1;
        }
    }
}

/// First row of LocalToWorldNoScaling in UE 4.16's LandscapeParameters buffer.
const LANDSCAPE_TO_WORLD: i32 = 9;

/// Slot and row of an engine constant's "cb<slot>[<row>]".
fn cb_slot_row(detail: &str) -> Option<(i32, i32)> {
    detail.split_whitespace().find_map(|word| {
        let (slot, rest) = word.strip_prefix("cb")?.split_once('[')?;
        Some((slot.parse().ok()?, rest.split_once(']')?.0.parse().ok()?))
    })
}

/// The slot the View buffer is bound to: the first one, except in a landscape's shaders, where
/// the small LandscapeParameters buffer can come before it.
fn view_slot(w: &Wiring) -> i32 {
    if !w.landscape {
        return 0;
    }
    let rows = w.nodes.iter().filter(|n| n.op == "cbrow" && n.source.is_none()).filter_map(|n| cb_slot_row(&n.detail));
    rows.max_by_key(|&(_, row)| row).filter(|&(_, row)| row >= LANDSCAPE_TO_WORLD + 4).map_or(-1, |(slot, _)| slot)
}

fn fold(cls: &str, a: &[f32], b: &[f32]) -> Option<Vec<f32>> {
    let n = a.len().max(b.len());
    if (a.len() != n && a.len() != 1) || (b.len() != n && b.len() != 1) {
        return None;
    }
    let ga = |i: usize| a[if a.len() == 1 { 0 } else { i }];
    let gb = |i: usize| b[if b.len() == 1 { 0 } else { i }];
    let f: fn(f32, f32) -> f32 = match cls {
        "Add" => |x, y| x + y,
        "Subtract" => |x, y| x - y,
        "Multiply" => |x, y| x * y,
        "Divide" => |x, y| if y == 0.0 { f32::NAN } else { x / y },
        "Min" => |x: f32, y: f32| if x < y { x } else { y },
        "Max" => |x: f32, y: f32| if x > y { x } else { y },
        _ => return None,
    };
    let r: Vec<f32> = (0..n).map(|i| f(ga(i), gb(i))).collect();
    if r.iter().any(|x| x.is_nan()) { None } else { Some(r) }
}

fn fold1(cls: &str, a: &[f32]) -> Option<Vec<f32>> {
    Some(match cls {
        "Saturate" => a.iter().map(|x| x.clamp(0.0, 1.0)).collect(),
        "Abs" => a.iter().map(|x| x.abs()).collect(),
        "SquareRoot" if a.iter().all(|&x| x >= 0.0) => a.iter().map(|x| x.sqrt()).collect(),
        "Frac" => a.iter().map(|x| x - x.floor()).collect(),
        "Floor" => a.iter().map(|x| x.floor()).collect(),
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::fmt_f32;

    #[test]
    fn engine_constant_rows_stay_apart() {
        use super::super::dxbc::{Arg, Node, Wiring};
        let arg = |node| Arg { node, ..Default::default() };
        let mut w = Wiring { shader_type: "Pixel".into(), ..Default::default() };
        let r0 = w.nodes.len(); w.nodes.push(Node { op: "cbrow".into(), detail: "cb0[40]".into(), ..Default::default() });
        let r1 = w.nodes.len(); w.nodes.push(Node { op: "cbrow".into(), detail: "cb0[41]".into(), ..Default::default() });
        let add = w.nodes.len(); w.nodes.push(Node { op: "add".into(), args: vec![arg(r0), arg(r1)], ..Default::default() });
        w.pins.push(("Base Color".into(), add));
        let text = super::build(&super::super::legacy::ExpressionSet::default(), w).to_string();
        assert!(text.contains("SVPositionToTranslatedWorld[0]") && text.contains("SVPositionToTranslatedWorld[1]"), "{text}");
    }

    #[test]
    fn weightmap_reads_become_layer_samples() {
        use super::super::dxbc::{Arg, Node, Source, SourceKind, Wiring};
        use super::super::legacy::{Expr, ExpressionSet};
        let arg = |node| Arg { node, ..Default::default() };
        let named = |n: &str| Expr { parameter_name: Some(n.into()), ..Default::default() };
        let set = ExpressionSet { textures_2d: vec![named("Weightmap0")], vectors: vec![named("LayerMask_Grass")], ..Default::default() };
        let mut w = Wiring { landscape: true, ..Default::default() };
        w.nodes.push(Node { op: "input".into(), detail: "TEXCOORD1 (v1)".into(), ..Default::default() });
        w.nodes.push(Node { op: "sample".into(), args: vec![arg(0)], source: Some(Source { kind: SourceKind::Texture, index: 0, slot: 0 }), ..Default::default() });
        w.nodes.push(Node { op: "cbrow".into(), source: Some(Source { kind: SourceKind::Vector, index: 0, slot: 0 }), ..Default::default() });
        w.nodes.push(Node { op: "dp4".into(), args: vec![arg(1), arg(2)], ..Default::default() });
        // The layer position's xz: UV channel 1.
        w.nodes.push(Node { op: "input".into(), detail: "TEXCOORD0 (v0)".into(), ..Default::default() });
        w.nodes.push(Node { op: "mov".into(), args: vec![Arg { node: 4, swizzle: "xz".into(), ..Default::default() }], lanes: Some(vec![0, 1]), ..Default::default() });
        w.pins.push(("Metallic".into(), 3));
        w.pins.push(("Emissive Color".into(), 5));
        let g = super::build(&set, w);
        let nodes = g["nodes"].as_array().unwrap();
        assert_eq!(nodes.len(), 2, "{g}");
        assert!(nodes.iter().any(|n| n["class"] == "LandscapeLayerSample" && n["props"]["ParameterName"] == "Grass"), "{g}");
        assert!(nodes.iter().any(|n| n["class"] == "TextureCoordinate" && n["props"]["CoordinateIndex"] == "1"), "{g}");
    }

    #[test]
    fn finds_the_view_buffer() {
        use super::super::dxbc::{Node, Wiring};
        let row = |d: &str| Node { op: "cbrow".into(), detail: d.into(), ..Default::default() };
        let mut w = Wiring { nodes: vec![row("cb0[9]"), row("cb1[62]"), row("cb0[11]")], ..Default::default() };
        assert_eq!(super::view_slot(&w), 0);
        w.landscape = true;
        assert_eq!(super::view_slot(&w), 1);
        assert_eq!(super::cb_slot_row("Material cb2[5] (virtual-texture constants)"), Some((2, 5)));
    }

    #[test]
    fn comparison_mask_and_value_is_a_product() {
        use super::super::dxbc::{Arg, Node, Wiring};
        let arg = |node| Arg { node, ..Default::default() };
        let mut w = Wiring { shader_type: "Pixel".into(), ..Default::default() };
        let x = w.nodes.len(); w.nodes.push(Node { op: "input".into(), detail: "v0".into(), ..Default::default() });
        let y = w.nodes.len(); w.nodes.push(Node { op: "input".into(), detail: "v1".into(), ..Default::default() });
        let lt = w.nodes.len(); w.nodes.push(Node { op: "lt".into(), args: vec![arg(x), arg(y)], ..Default::default() });
        let and = w.nodes.len(); w.nodes.push(Node { op: "and".into(), args: vec![arg(lt), arg(y)], ..Default::default() });
        w.pins.push(("Base Color".into(), and));
        let g = super::build(&super::super::legacy::ExpressionSet::default(), w);
        let text = g.to_string();
        assert!(text.contains("\"Multiply\""), "{text}");
        assert!(!text.contains("asuint(a) & asuint(b)"), "{text}");
    }

    #[test]
    fn formats_like_dotnet() {
        assert_eq!(fmt_f32(1.0), "1");
        assert_eq!(fmt_f32(0.5), "0.5");
        assert_eq!(fmt_f32(-1.0), "-1");
        assert_eq!(fmt_f32(1e-5), "1E-05");
        assert_eq!(fmt_f32(6.2831855), "6.2831855");
        assert_eq!(fmt_f32(0.000244140625), "0.00024414062");
        assert_eq!(fmt_f32(1.1111111e12), "1.1111111E+12");
        assert_eq!(fmt_f32(1e7), "10000000");
        assert_eq!(fmt_f32(123456789.0), "123456790");
        assert_eq!(fmt_f32(1e8), "100000000");
        assert_eq!(fmt_f32(1e9), "1E+09");
        assert_eq!(fmt_f32(1234567890.0), "1.234568E+09");
        assert_eq!(fmt_f32(3.4028235e38), "3.4028235E+38");
        assert_eq!(fmt_f32(1.5e-45), "1E-45");
        assert_eq!(fmt_f32(1234567.0), "1234567");
        assert_eq!(fmt_f32(0.0001), "0.0001");
        assert_eq!(fmt_f32(-0.0), "-0");
        assert_eq!(fmt_f32(100.0), "100");
        assert_eq!(fmt_f32(0.1), "0.1");
        assert_eq!(fmt_f32(-12.5), "-12.5");
    }
}
