// Prism bridge: exposes CUE4Parse to the native Prism app over a small C ABI.
//
// Conventions
//  * Every string crossing the boundary is NUL-terminated UTF-8.
//  * Functions returning `byte*` hand ownership to the caller, who must release
//    it with `prism_free`. A null return means failure; call `prism_last_error`.
//  * Functions returning `int` return 0 on success, non-zero on failure.
//  * All exports are safe to call from any thread. Loading/unloading a game is
//    serialized; reads against a loaded provider may run concurrently.

using System.Runtime.InteropServices;
using System.Text;
using CUE4Parse.Compression;
using CUE4Parse.Encryption.Aes;
using CUE4Parse.FileProvider;
using CUE4Parse.FileProvider.Objects;
using CUE4Parse.MappingsProvider.Usmap;
using CUE4Parse.UE4.Assets;
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Objects.Core.Misc;
using CUE4Parse.UE4.Objects.Core.Serialization;
using CUE4Parse.UE4.Versions;
using CUE4Parse.UE4.VirtualFileSystem;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace PrismBridge;

public static unsafe partial class Bridge
{
    private const string BridgeVersion = "1.0.0";

    private static readonly object LoadLock = new();
    private static volatile PrismProvider? _provider;

    [ThreadStatic] private static string? _lastError;

    // ------------------------------------------------------------------ helpers

    private static byte* Utf8Out(string s)
    {
        var count = Encoding.UTF8.GetByteCount(s);
        var mem = (byte*)NativeMemory.Alloc((nuint)count + 1);
        fixed (char* chars = s)
            Encoding.UTF8.GetBytes(chars, s.Length, mem, count);
        mem[count] = 0;
        return mem;
    }

    private static string Utf8In(byte* p) =>
        p == null ? string.Empty : Marshal.PtrToStringUTF8((IntPtr)p) ?? string.Empty;

    private static int Fail(Exception e)
    {
        _lastError = e.InnerException is null ? e.Message : $"{e.Message} ({e.InnerException.Message})";
        return 1;
    }

    private static byte* FailPtr(Exception e)
    {
        Fail(e);
        return null;
    }

    private static PrismProvider Provider =>
        _provider ?? throw new InvalidOperationException("No game is loaded.");

    private static GameFile ResolveFile(string path)
    {
        if (Provider.TryGetGameFile(path, out var file)) return file;
        throw new FileNotFoundException($"Asset not found: {path}");
    }

    private static readonly JsonSerializerSettings JsonSettings = new()
    {
        Formatting = Formatting.Indented,
        ReferenceLoopHandling = ReferenceLoopHandling.Ignore,
    };

    // ------------------------------------------------------------------ exports

    [UnmanagedCallersOnly(EntryPoint = "prism_free")]
    public static void Free(byte* p)
    {
        if (p != null) NativeMemory.Free(p);
    }

    [UnmanagedCallersOnly(EntryPoint = "prism_last_error")]
    public static byte* LastError() => Utf8Out(_lastError ?? string.Empty);

    [UnmanagedCallersOnly(EntryPoint = "prism_bridge_version")]
    public static byte* Version() => Utf8Out(BridgeVersion);

    /// Newline-separated list of every EGame value CUE4Parse knows, newest UE first.
    [UnmanagedCallersOnly(EntryPoint = "prism_list_versions")]
    public static byte* ListVersions()
    {
        var names = Enum.GetNames<EGame>();
        var ue = names.Where(n => n.StartsWith("GAME_UE")).Reverse();
        var games = names.Where(n => !n.StartsWith("GAME_UE")).Order();
        return Utf8Out(string.Join('\n', ue.Concat(games)));
    }

