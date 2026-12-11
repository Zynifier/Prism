// Decoding for the Refraction importer.
//
// Every request goes through one export, `prism_request`, which takes a JSON
// request ({ "op": "...", ... }) and returns one binary frame:
//
//   "PRB1" | u32 headerLength | header (UTF-8 JSON) | blob
//
// The header describes the blob with byte offsets, so the importer reads
// geometry, pixels and keys straight out of the buffer without parsing them.
// All numbers in the blob are little-endian. Frames are released with
// `prism_free_buf`.

using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Text;
using CUE4Parse.FileProvider.Objects;
using CUE4Parse.UE4.VirtualFileSystem;
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Assets.Exports.Animation;
using CUE4Parse.UE4.Assets.Exports.SkeletalMesh;
using CUE4Parse.UE4.Assets.Exports.Sound;
using CUE4Parse.UE4.Assets.Exports.StaticMesh;
using CUE4Parse.UE4.Assets.Exports.Texture;
using CUE4Parse.UE4.Objects.Core.Math;
using CUE4Parse.UE4.Objects.UObject;
using CUE4Parse.UE4.Assets.Objects;
using CUE4Parse_Conversion.Animations;
using CUE4Parse_Conversion.Dto;
using CUE4Parse_Conversion.Meshes;
using CUE4Parse_Conversion.Options;
using CUE4Parse_Conversion.Sounds;
using CUE4Parse_Conversion.Textures;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace PrismBridge;

public static unsafe partial class Bridge
{
    private static readonly JsonSerializerSettings CompactJson = new()
    {
        Formatting = Formatting.None,
        ReferenceLoopHandling = ReferenceLoopHandling.Ignore,
    };

    private static readonly ExportOptions DecodeOptions = new();

    [UnmanagedCallersOnly(EntryPoint = "prism_free_buf")]
    public static void FreeBuf(byte* p)
    {
        if (p != null) NativeMemory.Free(p);
    }

    /// Runs one importer request. Returns a PRB1 frame and its length, or null
    /// (see `prism_last_error`).
    [UnmanagedCallersOnly(EntryPoint = "prism_request")]
    public static byte* Request(byte* requestPtr, long* outLength)
    {
        *outLength = 0;
        try
        {
            var req = JObject.Parse(Utf8In(requestPtr));
            var op = (string?)req["op"] ?? throw new ArgumentException("op is required.");
            var frame = op switch
            {
                "package" => PackageJson(req),
                "resolve" => Resolve(req),
                "folder" => Folder(req),
                "class" => ClassChain(req),
                "schema" => Schema(req),
                "texture" => Texture(req),
                "static_mesh" => StaticMesh(req),
                "skeletal_mesh" => SkeletalMesh(req),
                "skeleton" => SkeletonBones(req),
                "anim" => Animation(req),
                "audio" => Audio(req),
                "vector_field" => VectorField(req),
                "file" => RawFile(req),
                _ => throw new ArgumentException($"Unknown op: {op}"),
            };
            return frame.Finish(outLength);
        }
        catch (Exception e)
        {
            Fail(e);
            return null;
        }
    }

    // ------------------------------------------------------------------ frame

    private sealed class Frame
    {
        public readonly JObject Header = new();
        private byte[] _blob = new byte[1024];
        private int _len;

        public int Length => _len;

        public Frame() { }

        public Frame(JToken header)
        {
            Header = header as JObject ?? new JObject { ["value"] = header };
        }

        private void Grow(int extra)
        {
            if (_len + extra <= _blob.Length) return;
            var size = Math.Max(_blob.Length * 2, _len + extra);
            Array.Resize(ref _blob, size);
        }

        /// Appends raw bytes, 4-byte aligned, and returns their offset.
        public int Write(ReadOnlySpan<byte> data)
        {
            Align();
            Grow(data.Length);
            var at = _len;
            data.CopyTo(_blob.AsSpan(_len));
            _len += data.Length;
            return at;
        }

        public int Write<T>(ReadOnlySpan<T> data) where T : unmanaged => Write(MemoryMarshal.AsBytes(data));

        private void Align()
        {
            var pad = (4 - (_len & 3)) & 3;
            Grow(pad);
            _len += pad;
        }

        public byte* Finish(long* outLength)
        {
            var header = Encoding.UTF8.GetBytes(Header.ToString(Formatting.None));
            var total = 8 + header.Length + _len;
            var mem = (byte*)NativeMemory.Alloc((nuint)total);
            var span = new Span<byte>(mem, total);
            "PRB1"u8.CopyTo(span);
            BinaryPrimitives.WriteUInt32LittleEndian(span[4..], (uint)header.Length);
            header.CopyTo(span[8..]);
            _blob.AsSpan(0, _len).CopyTo(span[(8 + header.Length)..]);
            *outLength = total;
            return mem;
        }
    }

