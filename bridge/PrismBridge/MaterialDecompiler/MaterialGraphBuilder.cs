// Turns a decompiled material (MaterialPixelShaderAnalyzer's per-pin DAG of DXBC instructions,
// plus the uniform expression trees behind the constant buffer reads) into a graph of Unreal
// material expressions Refraction can create one to one.
//
// Output:
// {
//   "nodes": [ { "class": "Multiply", "props": { "ConstB": "2" }, "in": { "A": [node, output, "mask"] },
//                "custom": ["A", "B"], "texture": { "index": k, "kind": "2D", "param": "Name", "sampler": "Normal" },
//                "pos": [x, y], "note": "..." } ],
//   "pins": { "BaseColor": [node, output, "mask"], ... },
//   "tangentSpaceNormal": true,
//   "notes": [ "..." ]
// }
// "class" drops the MaterialExpression prefix. Props are property text as the editor imports it.
// A "texture.index" is an index into the material's referenced textures (the order the engine
// lists them in: the texture expressions of the material, then of its functions).
//
// What the pixel shader computes includes the engine's own code around the material: GBuffer
// encoding of the normal, the tangent-to-world transform, normal map unpacking and the clamp on
// emissive. Those are recognized and taken off, so the pins get what the material itself fed
// them. Instructions with no expression of their own become Custom expressions with the same
// HLSL, so the result always compiles to the same math.
using System.Globalization;
using Newtonsoft.Json.Linq;

namespace PrismBridge.MaterialDecompiler;

public sealed class MaterialGraphBuilder
{
    private readonly FUniformExpressionSetLegacy _set;
    private readonly JArray _nodes = [];
    private readonly List<string> _notes = [];
    private readonly Dictionary<PixelExpressionNode, Val> _values = new(ReferenceEqualityComparer.Instance);
    private readonly Dictionary<string, int> _shared = new();
    private readonly Dictionary<int, int> _depth = new();
    private readonly Dictionary<string, Val> _byKey = new();
    private readonly Dictionary<int, float[]> _consts = new();

    /// <summary>An expression output, the channels taken from it and how many components that leaves.</summary>
    private readonly record struct Val(int Node, int Output, string Mask, int Width)
    {
        public JArray Link() => new(Node, Output, Mask);
    }

    /// <summary>How an expression's outputs are laid out: plain, or RGB on output 0 with R, G, B, A after it.</summary>
    private enum Outputs { Plain, Rgba5 }

    private readonly Dictionary<int, Outputs> _outputs = new();
    private readonly Dictionary<int, int> _widths = new();

    private MaterialGraphBuilder(FUniformExpressionSetLegacy set) => _set = set;

    public static JObject Build(FMaterialShaderMapLegacy map, PixelShaderWiring wiring)
    {
        var b = new MaterialGraphBuilder(map.MaterialCompilationOutput.UniformExpressionSet);
        return b.Run(wiring);
    }

    private static readonly Dictionary<string, string> PinProperty = new()
    {
        ["Base Color"] = "BaseColor", ["Metallic"] = "Metallic", ["Specular"] = "Specular", ["Roughness"] = "Roughness",
        ["Emissive Color"] = "EmissiveColor", ["Normal"] = "Normal", ["Opacity"] = "Opacity", ["Opacity Mask"] = "OpacityMask",
        ["Ambient Occlusion"] = "AmbientOcclusion", ["World Position Offset"] = "WorldPositionOffset",
        ["Subsurface Color"] = "SubsurfaceColor", ["Custom Data 0"] = "ClearCoat", ["Custom Data 1"] = "ClearCoatRoughness",
        ["Pixel Depth Offset"] = "PixelDepthOffset", ["Refraction"] = "Refraction",
    };

    /// <summary>Values a pin has when nothing is connected: a pin reading only that is left unconnected.</summary>
    private static readonly Dictionary<string, float> PinDefault = new()
    {
        ["Metallic"] = 0, ["Specular"] = 0.5f, ["Roughness"] = 0.5f, ["AmbientOcclusion"] = 1, ["EmissiveColor"] = 0,
        ["Opacity"] = 1, ["BaseColor"] = 0,
    };

    private JObject Run(PixelShaderWiring wiring)
    {
        var pins = new JObject();
        var tangentSpace = true;
        IndexUsers(wiring.PinExpressions.Values.Where(r => r is not null)!);
        foreach (var (pinName, root) in wiring.PinExpressions)
        {
            if (root is null || !PinProperty.TryGetValue(pinName, out var prop)) continue;
            var node = root;
            var comps = PinWidth(prop);
            try
            {
                switch (prop)
                {
                    case "Normal":
                        node = PeelNormal(node, out var tangent);
                        tangentSpace = tangent;
                        break;
                    case "EmissiveColor":
                        node = PeelMaxZero(node);
                        break;
                }
                if (IsDefault(node, prop)) continue;
                var v = ValueOf(node);
                // A pin that takes fewer channels than the value has gets the leading ones.
                if (v.Width > comps) v = Select(v, Enumerable.Range(0, comps).ToArray());
                v = Materialize(v);
                pins[prop] = v.Link();
                SetDepth(v.Node, 1);
            }
            catch (Exception e)
            {
                _notes.Add($"{pinName}: {e.Message}");
                if (Environment.GetEnvironmentVariable("PRISM_GRAPH_TRACE") != null) _notes.Add(e.StackTrace ?? "");
            }
        }
        Compact(pins);
        Layout();
        return new JObject
        {
            ["nodes"] = _nodes,
            ["pins"] = pins,
            ["tangentSpaceNormal"] = tangentSpace,
            ["shader"] = wiring.ShaderTypeName,
            ["notes"] = new JArray(_notes.Distinct().Select(n => (JToken)n)),
        };
    }

    private static int PinWidth(string prop) => prop switch
    {
        "BaseColor" or "EmissiveColor" or "Normal" or "WorldPositionOffset" or "SubsurfaceColor" => 3,
        _ => 1,
    };

    private static bool IsDefault(PixelExpressionNode node, string prop) =>
        node.Op == "imm" && PinDefault.TryGetValue(prop, out var d) && node.Constants is { Length: > 0 } k && k.All(v => Math.Abs(v - d) < 1e-6f);

    // ------------------------------------------------------------------ engine code around the pins

    /// <summary>An immediate argument whose lanes read for the first `width` destination lanes are all `v`.</summary>
    private static bool IsImm(PixelExpressionArg a, float v, int width = 1)
    {
        if (a.Node is not { Op: "imm", Constants: { Length: > 0 } k } || a.Negate) return false;
        var lanes = a.Swizzle.Length > 0 ? a.Swizzle.Select(Lane) : Enumerable.Range(0, Math.Min(width, k.Length));
        return lanes.All(l => Math.Abs(k[Math.Min(l, k.Length - 1)] - v) < 1e-5f);
    }

