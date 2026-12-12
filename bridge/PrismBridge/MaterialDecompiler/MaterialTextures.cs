// The textures a cooked UE4 material's uniform texture expressions index into.
//
// A texture uniform expression stores only an index into the material's referenced textures. The
// engine built that list (UMaterial::RebuildExpressionTextureReferences) from the textures of the
// material's expressions in order, without repeats, then those of its material functions. Cooking
// keeps exactly the expressions that reference a texture, so the list can be rebuilt from them.
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Assets.Objects;
using CUE4Parse.UE4.Objects.UObject;

namespace PrismBridge.MaterialDecompiler;

public static class MaterialTextures
{
    /// <summary>Path names of the referenced textures, in index order.</summary>
    public static List<string> Referenced(UObject material)
    {
        var list = new List<string>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        // A material instance with its own shader map still indexes its parent's list.
        var root = material;
        for (var i = 0; i < 16 && !root.ExportType.Equals("Material", StringComparison.OrdinalIgnoreCase); i++)
        {
            if (!root.TryGetValue(out FPackageIndex parent, "Parent") || parent.IsNull || parent.Load<UObject>() is not { } p) break;
            root = p;
        }
        AddExpressions(root, "Expressions", list, seen, true);
        return list;
    }

    private static void AddExpressions(UObject owner, string property, List<string> list, HashSet<string> seen, bool expandCalls)
    {
        if (!owner.TryGetValue(out FPackageIndex[] expressions, property)) return;
        foreach (var index in expressions)
        {
            if (index.IsNull) continue;
            UObject? e;
            try { e = index.Load<UObject>(); }
            catch { continue; }
            if (e is null) continue;
            if (e.TryGetValue(out FPackageIndex texture, "Texture") && !texture.IsNull)
            {
                var path = MountPath(texture.ResolvedObject?.GetPathName() ?? texture.ToString());
                if (seen.Add(path)) list.Add(path);
            }
            else if (!e.TryGetValue(out FPackageIndex _, "Texture") && DefaultTexture(e.ExportType) is { } fallback && seen.Add(fallback))
                list.Add(fallback); // not saved: the class default
            // A function call adds its function's textures, then those of the functions it depends on, in place.
            if (expandCalls && FunctionOf(e) is { } called)
            {
                var functions = new List<UObject> { called };
                Dependents(called, functions, 0);
                foreach (var f in functions) AddExpressions(f, "FunctionExpressions", list, seen, false);
            }
        }
    }

    /// <summary>"Game/Content/X.Y" as the editor names it: "/Game/X.Y"; engine and plugin content likewise.</summary>
    public static string MountPath(string path)
    {
        if (path.StartsWith('/')) return path;
        var parts = path.Split('/');
        var content = Array.IndexOf(parts, "Content");
        if (content <= 0) return "/" + path;
        var rest = string.Join('/', parts.Skip(content + 1));
        if (parts[0].Equals("Engine", StringComparison.OrdinalIgnoreCase))
            return content == 1 ? "/Engine/" + rest : "/" + parts[content - 1] + "/" + rest; // engine plugins mount by name
        // Game root, or a game plugin (<Game>/Plugins/.../<Name>/Content).
        return (content == 1 ? "/Game/" : "/" + parts[content - 1] + "/") + rest;
    }

    /// <summary>The texture an expression class's constructor assigns, which cooking leaves unsaved.</summary>
    public static string? DefaultTexture(string expressionClass) => expressionClass switch
    {
        "MaterialExpressionTextureSampleParameter2D" or "MaterialExpressionTextureObjectParameter" or "MaterialExpressionTextureSampleParameterSubUV"
            or "MaterialExpressionTextureSampleParameter2DArray" => "/Engine/EngineResources/DefaultTexture.DefaultTexture",
        "MaterialExpressionTextureSampleParameterCube" => "/Engine/EngineResources/DefaultTextureCube.DefaultTextureCube",
        "MaterialExpressionTextureSampleParameterVolume" => "/Engine/EngineResources/DefaultVolumeTexture.DefaultVolumeTexture",
        _ => null,
    };

    /// <summary>Every material function the material calls, directly or through other functions.</summary>
    public static List<UObject> Functions(UObject material)
    {
        var into = new List<UObject>();
        if (!material.TryGetValue(out FPackageIndex[] expressions, "Expressions")) return into;
        foreach (var index in expressions)
        {
            if (index.IsNull) continue;
            UObject? e;
            try { e = index.Load<UObject>(); }
            catch { continue; }
            if (e is null || FunctionOf(e) is not { } called) continue;
            Dependents(called, into, 1);
            if (!into.Any(f => f.GetPathName() == called.GetPathName())) into.Add(called);
        }
        return into;
    }

    private static UObject? FunctionOf(UObject expression)
    {
        if (!expression.TryGetValue(out FPackageIndex fn, "MaterialFunction") || fn.IsNull) return null;
        try { return fn.Load<UObject>(); }
        catch { return null; }
    }

    /// <summary>UMaterialFunction::GetDependentFunctions: each called function's dependencies, then the function.</summary>
    private static void Dependents(UObject function, List<UObject> into, int depth)
    {
        if (depth > 32 || !function.TryGetValue(out FPackageIndex[] expressions, "FunctionExpressions")) return;
        foreach (var index in expressions)
        {
            if (index.IsNull) continue;
            UObject? e;
            try { e = index.Load<UObject>(); }
            catch { continue; }
            if (e is null || FunctionOf(e) is not { } called) continue;
            Dependents(called, into, depth + 1);
            if (!into.Any(f => f.GetPathName() == called.GetPathName())) into.Add(called);
        }
    }
}
