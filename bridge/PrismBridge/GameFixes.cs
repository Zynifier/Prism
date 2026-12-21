// Game fixes: per-game layout switches, supplied by Prism's game plugins.
//
// The bridge itself never decides that a game is special. Prism finds the plugins that apply to
// the loaded profile (plugins/*.json), merges their "fixes" and passes them with the load
// request. Each fix is a general switch over how CUE4Parse reads a layout; no game, path or
// asset name appears here.
//
//   "fixes": {
//     "versionOptions":      { "<CUE4Parse option>": true|false },   // provider.Versions.Options
//     "customVersions":      [{ "guid": "...", "version": N }],      // unversioned packages
//     "mapStructTypes":      { "<map property>": { "key": "...", "value": "..." } },
//     "staticMeshUE53Layout": true,   // distance field vectors as doubles, no closing strip flags
//     "legacyClothSections":  true    // skeletal sections keep the pre-NewClothingSystem fields
//   }
//
// The two layout switches are thread-static fields IlFix adds to CUE4Parse; every request sets
// them from the loaded game's fixes before it reads anything.
using System.Reflection;
using CUE4Parse.UE4.Assets.Exports.SkeletalMesh;
using CUE4Parse.UE4.Assets.Exports.StaticMesh;
using CUE4Parse.UE4.Objects.Core.Misc;
using CUE4Parse.UE4.Objects.Core.Serialization;
using CUE4Parse.UE4.Versions;
using Newtonsoft.Json.Linq;

namespace PrismBridge;

internal sealed record GameFixes(bool StaticMeshUE53Layout, bool LegacyClothSections)
{
    public static readonly GameFixes None = new(false, false);

    /// Reads the fixes object and applies the ones that live in the provider's versions.
    public static GameFixes Apply(JObject? fixes, VersionContainer versions)
    {
        if (fixes is null) return None;

        if (fixes["versionOptions"] is JObject options)
            foreach (var (name, value) in options)
                if (value?.Type == JTokenType.Boolean) versions.Options[name] = (bool)value;

        if (fixes["mapStructTypes"] is JObject maps)
            foreach (var (name, value) in maps)
                if (value is JObject kv)
                    versions.MapStructTypes[name] = new KeyValuePair<string, string?>((string?)kv["key"] ?? "", (string?)kv["value"]);

        if (fixes["customVersions"] is JArray custom && custom.Count > 0)
        {
            var given = custom
                .Select(v => new FCustomVersion(new FGuid(((string?)v["guid"] ?? "").Replace("-", "")), (int?)v["version"] ?? 0))
                .ToList();
            var existing = versions.CustomVersions?.Versions ?? [];
            versions.CustomVersions = new FCustomVersionContainer(
                existing.Where(e => given.All(g => g.Key != e.Key)).Concat(given));
        }

        return new GameFixes((bool?)fixes["staticMeshUE53Layout"] ?? false, (bool?)fixes["legacyClothSections"] ?? false);
    }
}

public static unsafe partial class Bridge
{
    /// Switches IlFix adds; null when CUE4Parse was not patched (JIT builds).
    private static readonly FieldInfo? UE53LayoutSwitch =
        typeof(FSparseDistanceFieldMip).GetField("PrismUE53MeshLayout", BindingFlags.Public | BindingFlags.Static);
    private static readonly FieldInfo? LegacyClothSwitch =
        typeof(FSkelMeshSection).GetField("PrismLegacyClothSections", BindingFlags.Public | BindingFlags.Static);

    private static volatile GameFixes _fixes = GameFixes.None;

    /// Sets this thread's layout switches from the loaded game's fixes.
    private static void UseGameFixes()
    {
        var fixes = _fixes;
        UE53LayoutSwitch?.SetValue(null, fixes.StaticMeshUE53Layout);
        LegacyClothSwitch?.SetValue(null, fixes.LegacyClothSections);
    }

    /// The fixes object of a load request, applied to the provider's versions before it mounts.
    private static void ApplyGameFixes(JObject cfg, VersionContainer versions) =>
        _fixes = GameFixes.Apply(cfg["fixes"] as JObject, versions);

    /// Loads an export and collects the read failures CUE4Parse logs while reading it.
    private static T LoadWithFailures<T>(JObject req, out List<(string Type, string Name, bool InProperties, string Error)> heard) where T : CUE4Parse.UE4.Assets.Exports.UObject
    {
        FailureSink.EnsureInstalled();
        heard = [];
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        try { return LoadExport<T>(req); }
        finally { FailureSink.Current = previous; }
    }
}
