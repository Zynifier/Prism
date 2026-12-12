// Folds decompiled permutations of one material (MaterialPermutations) into a single graph with
// StaticSwitchParameter nodes.
//
// Every permutation is a graph in MaterialGraphBuilder's format, built from the same root graph
// with different switch values. Starting at each output pin, the merger compares what the
// permutations feed it:
//   - all the same subtree: one shared copy;
//   - the same node with different inputs: the node once, each input merged in turn, so a switch
//     sits as close to what it changes as possible;
//   - different nodes: a StaticSwitchParameter on the switch that best separates them (fewest
//     distinct subtrees left on either side), each side merged again.
// So the merged graph, with any one permutation's switch values, computes that permutation's
// graph exactly. Values no instance used have no shader to read: such a branch repeats the
// other side, and the notes say which switches were only seen one way.

using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace PrismBridge.MaterialDecompiler;

public sealed class PermutationMerger
{
    private readonly List<MaterialPermutation> _perms;
    private readonly Dictionary<string, bool> _defaults;
    private readonly List<JObject> _nodes = [];
    private readonly List<string> _keys = [];
    private readonly Dictionary<string, int> _byKey = [];
    private readonly Dictionary<(int Perm, int Node), string> _sourceKeys = [];
    private readonly Dictionary<string, string> _intern = [];
    private readonly HashSet<string> _used = new(StringComparer.OrdinalIgnoreCase);
    private readonly List<string> _notes = [];

    private PermutationMerger(List<MaterialPermutation> perms, Dictionary<string, bool> defaults)
    {
        _perms = perms;
        _defaults = defaults;
    }

    /// <summary>One graph from the permutations; the first is the material's own (its defaults).</summary>
    public static JObject Merge(List<MaterialPermutation> perms, Dictionary<string, bool> defaults)
    {
        if (perms.Count == 1) return perms[0].Graph;
        return new PermutationMerger(perms, defaults).Run();
    }

    private JObject Run()
    {
        var pinNames = new List<string>();
        foreach (var p in _perms)
            if (p.Graph["pins"] is JObject pins)
                foreach (var prop in pins.Properties())
                    if (!pinNames.Contains(prop.Name)) pinNames.Add(prop.Name);

        var pinsOut = new JObject();
        foreach (var pin in pinNames)
        {
            var items = Enumerable.Range(0, _perms.Count).Select(i => (i, _perms[i].Graph["pins"]?[pin] as JArray)).ToList();
            if (Merge(items, pin) is { } r) pinsOut[pin] = r;
        }

        // Switches the instances used both ways but whose branches came out the same are not shown;
        // ones only ever seen one way are listed for the user.
        var oneWay = _defaults.Keys.Where(s => _perms.Select(p => Value(p, s)).Distinct().Count() < 2).ToList();
        var notes = new List<string>();
        foreach (var p in _perms)
            if (p.Graph["notes"] is JArray n) notes.AddRange(n.Select(t => (string?)t ?? "").Where(t => t.Length > 0));
        notes.AddRange(_notes);
        notes.Add($"static switches rebuilt from {_perms.Count} permutation(s) the game's instances compiled: {_used.Count} switch node(s) placed");
        if (oneWay.Count > 0) notes.Add($"{oneWay.Count} static switch(es) never set the other way by any instance; only their default branch is known");

        Layout(pinsOut);
        var first = _perms[0].Graph;
        return new JObject
        {
            ["nodes"] = new JArray(_nodes),
            ["pins"] = pinsOut,
            ["tangentSpaceNormal"] = first["tangentSpaceNormal"] ?? false,
            ["shader"] = first["shader"],
            ["notes"] = new JArray(notes.Distinct().Select(t => (JToken)t)),
            ["switches"] = new JArray(_used.OrderBy(s => s).Select(s => (JToken)s)),
            ["permutations"] = new JArray(_perms.Select(p => (JToken)new JObject
            {
                ["source"] = p.Source,
                ["instances"] = p.Instances,
                ["switches"] = new JObject(p.Switches.Where(kv => _used.Contains(kv.Key)).Select(kv => new JProperty(kv.Key, kv.Value))),
            })),
        };
    }