    /// Initializes Oodle and zlib-ng. Downloads the libraries into `dataDir` when missing.
    /// Returns 0 when both are ready; on partial failure the message lists what is missing,
    /// but the bridge stays usable for games that do not need the failed codec.
    [UnmanagedCallersOnly(EntryPoint = "prism_init_natives")]
    public static int InitNatives(byte* dataDirPtr)
    {
        var dataDir = Utf8In(dataDirPtr);
        var problems = new List<string>();
        try
        {
            Directory.CreateDirectory(dataDir);

            var oodlePath = Path.Combine(dataDir, OodleHelper.OodleFileName);
            try
            {
                if (!File.Exists(oodlePath))
                {
                    using var http = new HttpClient { Timeout = TimeSpan.FromMinutes(2) };
                    OodleHelper.DownloadOodleDllFromOodleUEAsync(http, oodlePath, CancellationToken.None).GetAwaiter().GetResult();
                }
                OodleHelper.Initialize(oodlePath);
            }
            catch (Exception e) { problems.Add($"Oodle: {e.Message}"); }

            var zlibPath = Path.Combine(dataDir, ZlibHelper.DllName);
            try
            {
                if (!File.Exists(zlibPath))
                    ZlibHelper.DownloadDll(zlibPath, "https://github.com/NotOfficer/Zlib-ng.NET/releases/download/1.0.0/zlib-ng2.dll");
                ZlibHelper.Initialize(zlibPath);
            }
            catch (Exception e) { problems.Add($"zlib-ng: {e.Message}"); }
        }
        catch (Exception e) { return Fail(e); }

        if (problems.Count == 0) return 0;
        _lastError = string.Join("; ", problems);
        return 2;
    }

    /// Loads a game. `configJson`:
    /// { "gameDir": "...", "version": "GAME_UE5_6", "mappingsPath": "...",
    ///   "mainKey": "0x...", "dynamicKeys": [{ "guid": "...", "key": "0x..." }] }
    /// Returns a JSON summary: { files, mountedVfs, unloadedVfs, requiredKeys: [guid...] }.
    [UnmanagedCallersOnly(EntryPoint = "prism_load")]
    public static byte* Load(byte* configPtr)
    {
        try
        {
            var cfg = JObject.Parse(Utf8In(configPtr));
            var gameDir = (string?)cfg["gameDir"] ?? throw new ArgumentException("gameDir is required.");
            if (!Directory.Exists(gameDir)) throw new DirectoryNotFoundException($"Game directory not found: {gameDir}");

            var versionName = (string?)cfg["version"] ?? "GAME_UE5_LATEST";
            if (!Enum.TryParse<EGame>(versionName, out var game))
                throw new ArgumentException($"Unknown UE version: {versionName}");

            lock (LoadLock)
            {
                var old = _provider;
                _provider = null;
                old?.Dispose();

                var provider = new PrismProvider(gameDir, SearchOption.AllDirectories,
                    new VersionContainer(game), StringComparer.OrdinalIgnoreCase)
                {
                    ReadScriptData = true,
                    ReadShaderMaps = true,
                    ReadNaniteData = true,
                    SkipReferencedTextures = true,
                };
                RegisterEditorReaders();

                var mappings = (string?)cfg["mappingsPath"];
                if (!string.IsNullOrWhiteSpace(mappings))
                {
                    if (!File.Exists(mappings)) throw new FileNotFoundException($"Mappings file not found: {mappings}");
                    provider.MappingsContainer = new FileUsmapTypeMappingsProvider(mappings, StringComparer.OrdinalIgnoreCase);
                }

                // Editor mappings, prepared by Prism, for the editor-only companions of UEFN builds.
                _editorMappings = null;
                var editorMappings = (string?)cfg["editorMappingsPath"];
                if (!string.IsNullOrWhiteSpace(editorMappings) && File.Exists(editorMappings))
                {
                    _editorMappings = new FileUsmapTypeMappingsProvider(editorMappings, StringComparer.OrdinalIgnoreCase).MappingsForGame;
                    // Versions the editor mappings carry and the game's settings lack.
                    if (cfg["editorCustomVersions"] is JArray custom && custom.Count > 0)
                    {
                        var existing = provider.Versions.CustomVersions?.Versions ?? [];
                        var added = custom
                            .Select(v => new FCustomVersion(new FGuid(((string?)v["guid"] ?? "").Replace("-", "")), (int?)v["version"] ?? 0))
                            .Where(v => existing.All(e => e.Key != v.Key));
                        provider.Versions.CustomVersions = new FCustomVersionContainer(existing.Concat(added));
                    }
                }

                provider.Initialize();

                var keys = new List<KeyValuePair<FGuid, FAesKey>>();
                var main = (string?)cfg["mainKey"];
                keys.Add(new(new FGuid(), string.IsNullOrWhiteSpace(main)
                    ? new FAesKey(new byte[32], true)
                    : new FAesKey(main.Trim())));

                if (cfg["dynamicKeys"] is JArray dyn)
                {
                    foreach (var entry in dyn)
                    {
                        var guid = ((string?)entry["guid"])?.Trim();
                        var key = ((string?)entry["key"])?.Trim();
                        if (string.IsNullOrEmpty(guid) || string.IsNullOrEmpty(key)) continue;
                        keys.Add(new(new FGuid(guid.Replace("-", "")), new FAesKey(key)));
                    }
                }

                provider.SubmitKeys(keys);
                provider.PostMount();
                provider.LoadVirtualPaths();
                _provider = provider;

                var summary = new JObject
                {
                    ["files"] = provider.Files.Count,
                    ["mountedVfs"] = provider.MountedVfs.Count,
                    ["unloadedVfs"] = provider.UnloadedVfs.Count,
                    ["requiredKeys"] = new JArray(provider.RequiredKeys.Select(k => k.ToString())),
                    ["projectName"] = provider.ProjectName,
                    ["editorMappings"] = _editorMappings is not null,
                };
                return Utf8Out(summary.ToString(Formatting.None));
            }
        }
        catch (Exception e) { return FailPtr(e); }
    }