    private static PixelExpressionNode PeelMaxZero(PixelExpressionNode n)
    {
        if (n.Op == "max" && n.Args.Count == 2 && IsImm(n.Args[1], 0, 3) && n.Args[0].Swizzle.Length == 0) return n.Args[0].Node;
        return n;
    }

    /// <summary>The material's normal from the GBuffer value: EncodeNormal, normalize, tangent-to-world, normalize.</summary>
    private static PixelExpressionNode PeelNormal(PixelExpressionNode n, out bool tangentSpace)
    {
        tangentSpace = false;
        // GBufferA.xyz = N * 0.5 + 0.5
        if (n.Op == "mad" && n.Args.Count == 3 && IsImm(n.Args[1], 0.5f, 3) && IsImm(n.Args[2], 0.5f, 3) && n.Args[0].Swizzle.Length == 0)
            n = n.Args[0].Node;
        n = PeelNormalize(n);
        if (TryTangentFromWorld(n, out var tangent))
        {
            tangentSpace = true;
            return PeelNormalUnpack(PeelNormalize(tangent));
        }
        return n;
    }

    /// <summary>
    /// A normal map read: (xy * 2 - 1, sqrt(1 - dot(xy, xy))) over a texture sample is that texture
    /// sampled with the normal sampler, which unpacks the same way.
    /// </summary>
    private static PixelExpressionNode PeelNormalUnpack(PixelExpressionNode n)
    {
        if (n.Op != "append" || n.Args.Count != 3) return n;
        var x = n.Args[0];
        var y = n.Args[1];
        if (!ReferenceEquals(x.Node, y.Node) || x.Swizzle.Length > 0 && x.Swizzle != "x" || y.Swizzle.Length > 0 && y.Swizzle != "y") return n;
        var m = x.Node;
        if (m.Op != "mad" || m.Args.Count != 3 || !IsImm(m.Args[1], 2, 2) || !IsImm(m.Args[2], -1, 2) || m.Args[0].Node.Op != "sample") return n;
        if (m.Args[0].Swizzle.Length > 0 && !m.Args[0].Swizzle.StartsWith("xy", StringComparison.Ordinal) && !m.Args[0].Swizzle.StartsWith("rg", StringComparison.Ordinal)) return n;
        if (!OnlyReads(n.Args[2].Node, m, 0)) return n;
        return new PixelExpressionNode { Op = "normalsample", Args = { new PixelExpressionArg { Node = m.Args[0].Node } } };
    }

    private static bool OnlyReads(PixelExpressionNode n, PixelExpressionNode leaf, int depth)
    {
        if (ReferenceEquals(n, leaf)) return true;
        if (depth > 10) return false;
        if (n.Op == "imm") return true;
        return n.Args.Count > 0 && n.Args.All(a => OnlyReads(a.Node, leaf, depth + 1));
    }

    private static readonly System.Runtime.CompilerServices.ConditionalWeakTable<PixelExpressionNode, string> Keys = new();

    /// <summary>A key equal for nodes computing the same thing from the same leaves.</summary>
    private static string Key(PixelExpressionNode n, int depth = 0)
    {
        if (Keys.TryGetValue(n, out var k)) return k;
        if (depth > 64) return "#" + System.Runtime.CompilerServices.RuntimeHelpers.GetHashCode(n);
        var sb = new System.Text.StringBuilder();
        sb.Append(n.Op).Append(n.Saturate ? "!" : "").Append('(');
        if (n.Constants != null) sb.Append(string.Join(",", n.Constants.Select(F)));
        if (n.Source is { } src) sb.Append(src.ToString());
        if (n.Op is "input" or "opaque" or "sample") sb.Append(n.Detail);
        if (n.ChannelMap != null) sb.Append(string.Concat(n.ChannelMap));
        if (n.Lanes != null) sb.Append('@').Append(string.Concat(n.Lanes));
        foreach (var a in n.Args)
            sb.Append(a.Negate ? "-" : "").Append(a.Absolute ? "|" : "").Append(Key(a.Node, depth + 1)).Append('.').Append(a.Swizzle).Append(';');
        sb.Append(')');
        k = sb.ToString();
        if (k.Length > 4096) k = "h" + k.GetHashCode() + ":" + k.Length;
        Keys.AddOrUpdate(n, k);
        return k;
    }

    private static bool Same(PixelExpressionArg a, PixelExpressionArg b) =>
        a.Swizzle == b.Swizzle && a.Negate == b.Negate && a.Absolute == b.Absolute && (ReferenceEquals(a.Node, b.Node) || Key(a.Node) == Key(b.Node));

    /// <summary>x * rsqrt(dot(x, x)) is x: the editor normalizes the normal itself.</summary>
    private static PixelExpressionNode PeelNormalize(PixelExpressionNode n)
    {
        if (n.Op != "mul" || n.Args.Count != 2) return n;
        foreach (var (r, x) in new[] { (n.Args[0], n.Args[1]), (n.Args[1], n.Args[0]) })
        {
            if (r.Node.Op != "rsq" || r.Node.Args.Count != 1) continue;
            var dot = r.Node.Args[0].Node;
            if (dot.Op != "dp3" || dot.Args.Count != 2) continue;
            if (Same(dot.Args[0], x) && Same(dot.Args[1], x) && x.Swizzle.Length == 0)
                return x.Node;
        }
        return n;
    }

    /// <summary>
    /// The tangent-space vector T of a world normal written as T.x * TangentX + T.y * Binormal + T.z * Normal,
    /// where the basis comes from the interpolated tangent frame (TEXCOORD10 / TEXCOORD11).
    /// </summary>
    private static bool TryTangentFromWorld(PixelExpressionNode n, out PixelExpressionNode tangent)
    {
        tangent = n;
        var terms = new List<(PixelExpressionArg Scale, PixelExpressionArg Basis)>();
        void Products(PixelExpressionNode x, int depth)
        {
            if (depth > 8) return;
            if (x.Op == "mad" && x.Args.Count == 3)
            {
                terms.Add((x.Args[0], x.Args[1]));
                if (x.Args[2].Swizzle.Length == 0 && !x.Args[2].Negate) Products(x.Args[2].Node, depth + 1);
                else terms.Add((x.Args[2], x.Args[2]));
            }
            else if (x.Op == "mul" && x.Args.Count == 2) terms.Add((x.Args[0], x.Args[1]));
            else if (x.Op == "add" && x.Args.Count == 2)
            {
                Products(x.Args[0].Node, depth + 1);
                Products(x.Args[1].Node, depth + 1);
            }
        }
        Products(n, 0);
        if (terms.Count != 3) return false;
        PixelExpressionNode? t = null;
        var found = new HashSet<int>();
        foreach (var (a, b) in terms)
        {
            // One factor broadcasts one component of T, the other is a basis vector built from the tangent frame.
            foreach (var (s, basis) in new[] { (a, b), (b, a) })
            {
                if (s.Swizzle.Length < 1 || s.Swizzle.Distinct().Count() != 1 || !OnlyFrame(basis.Node, 0)) continue;
                if (t is not null && !ReferenceEquals(t, s.Node)) return false;
                t = s.Node;
                found.Add("xyzw".IndexOf(s.Swizzle[0]));
                break;
            }
        }
        if (t is null || found.Count != 3 || !found.SetEquals([0, 1, 2])) return false;
        tangent = t;
        return true;
    }

