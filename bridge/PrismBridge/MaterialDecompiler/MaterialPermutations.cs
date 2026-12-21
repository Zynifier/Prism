// Static switch logic from the permutations a game shipped.
//
// A static switch is resolved when a material compiles: a cooked material's shader map is its
// graph with every switch at its default, and a material instance that overrides a switch gets
// its own shader map, compiled from the same root graph with the other branch taken (UE4 cooks it
// into the instance's package, named after the root material). So each distinct set of switch
// values the game uses is one decompilable graph, and where two of them differ is exactly what
// the switches choose between.
//
// Gather finds the instances of a root material through the asset registry's referencers,
// works out each one's switch values (root defaults, then the overrides down its parent chain)
// and sends the packages that hold one shader map per distinct set to Prism, which decompiles
// them and folds the graphs into one with StaticSwitchParameter nodes where they diverge
// (app/src/material/merger.rs).

using CUE4Parse.FileProvider;
using CUE4Parse.UE4.AssetRegistry;
using CUE4Parse.UE4.Assets;
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Assets.Exports.Material;
using CUE4Parse.UE4.Objects.UObject;
using Newtonsoft.Json.Linq;

namespace PrismBridge.MaterialDecompiler;

public static class MaterialPermutations
{
    /// <summary>At most this many distinct permutations are decompiled per material.</summary>
    public const int MaxPermutations = 256;

    private static readonly object RegistryLock = new();
    private static AbstractFileProvider? _registryOwner;
    private static Dictionary<string, List<string>>? _referencers;
    private static Dictionary<string, string>? _classes;

