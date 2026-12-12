// The recovered material logic as JSON, for Refraction to rebuild as material expressions.
//
// {
//   "shader": "TBasePassPS...",            the analyzed base-pass pixel shader
//   "gbuffer": true,
//   "pins": { "Base Color": 3, ... },     output pin -> node id
//   "nodes": [ { "op": "mul", "sat": false, "args": [ { "n": 1, "sw": "xyz", "neg": false, "abs": false, "name": "A" } ],
//                "k": [..], "src": { "kind": "Vector", "index": 2, "slot": -1, "ch": -1 }, "detail": "...", "cmap": [..], "lanes": [..] } ],
//   "vectors": [ expr ], "scalars": [ expr ], "textures2d": [ expr ], "cubes": [ expr ],
//   "collections": [ "guid" ]
// }
// A uniform expression is { "type", "op", "param", "default", "value", "texture", "swizzle", "numA", "args": { slot: expr } }.
// Nodes are listed so that every argument comes before the node using it.
using Newtonsoft.Json.Linq;

namespace PrismBridge.MaterialDecompiler;

public static class MaterialGraphJson
{
    public static JObject Build(FMaterialShaderMapLegacy map, PixelShaderWiring wiring)
    {
        var set = map.MaterialCompilationOutput.UniformExpressionSet;
        var ids = new Dictionary<PixelExpressionNode, int>(ReferenceEqualityComparer.Instance);
        var nodes = new JArray();

        int Visit(PixelExpressionNode node)
        {
            if (ids.TryGetValue(node, out var known)) return known;
            // Iterative post-order: shaders can chain thousands of instructions.
            var stack = new Stack<(PixelExpressionNode Node, bool Expanded)>();
            stack.Push((node, false));
            var onStack = new HashSet<PixelExpressionNode>(ReferenceEqualityComparer.Instance);
            while (stack.Count > 0)
            {
                var (n, expanded) = stack.Pop();
                if (ids.ContainsKey(n)) continue;
                if (!expanded)
                {
                    if (!onStack.Add(n)) continue; // a cycle (loop-carried value): leave the back edge out
                    stack.Push((n, true));
                    foreach (var a in n.Args)
                        if (a.Node is { } child && !ids.ContainsKey(child) && !onStack.Contains(child)) stack.Push((child, false));
                    continue;
                }
                var obj = new JObject { ["op"] = n.Op };
                if (n.Saturate) obj["sat"] = true;
                if (n.Args.Count > 0)
                {
                    var args = new JArray();
                    foreach (var a in n.Args)
                    {
                        var arg = new JObject { ["n"] = a.Node is { } c && ids.TryGetValue(c, out var cid) ? cid : -1 };
                        if (!string.IsNullOrEmpty(a.Swizzle)) arg["sw"] = a.Swizzle;
                        if (a.Negate) arg["neg"] = true;
                        if (a.Absolute) arg["abs"] = true;
                        if (!string.IsNullOrEmpty(a.Name)) arg["name"] = a.Name;
                        args.Add(arg);
                    }
                    obj["args"] = args;
                }
                if (n.Constants is { Length: > 0 }) obj["k"] = new JArray(n.Constants.Select(f => (JToken)f));
                if (n.Source is { } s)
                    obj["src"] = new JObject
                    {
                        ["kind"] = s.Kind switch
                        {
                            PixelValueKind.VectorExpression => "Vector",
                            PixelValueKind.ScalarExpression => "Scalar",
                            PixelValueKind.Texture => "Texture",
                            _ => "Uniform",
                        },
                        ["index"] = s.Index,
                        ["slot"] = s.TextureSlot,
                        ["ch"] = s.Channel,
                    };
                if (!string.IsNullOrEmpty(n.Detail)) obj["detail"] = n.Detail;
                if (n.ChannelMap is { Length: > 0 }) obj["cmap"] = new JArray(n.ChannelMap.Select(v => (JToken)v));
                if (n.Lanes is { Length: > 0 }) obj["lanes"] = new JArray(n.Lanes.Select(v => (JToken)v));
                ids[n] = nodes.Count;
                nodes.Add(obj);
                onStack.Remove(n);
            }
            return ids[node];
        }

        var pins = new JObject();
        foreach (var (pin, root) in wiring.PinExpressions)
            if (root is not null) pins[pin] = Visit(root);

        return new JObject
        {
            ["shader"] = wiring.ShaderTypeName,
            ["gbuffer"] = wiring.UsesGBuffer ?? false,
            ["platform"] = map.ShaderPlatform,
            ["description"] = map.DebugDescription,
            ["pins"] = pins,
            ["nodes"] = nodes,
            ["vectors"] = new JArray(set.UniformVectorExpressions.Select(Expr)),
            ["scalars"] = new JArray(set.UniformScalarExpressions.Select(Expr)),
            ["textures2d"] = new JArray(set.Uniform2DTextureExpressions.Select(Expr)),
            ["cubes"] = new JArray(set.UniformCubeTextureExpressions.Select(Expr)),
            ["volumes"] = new JArray(set.UniformVolumeTextureExpressions.Select(Expr)),
            ["collections"] = new JArray(set.ParameterCollections.Select(g => (JToken)g.ToString())),
        };
    }

    public static JObject Expr(FMaterialUniformExpressionLegacy e)
    {
        var o = new JObject { ["type"] = e.TypeName.Replace("FMaterialUniformExpression", "") };
        if (e.OpName is not null) o["op"] = e.OpName;
        if (e.ParameterName is not null) o["param"] = e.ParameterName;
        if (e.ScalarDefault is { } sd) o["default"] = sd;
        if (e.VectorDefault is { } vd) o["default"] = new JArray(vd.R, vd.G, vd.B, vd.A);
        if (e.ConstantValue is { } cv) o["value"] = new JArray(cv.R, cv.G, cv.B, cv.A);
        if (e.TextureIndex >= 0) o["texture"] = e.TextureIndex;
        if (e.Swizzle.Length > 0) o["swizzle"] = new JArray(e.Swizzle.Select(v => (JToken)v));
        if (e.NumComponentsA > 0) o["numA"] = e.NumComponentsA;
        foreach (var (k, v) in e.Values)
            if (k == "Property") o["property"] = v;
        if (e.Operands.Count > 0)
        {
            var args = new JObject();
            foreach (var (slot, child) in e.Operands) args[slot] = Expr(child);
            o["args"] = args;
        }
        return o;
    }
}