    [UnmanagedCallersOnly(EntryPoint = "prism_unload")]
    public static void Unload()
    {
        lock (LoadLock)
        {
            var old = _provider;
            _provider = null;
            old?.Dispose();
        }
    }

    /// Every file inside the mounted paks / IoStore containers, as
    /// "path\tsize\n" lines. Loose files on disk are excluded.
    [UnmanagedCallersOnly(EntryPoint = "prism_list_files")]
    public static byte* ListFiles()
    {
        try
        {
            var provider = Provider;
            var sb = new StringBuilder(provider.Files.Count * 96);
            foreach (var file in provider.Files.Values)
            {
                // Only entries that live inside a pak / IoStore container.
                if (file is not VfsEntry) continue;
                sb.Append(file.Path).Append('\t').Append(file.Size).Append('\n');
            }
            return Utf8Out(sb.ToString());
        }
        catch (Exception e) { return FailPtr(e); }
    }

    /// Lightweight info about one asset:
    /// { path, size, extension, isPackage, mainType, exports: [{ name, type }] }
    [UnmanagedCallersOnly(EntryPoint = "prism_asset_info")]
    public static byte* AssetInfo(byte* pathPtr)
    {
        try
        {
            var file = ResolveFile(Utf8In(pathPtr));
            var info = new JObject
            {
                ["path"] = file.Path,
                ["size"] = file.Size,
                ["extension"] = file.Extension,
                ["isPackage"] = file.IsUePackage,
                ["encrypted"] = file.IsEncrypted,
                ["compression"] = file.CompressionMethod.ToString(),
            };

            if (file.IsUePackage && Provider.TryLoadPackage(file, out var package))
            {
                var exports = new JArray();
                string? main = null;
                var mainName = file.NameWithoutExtension;
                for (var i = 0; i < package.ExportMapLength; i++)
                {
                    var lazy = package.ExportsLazy[i];
                    string name, type;
                    try
                    {
                        var obj = lazy.Value;
                        name = obj.Name;
                        type = obj.ExportType;
                    }
                    catch (Exception)
                    {
                        name = $"Export_{i}";
                        type = "Unknown";
                    }
                    exports.Add(new JObject { ["name"] = name, ["type"] = type });
                    if (main is null && string.Equals(name, mainName, StringComparison.OrdinalIgnoreCase)) main = type;
                }
                info["exports"] = exports;
                info["mainType"] = main ?? (exports.Count > 0 ? (string?)exports[0]["type"] : null);
            }
            else
            {
                info["mainType"] = DescribeRawType(file.Extension);
            }
            return Utf8Out(info.ToString(Formatting.None));
        }
        catch (Exception e) { return FailPtr(e); }
    }

    /// Full JSON dump of every export in a package (FModel-compatible shape).
    /// Non-package files are returned as a small descriptor with text content when it is text.
    [UnmanagedCallersOnly(EntryPoint = "prism_asset_json")]
    public static byte* AssetJson(byte* pathPtr)
    {
        try
        {
            return Utf8Out(BuildJson(ResolveFile(Utf8In(pathPtr))));
        }
        catch (Exception e) { return FailPtr(e); }
    }

