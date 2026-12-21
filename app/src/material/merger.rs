//! Folds decompiled permutations of one material into a single graph with StaticSwitchParameter
//! nodes.
//!
//! Every permutation is a graph in `graph::build`'s format, built from the same root graph with
//! different switch values. Starting at each output pin, the merger compares what the
//! permutations feed it:
//!   - all the same subtree: one shared copy;
//!   - the same node with different inputs: the node once, each input merged in turn, so a switch
//!     sits as close to what it changes as possible;
//!   - different nodes: a StaticSwitchParameter on the switch that best separates them (fewest
//!     distinct subtrees left on either side), each side merged again.
//!
//! So the merged graph, with any one permutation's switch values, computes that permutation's
//! graph exactly. Values no instance used have no shader to read: such a branch repeats the
//! other side, and the notes say which switches were only seen one way.

use std::collections::{BTreeSet, HashMap, HashSet};

use serde_json::{Map, Value, json};

/// Switch name to value. Names compare case-insensitively, as the engine's FNames do.
pub type Switches = Vec<(String, bool)>;

pub struct Permutation {
    pub switches: Switches,
    pub graph: Value,
    /// The package the shader map came from (the root material or an instance).
    pub source: String,
    /// Instances with these switch values.
    pub instances: usize,
}

fn lookup(s: &Switches, name: &str) -> Option<bool> {
    s.iter().find(|(k, _)| k.eq_ignore_ascii_case(name)).map(|(_, v)| *v)
}

/// A link `[node, output, mask]`.
#[derive(Clone, Debug, PartialEq)]
struct Link {
    node: usize,
    output: i64,
    mask: String,
}

impl Link {
    fn parse(v: &Value) -> Option<Link> {
        let a = v.as_array()?;
        Some(Link {
            node: a.first()?.as_u64()? as usize,
            output: a.get(1).and_then(Value::as_i64).unwrap_or(0),
            mask: a.get(2).and_then(Value::as_str).unwrap_or_default().to_string(),
        })
    }
    fn to_value(&self) -> Value {
        json!([self.node, self.output, self.mask])
    }
    fn tail(&self) -> String {
        format!("#{}#{}", self.output, self.mask)
    }
}

/// One graph from the permutations; the first is the material's own (its defaults).
pub fn merge(perms: Vec<Permutation>, defaults: &Switches) -> Value {
    if perms.len() == 1 {
        return perms.into_iter().next().unwrap().graph;
    }
    Merger::new(perms, defaults).run()
}

struct Merger<'a> {
    perms: Vec<Permutation>,
    defaults: &'a Switches,
    /// Each permutation's nodes.
    sources: Vec<Vec<Map<String, Value>>>,
    nodes: Vec<Map<String, Value>>,
    keys: Vec<String>,
    by_key: HashMap<String, usize>,
    source_keys: HashMap<(usize, usize), String>,
    intern: HashMap<String, String>,
    used: Vec<String>,
    notes: Vec<String>,
    merged: HashMap<String, Option<Link>>,
    /// Every switch name, defaults first, without case-insensitive repeats.
    names: Vec<String>,
}

impl<'a> Merger<'a> {
    fn new(perms: Vec<Permutation>, defaults: &'a Switches) -> Self {
        let sources = perms
            .iter()
            .map(|p| {
                p.graph["nodes"].as_array().map(|a| a.iter().map(|n| n.as_object().cloned().unwrap_or_default()).collect()).unwrap_or_default()
            })
            .collect();
        let mut names: Vec<String> = Vec::new();
        for (k, _) in defaults.iter().chain(perms.iter().flat_map(|p| p.switches.iter())) {
            if !names.iter().any(|n| n.eq_ignore_ascii_case(k)) {
                names.push(k.clone());
            }
        }
        Self {
            perms,
            defaults,
            sources,
            nodes: Vec::new(),
            keys: Vec::new(),
            by_key: HashMap::new(),
            source_keys: HashMap::new(),
            intern: HashMap::new(),
            used: Vec::new(),
            notes: Vec::new(),
            merged: HashMap::new(),
            names,
        }
    }