    private static bool OnlyFrame(PixelExpressionNode n, int depth)
    {
        if (depth > 12) return false;
        if (n.Op == "input") return n.Detail.StartsWith("TEXCOORD10", StringComparison.Ordinal) || n.Detail.StartsWith("TEXCOORD11", StringComparison.Ordinal);
        if (n.Op == "imm") return true;
        return n.Args.Count > 0 && n.Args.All(a => OnlyFrame(a.Node, depth + 1));
    }

    // ------------------------------------------------------------------ DAG values

    private static int Lane(char c) => c switch { 'x' or 'r' => 0, 'y' or 'g' => 1, 'z' or 'b' => 2, 'w' or 'a' => 3, _ => 0 };

    /// <summary>The lanes a node's value has, in order.</summary>
    private static int[] LanesOf(PixelExpressionNode n) => n.Lanes is { Length: > 0 } l ? l : n.Op switch
    {
        "imm" => Enumerable.Range(0, Math.Max(1, n.Constants?.Length ?? 1)).ToArray(),
        "dp2" or "dp3" or "dp4" or "mask" => [0],
        "cbrow" when n.Source is { Kind: PixelValueKind.ScalarExpression } => [0],
        "append" => Enumerable.Range(0, Math.Max(1, n.Args.Count)).ToArray(),
        _ => [0, 1, 2, 3],
    };

    /// <summary>The components of `n` an argument reads for destination lanes `dest`, as positions in n's value.</summary>
    private static int[] ArgComponents(PixelExpressionArg a, int[] dest)
    {
        var n = a.Node;
        int[] lanes;
        if (a.Swizzle.Length > 0)
        {
            lanes = a.Swizzle.Select(Lane).ToArray();
            if (lanes.Length < dest.Length) lanes = Enumerable.Range(0, dest.Length).Select(i => lanes[Math.Min(i, lanes.Length - 1)]).ToArray();
        }
        else lanes = dest;
        if (n.Op == "sample") return lanes; // channels of the texture
        var own = LanesOf(n);
        if (own.Length == 1) return lanes.Select(_ => 0).ToArray();
        return lanes.Select(l => Array.IndexOf(own, l) is var i && i >= 0 ? i : Math.Min(l, own.Length - 1)).ToArray();
    }

    private Val Arg(PixelExpressionArg a, int[] dest)
    {
        Val v;
        if (a.Node.Op == "sample") v = SampleChannels(a.Node, ArgComponents(a, dest));
        else if (a.Node.Op == "input") v = InputValue(a.Node, ArgComponents(a, dest));
        else
        {
            var whole = ValueOf(a.Node);
            var comps = ArgComponents(a, dest);
            v = whole.Width == 1 ? whole : Select(whole, comps);
        }
        if (a.Absolute) v = Op("Abs", ("Input", v));
        if (a.Negate) v = Op("Multiply", ("A", v), ("B", Constant([-1f])));
        return v;
    }

    private Val ValueOf(PixelExpressionNode n)
    {
        if (_values.TryGetValue(n, out var known)) return known;
        var key = Key(n);
        if (_byKey.TryGetValue(key, out known)) { _values[n] = known; return known; }
        var v = Convert(n);
        if (n.Saturate) v = Op("Saturate", ("Input", v));
        _values[n] = v;
        _byKey[key] = v;
        return v;
    }

    private Val Convert(PixelExpressionNode n)
    {
        var dest = LanesOf(n);
        Val A(int i) => Arg(n.Args[i], dest);
        Val D(int i, int width) => Arg(n.Args[i], Enumerable.Range(0, width).ToArray());
        switch (n.Op)
        {
            case "imm":
                return Constant(n.Constants ?? [0f]);
            case "input":
                return InputValue(n, dest);
            case "cbrow":
                return CbRow(n);
            case "sample":
                return SampleChannels(n, [0, 1, 2, 3]);
            case "normalsample":
            {
                var v = SampleChannels(n.Args[0].Node, [0, 1, 2]);
                if (SharedId("sample:" + Key(n.Args[0].Node)) is var id and >= 0 && _nodes[id]["texture"] is JObject texture)
                    texture["sampler"] = "Normal";
                return v;
            }
            case "append" when PeelNormalUnpack(n) is { Op: "normalsample" } unpacked:
                return ValueOf(unpacked);
            case "append":
            {
                var parts = n.Args.Select((a, i) => Arg(a, [Math.Min(i, 3)])).ToList();
                return Append(parts);
            }
            case "mask":
                return n.Args.Count > 0 ? Arg(n.Args[0], n.Args[0].Swizzle.Length > 0 ? n.Args[0].Swizzle.Select(Lane).ToArray() : [0]) : Constant([0f]);
            case "mov":
                return A(0);
            case "add": return Op("Add", ("A", A(0)), ("B", A(1)));
            case "mul": return Op("Multiply", ("A", A(0)), ("B", A(1)));
            case "div": return Op("Divide", ("A", A(0)), ("B", A(1)));
            case "mad": return Op("Add", ("A", Op("Multiply", ("A", A(0)), ("B", A(1)))), ("B", A(2)));
            case "min": return Op("Min", ("A", A(0)), ("B", A(1)));
            case "max": return Op("Max", ("A", A(0)), ("B", A(1)));
            case "dp2": return Op("DotProduct", ("A", D(0, 2)), ("B", D(1, 2)));
            case "dp3": return Op("DotProduct", ("A", D(0, 3)), ("B", D(1, 3)));
            case "dp4": return Op("DotProduct", ("A", D(0, 4)), ("B", D(1, 4)));
            case "sqrt": return Op("SquareRoot", ("Input", A(0)));
            case "rsq": return Op("Divide", ("A", Constant([1f])), ("B", Op("SquareRoot", ("Input", A(0)))));
            case "rcp": return Op("Divide", ("A", Constant([1f])), ("B", A(0)));
            case "frc": return Op("Frac", ("Input", A(0)));
            case "round_ni": return Op("Floor", ("Input", A(0)));
            case "round_pi": return Op("Ceil", ("Input", A(0)));
            case "round_z": return Op("Truncate", ("Input", A(0)));
            case "round_ne": return Op("Round", ("Input", A(0)));
            case "log": return Op("Logarithm2", ("X", A(0)));
            case "exp": return Op("Power", ("Base", Constant([2f])), ("Exponent", A(0)));
            case "deriv_rtx" or "deriv_rtx_coarse" or "deriv_rtx_fine": return Op("DDX", ("Value", A(0)));
            case "deriv_rty" or "deriv_rty_coarse" or "deriv_rty_fine": return Op("DDY", ("Value", A(0)));
            case "lt": return Custom("a < b", dest.Length, ("a", A(0)), ("b", A(1)));
            case "ge": return Custom("a >= b", dest.Length, ("a", A(0)), ("b", A(1)));
            case "eq": return Custom("a == b", dest.Length, ("a", A(0)), ("b", A(1)));
            case "ne": return Custom("a != b", dest.Length, ("a", A(0)), ("b", A(1)));
            case "and":
                // A comparison mask ANDed with a float constant selects that constant.
                if (n.Args.Count == 2 && n.Args[1].Node.Op == "imm") return Op("Multiply", ("A", A(0)), ("B", A(1)));
                if (n.Args.Count == 2 && n.Args[0].Node.Op == "imm") return Op("Multiply", ("A", A(1)), ("B", A(0)));
                return Custom("asfloat(asuint(a) & asuint(b))", dest.Length, ("a", A(0)), ("b", A(1)));
            case "movc":
                return Custom("c != 0 ? a : b", dest.Length, ("c", A(0)), ("a", A(1)), ("b", A(2)));
            case "itof" or "utof" or "ftoi" or "ftou":
                return Op("Truncate", ("Input", A(0)));
            case "sincos" or "sin":
                return Op("Sine", "Period", "6.283185", ("Input", A(0)));
            case "cos":
                return Op("Cosine", "Period", "6.283185", ("Input", A(0)));
            case "phi":
                if (n.Args.Count >= 3) return Custom("c != 0 ? a : b", dest.Length, ("c", A(0)), ("a", A(1)), ("b", A(2)));
                if (n.Args.Count >= 1) return A(0);
                break;
            case "discard":
                if (n.Args.Count >= 1) return A(0);
                break;
        }
        if (n.Args.Count > 0)
        {
            // Anything else: the instruction as HLSL over its arguments.
            var names = n.Args.Select((_, i) => ((char)('a' + i)).ToString()).ToArray();
            _notes.Add($"{n.Op} has no expression; a Custom expression computes it");
            return Custom($"{n.Op}({string.Join(", ", names)})", dest.Length, n.Args.Select((a, i) => (names[i], Arg(a, dest))).ToArray());
        }
        _notes.Add($"{n.Op} {n.Detail}: not recoverable, 0 used");
        return Constant([0f]);
    }