    // ------------------------------------------------------------------ lookup

    private static string ReqPath(JObject req) =>
        (string?)req["path"] ?? throw new ArgumentException("path is required.");

    /// Accepts a container path ("Game/Content/X.uasset") or a package path
    /// without extension, and returns the package file.
    private static GameFile PackageFile(string path)
    {
        path = path.Trim();
        var dot = path.LastIndexOf('.');
        if (dot > path.LastIndexOf('/')) path = path[..dot];
        if (Provider.TryGetGameFile(path + ".uasset", out var f)) return f;
        if (Provider.TryGetGameFile(path + ".umap", out f)) return f;
        if (Provider.TryGetGameFile(path, out f)) return f;
        throw new FileNotFoundException($"Package not found: {path}");
    }

    /// The export the caller named, or the package's main asset, or the first
    /// export of type T.
    private static T LoadExport<T>(JObject req) where T : UObject
    {
        var file = PackageFile(ReqPath(req));
        var package = Provider.LoadPackage(file);
        var wanted = (string?)req["export"];
        if (string.IsNullOrEmpty(wanted)) wanted = file.NameWithoutExtension;

        T? first = null;
        for (var i = 0; i < package.ExportMapLength; i++)
        {
            UObject obj;
            try { obj = package.ExportsLazy[i].Value; }
            catch (Exception) { continue; }
            if (obj is not T typed) continue;
            if (string.Equals(obj.Name, wanted, StringComparison.OrdinalIgnoreCase)) return typed;
            first ??= typed;
        }
        return first ?? throw new InvalidDataException($"{file.Path} has no {typeof(T).Name[1..]} export.");
    }

    // ------------------------------------------------------------------ package / resolve

    /// The compact export list of one package, exactly as CUE4Parse serializes it.
    private static Frame PackageJson(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var package = Provider.LoadPackage(file);
        // The cooked exports are read first, with the game's mappings, before any companion export.
        var json = JsonConvert.SerializeObject(Bridge.RuntimeExports(package), CompactJson);
        var frame = new Frame();
        frame.Header["path"] = file.PathWithoutExtension;
        frame.Header["isMap"] = file.Extension.Equals("umap", StringComparison.OrdinalIgnoreCase);
        frame.Header["json"] = new JArray(frame.Write(Encoding.UTF8.GetBytes(json)), frame.Length);
        if ((bool?)req["companion"] != false && ReadCompanion(package) is { } companion)
        {
            frame.Header["packageName"] = package.Name;
            frame.Header["companion"] = new JArray(frame.Write(Encoding.UTF8.GetBytes(companion.Json)), frame.Length);
            frame.Header["companionFailed"] = companion.Failed;
        }
        return frame;
    }

    /// Dependency closure of the requested packages in import order
    /// (dependencies before dependents). `depth` limits how far references are
    /// followed; 0 returns only the requested packages.
    private static Frame Resolve(JObject req)
    {
        var roots = req["paths"]?.Values<string>().Where(p => !string.IsNullOrWhiteSpace(p)).ToList() ?? [];
        var depth = (int?)req["depth"] ?? 0;
        var skip = req["skipPrefixes"]?.Values<string>().Where(s => !string.IsNullOrEmpty(s)).Select(s => s!).ToArray() ?? [];

        var order = new List<GameFile>();
        var state = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase); // false = visiting, true = done
        var missing = new JArray();

        bool Skipped(string p) => skip.Any(s => p.StartsWith(s, StringComparison.OrdinalIgnoreCase));

        // Iterative DFS so deep chains cannot overflow the stack.
        foreach (var root in roots)
        {
            GameFile rootFile;
            try { rootFile = PackageFile(root!); }
            catch (FileNotFoundException) { missing.Add(root); continue; }

            var stack = new Stack<(GameFile File, int Level, IEnumerator<GameFile>? Refs)>();
            if (state.ContainsKey(rootFile.PathWithoutExtension)) continue;
            state[rootFile.PathWithoutExtension] = false;
            stack.Push((rootFile, 0, null));

            while (stack.Count > 0)
            {
                var (file, level, refs) = stack.Pop();
                if (refs is null && level < depth)
                {
                    List<GameFile> list;
                    list = PackageReferences(file);
                    refs = list.GetEnumerator();
                }

                var pushed = false;
                while (refs is not null && refs.MoveNext())
                {
                    var dep = refs.Current;
                    var key = dep.PathWithoutExtension;
                    if (state.ContainsKey(key) || Skipped(key)) continue;
                    if (!dep.IsUePackage) continue;
                    state[key] = false;
                    stack.Push((file, level, refs));
                    stack.Push((dep, level + 1, null));
                    pushed = true;
                    break;
                }
                if (pushed) continue;

                state[file.PathWithoutExtension] = true;
                order.Add(file);
            }
        }