    /// <summary>
    /// Checks a merged graph: with each permutation's switch values, every pin must compute exactly
    /// what that permutation's own graph computes. Returns the pins that do not.
    /// </summary>
    public static List<string> Verify(List<MaterialPermutation> perms, JObject merged, Dictionary<string, bool> defaults)
    {
        var m = new PermutationMerger(perms, defaults);
        var nodes = (JArray)merged["nodes"]!;
        var bad = new List<string>();
        for (var i = 0; i < perms.Count; i++)
        {
            var memo = new Dictionary<int, string>();
            var perm = perms[i];
            string Node(int n)
            {
                if (memo.TryGetValue(n, out var k)) return k;
                var node = (JObject)nodes[n];
                var inputs = node["in"] is JObject ins
                    ? string.Join(",", ins.Properties().OrderBy(p => p.Name).Select(p => p.Name + ":" + Eval(p.Value as JArray)))
                    : "";
                return memo[n] = m.Intern("(" + Shape(node) + "{" + inputs + "})");
            }
            string Eval(JArray? r)
            {
                if (r is null) return "null";
                var node = (JObject)nodes[(int)r[0]];
                if ((string?)node["class"] == "StaticSwitchParameter" && (string?)node["props"]?["ParameterName"] is { } name)
                    return Eval(node["in"]?[m.Value(perm, name) ? "A" : "B"] as JArray);
                return Node((int)r[0]) + "#" + (int)r[1] + "#" + ((string?)r[2] ?? "");
            }
            if (perm.Graph["pins"] is not JObject pins) continue;
            foreach (var pin in pins.Properties())
                if (m.RefKey(i, pin.Value as JArray) != Eval(merged["pins"]?[pin.Name] as JArray))
                    bad.Add($"{perm.Source} {pin.Name}");
        }
        return bad;
    }

    private bool Value(MaterialPermutation p, string name) =>
        p.Switches.TryGetValue(name, out var v) ? v : _defaults.TryGetValue(name, out var d) && d;

    // ------------------------------------------------------------------ keys

    private static JArray? Nodes(MaterialPermutation p) => p.Graph["nodes"] as JArray;

    /// <summary>A node without its inputs: class, properties, texture, custom inputs.</summary>
    private static string Shape(JObject n) => string.Join("|",
        (string?)n["class"] ?? "",
        n["props"] is JObject props ? string.Join(",", props.Properties().OrderBy(p => p.Name).Select(p => p.Name + "=" + p.Value.ToString(Formatting.None))) : "",
        n["texture"]?.ToString(Formatting.None) ?? "",
        n["custom"]?.ToString(Formatting.None) ?? "",
        n["in"] is JObject ins ? string.Join(",", ins.Properties().Select(p => p.Name).OrderBy(x => x)) : "");

    /// <summary>A whole subtree of one permutation's graph.</summary>
    private string SourceKey(int perm, int node)
    {
        if (_sourceKeys.TryGetValue((perm, node), out var k)) return k;
        _sourceKeys[(perm, node)] = "cycle"; // graphs are acyclic; guards against a bad one
        var n = (JObject)Nodes(_perms[perm])![node];
        var inputs = n["in"] is JObject ins
            ? string.Join(",", ins.Properties().OrderBy(p => p.Name).Select(p => p.Name + ":" + RefKey(perm, p.Value as JArray)))
            : "";
        k = Intern("(" + Shape(n) + "{" + inputs + "})");
        _sourceKeys[(perm, node)] = k;
        return k;
    }

    /// <summary>A short id for a structural key built from ids, so keys stay small on shared subgraphs.</summary>
    private string Intern(string key)
    {
        if (!_intern.TryGetValue(key, out var id)) _intern[key] = id = "k" + _intern.Count;
        return id;
    }