    // ------------------------------------------------------------------ leaves

    private Val InputValue(PixelExpressionNode n, int[] comps)
    {
        var semantic = n.Detail.Split(' ')[0];
        if (semantic.StartsWith("TEXCOORD", StringComparison.Ordinal) && int.TryParse(semantic[8..], out var slot))
        {
            switch (slot)
            {
                case <= 3:
                {
                    // Packed UVs: xy is channel 2k, zw channel 2k + 1.
                    Val Uv(int channel) => Shared($"uv{channel}", () => Node("TextureCoordinate", new JObject { ["CoordinateIndex"] = channel.ToString() }, 2));
                    if (comps.All(c => c < 2)) return Select(Uv(slot * 2), comps);
                    if (comps.All(c => c >= 2)) return Select(Uv(slot * 2 + 1), comps.Select(c => c - 2).ToArray());
                    return Append(comps.Select(c => Select(Uv(slot * 2 + c / 2), [c % 2])).ToList());
                }
                case 8: // PixelPosition: world position, clip w
                case 9: // PixelPositionExcludingWPO
                {
                    var world = Shared($"world{slot}", () => Node("WorldPosition",
                        slot == 9 ? new JObject { ["WorldPositionShaderOffset"] = "WPT_ExcludeAllShaderOffsets" } : null, 3));
                    if (comps.All(c => c < 3)) return Select(world, comps);
                    var depth = Shared("pixeldepth", () => Node("PixelDepth", null, 1));
                    return Append(comps.Select(c => c < 3 ? Select(world, [c]) : depth).ToList());
                }
                case 7:
                    // Translucent vertex fog (rgb added, a scales): none, so the pins get the material's own color.
                    return Constant(comps.Select(c => c == 3 ? 1f : 0f).ToArray());
                case 10:
                {
                    var t = Shared("tangent", () => Node("VertexTangentWS", null, 3));
                    return comps.All(c => c < 3) ? Select(t, comps) : Append(comps.Select(c => c < 3 ? Select(t, [c]) : Constant([1f])).ToList());
                }
                case 11:
                {
                    var t = Shared("normal", () => Node("VertexNormalWS", null, 3));
                    return comps.All(c => c < 3) ? Select(t, comps) : Append(comps.Select(c => c < 3 ? Select(t, [c]) : Constant([1f])).ToList());
                }
            }
        }
        if (semantic.StartsWith("PARTICLE_", StringComparison.Ordinal))
        {
            var name = semantic.TrimEnd('0', '1', '2', '3');
            Val Lanes(Func<int, Val> lane) => comps.Length == 1 ? lane(comps[0]) : Append(comps.Select(lane).ToList());
            switch (name)
            {
                case "PARTICLE_POSITION":
                    return Lanes(c => c < 3 ? Select(Shared("ppos", () => Node("ParticlePositionWS", null, 3)), [c]) : Shared("pradius", () => Node("ParticleRadius", null, 1)));
                case "PARTICLE_TIME":
                    return Lanes(c => c == 0 ? Shared("ptime", () => Node("ParticleRelativeTime", null, 1)) : Shared("prandom", () => Node("ParticleRandom", null, 1)));
                case "PARTICLE_VELOCITY":
                    return Lanes(c => c < 3 ? Select(Shared("pdir", () => Node("ParticleDirection", null, 3)), [c]) : Shared("pspeed", () => Node("ParticleSpeed", null, 1)));
                case "PARTICLE_SUBUVS":
                    return Select(Shared("psubuv", () => Custom("return float4(Parameters.Particle.SubUVCoords[0].xy, Parameters.Particle.SubUVCoords[1].xy);", 4)), comps);
                case "PARTICLE_LIGHTING_OFFSET":
                    return Select(Shared("plight", () => Custom("return float4(0, 0, 0, 0);", 4)), comps);
            }
        }
        if (semantic.StartsWith("COLOR", StringComparison.Ordinal))
            return RgbaSelect(Shared("vertexcolor", () => Node("VertexColor", null, 4, Outputs.Rgba5)), comps);
        if (semantic.Equals("SV_POSITION", StringComparison.OrdinalIgnoreCase) || semantic.StartsWith("SV_Position", StringComparison.Ordinal))
            return Select(Shared("svposition", () => Custom("Parameters.SvPosition", 4)), comps);
        if (semantic.StartsWith("SV_IsFrontFace", StringComparison.OrdinalIgnoreCase))
            return Shared("twosidedsign", () => Node("TwoSidedSign", null, 1));
        _notes.Add($"interpolant {n.Detail}: not recoverable, 0 used");
        return Constant(comps.Select(_ => 0f).ToArray());
    }

