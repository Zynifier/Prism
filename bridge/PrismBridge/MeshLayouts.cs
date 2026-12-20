// Static mesh layouts CUE4Parse picks by engine version alone.
//
// Some UE 5.4 based games (Fortnite 27.x among them) write static mesh render data the UE 5.3
// way in places (distance field vectors as doubles, no closing strip flags); CUE4Parse reads
// it the UE 5.4 way, runs off the data and the mesh has no geometry. IlFix adds a per-thread
// switch for that layout; a mesh whose render data or materials fail to read is read again
// with the other layout, and the one that worked becomes the default for the session.
//
// Older builds differ the same way inside one engine version: Fortnite 1.7.2 (UE 4.16) leaves
// out the "LODs share static lighting" flag that stock 4.16 writes after the bounds. A mesh that
// fails is also read with that option flipped, and the flipped value is kept when it reads.
// Its skeletal meshes likewise write the pre-4.16 cloth fields of a section under the custom
// version that announces the new ones; IlFix adds a switch for that and the same retry applies.
using System.Reflection;
using CUE4Parse.UE4.Assets.Exports.SkeletalMesh;
using CUE4Parse.UE4.Assets.Exports.StaticMesh;
using CUE4Parse.UE4.Versions;
using Newtonsoft.Json.Linq;

namespace PrismBridge;

public static unsafe partial class Bridge
{
    /// The switch IlFix adds; null when CUE4Parse was not patched (JIT builds).
    private static readonly FieldInfo? DoubleVectorsSwitch =
        typeof(FSparseDistanceFieldMip).GetField("PrismUE53MeshLayout", BindingFlags.Public | BindingFlags.Static);

    /// The layout that last read a mesh of this game; reset when a game is loaded.
    private static volatile bool _ue53Layout;

    /// The legacy cloth section switch IlFix adds; null when CUE4Parse was not patched.
    private static readonly FieldInfo? LegacyClothSwitch =
        typeof(FSkelMeshSection).GetField("PrismLegacyClothSections", BindingFlags.Public | BindingFlags.Static);

    private static volatile bool _legacyCloth;

    private static void ResetMeshLayout()
    {
        _ue53Layout = false;
        _legacyCloth = false;
    }

    private static void UseMeshLayout(bool ue53)
    {
        DoubleVectorsSwitch?.SetValue(null, ue53);
        LegacyClothSwitch?.SetValue(null, _legacyCloth);
    }

    /// Loads a skeletal mesh with the session's section layout, then with the other one if its
    /// LOD models did not read; the one that worked becomes the session's.
    private static USkeletalMesh LoadSkeletalMesh(JObject req) => LoadSkeletalMesh(req, out _);

    private static USkeletalMesh LoadSkeletalMesh(JObject req, out List<(string Type, string Name, bool InProperties, string Error)> kept)
    {
        var mesh = LoadSkeletalMeshWith(req, _legacyCloth, out var heard);
        kept = heard;
        if (SkeletalReadWhole(mesh, heard) || LegacyClothSwitch is null || Provider.Versions.Game >= EGame.GAME_UE4_20) return mesh;
        var retry = LoadSkeletalMeshWith(req, !_legacyCloth, out var retryHeard);
        if (!SkeletalReadWhole(retry, retryHeard)) return mesh;
        _legacyCloth = !_legacyCloth;
        kept = retryHeard;
        return retry;
    }

    private static bool SkeletalReadWhole(USkeletalMesh mesh, List<(string Type, string Name, bool InProperties, string Error)> heard) =>
        mesh.LODModels is { Length: > 0 } && !heard.Any(h => h.Name == mesh.Name && !h.InProperties);

    private static USkeletalMesh LoadSkeletalMeshWith(JObject req, bool legacy, out List<(string Type, string Name, bool InProperties, string Error)> heard)
    {
        FailureSink.EnsureInstalled();
        PrismProvider.ForgetRequestPackages();
        heard = [];
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        LegacyClothSwitch?.SetValue(null, legacy);
        try { return LoadExport<USkeletalMesh>(req); }
        finally
        {
            FailureSink.Current = previous;
            LegacyClothSwitch?.SetValue(null, _legacyCloth);
        }
    }

    /// Loads a static mesh with the session's layout, then with the other one if the
    /// render data did not read. `heard` collects the read failures of the attempt kept.
    private static UStaticMesh LoadStaticMesh(JObject req, out List<(string Type, string Name, bool InProperties, string Error)> heard)
    {
        var layout = _ue53Layout;
        var mesh = LoadStaticMeshWith(req, layout, out heard);
        if (ReadWhole(mesh, heard)) return mesh;

        if (TryFlippedOption(req, "StaticMesh.HasLODsShareStaticLighting", layout, out var flipped, out var flippedHeard))
        {
            heard = flippedHeard;
            return flipped;
        }

        if (DoubleVectorsSwitch is null || Provider.Versions.Game < EGame.GAME_UE5_4) return mesh;
        var retry = LoadStaticMeshWith(req, !layout, out var retryHeard);
        if (!ReadWhole(retry, retryHeard)) return mesh;
        _ue53Layout = !layout;
        heard = retryHeard;
        return retry;
    }

    private static readonly object OptionLock = new();

    /// Reads the mesh again with a version option flipped; keeps the flip when the mesh reads whole.
    private static bool TryFlippedOption(JObject req, string option, bool layout, out UStaticMesh mesh,
        out List<(string Type, string Name, bool InProperties, string Error)> heard)
    {
        var options = Provider.Versions.Options;
        bool original;
        lock (OptionLock)
        {
            if (!options.TryGetValue(option, out original)) original = false;
            options[option] = !original;
        }
        mesh = LoadStaticMeshWith(req, layout, out heard);
        if (ReadWhole(mesh, heard)) return true;
        lock (OptionLock) options[option] = original;
        return false;
    }

    private static bool ReadWhole(UStaticMesh mesh, List<(string Type, string Name, bool InProperties, string Error)> heard) =>
        mesh.RenderData is not null && !heard.Any(h => h.Name == mesh.Name && !h.InProperties);

    private static UStaticMesh LoadStaticMeshWith(JObject req, bool ue53, out List<(string Type, string Name, bool InProperties, string Error)> heard)
    {
        FailureSink.EnsureInstalled();
        PrismProvider.ForgetRequestPackages();
        heard = [];
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        UseMeshLayout(ue53);
        try { return LoadExport<UStaticMesh>(req); }
        finally
        {
            FailureSink.Current = previous;
            UseMeshLayout(_ue53Layout);
        }
    }
}