    fn value(&self, perm: usize, name: &str) -> bool {
        lookup(&self.perms[perm].switches, name).or_else(|| lookup(self.defaults, name)).unwrap_or(false)
    }

    fn is_used(&self, name: &str) -> bool {
        self.used.iter().any(|u| u.eq_ignore_ascii_case(name))
    }

    fn run(mut self) -> Value {
        let mut pin_names: Vec<String> = Vec::new();
        for p in &self.perms {
            if let Some(pins) = p.graph["pins"].as_object() {
                for k in pins.keys() {
                    if !pin_names.contains(k) {
                        pin_names.push(k.clone());
                    }
                }
            }
        }
        let mut pins_out = Map::new();
        for pin in &pin_names {
            let items: Vec<(usize, Option<Link>)> =
                (0..self.perms.len()).map(|i| (i, self.perms[i].graph["pins"].get(pin.as_str()).and_then(Link::parse))).collect();
            if let Some(r) = self.merge(&items, pin) {
                pins_out.insert(pin.clone(), r.to_value());
            }
        }

        // Switches only ever seen one way are listed for the user.
        let one_way = self
            .defaults
            .iter()
            .filter(|(s, _)| {
                let vals: HashSet<bool> = (0..self.perms.len()).map(|p| self.value(p, s)).collect();
                vals.len() < 2
            })
            .count();
        let mut notes: Vec<String> = Vec::new();
        for p in &self.perms {
            for n in p.graph["notes"].as_array().into_iter().flatten() {
                if let Some(t) = n.as_str().filter(|t| !t.is_empty()) {
                    notes.push(t.to_string());
                }
            }
        }
        notes.extend(self.notes.iter().cloned());
        notes.push(format!(
            "static switches rebuilt from {} permutation(s) the game's instances compiled: {} switch node(s) placed",
            self.perms.len(),
            self.used.len()
        ));
        if one_way > 0 {
            notes.push(format!("{one_way} static switch(es) never set the other way by any instance; only their default branch is known"));
        }
        let mut seen = HashSet::new();
        notes.retain(|n| seen.insert(n.clone()));

        self.layout(&pins_out);
        let used: BTreeSet<String> = self.used.iter().cloned().collect();
        let first = &self.perms[0].graph;
        let permutations: Vec<Value> = self
            .perms
            .iter()
            .map(|p| {
                let sw: Map<String, Value> =
                    p.switches.iter().filter(|(k, _)| self.is_used(k)).map(|(k, v)| (k.clone(), json!(v))).collect();
                json!({ "source": p.source, "instances": p.instances, "switches": sw })
            })
            .collect();
        json!({
            "nodes": self.nodes.iter().cloned().map(Value::Object).collect::<Vec<_>>(),
            "pins": pins_out,
            "tangentSpaceNormal": first.get("tangentSpaceNormal").cloned().unwrap_or(json!(false)),
            "shader": first.get("shader").cloned().unwrap_or(Value::Null),
            "vertexFactories": first.get("vertexFactories").cloned().unwrap_or(json!([])),
            "notes": notes,
            "switches": used.into_iter().collect::<Vec<_>>(),
            "permutations": permutations,
        })
    }

    // -------------------------------------------------------------- keys

    /// A short id for a structural key built from ids, so keys stay small on shared subgraphs.
    fn intern(&mut self, key: String) -> String {
        let n = self.intern.len();
        self.intern.entry(key).or_insert_with(|| format!("k{n}")).clone()
    }

    fn source_key(&mut self, perm: usize, node: usize) -> String {
        if let Some(k) = self.source_keys.get(&(perm, node)) {
            return k.clone();
        }
        self.source_keys.insert((perm, node), "cycle".into()); // graphs are acyclic; guards against a bad one
        let Some(n) = self.sources[perm].get(node).cloned() else { return "missing".into() };
        let mut inputs = Vec::new();
        if let Some(Value::Object(ins)) = n.get("in") {
            let mut names: Vec<&String> = ins.keys().collect();
            names.sort();
            for name in names {
                let link = Link::parse(&ins[name]);
                inputs.push(format!("{name}:{}", self.ref_key(perm, link.as_ref())));
            }
        }
        let k = self.intern(format!("({}{{{}}})", shape(&n), inputs.join(",")));
        self.source_keys.insert((perm, node), k.clone());
        k
    }