    private Val CbRow(PixelExpressionNode n)
    {
        if (n.Source is { Kind: PixelValueKind.VectorExpression } v && v.Index < _set.UniformVectorExpressions.Length)
            return Shared($"vec{v.Index}", () => Uniform(_set.UniformVectorExpressions[v.Index], 4));
        if (n.Source is { Kind: PixelValueKind.ScalarExpression } s && s.Index < _set.UniformScalarExpressions.Length)
            return Shared($"scalar{s.Index}", () => Uniform(_set.UniformScalarExpressions[s.Index], 1));
        if (System.Text.RegularExpressions.Regex.Match(n.Detail, @"(?:^|\s)cb0\[(\d+)\]") is { Success: true } m && ViewRow(int.Parse(m.Groups[1].Value)) is { } row)
            return row;
        _notes.Add($"engine constant {n.Detail}: not recoverable, 0 used");
        return Constant([0f, 0f, 0f, 0f]);
    }

    /// <summary>
    /// A row of UE 4.16's View uniform buffer (cb0 of the base pass pixel shader), as four lanes.
    /// Rows are from FViewUniformShaderParameters' member order, checked against how cooked
    /// shaders use them. Translated world space is taken as world space: PreViewTranslation is 0.
    /// </summary>
    private Val? ViewRow(int row)
    {
        string? Matrix(int r) => r switch
        {
            < 4 => $"View.TranslatedWorldToClip[{r}]",
            < 8 => null, // WorldToClip
            < 12 => $"View.TranslatedWorldToView[{r - 8}]",
            < 16 => $"View.ViewToTranslatedWorld[{r - 12}]",
            < 20 => $"View.TranslatedWorldToCameraView[{r - 16}]",
            < 24 => $"View.CameraViewToTranslatedWorld[{r - 20}]",
            < 28 => $"View.ViewToClip[{r - 24}]",
            < 32 => $"View.ViewToClipNoAA[{r - 28}]",
            < 36 => $"View.ClipToView[{r - 32}]",
            < 40 => $"View.ClipToTranslatedWorld[{r - 36}]",
            < 44 => $"View.SVPositionToTranslatedWorld[{r - 40}]",
            < 48 => null, // ScreenToWorld
            < 52 => $"View.ScreenToTranslatedWorld[{r - 48}]",
            _ => null,
        };
        Val Read(string member, int width = 4) => Shared("view:" + member, () => Custom($"return View.{member};", width));
        Val Pad(Val v) => v.Width >= 4 ? v : Append([v, Constant(Enumerable.Repeat(0f, 4 - v.Width).ToArray())]);
        Val Camera() => Pad(Shared("camera", () => Node("CameraPositionWS", null, 3)));
        if (Matrix(row) is { } matrix)
            return Shared("view:" + matrix, () => Custom($"return {matrix};", 4));
        switch (row)
        {
            case 52: return Pad(Read("ViewForward", 3));
            case 53: return Pad(Read("ViewUp", 3));
            case 54: return Pad(Read("ViewRight", 3));
            case 57: return Read("InvDeviceZToWorldZTransform");
            case 58: return Read("ScreenPositionScaleBias");
            case 59 or 60 or 61: return Camera(); // World, translated world camera origin, world view origin
            case 62: return Constant([0f, 0f, 0f, 0f]); // PreViewTranslation
            case 120: return Read("ViewRectMin");
            case 121: return Read("ViewSizeAndInvSize");
            case 122: return Read("BufferSizeAndInvSize");
            case 125 or 126 or 127: return Constant([0f, 0f, 0f, 1f]); // diffuse, specular, normal debug overrides: off
            case 128: return Constant([0f, 1f, 0f, 0f]); // roughness debug override: off
            case 131:
            {
                var time = Shared("time", () => Node("Time", null, 1));
                var real = Shared("realtime", () => Node("Time", new JObject { ["bIgnorePause"] = "True" }, 1));
                return Append([Constant([0f, 0f]), time, real]);
            }
            case 134:
                _notes.Add("cb0[134] read as the atmospheric sun light color");
                return Pad(Shared("sunColor", () => Node("AtmosphericLightColor", null, 3)));
            case 135:
                _notes.Add("cb0[135] read as the atmospheric sun light direction");
                return Pad(Shared("sunVector", () => Node("AtmosphericLightVector", null, 3)));
        }
        return null;
    }

    /// <summary>Texture channels of a sample. Sampler outputs are RGB on 0, then R, G, B, A.</summary>
    private Val SampleChannels(PixelExpressionNode n, int[] channels)
    {
        var map = n.ChannelMap is { Length: 4 } cm ? cm : [0, 1, 2, 3];
        var mapped = channels.Select(c => map[Math.Clamp(c, 0, 3)]).ToArray();
        if (n.Source is not { Kind: PixelValueKind.Texture } && SceneTexture(n) is { } scene)
            return Select(scene, mapped);
        var sample = Shared("sample:" + Key(n), () => MakeSample(n));
        return RgbaSelect(sample, mapped);
    }

    /// <summary>
    /// An engine texture read at a screen position: scene depth when what it reads goes through the
    /// device-Z-to-depth constants (cb0[57]), scene color otherwise. Read with the engine's own
    /// lookups so the shader's math after it stays as it was.
    /// </summary>
    private Val? SceneTexture(PixelExpressionNode n)
    {
        if (n.Args.Count == 0) return null;
        var key = "scene:" + Key(n);
        if (_shared.ContainsKey(key)) return new Val(_shared[key], 0, "", 4);
        var uv = Arg(n.Args[0], [0, 1]);
        var depth = FeedsDepthConversion(n);
        _notes.Add(depth ? "an engine texture read as scene depth" : "an engine texture read as scene color");
        return Shared(key, () => depth
            ? Custom("float D = LookupDeviceZ(UV); return float4(D, D, D, D);", 4, ("UV", uv))
            : Custom("return float4(DecodeSceneColorForMaterialNode(UV), 1);", 4, ("UV", uv)));
    }

    private bool FeedsDepthConversion(PixelExpressionNode sample)
    {
        var frontier = new List<PixelExpressionNode> { sample };
        var seen = new HashSet<PixelExpressionNode>(ReferenceEqualityComparer.Instance) { sample };
        for (var hop = 0; hop < 4 && frontier.Count > 0; hop++)
        {
            var next = new List<PixelExpressionNode>();
            foreach (var f in frontier)
                if (_users.TryGetValue(f, out var users))
                    foreach (var u in users)
                    {
                        if (u.Args.Any(a => a.Node is { Op: "cbrow" } c && c.Detail.Contains("cb0[57]"))) return true;
                        if (seen.Add(u)) next.Add(u);
                    }
            frontier = next;
        }
        return false;
    }

    private readonly Dictionary<PixelExpressionNode, List<PixelExpressionNode>> _users = new(ReferenceEqualityComparer.Instance);