    private string RefKey(int perm, JArray? r) =>
        r is null ? "null" : SourceKey(perm, (int)r[0]) + "#" + (int)r[1] + "#" + ((string?)r[2] ?? "");

    // ------------------------------------------------------------------ merge

    /// <summary>A node in the merged graph, shared with an identical one already there.</summary>
    private int Add(JObject node, string key)
    {
        if (_byKey.TryGetValue(key, out var at)) return at;
        _nodes.Add(node);
        _keys.Add(key);
        return _byKey[key] = _nodes.Count - 1;
    }

    private static JArray Ref(int node, JArray? like) =>
        new(node, like is null ? 0 : (int)like[1], like is null ? "" : (string?)like[2] ?? "");

    /// <summary>A copy of one permutation's subtree.</summary>
    private int Copy(int perm, int node)
    {
        var key = SourceKey(perm, node);
        if (_byKey.TryGetValue(key, out var at)) return at;
        var src = (JObject)Nodes(_perms[perm])![node];
        var copy = Strip(src);
        if (src["in"] is JObject ins)
        {
            var inputs = new JObject();
            foreach (var p in ins.Properties())
                if (p.Value is JArray r) inputs[p.Name] = Ref(Copy(perm, (int)r[0]), r);
            copy["in"] = inputs;
        }
        return Add(copy, key);
    }

    private static JObject Strip(JObject src)
    {
        var copy = new JObject();
        foreach (var p in src.Properties())
            if (p.Name is not ("in" or "pos")) copy[p.Name] = p.Value.DeepClone();
        return copy;
    }

    private readonly Dictionary<string, JArray?> _merged = [];

    private JArray? Merge(List<(int Perm, JArray? Ref)> items, string pin)
    {
        var keys = items.Select(i => RefKey(i.Perm, i.Ref)).ToList();
        // The same values reached along another path: the same answer.
        var memo = pin + "|" + string.Join(",", items.Select((it, k) => it.Perm + ":" + keys[k]));
        if (_merged.TryGetValue(memo, out var known)) return known?.DeepClone() as JArray;
        var result = MergeNew(items, keys, pin);
        _merged[memo] = result;
        return result?.DeepClone() as JArray;
    }