    fn ref_key(&mut self, perm: usize, r: Option<&Link>) -> String {
        match r {
            None => "null".into(),
            Some(r) => self.source_key(perm, r.node) + &r.tail(),
        }
    }

    // -------------------------------------------------------------- merge

    /// A node in the merged graph, shared with an identical one already there.
    fn add(&mut self, node: Map<String, Value>, key: String) -> usize {
        if let Some(&at) = self.by_key.get(&key) {
            return at;
        }
        self.nodes.push(node);
        self.keys.push(key.clone());
        self.by_key.insert(key, self.nodes.len() - 1);
        self.nodes.len() - 1
    }

    /// A copy of one permutation's subtree.
    fn copy(&mut self, perm: usize, node: usize) -> usize {
        let key = self.source_key(perm, node);
        if let Some(&at) = self.by_key.get(&key) {
            return at;
        }
        let src = self.sources[perm].get(node).cloned().unwrap_or_default();
        let mut copy = strip(&src);
        if let Some(Value::Object(ins)) = src.get("in") {
            let mut inputs = Map::new();
            for (name, v) in ins {
                if let Some(r) = Link::parse(v) {
                    let at = self.copy(perm, r.node);
                    inputs.insert(name.clone(), Link { node: at, ..r }.to_value());
                }
            }
            copy.insert("in".into(), Value::Object(inputs));
        }
        self.add(copy, key)
    }

    fn copy_link(&mut self, perm: usize, r: &Option<Link>) -> Option<Link> {
        let r = r.as_ref()?;
        Some(Link { node: self.copy(perm, r.node), ..r.clone() })
    }

    fn merge(&mut self, items: &[(usize, Option<Link>)], pin: &str) -> Option<Link> {
        let keys: Vec<String> = items.iter().map(|(p, r)| self.ref_key(*p, r.as_ref())).collect();
        // The same values reached along another path: the same answer.
        let memo = format!("{pin}|{}", items.iter().zip(&keys).map(|((p, _), k)| format!("{p}:{k}")).collect::<Vec<_>>().join(","));
        if let Some(known) = self.merged.get(&memo) {
            return known.clone();
        }
        let result = self.merge_new(items, &keys, pin);
        self.merged.insert(memo, result.clone());
        result
    }