    /// <summary>
    /// Switch names and defaults, from the switch nodes the cook kept: the material's own, then
    /// those of the functions it calls (a function's switch is a parameter of the material too).
    /// </summary>
    public static Dictionary<string, bool> Defaults(UObject material)
    {
        var defaults = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);
        void Add(UObject expression)
        {
            if (!expression.ExportType.Contains("StaticSwitchParameter", StringComparison.Ordinal)) return;
            if (!expression.TryGetValue(out FName name, "ParameterName") || name.IsNone) return;
            defaults.TryAdd(name.Text, expression.GetOrDefault("DefaultValue", false));
        }
        if (material.Owner is { } package)
            foreach (var export in package.GetExports()) Add(export);
        foreach (var function in MaterialTextures.Functions(material))
        {
            if (!function.TryGetValue(out FPackageIndex[] expressions, "FunctionExpressions")) continue;
            foreach (var index in expressions)
            {
                if (index.IsNull) continue;
                try { if (index.Load<UObject>() is { } e) Add(e); }
                catch { }
            }
        }
        return defaults;
    }

    /// <summary>
    /// Every material instance whose parent chain ends at the root material, with its switch
    /// values; the root itself first. Instances with the same values share one entry.
    /// </summary>
    public static List<(Dictionary<string, bool> Switches, List<UMaterialInstance> Instances)> Instances(
        AbstractFileProvider provider, UObject root, Dictionary<string, bool> defaults, List<string> log)
    {
        var groups = new Dictionary<string, (Dictionary<string, bool>, List<UMaterialInstance>)>();
        string Key(Dictionary<string, bool> s) => string.Join(";", s.OrderBy(p => p.Key, StringComparer.OrdinalIgnoreCase).Select(p => p.Key + "=" + (p.Value ? 1 : 0)));
        groups[Key(defaults)] = (new Dictionary<string, bool>(defaults, StringComparer.OrdinalIgnoreCase), []);

        var rootName = MaterialTextures.MountPath(root.Owner?.Name ?? "");
        var (referencers, classes) = Registry(provider, log);
        if (referencers is null) return groups.Values.ToList();

        // Breadth first from the root, one level of referencers at a time. Each level's instance
        // packages load in parallel; they are then taken in registry order, so the groups and
        // their instance lists come out the same on every run.
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { rootName };
        var level = new List<string> { rootName };
        var errors = new System.Collections.Concurrent.ConcurrentQueue<string>();
        while (level.Count > 0)
        {
            var candidates = new List<string>();
            foreach (var parent in level)
            {
                if (!referencers.TryGetValue(parent, out var refs)) continue;
                foreach (var r in refs)
                    if (seen.Add(r) && classes!.TryGetValue(r, out var cls) && cls.StartsWith("MaterialInstance", StringComparison.Ordinal))
                        candidates.Add(r);
            }
            var loaded = new (UMaterialInstance Mi, List<UMaterialInstance> Chain)?[candidates.Count];
            Parallel.For(0, candidates.Count, new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, Environment.ProcessorCount / 2) }, i =>
            {
                try
                {
                    if (provider.LoadPackage(candidates[i]).GetExports().OfType<UMaterialInstance>().FirstOrDefault() is not { } mi) return;
                    // The chain from this instance up to the root; one that ends elsewhere is not ours.
                    var chain = new List<UMaterialInstance>();
                    UObject? at = mi;
                    for (var guard = 0; at is UMaterialInstance step && guard < 32; guard++)
                    {
                        chain.Add(step);
                        at = step.Parent?.Load();
                    }
                    if (at is null || !string.Equals(at.GetPathName(), root.GetPathName(), StringComparison.OrdinalIgnoreCase)) return;
                    loaded[i] = (mi, chain);
                }
                catch (Exception e) { errors.Enqueue($"{candidates[i]}: {e.Message}"); }
            });
            level = [];
            for (var i = 0; i < candidates.Count; i++)
            {
                if (loaded[i] is not var (mi, chain)) continue;
                level.Add(candidates[i]); // instances of this instance come next
                var values = new Dictionary<string, bool>(defaults, StringComparer.OrdinalIgnoreCase);
                for (var c = chain.Count - 1; c >= 0; c--)
                {
                    if (chain[c].StaticParameters?.StaticSwitchParameters is not { } switches) continue;
                    foreach (var sw in switches)
                    {
                        var name = sw.ParameterInfo?.Name.Text ?? sw.Name;
                        // Instances keep overrides of switches their parent no longer has; the engine ignores those.
                        if (sw.bOverride && !string.IsNullOrEmpty(name) && defaults.ContainsKey(name)) values[name] = sw.Value;
                    }
                }
                var key = Key(values);
                if (!groups.TryGetValue(key, out var group)) groups[key] = group = (values, []);
                group.Item2.Add(mi);
            }
        }
        log.AddRange(errors.Take(10));
        return groups.Values.ToList();
    }

    /// <summary>A package's header (.uasset, or .umap) and .uexp as one buffer, and its name map.</summary>
    public static (byte[] Bytes, string[] Names)? PackageBytes(AbstractFileProvider provider, string packagePath, string extension = ".uasset")
    {
        var path = packagePath.EndsWith(extension, StringComparison.OrdinalIgnoreCase) ? packagePath[..^extension.Length] : packagePath;
        if (!provider.TryGetGameFile(path + extension, out var head)) return null;
        if (provider.LoadPackage(head) is not Package package) return null;
        var a = head.Read();
        var b = provider.TryGetGameFile(path + ".uexp", out var uexp) ? uexp.Read() : [];
        var all = new byte[a.Length + b.Length];
        a.CopyTo(all, 0);
        b.CopyTo(all, a.Length);
        return (all, package.NameMap.Select(n => n.Name).ToArray());
    }

    /// <summary>Candidate instance packages sent per switch set; the first that decompiles is used.</summary>
    public const int CandidatesPerGroup = 2;

    /// <summary>
    /// The static switch data Prism merges permutations from: `{ defaults, source, defaultInstances,
    /// differing, groups: [{ switches, instances, candidates: [{ source, bytes, names }] }] }`.
    /// Null when the material has no switches. `write` stores bytes in the frame blob and returns
    /// their offset.
    /// </summary>
    public static JObject? Sources(AbstractFileProvider provider, UObject material, Func<byte[], int> write, List<string> log)
    {
        var defaults = Defaults(material);
        if (defaults.Count == 0) return null;
        var clock = System.Diagnostics.Stopwatch.StartNew();
        var groups = Instances(provider, material, defaults, log);
        var gathered = clock.ElapsedMilliseconds;
        var defaultInstances = 0;
        var differing = 0;
        var outGroups = new JArray();
        foreach (var (switches, instances) in groups)
        {
            if (instances.Count == 0 || switches.All(kv => defaults.TryGetValue(kv.Key, out var d) && d == kv.Value))
            {
                defaultInstances += instances.Count;
                continue;
            }
            differing++;
            if (outGroups.Count >= MaxPermutations - 1) continue;
            var candidates = new JArray();
            // Only instances that override a static parameter carry their own shader map.
            foreach (var mi in instances.Where(i => i.GetOrDefault("bHasStaticPermutationResource", false)))
            {
                if (mi.Owner?.Name is not { } path || PackageBytes(provider, path) is not { } pkg) continue;
                candidates.Add(new JObject
                {
                    ["source"] = mi.GetPathName(),
                    ["bytes"] = new JArray(write(pkg.Bytes), pkg.Bytes.Length),
                    ["names"] = new JArray(pkg.Names.Select(n => (JToken)n)),
                });
                if (candidates.Count >= CandidatesPerGroup) break;
            }
            if (candidates.Count == 0) continue;
            outGroups.Add(new JObject
            {
                ["switches"] = new JObject(switches.Select(kv => new JProperty(kv.Key, kv.Value))),
                ["instances"] = instances.Count,
                ["candidates"] = candidates,
            });
        }
        log.Add($"static switches: {groups.Sum(g => g.Instances.Count)} instance(s) in {groups.Count} group(s) found in {gathered} ms, {outGroups.Count} package(s) read in {clock.ElapsedMilliseconds - gathered} ms");
        return new JObject
        {
            ["defaults"] = new JObject(defaults.Select(kv => new JProperty(kv.Key, kv.Value))),
            ["source"] = material.GetPathName(),
            ["defaultInstances"] = defaultInstances,
            ["differing"] = differing,
            ["groups"] = outGroups,
        };
    }

    /// <summary>A compiled landscape layer combination in a map: its material chain's root and the layers it paints.</summary>
    private sealed record LandscapeCombination(string Root, string Source, string[] Layers);

    /// <summary>The combinations each map holds, by package name; a map is read once.</summary>
    private static readonly System.Collections.Concurrent.ConcurrentDictionary<string, LandscapeCombination[]> LandscapeMaps = new(StringComparer.OrdinalIgnoreCase);
    private static AbstractFileProvider? _landscapeOwner;

    /// <summary>Map packages sent for a landscape material.</summary>
    public const int LandscapePackages = 2;

    /// <summary>
    /// The maps whose landscapes compiled this material: `[{ source, bytes, names }]`, those with
    /// the most paint layers first. A landscape material's own shader map has no layers at all;
    /// only the landscape's material instances, which live in the map, compile them, one shader
    /// map per layer combination. Null when no landscape uses the material.
    /// </summary>
    public static JArray? Landscapes(AbstractFileProvider provider, UObject root, Func<byte[], int> write, List<string> log)
    {
        var (referencers, classes) = Registry(provider, log);
        if (referencers is null) return null;
        // Maps that reference the material or an instance of it.
        var rootName = MaterialTextures.MountPath(root.Owner?.Name ?? "");
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { rootName };
        var queue = new Queue<string>([rootName]);
        var maps = new List<string>();
        while (queue.TryDequeue(out var at))
        {
            if (!referencers.TryGetValue(at, out var refs)) continue;
            foreach (var r in refs)
            {
                if (!classes!.TryGetValue(r, out var cls) || !seen.Add(r)) continue;
                if (cls == "World") maps.Add(r);
                else if (cls.StartsWith("MaterialInstance", StringComparison.Ordinal)) queue.Enqueue(r);
            }
        }
        if (maps.Count == 0) return null;
        lock (RegistryLock)
        {
            if (_landscapeOwner != provider) LandscapeMaps.Clear();
            _landscapeOwner = provider;
        }

        var errors = new System.Collections.Concurrent.ConcurrentQueue<string>();
        Parallel.ForEach(maps, new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, Environment.ProcessorCount / 2) }, map =>
        {
            if (LandscapeMaps.ContainsKey(map)) return;
            try { LandscapeMaps[map] = Combinations(provider, map); }
            catch (Exception e) { errors.Enqueue($"{map}: {e.Message}"); }
        });
        log.AddRange(errors.Take(5));

        var rootPath = root.GetPathName();
        var found = maps
            .Select(m => (Map: m, Own: LandscapeMaps.GetValueOrDefault(m, []).Where(c => string.Equals(c.Root, rootPath, StringComparison.OrdinalIgnoreCase)).ToArray()))
            .Where(m => m.Own.Length > 0)
            .OrderByDescending(m => m.Own.Max(c => c.Layers.Length)).ThenBy(m => m.Map, StringComparer.OrdinalIgnoreCase)
            .ToList();
        if (found.Count == 0) return null;
        var result = new JArray();
        // The fullest map, then maps that add a layer no earlier one has.
        var covered = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var (map, own) in found)
        {
            if (result.Count >= LandscapePackages) break;
            var layers = own.SelectMany(c => c.Layers).Distinct(StringComparer.OrdinalIgnoreCase).ToArray();
            if (result.Count > 0 && layers.All(covered.Contains)) continue;
            if (PackageBytes(provider, map, ".umap") is not { } pkg) continue;
            covered.UnionWith(layers);
            result.Add(new JObject
            {
                ["source"] = own[0].Source,
                ["bytes"] = new JArray(write(pkg.Bytes), pkg.Bytes.Length),
                ["names"] = new JArray(pkg.Names.Select(n => (JToken)n)),
            });
        }
        log.Add($"landscape: {found.Count} map(s) use the material, layers {string.Join(", ", covered)}");
        return result.Count > 0 ? result : null;
    }

    private static LandscapeCombination[] Combinations(AbstractFileProvider provider, string map)
    {
        const string cls = "LandscapeMaterialInstanceConstant";
        if (provider.LoadPackage(map + ".umap") is not Package package || package.NameMap.All(n => n.Name != cls)) return [];
        var list = new List<LandscapeCombination>();
        for (var i = 0; i < package.ExportMap.Length; i++)
        {
            if (package.ExportMap[i].ClassName != cls) continue;
            // Per-component instances share a combination instance's shader map and have none of their own.
            if (package.ExportsLazy[i].Value is not UMaterialInstance { bHasStaticPermutationResource: true } mi) continue;
            var layers = (mi.StaticParameters?.TerrainLayerWeightParameters ?? [])
                .Where(l => l.WeightmapIndex >= 0).Select(l => l.Name).Distinct(StringComparer.OrdinalIgnoreCase).ToArray();
            UObject? at = mi;
            for (var guard = 0; at is UMaterialInstance step && guard < 32; guard++) at = step.Parent?.Load();
            if (at is not null) list.Add(new LandscapeCombination(at.GetPathName(), mi.GetPathName(), layers));
        }
        return list.ToArray();
    }

    /// <summary>Package name ("/Game/X") to the packages that reference it, and to its main asset's class.</summary>
    private static (Dictionary<string, List<string>>?, Dictionary<string, string>?) Registry(AbstractFileProvider provider, List<string> log)
    {
        lock (RegistryLock)
        {
            if (_registryOwner == provider) return (_referencers, _classes);
            _registryOwner = provider;
            _referencers = null;
            _classes = null;
            // The development registry keeps the dependency graph; the shipping one may not.
            var files = provider.Files.Keys.Where(k => k.EndsWith("AssetRegistry.bin", StringComparison.OrdinalIgnoreCase))
                .OrderBy(k => k.Contains("Development", StringComparison.OrdinalIgnoreCase) ? 0 : 1).ToList();
            foreach (var file in files)
            {
                try
                {
                    var state = new FAssetRegistryState(provider.CreateReader(file));
                    var nodes = state.PreallocatedDependsNodeDataBuffers;
                    if (nodes is not { Length: > 0 }) continue;
                    var referencers = new Dictionary<string, List<string>>(StringComparer.OrdinalIgnoreCase);
                    foreach (var node in nodes)
                    {
                        var name = node.Identifier?.PackageName.Text;
                        if (string.IsNullOrEmpty(name) || node.Referencers is null) continue;
                        var list = new List<string>();
                        foreach (var r in node.Referencers)
                            if (r >= 0 && r < nodes.Length && nodes[r].Identifier?.PackageName.Text is { Length: > 0 } rn) list.Add(rn);
                        referencers[name] = list;
                    }
                    var classes = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                    foreach (var asset in state.PreallocatedAssetDataBuffers)
                        if (asset.PackageName.Text is { Length: > 0 } pn && asset.AssetName.Text == pn[(pn.LastIndexOf('/') + 1)..])
                            classes[pn] = asset.AssetClass.Text;
                    _referencers = referencers;
                    _classes = classes;
                    break;
                }
                catch (Exception e) { log.Add($"{file}: {e.Message}"); }
            }
            if (_referencers is null) log.Add("no asset registry with dependencies; static switch permutations from instances are not gathered");
            return (_referencers, _classes);
        }
    }
}