    private void IndexUsers(IEnumerable<PixelExpressionNode> roots)
    {
        var stack = new Stack<PixelExpressionNode>(roots);
        var seen = new HashSet<PixelExpressionNode>(ReferenceEqualityComparer.Instance);
        while (stack.Count > 0)
        {
            var n = stack.Pop();
            if (!seen.Add(n)) continue;
            foreach (var a in n.Args)
            {
                if (!_users.TryGetValue(a.Node, out var list)) _users[a.Node] = list = [];
                list.Add(n);
                stack.Push(a.Node);
            }
        }
    }

    private Val MakeSample(PixelExpressionNode n)
    {
        var tex = new JObject();
        string cls = "TextureSample";
        if (n.Source is { Kind: PixelValueKind.Texture } src)
        {
            var list = src.TextureSlot switch
            {
                1 => _set.UniformCubeTextureExpressions,
                3 => _set.UniformVolumeTextureExpressions,
                _ => _set.Uniform2DTextureExpressions,
            };
            var kind = src.TextureSlot switch { 1 => "Cube", 3 => "Volume", _ => "2D" };
            tex["kind"] = kind;
            if (src.Index < list.Length)
            {
                var e = list[src.Index];
                tex["index"] = e.TextureIndex;
                if (e.ParameterName is { } p)
                {
                    tex["param"] = p;
                    cls = kind == "Cube" ? "TextureSampleParameterCube" : kind == "Volume" ? "TextureSampleParameterVolume" : "TextureSampleParameter2D";
                }
            }
        }
        else _notes.Add($"{n.Detail}: an engine texture; a default texture stands in");
        var id = AddNode(cls, null, 4, Outputs.Rgba5);
        _nodes[id]["texture"] = tex;
        if (n.Args.Count > 0)
        {
            var uv = n.Args[0];
            var coords = src2(n) == "Cube" || src2(n) == "Volume" ? 3 : 2;
            var v = Arg(uv, Enumerable.Range(0, coords).ToArray());
            // The default UV channel needs no wire.
            if (!(v.Node == SharedId("uv0") && v.Mask is "" or "rg"))
                Link(id, "Coordinates", v);
        }
        if (n.Detail is "sample_l" or "sample_b" or "sample_d") _notes.Add($"{n.Detail}: sampled with an explicit mip; the default mip is used");
        return new Val(id, 0, "", 4);

        static string src2(PixelExpressionNode n) => n.Source is { Kind: PixelValueKind.Texture, TextureSlot: 1 } ? "Cube" : n.Source is { TextureSlot: 3 } ? "Volume" : "2D";
    }

    // ------------------------------------------------------------------ uniform expressions

    private Val Uniform(FMaterialUniformExpressionLegacy e, int width)
    {
        Val X(string slot, int w) => e.Operands.FirstOrDefault(o => o.Key == slot).Value is { } child ? UniformCached(child, w) : Constant([0f]);
        switch (e.TypeName)
        {
            case "FMaterialUniformExpressionConstant":
            {
                var c = e.ConstantValue ?? new CUE4Parse.UE4.Objects.Core.Math.FLinearColor();
                float[] all = [c.R, c.G, c.B, c.A];
                return Constant(all.Take(Math.Clamp(width, 1, 4)).ToArray());
            }
            case "FMaterialUniformExpressionVectorParameter":
                return Shared($"vparam:{e.ParameterName}", () =>
                {
                    var d = e.VectorDefault ?? new CUE4Parse.UE4.Objects.Core.Math.FLinearColor();
                    var id = AddNode("VectorParameter", new JObject
                    {
                        ["ParameterName"] = e.ParameterName,
                        ["DefaultValue"] = $"(R={F(d.R)},G={F(d.G)},B={F(d.B)},A={F(d.A)})",
                    }, 4, Outputs.Rgba5);
                    return new Val(id, 0, "", 4);
                }) is var p && width >= 4 ? p : RgbaSelect(p, Enumerable.Range(0, Math.Max(1, width)).ToArray());
            case "FMaterialUniformExpressionScalarParameter":
                return Shared($"sparam:{e.ParameterName}", () => Node("ScalarParameter", new JObject
                {
                    ["ParameterName"] = e.ParameterName,
                    ["DefaultValue"] = F(e.ScalarDefault ?? 0),
                }, 1));
            case "FMaterialUniformExpressionTime":
                return Shared("time", () => Node("Time", null, 1));
            case "FMaterialUniformExpressionRealTime":
                return Shared("realtime", () => Node("Time", new JObject { ["bIgnorePause"] = "True" }, 1));
        }
        switch (e.OpName)
        {
            case "Add": return Op("Add", ("A", X("A", width)), ("B", X("B", width)));
            case "Sub": return Op("Subtract", ("A", X("A", width)), ("B", X("B", width)));
            case "Mul": return Op("Multiply", ("A", X("A", width)), ("B", X("B", width)));
            case "Div": return Op("Divide", ("A", X("A", width)), ("B", X("B", width)));
            case "Dot": return Op("DotProduct", ("A", X("A", width)), ("B", X("B", width)));
            case "Cross": return Op("CrossProduct", ("A", X("A", 3)), ("B", X("B", 3)));
            case "Sin": return Op("Sine", "Period", "6.283185", ("Input", X("X", width)));
            case "Cos": return Op("Cosine", "Period", "6.283185", ("Input", X("X", width)));
            case "Tan": return Op("Tangent", "Period", "6.283185", ("Input", X("X", width)));
            case "Asin": return Op("Arcsine", ("Input", X("X", width)));
            case "Acos": return Op("Arccosine", ("Input", X("X", width)));
            case "Atan": return Op("Arctangent", ("Input", X("X", width)));
            case "Atan2": return Op("Arctangent2", ("Y", X("X", width)), ("X", X("Y", width)));
            case "Sqrt": return Op("SquareRoot", ("Input", X("X", width)));
            case "Length": return Op("Length", ("Input", X("X", 4)));
            case "Log2": return Op("Logarithm2", ("X", X("X", width)));
            case "Log10": return Op("Logarithm10", ("X", X("X", width)));
            case "Periodic": case "Frac": return Op("Frac", ("Input", X("X", width)));
            case "Min": return Op("Min", ("A", X("A", width)), ("B", X("B", width)));
            case "Max": return Op("Max", ("A", X("A", width)), ("B", X("B", width)));
            case "Clamp": return Op("Clamp", ("Input", X("Input", width)), ("Min", X("Min", width)), ("Max", X("Max", width)));
            case "Saturate": return Op("Saturate", ("Input", X("Input", width)));
            case "Floor": return Op("Floor", ("Input", X("X", width)));
            case "Ceil": return Op("Ceil", ("Input", X("X", width)));
            case "Round": return Op("Round", ("Input", X("X", width)));
            case "Truncate": return Op("Truncate", ("Input", X("X", width)));
            case "Sign": return Op("Sign", ("Input", X("X", width)));
            case "Fmod": return Op("Fmod", ("A", X("A", width)), ("B", X("B", width)));
            case "Abs": return Op("Abs", ("Input", X("X", width)));
            case "Swizzle":
            {
                var x = X("X", 4);
                return e.Swizzle.Length == 0 ? x : Select(x, e.Swizzle.Select(c => Math.Min(c, x.Width - 1)).ToArray());
            }
            case "Append":
            {
                var a = X("A", Math.Max(1, e.NumComponentsA));
                if (a.Width > e.NumComponentsA && e.NumComponentsA > 0) a = Select(a, Enumerable.Range(0, e.NumComponentsA).ToArray());
                var b = X("B", Math.Max(1, width - e.NumComponentsA));
                return Append([a, b]);
            }
            case "TextureProperty":
                _notes.Add("texture size of a texture: a TextureProperty expression needs its texture object; 1 used");
                return Constant([1f, 1f]);
        }
        _notes.Add($"uniform {e.TypeName}: no expression, 0 used");
        return Constant([0f]);
    }