    /// Exports one asset to disk. `requestJson`:
    /// { "path": "...", "outDir": "...", "targetPath": "Game/Redirected/Path",
    ///   "writeRaw": true, "writeJson": true, "includeReferences": false }
    /// Returns { files: [written paths], references: [package paths] }.
    [UnmanagedCallersOnly(EntryPoint = "prism_export")]
    public static byte* Export(byte* requestPtr)
    {
        try
        {
            var req = JObject.Parse(Utf8In(requestPtr));
            var path = (string?)req["path"] ?? throw new ArgumentException("path is required.");
            var outDir = (string?)req["outDir"] ?? throw new ArgumentException("outDir is required.");
            var target = ((string?)req["targetPath"])?.Trim('/') ;
            var writeRaw = (bool?)req["writeRaw"] ?? true;
            var writeJson = (bool?)req["writeJson"] ?? true;
            var includeRefs = (bool?)req["includeReferences"] ?? false;

            var file = ResolveFile(path);
            var relBase = string.IsNullOrEmpty(target) ? file.PathWithoutExtension : target;
            var written = new JArray();

            if (writeRaw)
            {
                if (file.IsUePackage && Provider.TrySavePackage(file, out var parts))
                {
                    foreach (var (partPath, bytes) in parts)
                    {
                        var ext = Path.GetExtension(partPath);
                        var dest = SafeJoin(outDir, "raw", relBase + ext);
                        WriteFile(dest, bytes);
                        written.Add(dest);
                    }
                }
                else
                {
                    var dest = SafeJoin(outDir, "raw", relBase + "." + file.Extension);
                    WriteFile(dest, file.Read());
                    written.Add(dest);
                }
            }

            if (writeJson)
            {
                var dest = SafeJoin(outDir, "json", relBase + ".json");
                WriteFile(dest, Encoding.UTF8.GetBytes(BuildJson(file)));
                written.Add(dest);
            }

            var refs = new JArray();
            if (includeRefs && file.IsUePackage)
            {
                foreach (var r in Provider.ScanForPackageRefs(file))
                    refs.Add(r.Path);
            }

            return Utf8Out(new JObject { ["files"] = written, ["references"] = refs }.ToString(Formatting.None));
        }
        catch (Exception e) { return FailPtr(e); }
    }

    // ------------------------------------------------------------------ internals

    /// The package's exports without its optional segment (the editor-only ".o" companion).
    /// Its properties are not in the game's mappings, so it decodes to empty or wrong objects,
    /// and it can be far larger than the package itself.
    internal static IEnumerable<UObject> RuntimeExports(IPackage package)
    {
        var exports = package.GetExports();
        if (package is IoPackage io && io.HasOptionalSegment)
            return exports.Take(Math.Max(0, package.ExportMapLength - io.OptionalSegmentExportCount));
        return exports;
    }

    private static string BuildJson(GameFile file)
    {
        if (file.IsUePackage)
        {
            var package = Provider.LoadPackage(file);
            return JsonConvert.SerializeObject(RuntimeExports(package), JsonSettings);
        }

        var descriptor = new JObject
        {
            ["Path"] = file.Path,
            ["Size"] = file.Size,
            ["Type"] = DescribeRawType(file.Extension),
        };
        if (IsTextExtension(file.Extension) && file.Size < 8 * 1024 * 1024)
            descriptor["Content"] = Encoding.UTF8.GetString(file.Read());
        return descriptor.ToString(Formatting.Indented);
    }

    private static bool IsTextExtension(string ext) => ext.ToLowerInvariant() switch
    {
        "ini" or "txt" or "json" or "xml" or "csv" or "uplugin" or "uproject" or "locmeta" or "po" or "lua" or "md" => true,
        _ => false,
    };

    private static string DescribeRawType(string ext) => ext.ToLowerInvariant() switch
    {
        "umap" => "World",
        "uasset" => "Package",
        "ubulk" or "uptnl" or "uexp" => "Package Payload",
        "locres" => "Localization",
        "ini" => "Config",
        "bin" => "Binary",
        "ushaderbytecode" => "Shader Library",
        "wem" or "bnk" => "Wwise Audio",
        "png" or "jpg" or "bmp" or "ico" => "Image",
        "ttf" or "otf" or "ufont" => "Font",
        "" => "File",
        var e => e.ToUpperInvariant(),
    };

    private static string SafeJoin(string root, string sub, string relative)
    {
        var baseDir = Path.GetFullPath(Path.Combine(root, sub));
        var full = Path.GetFullPath(Path.Combine(baseDir, relative.TrimStart('/', '\\')));
        if (!full.StartsWith(baseDir, StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException($"Refusing to write outside export directory: {relative}");
        return full;
    }

    private static void WriteFile(string dest, byte[] data)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
        File.WriteAllBytes(dest, data);
    }
}