    fn merge_new(&mut self, items: &[(usize, Option<Link>)], keys: &[String], pin: &str) -> Option<Link> {
        if keys.iter().all(|k| *k == keys[0]) {
            let (perm, r) = &items[0];
            return self.copy_link(*perm, r);
        }

        // Same node, same output, different inputs: the node once, its inputs merged.
        if items.iter().all(|(_, r)| r.is_some()) {
            let heads: Vec<Map<String, Value>> =
                items.iter().map(|(p, r)| self.sources[*p].get(r.as_ref().unwrap().node).cloned().unwrap_or_default()).collect();
            let shapes: Vec<String> = heads.iter().map(shape).collect();
            let first = items[0].1.clone().unwrap();
            let same_out = items.iter().all(|(_, r)| r.as_ref().unwrap().tail() == first.tail());
            if same_out && shapes.iter().all(|s| *s == shapes[0]) {
                let mut node = strip(&heads[0]);
                let mut inputs = Map::new();
                let mut key_parts = Vec::new();
                if let Some(Value::Object(ins0)) = heads[0].get("in") {
                    let mut names: Vec<String> = ins0.keys().cloned().collect();
                    names.sort();
                    for name in names {
                        let sub: Vec<(usize, Option<Link>)> =
                            items.iter().zip(&heads).map(|((p, _), h)| (*p, h.get("in").and_then(|i| i.get(&name)).and_then(Link::parse))).collect();
                        let Some(merged) = self.merge(&sub, pin) else { continue };
                        key_parts.push(format!("{name}:{}{}", self.keys[merged.node], merged.tail()));
                        inputs.insert(name, merged.to_value());
                    }
                }
                node.insert("in".into(), Value::Object(inputs));
                let key = self.intern(format!("({}{{{}}})", shapes[0], key_parts.join(",")));
                let at = self.add(node, key);
                return Some(Link { node: at, ..first });
            }
        }

        // Different values: split on the switch that separates them best.
        let mut best: Option<String> = None;
        let mut best_score = usize::MAX;
        for name in self.names.clone() {
            let mut on = HashSet::new();
            let mut off = HashSet::new();
            let (mut n_on, mut n_off) = (0, 0);
            for ((p, _), k) in items.iter().zip(keys) {
                if self.value(*p, &name) {
                    on.insert(k);
                    n_on += 1;
                } else {
                    off.insert(k);
                    n_off += 1;
                }
            }
            if n_on == 0 || n_off == 0 {
                continue;
            }
            let score = on.len() + off.len();
            let better_tie = score == best_score && self.is_used(&name) && !best.as_deref().is_some_and(|b| self.is_used(b));
            if score < best_score || better_tie {
                best = Some(name);
                best_score = score;
            }
        }
        let Some(best) = best else {
            // Same switch values, different graphs: values the switches do not decide (static
            // component masks, a function's static bool inputs). The material's own wins.
            self.notes.push(
                "some permutations differ by something other than a static switch (component masks or static function inputs); the material's own version is kept there".into(),
            );
            let (perm, r) = items.iter().min_by_key(|(p, _)| *p).unwrap();
            return self.copy_link(*perm, r);
        };

        if !self.is_used(&best) {
            self.used.push(best.clone());
        }
        let on: Vec<_> = items.iter().filter(|(p, _)| self.value(*p, &best)).cloned().collect();
        let off: Vec<_> = items.iter().filter(|(p, _)| !self.value(*p, &best)).cloned().collect();
        let true_side = match self.merge(&on, pin) {
            Some(l) => l,
            None => self.pin_default(pin),
        };
        let false_side = match self.merge(&off, pin) {
            Some(l) => l,
            None => self.pin_default(pin),
        };
        let default = lookup(self.defaults, &best).unwrap_or(false);
        let key = format!(
            "(switch:{best}{{A:{}{},B:{}{}}})",
            self.keys[true_side.node],
            true_side.tail(),
            self.keys[false_side.node],
            false_side.tail()
        );
        let key = self.intern(key);
        let sw = json!({
            "class": "StaticSwitchParameter",
            "props": { "ParameterName": best, "DefaultValue": if default { "True" } else { "False" } },
            "in": { "A": true_side.to_value(), "B": false_side.to_value() },
        });
        let at = self.add(sw.as_object().unwrap().clone(), key);
        Some(Link { node: at, output: 0, mask: String::new() })
    }

    /// What an output pin reads when nothing feeds it, for a branch that leaves it empty.
    fn pin_default(&mut self, pin: &str) -> Link {
        let node = if pin == "Normal" {
            json!({ "class": "Constant3Vector", "props": { "Constant": "(R=0,G=0,B=1,A=1)" } })
        } else {
            let value = match pin {
                "Roughness" | "Specular" => "0.5",
                "Opacity" | "OpacityMask" | "AmbientOcclusion" => "1",
                _ => "0",
            };
            json!({ "class": "Constant", "props": { "R": value } })
        };
        let key = self.intern(node.to_string());
        let at = self.add(node.as_object().unwrap().clone(), key);
        Link { node: at, output: 0, mask: String::new() }
    }