    private readonly Dictionary<FMaterialUniformExpressionLegacy, Val> _uniforms = new(ReferenceEqualityComparer.Instance);

    private Val UniformCached(FMaterialUniformExpressionLegacy e, int width)
    {
        if (_uniforms.TryGetValue(e, out var v)) return v;
        v = Uniform(e, width);
        _uniforms[e] = v;
        return v;
    }

    // ------------------------------------------------------------------ graph helpers

    private static string F(float f) => f.ToString("R", CultureInfo.InvariantCulture);

    private int AddNode(string cls, JObject? props, int width, Outputs outputs = Outputs.Plain)
    {
        var o = new JObject { ["class"] = cls };
        if (props is { Count: > 0 }) o["props"] = props;
        _nodes.Add(o);
        var id = _nodes.Count - 1;
        _widths[id] = width;
        _outputs[id] = outputs;
        return id;
    }

    private Val Node(string cls, JObject? props, int width, Outputs outputs = Outputs.Plain) => new(AddNode(cls, props, width, outputs), 0, "", width);

    private int SharedId(string key) => _shared.TryGetValue(key, out var id) ? id : -1;

    private Val Shared(string key, Func<Val> make)
    {
        if (_shared.TryGetValue(key, out var id)) return new Val(id, 0, "", _widths[id]);
        var v = make();
        // Only a plain whole output can be shared by node id.
        if (v.Output == 0 && v.Mask == "") _shared[key] = v.Node;
        return v;
    }

    private void Link(int node, string input, Val v)
    {
        v = Materialize(v);
        var inputs = (JObject?)_nodes[node]["in"] ?? new JObject();
        inputs[input] = v.Link();
        _nodes[node]["in"] = inputs;
    }

    private Val Op(string cls, params (string Input, Val Value)[] inputs) => Op(cls, null, null, inputs);

    private Val Op(string cls, string? prop, string? value, params (string Input, Val Value)[] inputs)
    {
        // x + 0, x * 1, x / 1 are x when x is at least as wide as the constant.
        if (inputs.Length == 2 && prop is null)
        {
            var (a, b) = (inputs[0].Value, inputs[1].Value);
            if (cls is "Add" or "Subtract" && IsConst(b, 0)) return a;
            if (cls == "Add" && IsConst(a, 0)) return b;
            if (cls is "Multiply" or "Divide" && IsConst(b, 1)) return a;
            if (cls == "Multiply" && IsConst(a, 1)) return b;
            if (ConstOf(a) is { } ka && ConstOf(b) is { } kb && Fold(cls, ka, kb) is { } folded) return Constant(folded);
        }
        // Arithmetic needs equal widths or a scalar: the instruction only kept the lanes the narrower side has.
        if (cls is "Add" or "Subtract" or "Multiply" or "Divide" or "Min" or "Max" or "DotProduct" or "Fmod" or "Clamp" or "CrossProduct")
        {
            var widths = inputs.Select(i => i.Value.Width).Where(w => w > 1).ToList();
            if (widths.Count > 0)
            {
                var narrow = cls == "CrossProduct" ? 3 : widths.Min();
                inputs = inputs.Select(i => i.Value.Width > narrow ? (i.Input, Select(i.Value, Enumerable.Range(0, narrow).ToArray())) : i).ToArray();
            }
        }
        if (inputs.Length == 1 && prop is null && ConstOf(inputs[0].Value) is { } k1 && Fold1(cls, k1) is { } f1) return Constant(f1);
        var width = cls switch
        {
            "DotProduct" or "Length" => 1,
            "CrossProduct" => 3,
            _ => inputs.Length == 0 ? 1 : inputs.Max(i => i.Value.Width),
        };
        var id = AddNode(cls, prop is null ? null : new JObject { [prop] = value }, width);
        foreach (var (name, v) in inputs) Link(id, name, v);
        return new Val(id, 0, "", width);
    }

    private Val Constant(float[] k)
    {
        var key = "k:" + string.Join(",", k.Select(F));
        var made = Shared(key, () => k.Length switch
        {
            1 => Node("Constant", new JObject { ["R"] = F(k[0]) }, 1),
            2 => Node("Constant2Vector", new JObject { ["R"] = F(k[0]), ["G"] = F(k[1]) }, 2),
            3 => Node("Constant3Vector", new JObject { ["Constant"] = $"(R={F(k[0])},G={F(k[1])},B={F(k[2])},A=0)" }, 3),
            _ => Node("Constant4Vector", new JObject { ["Constant"] = $"(R={F(k[0])},G={F(k[1])},B={F(k[2])},A={F(k[3])})" }, 4),
        });
        _consts[made.Node] = k;
        return made;
    }

    /// <summary>The value of a constant input, by channel, when it is one.</summary>
    private float[]? ConstOf(Val v)
    {
        if (!_consts.TryGetValue(v.Node, out var k) || v.Output != 0) return null;
        return v.Mask == "" ? k : v.Mask.Select(c => k[Math.Min(Channels.IndexOf(c), k.Length - 1)]).ToArray();
    }

    private bool IsConst(Val v, float x) => ConstOf(v) is { } k && k.All(c => Math.Abs(c - x) < 1e-7f);

    private static float[]? Fold(string cls, float[] a, float[] b)
    {
        var n = Math.Max(a.Length, b.Length);
        if (a.Length != n && a.Length != 1 || b.Length != n && b.Length != 1) return null;
        float A(int i) => a[a.Length == 1 ? 0 : i];
        float B(int i) => b[b.Length == 1 ? 0 : i];
        Func<float, float, float>? f = cls switch
        {
            "Add" => (x, y) => x + y, "Subtract" => (x, y) => x - y, "Multiply" => (x, y) => x * y,
            "Divide" => (x, y) => y == 0 ? float.NaN : x / y, "Min" => Math.Min, "Max" => Math.Max, _ => null,
        };
        if (f is null) return null;
        var r = Enumerable.Range(0, n).Select(i => f(A(i), B(i))).ToArray();
        return r.Any(float.IsNaN) ? null : r;
    }