        var packages = new JArray();
        foreach (var f in order)
        {
            packages.Add(new JObject
            {
                ["path"] = f.PathWithoutExtension,
                ["isMap"] = f.Extension.Equals("umap", StringComparison.OrdinalIgnoreCase),
                ["size"] = f.Size,
            });
        }
        var frame = new Frame();
        frame.Header["packages"] = packages;
        frame.Header["missing"] = missing;
        return frame;
    }

    /// Packages a package imports from, read from its import map (legacy
    /// packages) or imported package list (IoStore). Script packages are left out.
    private static List<GameFile> PackageReferences(GameFile file)
    {
        var result = new List<GameFile>();
        List<string> names;
        try
        {
            var package = Provider.LoadPackage(file);
            names = package switch
            {
                CUE4Parse.UE4.Assets.Package legacy => legacy.ImportMap
                    .Where(i => i.ClassName.Text == "Package")
                    .Select(i => i.ObjectName.Text).ToList(),
                CUE4Parse.UE4.Assets.IoPackage io => io.ImportedPackages.Value
                    .Where(p => p is not null)
                    .Select(p => p!.Name).ToList(),
                _ => [],
            };
            // Soft references (asset pointers, soft class paths) are only names:
            // every mounted package path in the name map is one.
            var self = package.Name;
            foreach (var entry in package.NameMap)
            {
                var text = entry.Name;
                if (text is null || text.Length < 3 || text[0] != '/' || text.StartsWith("/Script/", StringComparison.OrdinalIgnoreCase)) continue;
                var dot = text.IndexOf('.');
                var path = dot > 0 ? text[..dot] : text;
                if (!string.Equals(path, self, StringComparison.OrdinalIgnoreCase)) names.Add(path);
            }
        }
        catch (Exception)
        {
            try { return Provider.ScanForPackageRefs(file).ToList(); }
            catch (Exception) { return result; }
        }

        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var name in names)
        {
            if (string.IsNullOrEmpty(name) || name.StartsWith("/Script/", StringComparison.OrdinalIgnoreCase)) continue;
            if (!seen.Add(name)) continue;
            string fixedPath;
            try { fixedPath = Provider.FixPath(name); }
            catch (Exception) { continue; }
            try { result.Add(PackageFile(fixedPath)); }
            catch (FileNotFoundException) { }
        }
        return result;
    }

    /// Every package below a folder: { packages: [{ path, isMap }] }.
    private static Frame Folder(JObject req)
    {
        var folder = ReqPath(req).Trim();
        if (folder.StartsWith('/'))
        {
            // Unreal path ("/Game/X"): let CUE4Parse map the mount point.
            var probe = Provider.FixPath(folder.TrimEnd('/') + "/__prism__");
            var at = probe.IndexOf("__prism__", StringComparison.OrdinalIgnoreCase);
            folder = at > 0 ? probe[..at] : folder.Trim('/') + "/";
        }
        else folder = folder.Trim('/') + "/";
        var recursive = (bool?)req["recursive"] ?? true;
        var list = new JArray();
        foreach (var file in Provider.Files.Values)
        {
            if (file is not VfsEntry || !file.IsUePackage) continue;
            if (!file.Extension.Equals("uasset", StringComparison.OrdinalIgnoreCase) &&
                !file.Extension.Equals("umap", StringComparison.OrdinalIgnoreCase)) continue;
            var p = file.PathWithoutExtension;
            if (!p.StartsWith(folder, StringComparison.OrdinalIgnoreCase)) continue;
            if (!recursive && p.IndexOf('/', folder.Length) >= 0) continue;
            list.Add(new JObject { ["path"] = p, ["isMap"] = file.Extension.Equals("umap", StringComparison.OrdinalIgnoreCase) });
        }
        var frame = new Frame();
        frame.Header["packages"] = list;
        return frame;
    }

    /// Super chain of a native class from the loaded mappings, nearest first.
    /// Empty when the game has no mappings or the class is unknown.
    private static Frame ClassChain(JObject req)
    {
        var name = (string?)req["name"] ?? throw new ArgumentException("name is required.");
        var chain = new JArray();
        var types = Provider.MappingsForGame?.Types;
        if (types is not null)
        {
            var seen = new HashSet<string>();
            var current = name;
            while (types.TryGetValue(current, out var s) && seen.Add(current))
            {
                var super = s.SuperType;
                if (string.IsNullOrEmpty(super)) break;
                chain.Add(super);
                current = super;
            }
        }
        var frame = new Frame();
        frame.Header["name"] = name;
        frame.Header["supers"] = chain;
        return frame;
    }

    /// Layouts of native structs and enums from the loaded mappings, for types the
    /// editor does not have: the requested structs plus every struct and enum they
    /// use, transitively. Supers are flattened in; property order is the mappings'.
    private static Frame Schema(JObject req)
    {
        var structs = new JObject();
        var enums = new JObject();
        var mappings = Provider.MappingsForGame;
        if (mappings is not null)
        {
            var pending = new Queue<string>(((JArray?)req["structs"] ?? new JArray()).Select(t => (string)t!));
            var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            JObject TypeJson(CUE4Parse.MappingsProvider.PropertyType t)
            {
                var o = new JObject { ["t"] = t.Type };
                if (!string.IsNullOrEmpty(t.StructType)) { o["s"] = t.StructType; pending.Enqueue(t.StructType); }
                if (!string.IsNullOrEmpty(t.EnumName))
                {
                    o["e"] = t.EnumName;
                    if (!enums.ContainsKey(t.EnumName) && mappings.Enums.TryGetValue(t.EnumName, out var values))
                        enums[t.EnumName] = new JArray(values.OrderBy(v => v.Key).Select(v => new JArray(v.Value, v.Key)));
                }
                if (t.InnerType is not null) o["i"] = TypeJson(t.InnerType);
                if (t.ValueType is not null) o["v"] = TypeJson(t.ValueType);
                return o;
            }

            while (pending.Count > 0)
            {
                var name = pending.Dequeue();
                if (!seen.Add(name) || !mappings.Types.TryGetValue(name, out var type)) continue;
                var props = new JArray();
                var chain = new List<CUE4Parse.MappingsProvider.Struct>();
                for (var s = type; s is not null && chain.Count < 64; s = s.Super.Value) chain.Insert(0, s);
                foreach (var s in chain)
                    foreach (var p in s.Properties.Values.OrderBy(p => p.Index))
                        props.Add(new JObject { ["name"] = p.Name, ["dim"] = p.ArraySize ?? 1, ["type"] = TypeJson(p.MappingType) });
                structs[name] = new JObject { ["super"] = type.SuperType, ["props"] = props };
            }
        }
        var frame = new Frame();
        frame.Header["structs"] = structs;
        frame.Header["enums"] = enums;
        return frame;
    }

    /// The raw bytes of any file in the containers (fonts, movies, ...).
    private static Frame RawFile(JObject req)
    {
        var path = ReqPath(req);
        if (!Provider.TryGetGameFile(path, out var file)) throw new FileNotFoundException($"File not found: {path}");
        var frame = new Frame();
        frame.Header["path"] = file.Path;
        frame.Header["data"] = new JArray(frame.Write(file.Read()), (int)file.Size);
        return frame;
    }

    // ------------------------------------------------------------------ textures

    /// Pixels of the largest available mip, every slice (cube faces, array
    /// layers, volume depth) back to back. Formats map onto UE source formats:
    /// BGRA8, G8, G16, RGBA16F, RGBA32F.
    private static Frame Texture(JObject req)
    {
        var texture = LoadExport<UTexture>(req);
        var decoded = TextureDecoder.Decode(texture, DecodeOptions, CancellationToken.None)
                      ?? throw new InvalidDataException($"Could not decode {texture.Name} ({texture.Format}).");

        var (format, bpp, data) = ToSourceFormat(decoded);
        var slice = decoded.Width * decoded.Height * bpp;
        var slices = slice > 0 ? Math.Max(1, data.Length / slice) : 1;

        // A cube decoded as one face still needs six; arrays and volumes keep what decoded.
        if (texture is UTextureCube && slices == 1)
        {
            var faces = new List<byte[]>();
            for (var face = 0; face < 6; face++)
            {
                try
                {
                    var f = TextureDecoder.DecodeMip(texture, texture.GetFirstMipIndex(), DecodeOptions, face, CancellationToken.None);
                    if (f is null) break;
                    faces.Add(ToSourceFormat(f).Data);
                }
                catch (Exception) { break; }
            }
            if (faces.Count == 6)
            {
                data = faces.SelectMany(b => b).ToArray();
                slices = 6;
            }
        }

        var frame = new Frame();
        frame.Header["name"] = texture.Name;
        frame.Header["class"] = texture.ExportType;
        frame.Header["format"] = format;
        frame.Header["width"] = decoded.Width;
        frame.Header["height"] = decoded.Height;
        frame.Header["slices"] = slices;
        frame.Header["sourcePixelFormat"] = texture.Format.ToString();
        frame.Header["data"] = new JArray(frame.Write(data.AsSpan(0, Math.Min(data.Length, slice * slices))), slice * slices);
        return frame;
    }

    private static (string Format, int Bpp, byte[] Data) ToSourceFormat(CTexture t)
    {
        var name = t.PixelFormat.ToString();
        switch (name)
        {
            case "PF_B8G8R8A8":
                return ("BGRA8", 4, t.Data);
            case "PF_R8G8B8A8":
            {
                var d = (byte[])t.Data.Clone();
                for (var i = 0; i + 3 < d.Length; i += 4) (d[i], d[i + 2]) = (d[i + 2], d[i]);
                return ("BGRA8", 4, d);
            }
            case "PF_G8":
            case "PF_L8":
            case "PF_A8":
            case "PF_R8":
                return ("G8", 1, t.Data);
            case "PF_G16":
            case "PF_R16_UINT":
                return ("G16", 2, t.Data);
            case "PF_FloatRGBA":
                return ("RGBA16F", 8, t.Data);
            case "PF_A32B32G32R32F":
                return ("RGBA32F", 16, t.Data);
            case "PF_R32_FLOAT":
            {
                // Expand to RGBA32F so the editor keeps full precision.
                var src = MemoryMarshal.Cast<byte, float>(t.Data);
                var dst = new float[src.Length * 4];
                for (var i = 0; i < src.Length; i++) { dst[i * 4] = src[i]; dst[i * 4 + 1] = src[i]; dst[i * 4 + 2] = src[i]; dst[i * 4 + 3] = 1f; }
                return ("RGBA32F", 16, MemoryMarshal.AsBytes(dst.AsSpan()).ToArray());
            }
            default:
            {
                // Anything else goes through the encoder's 8-bit path.
                using var bmp = TextureEncoder.ToSkBitmap(t);
                var converted = bmp.Copy(SkiaSharp.SKColorType.Bgra8888);
                return ("BGRA8", 4, converted.Bytes);
            }
        }
    }

    // ------------------------------------------------------------------ meshes

    private static EMeshQuality Quality(JObject req) =>
        ((bool?)req["bestLodOnly"] ?? false) ? EMeshQuality.Highest : EMeshQuality.All;

    /// Geometry of every LOD. Header: { materials: [{ slot, material }],
    /// lods: [{ vertices, indices, uvChannels, sections, screenSize, nanite,
    /// positions, normals, tangents, uvs, colors, triangles }] } where the last
    /// six are [offset, bytes] into the blob.
    private static Frame StaticMesh(JObject req)
    {
        var mesh = LoadExport<UStaticMesh>(req);
        var nanite = ((string?)req["nanite"]) switch
        {
            "only" => ENaniteMeshFormat.NaniteOnly,
            "none" => ENaniteMeshFormat.NoNanite,
            "last" => ENaniteMeshFormat.NaniteLast,
            _ => ENaniteMeshFormat.NaniteFirst,
        };
        if (!MeshConverter.TryConvert(mesh, out var dto, Quality(req), nanite, null) || dto is null)
            throw new InvalidDataException($"{mesh.Name} has no readable geometry.");

        var frame = new Frame();
        frame.Header["name"] = mesh.Name;
        frame.Header["materials"] = Materials(dto.Materials);
        var lods = new JArray();
        foreach (var lod in dto.LODs)
            lods.Add(WriteLod(frame, lod, lod.Vertices.Length, i => lod.Vertices[i].Position, i => lod.Vertices[i].Normal,
                i => lod.Vertices[i].Tangent, i => lod.Vertices[i].Uv, null));
        frame.Header["lods"] = lods;
        return frame;
    }

    /// Like StaticMesh, plus the reference skeleton, per-vertex influences and
    /// morph targets. Influences are stored as counts (u8 per vertex), then
    /// bone indices (u16) and weights (f32) for all influences in order.
    private static Frame SkeletalMesh(JObject req)
    {
        var mesh = LoadExport<USkeletalMesh>(req);
        if (!MeshConverter.TryConvert(mesh, out var dto, Quality(req)) || dto is null)
            throw new InvalidDataException($"{mesh.Name} has no readable geometry.");

        var frame = new Frame();
        frame.Header["name"] = mesh.Name;
        frame.Header["materials"] = Materials(dto.Materials);
        frame.Header["bones"] = Bones(dto.Bones);

        var lods = new JArray();
        foreach (var lod in dto.LODs)
        {
            var verts = lod.Vertices;
            var counts = new byte[verts.Length];
            var bones = new List<ushort>(verts.Length * 4);
            var weights = new List<float>(verts.Length * 4);
            for (var i = 0; i < verts.Length; i++)
            {
                var infl = verts[i].Influences ?? [];
                var n = 0;
                foreach (var w in infl)
                {
                    if (w.Weight <= 0f || n == 255) continue;
                    bones.Add(w.Bone);
                    weights.Add(w.Weight);
                    n++;
                }
                counts[i] = (byte)n;
            }
            lods.Add(WriteLod(frame, lod, verts.Length, i => verts[i].Position, i => verts[i].Normal,
                i => verts[i].Tangent, i => verts[i].Uv, lodObj =>
                {
                    lodObj["influenceCounts"] = Span(frame, counts);
                    lodObj["influenceBones"] = Span(frame, bones.ToArray());
                    lodObj["influenceWeights"] = Span(frame, weights.ToArray());
                }));
        }
        frame.Header["lods"] = lods;
        frame.Header["morphs"] = Morphs(frame, mesh);
        return frame;
    }

    /// Reference skeleton of a USkeleton: { bones: [{ name, parent, t, r, s }] }.
    private static Frame SkeletonBones(JObject req)
    {
        var skeleton = LoadExport<USkeleton>(req);
        var frame = new Frame();
        frame.Header["name"] = skeleton.Name;
        if (MeshConverter.TryConvert(skeleton, out var bones, out _))
            frame.Header["bones"] = Bones(bones);
        else
            frame.Header["bones"] = new JArray();
        return frame;
    }

    private static JArray Materials(MeshMaterialDto[]? materials)
    {
        var arr = new JArray();
        if (materials is null) return arr;
        foreach (var m in materials)
        {
            string? path = null;
            try
            {
                var resolved = m.Material?.ResolvedObject;
                if (resolved is not null) path = resolved.GetPathName();
            }
            catch (Exception) { }
            arr.Add(new JObject { ["slot"] = m.SlotName, ["material"] = path });
        }
        return arr;
    }

    private static JArray Bones(MeshBoneDto[]? bones)
    {
        var arr = new JArray();
        if (bones is null) return arr;
        foreach (var b in bones)
        {
            var t = b.Transform;
            arr.Add(new JObject
            {
                ["name"] = b.Name,
                ["parent"] = b.ParentIndex,
                ["t"] = new JArray(t.Translation.X, t.Translation.Y, t.Translation.Z),
                ["r"] = new JArray(t.Rotation.X, t.Rotation.Y, t.Rotation.Z, t.Rotation.W),
                ["s"] = new JArray(t.Scale3D.X, t.Scale3D.Y, t.Scale3D.Z),
            });
        }
        return arr;
    }

    private static JArray Span<T>(Frame frame, T[] data) where T : unmanaged
    {
        var bytes = data.Length * Marshal.SizeOf<T>();
        return new JArray(frame.Write<T>(data), bytes);
    }

    private static JObject WriteLod<TVertex>(Frame frame, MeshLodDto<TVertex> lod, int count,
        Func<int, FVector> pos, Func<int, FVector4> nrm, Func<int, FVector4> tan, Func<int, CUE4Parse.UE4.Objects.Meshes.FMeshUVFloat> uv0,
        Action<JObject>? extra) where TVertex : struct, IMeshVertex
    {
        var positions = new float[count * 3];
        var normals = new float[count * 4];
        var tangents = new float[count * 4];
        var extraUvs = lod.ExtraUvs ?? [];
        var uvChannels = 1 + extraUvs.Length;
        var uvs = new float[count * 2 * uvChannels];
        for (var i = 0; i < count; i++)
        {
            var p = pos(i);
            positions[i * 3] = p.X; positions[i * 3 + 1] = p.Y; positions[i * 3 + 2] = p.Z;
            var n = nrm(i);
            normals[i * 4] = n.X; normals[i * 4 + 1] = n.Y; normals[i * 4 + 2] = n.Z; normals[i * 4 + 3] = n.W;
            var t = tan(i);
            tangents[i * 4] = t.X; tangents[i * 4 + 1] = t.Y; tangents[i * 4 + 2] = t.Z; tangents[i * 4 + 3] = t.W;
            var u = uv0(i);
            uvs[i * 2] = u.U; uvs[i * 2 + 1] = u.V;
        }
        for (var c = 0; c < extraUvs.Length; c++)
        {
            var channel = extraUvs[c];
            var baseIdx = (c + 1) * count * 2;
            for (var i = 0; i < count && i < channel.Length; i++)
            {
                uvs[baseIdx + i * 2] = channel[i].U;
                uvs[baseIdx + i * 2 + 1] = channel[i].V;
            }
        }

        var obj = new JObject
        {
            ["vertices"] = count,
            ["indices"] = lod.Indices?.Length ?? 0,
            ["uvChannels"] = uvChannels,
            ["screenSize"] = lod.ScreenSize,
            ["nanite"] = lod.IsNanite,
            ["positions"] = Span(frame, positions),
            ["normals"] = Span(frame, normals),
            ["tangents"] = Span(frame, tangents),
            ["uvs"] = Span(frame, uvs),
            ["triangles"] = Span(frame, lod.Indices ?? []),
        };

        if (lod.VertexColors is { Length: > 0 } colors && colors[0].Colors is { Length: > 0 } first)
        {
            // FColor is BGRA in memory.
            var packed = new byte[count * 4];
            for (var i = 0; i < count && i < first.Length; i++)
            {
                packed[i * 4] = first[i].B; packed[i * 4 + 1] = first[i].G;
                packed[i * 4 + 2] = first[i].R; packed[i * 4 + 3] = first[i].A;
            }
            obj["colors"] = Span(frame, packed);
        }

        var sections = new JArray();
        foreach (var s in lod.Sections ?? [])
        {
            sections.Add(new JObject
            {
                ["material"] = s.MaterialIndex,
                ["firstIndex"] = s.FirstIndex,
                ["triangles"] = s.NumFaces,
                ["castShadow"] = s.CastShadow,
                ["collision"] = s.EnableCollision,
                ["disabled"] = s.IsDisabled,
            });
        }
        obj["sections"] = sections;
        extra?.Invoke(obj);
        return obj;
    }

    /// Per-LOD morph deltas: { name, lods: [{ count, data: [offset, bytes] }] }
    /// with 7 floats per delta: vertex index (as u32), position xyz, normal xyz.
    private static JArray Morphs(Frame frame, USkeletalMesh mesh)
    {
        var morphs = new JArray();
        foreach (var index in mesh.MorphTargets ?? [])
        {
            if (index?.Load<UMorphTarget>() is not { } morph) continue;
            var lods = new JArray();
            foreach (var model in morph.MorphLODModels ?? [])
            {
                var deltas = model.Vertices ?? [];
                var packed = new float[deltas.Length * 7];
                var asUint = MemoryMarshal.Cast<float, uint>(packed.AsSpan());
                for (var i = 0; i < deltas.Length; i++)
                {
                    var d = deltas[i];
                    asUint[i * 7] = d.SourceIdx;
                    packed[i * 7 + 1] = d.PositionDelta.X; packed[i * 7 + 2] = d.PositionDelta.Y; packed[i * 7 + 3] = d.PositionDelta.Z;
                    packed[i * 7 + 4] = d.TangentZDelta.X; packed[i * 7 + 5] = d.TangentZDelta.Y; packed[i * 7 + 6] = d.TangentZDelta.Z;
                }
                lods.Add(new JObject { ["count"] = deltas.Length, ["data"] = Span(frame, packed) });
            }
            morphs.Add(new JObject { ["name"] = morph.Name, ["lods"] = lods });
        }
        return morphs;
    }

    // ------------------------------------------------------------------ animation

    /// Dense local-space bone keys for every frame. Additive sequences are
    /// rebuilt on top of their own base pose, so the editor gets the authored
    /// animation and recomputes the additive itself.
    /// Header: { frames, fps, additiveApplied, tracks: [{ bone, data: [offset, bytes] }],
    /// curves: [{ name, keys: [[time, value, interp]] }] }; each track holds
    /// frames × (3 pos + 4 quat xyzw + 3 scale) floats.
    private static Frame Animation(JObject req)
    {
        var sequence = LoadExport<UAnimSequence>(req);
        var set = AnimConverter.ConvertAnims(sequence);
        var seq = set?.Sequences.FirstOrDefault() ?? throw new InvalidDataException($"{sequence.Name} has no decodable tracks.");

        var additiveApplied = false;
        if (seq.IsAdditive && sequence.RefPoseSeq?.Load<UAnimSequence>() is { } basePose && set!.Skeleton is { } skel)
        {
            try
            {
                seq = AnimConverter.ConvertAdditive(seq, basePose, skel);
                additiveApplied = true;
            }
            catch (Exception) { }
        }

        var frames = Math.Max(1, seq.NumFrames);
        var boneInfo = set!.Skeleton.ReferenceSkeleton.FinalRefBoneInfo;
        var tracks = new JArray();
        var frame = new Frame();
        for (var b = 0; b < seq.Tracks.Count && b < boneInfo.Length; b++)
        {
            var track = seq.Tracks[b];
            if (track is null || !track.HasKeys()) continue;
            var data = new float[frames * 10];
            for (var f = 0; f < frames; f++)
            {
                FQuat q = FQuat.Identity;
                FVector p = FVector.ZeroVector, s = FVector.OneVector;
                track.GetBoneTransform(f, frames, ref q, ref p, ref s);
                var o = f * 10;
                data[o] = p.X; data[o + 1] = p.Y; data[o + 2] = p.Z;
                data[o + 3] = q.X; data[o + 4] = q.Y; data[o + 5] = q.Z; data[o + 6] = q.W;
                data[o + 7] = s.X; data[o + 8] = s.Y; data[o + 9] = s.Z;
            }
            tracks.Add(new JObject { ["bone"] = boneInfo[b].Name.Text, ["data"] = Span(frame, data) });
        }

        var curves = new JArray();
        var raw = sequence.CompressedCurveData ?? sequence.RawCurveData;
        // UE4 stores curve names as smart names ({ Name: { DisplayName } }); CurveName stays None there.
        var legacyNames = new List<string>();
        if (sequence.TryGetValue(out FStructFallback rawStruct, "RawCurveData") &&
            rawStruct.TryGetValue(out FStructFallback[] rawCurves, "FloatCurves"))
        {
            foreach (var c in rawCurves)
                legacyNames.Add(c.TryGetValue(out FStructFallback smart, "Name") ? smart.GetOrDefault<FName>("DisplayName").Text : "None");
        }
        var index = 0;
        foreach (var curve in raw?.FloatCurves ?? [])
        {
            var keys = new JArray();
            foreach (var k in curve.FloatCurve?.Keys ?? [])
                keys.Add(new JArray(k.Time, k.Value, k.InterpMode.ToString()));
            var name = curve.CurveName.IsNone && index < legacyNames.Count ? legacyNames[index] : curve.CurveName.Text;
            index++;
            if (string.IsNullOrEmpty(name) || name == "None") continue;
            curves.Add(new JObject { ["name"] = name, ["keys"] = keys });
        }

        frame.Header["name"] = sequence.Name;
        frame.Header["frames"] = frames;
        frame.Header["fps"] = seq.FramesPerSecond;
        frame.Header["length"] = sequence.SequenceLength;
        frame.Header["additiveApplied"] = additiveApplied;
        frame.Header["tracks"] = tracks;
        frame.Header["curves"] = curves;
        return frame;
    }

    // ------------------------------------------------------------------ vector field

    /// Static vector field voxels: { sizeX, sizeY, sizeZ, data } where data is the
    /// engine's source layout (FFloat16Color per voxel, X fastest).
    private static Frame VectorField(JObject req)
    {
        var field = LoadExport<CUE4Parse.UE4.Objects.Engine.VectorField.UVectorFieldStatic>(req);
        var data = field.SourceData?.Data;
        if (data is null || data.Length == 0) throw new InvalidDataException($"{field.Name} has no voxel data.");
        var frame = new Frame();
        frame.Header["name"] = field.Name;
        frame.Header["sizeX"] = field.GetOrDefault<int>("SizeX");
        frame.Header["sizeY"] = field.GetOrDefault<int>("SizeY");
        frame.Header["sizeZ"] = field.GetOrDefault<int>("SizeZ");
        frame.Header["data"] = new JArray(frame.Write(data), data.Length);
        return frame;
    }

    // ------------------------------------------------------------------ audio

    /// Decoded audio. `format` is the container the data is in ("wav" when the
    /// codec could be decoded to PCM, otherwise the source codec).
    private static Frame Audio(JObject req)
    {
        var obj = LoadExport<UObject>(req);
        SoundDecoder.Decode(obj, true, out var format, out var data);
        if (data is null || data.Length == 0) throw new InvalidDataException($"{obj.Name} has no audio data.");
        var frame = new Frame();
        frame.Header["name"] = obj.Name;
        frame.Header["format"] = format?.ToLowerInvariant() ?? "";
        frame.Header["data"] = new JArray(frame.Write(data), data.Length);
        return frame;
    }
}