    /// Columns by longest distance from an output, rows in order within a column.
    fn layout(&mut self, pins: &Map<String, Value>) {
        // Inputs are always added before the nodes that read them, so walking down the indices
        // visits every reader of a node before the node.
        let mut depth: HashMap<usize, i64> = HashMap::new();
        for p in pins.values() {
            if let Some(r) = Link::parse(p) {
                depth.insert(r.node, 1);
            }
        }
        for n in (0..self.nodes.len()).rev() {
            let Some(&d) = depth.get(&n) else { continue };
            let Some(Value::Object(ins)) = self.nodes[n].get("in") else { continue };
            for v in ins.values() {
                if let Some(r) = Link::parse(v) {
                    let e = depth.entry(r.node).or_insert(0);
                    if *e < d + 1 {
                        *e = d + 1;
                    }
                }
            }
        }
        let mut rows: HashMap<i64, i64> = HashMap::new();
        for i in 0..self.nodes.len() {
            let d = depth.get(&i).copied().unwrap_or(1);
            let row = rows.entry(d).or_insert(0);
            self.nodes[i].insert("pos".into(), json!([-320 * d, *row * 180]));
            *row += 1;
        }
    }
}

/// A node without its inputs: class, properties, texture, custom inputs and input names.
fn shape(n: &Map<String, Value>) -> String {
    let class = n.get("class").and_then(Value::as_str).unwrap_or_default();
    let props = match n.get("props") {
        Some(Value::Object(p)) => {
            let mut kv: Vec<(&String, &Value)> = p.iter().collect();
            kv.sort_by(|a, b| a.0.cmp(b.0));
            kv.iter().map(|(k, v)| format!("{k}={v}")).collect::<Vec<_>>().join(",")
        }
        _ => String::new(),
    };
    let texture = n.get("texture").map(|t| t.to_string()).unwrap_or_default();
    let custom = n.get("custom").map(|t| t.to_string()).unwrap_or_default();
    let ins = match n.get("in") {
        Some(Value::Object(i)) => {
            let mut k: Vec<&String> = i.keys().collect();
            k.sort();
            k.iter().map(|s| s.as_str()).collect::<Vec<_>>().join(",")
        }
        _ => String::new(),
    };
    [class, &props, &texture, &custom, &ins].join("|")
}

fn strip(src: &Map<String, Value>) -> Map<String, Value> {
    src.iter().filter(|(k, _)| *k != "in" && *k != "pos").map(|(k, v)| (k.clone(), v.clone())).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn constant(v: &str) -> Value {
        json!({ "class": "Constant", "props": { "R": v } })
    }

    #[test]
    fn places_a_switch_where_permutations_differ() {
        // BaseColor = Multiply(Constant, X) where X is 1 by default and 2 with the switch on.
        let a = json!({
            "nodes": [constant("1"), constant("3"), { "class": "Multiply", "in": { "A": [1, 0, ""], "B": [0, 0, ""] } }],
            "pins": { "BaseColor": [2, 0, ""], "Roughness": [1, 0, ""] },
        });
        let b = json!({
            "nodes": [constant("2"), constant("3"), { "class": "Multiply", "in": { "A": [1, 0, ""], "B": [0, 0, ""] } }],
            "pins": { "BaseColor": [2, 0, ""], "Roughness": [1, 0, ""] },
        });
        let defaults = vec![("UseTwo".to_string(), false), ("Other".to_string(), false)];
        let perms = vec![
            Permutation { switches: defaults.clone(), graph: a, source: "M".into(), instances: 1 },
            Permutation { switches: vec![("UseTwo".into(), true), ("Other".into(), false)], graph: b, source: "MI".into(), instances: 2 },
        ];
        let merged = merge(perms, &defaults);
        let nodes = merged["nodes"].as_array().unwrap();
        let switches: Vec<&Value> = nodes.iter().filter(|n| n["class"] == "StaticSwitchParameter").collect();
        assert_eq!(switches.len(), 1);
        assert_eq!(switches[0]["props"]["ParameterName"], "UseTwo");
        assert_eq!(merged["switches"], json!(["UseTwo"]));
        // The multiply is shared; only its B input is switched.
        let mul = nodes.iter().filter(|n| n["class"] == "Multiply").count();
        assert_eq!(mul, 1);
        let roughness = &nodes[merged["pins"]["Roughness"][0].as_u64().unwrap() as usize];
        assert_eq!(roughness["props"]["R"], "3");
        // Constant "3" is shared by the multiply and Roughness.
        assert_eq!(nodes.iter().filter(|n| n["props"]["R"] == "3").count(), 1);
        assert!(nodes.iter().all(|n| n.get("pos").is_some()));
    }
}