    private static float[]? Fold1(string cls, float[] a) => cls switch
    {
        "Saturate" => a.Select(x => Math.Clamp(x, 0, 1)).ToArray(),
        "Abs" => a.Select(Math.Abs).ToArray(),
        "SquareRoot" when a.All(x => x >= 0) => a.Select(MathF.Sqrt).ToArray(),
        "Frac" => a.Select(x => x - MathF.Floor(x)).ToArray(),
        "Floor" => a.Select(MathF.Floor).ToArray(),
        _ => null,
    };

    private Val Custom(string code, int width, params (string Name, Val Value)[] inputs)
    {
        width = Math.Clamp(width, 1, 4);
        var type = width switch { 1 => "CMOT_Float1", 2 => "CMOT_Float2", 3 => "CMOT_Float3", _ => "CMOT_Float4" };
        var cast = width == 1 ? "float" : $"float{width}";
        var id = AddNode("Custom", new JObject
        {
            ["Code"] = code.StartsWith("return", StringComparison.Ordinal) ? code : $"return ({cast})({code});",
            ["OutputType"] = type,
            ["Description"] = code.Length > 40 ? code[..40] : code,
        }, width);
        _nodes[id]["custom"] = new JArray(inputs.Select(i => (JToken)i.Name));
        foreach (var (name, v) in inputs) Link(id, name, v);
        return new Val(id, 0, "", width);
    }

    private Val Append(List<Val> parts)
    {
        if (parts.Count == 0) return Constant([0f]);
        if (parts.Count == 1) return parts[0];
        var acc = parts[0];
        for (var i = 1; i < parts.Count; i++)
        {
            var id = AddNode("AppendVector", null, Math.Min(4, acc.Width + parts[i].Width));
            Link(id, "A", acc);
            Link(id, "B", parts[i]);
            acc = new Val(id, 0, "", _widths[id]);
        }
        return acc;
    }

    private static readonly string Channels = "rgba";

    /// <summary>Components `comps` (positions in v) of a value, by input masks where they are in order, else appended.</summary>
    private Val Select(Val v, int[] comps)
    {
        if (comps.Length == 0) return v;
        if (_outputs.TryGetValue(v.Node, out var kind) && kind == Outputs.Rgba5 && v.Output == 0 && v.Mask == "")
            return RgbaSelect(v, comps);
        if (v.Width == 1) return v;
        if (ConstOf(v) is { } k) return Constant(comps.Select(c => k[Math.Clamp(c, 0, k.Length - 1)]).ToArray());
        var baseChannels = v.Mask == "" ? Enumerable.Range(0, v.Width).ToArray() : v.Mask.Select(c => Channels.IndexOf(c)).ToArray();
        var picked = comps.Select(c => baseChannels[Math.Clamp(c, 0, baseChannels.Length - 1)]).ToArray();
        if (picked.Length == baseChannels.Length && picked.SequenceEqual(baseChannels)) return v;
        if (picked.Distinct().Count() == 1) return v with { Mask = Channels[picked[0]].ToString(), Width = 1 };
        if (IsIncreasing(picked)) return v with { Mask = string.Concat(picked.Select(c => Channels[c])), Width = picked.Length };
        return Append(picked.Select(c => v with { Mask = Channels[c].ToString(), Width = 1 }).ToList());
    }

    /// <summary>A whole four-channel node whose output 0 is only RGB, as RGB with A appended.</summary>
    private Val Materialize(Val v) =>
        v.Width == 4 && v.Output == 0 && v.Mask == "" && _outputs.TryGetValue(v.Node, out var o) && o == Outputs.Rgba5
            ? RgbaSelect(v, [0, 1, 2, 3])
            : v;

    /// <summary>Channels of a node with RGB on output 0 and R, G, B, A on outputs 1 to 4.</summary>
    private Val RgbaSelect(Val v, int[] channels)
    {
        if (channels.Length == 1) return new Val(v.Node, channels[0] + 1, "", 1);
        if (channels.All(c => c < 3) && IsIncreasing(channels))
        {
            if (channels.SequenceEqual([0, 1, 2])) return new Val(v.Node, 0, "", 3);
            return new Val(v.Node, 0, string.Concat(channels.Select(c => Channels[c])), channels.Length);
        }
        if (channels.SequenceEqual([0, 1, 2, 3]))
            return Append([new Val(v.Node, 0, "", 3), new Val(v.Node, 4, "", 1)]);
        return Append(channels.Select(c => new Val(v.Node, c + 1, "", 1)).ToList());
    }

    private static bool IsIncreasing(int[] a)
    {
        for (var i = 1; i < a.Length; i++) if (a[i] <= a[i - 1]) return false;
        return true;
    }

    // ------------------------------------------------------------------ layout

    private void SetDepth(int node, int depth)
    {
        var stack = new Stack<(int, int)>();
        stack.Push((node, depth));
        while (stack.Count > 0)
        {
            var (n, d) = stack.Pop();
            if (_depth.TryGetValue(n, out var known) && known >= d) continue;
            _depth[n] = d;
            if (d > 200) continue;
            if (_nodes[n]["in"] is JObject inputs)
                foreach (var (_, link) in inputs)
                    stack.Push(((int)link![0]!, d + 1));
        }
    }

    /// <summary>Drops expressions no pin reaches and renumbers the rest.</summary>
    private void Compact(JObject pins)
    {
        var live = new HashSet<int>();
        var stack = new Stack<int>(pins.Properties().Select(p => (int)p.Value[0]!));
        while (stack.Count > 0)
        {
            var n = stack.Pop();
            if (!live.Add(n)) continue;
            if (_nodes[n]["in"] is JObject inputs)
                foreach (var (_, link) in inputs) stack.Push((int)link![0]!);
        }
        var map = new Dictionary<int, int>();
        var kept = new JArray();
        var depth = new Dictionary<int, int>();
        for (var i = 0; i < _nodes.Count; i++)
        {
            if (!live.Contains(i)) continue;
            map[i] = kept.Count;
            if (_depth.TryGetValue(i, out var d)) depth[kept.Count] = d;
            kept.Add(_nodes[i]);
        }
        foreach (var n in kept)
            if (n["in"] is JObject inputs)
                foreach (var (_, link) in inputs) link![0] = map[(int)link[0]!];
        foreach (var p in pins.Properties()) p.Value[0] = map[(int)p.Value[0]!];
        _nodes.Clear();
        foreach (var n in kept) _nodes.Add(n);
        _depth.Clear();
        foreach (var (k, v) in depth) _depth[k] = v;
    }

    /// <summary>Columns by distance from the output, rows in order of creation within a column.</summary>
    private void Layout()
    {
        var rows = new Dictionary<int, int>();
        for (var i = 0; i < _nodes.Count; i++)
        {
            var d = _depth.TryGetValue(i, out var v) ? v : 1;
            var row = rows.TryGetValue(d, out var r) ? r : 0;
            rows[d] = row + 1;
            _nodes[i]["pos"] = new JArray(-320 * d, row * 180);
        }
    }
}