    private JArray? MergeNew(List<(int Perm, JArray? Ref)> items, List<string> keys, string pin)
    {
        if (keys.Distinct().Count() == 1)
        {
            var (perm, r) = items[0];
            return r is null ? null : Ref(Copy(perm, (int)r[0]), r);
        }

        // Same node, same output, different inputs: the node once, its inputs merged.
        if (items.All(i => i.Ref is not null))
        {
            var heads = items.Select(i => (JObject)Nodes(_perms[i.Perm])![(int)i.Ref![0]]).ToList();
            var shapes = heads.Select(Shape).ToList();
            var outs = items.Select(i => (int)i.Ref![1] + "#" + ((string?)i.Ref![2] ?? "")).ToList();
            if (shapes.Distinct().Count() == 1 && outs.Distinct().Count() == 1)
            {
                var node = Strip(heads[0]);
                var inputs = new JObject();
                var keyParts = new List<string>();
                if (heads[0]["in"] is JObject ins0)
                    foreach (var name in ins0.Properties().Select(p => p.Name).OrderBy(x => x))
                    {
                        var sub = items.Select((it, k) => (it.Perm, heads[k]["in"]?[name] as JArray)).ToList();
                        var merged = Merge(sub, pin);
                        if (merged is null) continue;
                        inputs[name] = merged;
                        keyParts.Add(name + ":" + _keys[(int)merged[0]] + "#" + (int)merged[1] + "#" + (string?)merged[2]);
                    }
                node["in"] = inputs;
                var at = Add(node, Intern("(" + shapes[0] + "{" + string.Join(",", keyParts) + "})"));
                return Ref(at, items[0].Ref);
            }
        }

        // Different values: split on the switch that separates them best.
        string? best = null;
        var bestScore = int.MaxValue;
        foreach (var name in _defaults.Keys.Concat(_perms.SelectMany(p => p.Switches.Keys)).Distinct(StringComparer.OrdinalIgnoreCase))
        {
            var on = items.Select((it, k) => (it, k)).Where(x => Value(_perms[x.it.Perm], name)).Select(x => keys[x.k]).ToList();
            var off = items.Select((it, k) => (it, k)).Where(x => !Value(_perms[x.it.Perm], name)).Select(x => keys[x.k]).ToList();
            if (on.Count == 0 || off.Count == 0) continue;
            var score = on.Distinct().Count() + off.Distinct().Count();
            if (score < bestScore || (score == bestScore && _used.Contains(name) && !_used.Contains(best!)))
            {
                best = name;
                bestScore = score;
            }
        }
        if (best is null)
        {
            // Same switch values, different graphs: values the switches do not decide (static
            // component masks, a function's static bool inputs). The material's own wins.
            _notes.Add("some permutations differ by something other than a static switch (component masks or static function inputs); the material's own version is kept there");
            var (perm, r) = items.OrderBy(i => i.Perm).First();
            return r is null ? null : Ref(Copy(perm, (int)r[0]), r);
        }

        _used.Add(best);
        var trueSide = Merge(items.Where(i => Value(_perms[i.Perm], best)).ToList(), pin) ?? PinDefault(pin);
        var falseSide = Merge(items.Where(i => !Value(_perms[i.Perm], best)).ToList(), pin) ?? PinDefault(pin);
        var sw = new JObject
        {
            ["class"] = "StaticSwitchParameter",
            ["props"] = new JObject
            {
                ["ParameterName"] = best,
                ["DefaultValue"] = _defaults.TryGetValue(best, out var d) && d ? "True" : "False",
            },
            ["in"] = new JObject { ["A"] = trueSide, ["B"] = falseSide },
        };
        var key = Intern($"(switch:{best}{{A:{_keys[(int)trueSide[0]]}#{trueSide[1]}#{trueSide[2]},B:{_keys[(int)falseSide[0]]}#{falseSide[1]}#{falseSide[2]}}})");
        return new JArray(Add(sw, key), 0, "");
    }

    /// <summary>What an output pin reads when nothing feeds it, for a branch that leaves it empty.</summary>
    private JArray PinDefault(string pin)
    {
        JObject node;
        if (pin == "Normal")
            node = new JObject { ["class"] = "Constant3Vector", ["props"] = new JObject { ["Constant"] = "(R=0,G=0,B=1,A=1)" } };
        else
        {
            var value = pin switch
            {
                "Roughness" or "Specular" => "0.5",
                "Opacity" or "OpacityMask" or "AmbientOcclusion" => "1",
                _ => "0",
            };
            node = new JObject { ["class"] = "Constant", ["props"] = new JObject { ["R"] = value } };
        }
        return new JArray(Add(node, Intern(node.ToString(Formatting.None))), 0, "");
    }

    /// <summary>Columns by longest distance from an output, rows in order within a column.</summary>
    private void Layout(JObject pins)
    {
        // Inputs are always added before the nodes that read them, so walking down the indices
        // visits every reader of a node before the node.
        var depth = new Dictionary<int, int>();
        foreach (var p in pins.Properties())
            if (p.Value is JArray r) depth[(int)r[0]] = 1;
        for (var n = _nodes.Count - 1; n >= 0; n--)
        {
            if (!depth.TryGetValue(n, out var d) || _nodes[n]["in"] is not JObject ins) continue;
            foreach (var p in ins.Properties())
                if (p.Value is JArray r && (!depth.TryGetValue((int)r[0], out var have) || have < d + 1)) depth[(int)r[0]] = d + 1;
        }
        var rows = new Dictionary<int, int>();
        for (var i = 0; i < _nodes.Count; i++)
        {
            var d = depth.TryGetValue(i, out var v) ? v : 1;
            var row = rows.TryGetValue(d, out var rr) ? rr : 0;
            rows[d] = row + 1;
            _nodes[i]["pos"] = new JArray(-320 * d, row * 180);
        }
    }
}
