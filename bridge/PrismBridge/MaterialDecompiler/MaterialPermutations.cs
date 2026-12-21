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

    /// <summary>A package's .uasset and .uexp as one buffer, and its name map.</summary>
    public static (byte[] Bytes, string[] Names)? PackageBytes(AbstractFileProvider provider, string packagePath)
    {
        var path = packagePath.EndsWith(".uasset", StringComparison.OrdinalIgnoreCase) ? packagePath[..^7] : packagePath;
        if (!provider.TryGetGameFile(path + ".uasset", out var head)) return null;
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
