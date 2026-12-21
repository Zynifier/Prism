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
using CUE4Parse.UE4.Assets.Exports.Component.StaticMesh;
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
using CUE4Parse_Conversion.Writers.ActorX.Structs.Animations;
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
            UseGameFixes();
            using var packages = PrismProvider.CacheRequestPackages();
            var frame = op switch
            {
                "package" => PackageJson(req),
                "package_refs" => PackageRefs(req),
                "package_parts" => PackageParts(req),
                "texture" => Texture(req),
                "static_mesh" => StaticMesh(req),
                "skeletal_mesh" => SkeletalMesh(req),
                "skeleton" => SkeletonBones(req),
                "anim" => Animation(req),
                "audio" => Audio(req),
                "vector_field" => VectorField(req),
                "file" => RawFile(req),
                "vertex_colors" => VertexColors(req),
                "font_face" => FontFace(req),
                "material_source" => MaterialSource(req),
                "scan" => Scan(req),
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
        frame.Header["json"] = Bytes(frame, Encoding.UTF8.GetBytes(json));
        if ((bool?)req["companion"] != false && ReadCompanion(package) is { } companion)
        {
            frame.Header["packageName"] = package.Name;
            frame.Header["companion"] = Bytes(frame, Encoding.UTF8.GetBytes(companion.Json));
            frame.Header["companionFailed"] = companion.Failed;
        }
        return frame;
    }

    /// What a package references, for Prism's resolver: package names from its imports and
    /// soft references, or file paths when the package cannot be parsed.
    private static Frame PackageRefs(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var names = new JArray();
        var paths = new JArray();
        var parents = new JArray();
        try
        {
            var package = Provider.LoadPackage(file);
            // A Blueprint cannot be rebuilt without its parent class, so that package is a hard
            // dependency, followed however deep the crawl goes. The class is "<Package>_C".
            try
            {
                var shortName = package.Name[(package.Name.LastIndexOf('/') + 1)..];
                var index = package.GetExportIndex(shortName + "_C", StringComparison.OrdinalIgnoreCase);
                if (index >= 0 && package.ExportsLazy[index].Value is UStruct cls
                    && cls.SuperStruct?.ResolvedObject?.GetPathName() is { } super
                    && !super.StartsWith("/Script/", StringComparison.OrdinalIgnoreCase))
                {
                    var dot = super.IndexOf('.');
                    parents.Add(dot > 0 ? super[..dot] : super);
                }
            }
            catch (Exception) { }
            IEnumerable<string> imports = package switch
            {
                CUE4Parse.UE4.Assets.Package legacy => legacy.ImportMap
                    .Where(i => i.ClassName.Text == "Package")
                    .Select(i => i.ObjectName.Text),
                CUE4Parse.UE4.Assets.IoPackage io => io.ImportedPackages.Value
                    .Where(p => p is not null)
                    .Select(p => p!.Name),
                _ => [],
            };
            foreach (var name in imports) names.Add(name);
            // Soft references (asset pointers, soft class paths) are only names in the name map.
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
            try { foreach (var f in Provider.ScanForPackageRefs(file)) paths.Add(f.Path); }
            catch (Exception) { }
        }
        var frame = new Frame();
        frame.Header["names"] = names;
        frame.Header["paths"] = paths;
        frame.Header["parents"] = parents;
        return frame;
    }

    /// The raw bytes of any file in the containers (fonts, movies, ...).
    private static Frame RawFile(JObject req)
    {
        var path = ReqPath(req);
        if (!Provider.TryGetGameFile(path, out var file)) throw new FileNotFoundException($"File not found: {path}");
        var frame = new Frame();
        frame.Header["path"] = file.Path;
        frame.Header["data"] = Bytes(frame, file.Read());
        return frame;
    }

    /// A package as it would be saved to disk: one range per part (.uasset, .uexp, .ubulk, ...).
    /// No parts when the package cannot be rebuilt; Prism then falls back to the file's bytes.
    private static Frame PackageParts(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var frame = new Frame();
        var parts = new JArray();
        if (Provider.TrySavePackage(file, out var saved))
        {
            foreach (var (partPath, bytes) in saved)
            {
                // Everything after the package's name, so "X.o.uasset" stays apart from "X.uasset".
                var ext = partPath.StartsWith(file.PathWithoutExtension, StringComparison.OrdinalIgnoreCase)
                    ? partPath[file.PathWithoutExtension.Length..]
                    : Path.GetExtension(partPath);
                parts.Add(new JObject { ["ext"] = ext, ["range"] = Bytes(frame, bytes) });
            }
        }
        frame.Header["path"] = file.Path;
        frame.Header["parts"] = parts;
        return frame;
    }

    /// Vertex colors painted on one placed static mesh component (`index` is its export), per
    /// LOD, as B,G,R,A bytes. A LOD also carries the cooked mesh's positions and normals there,
    /// so the editor can move the colors onto its rebuilt mesh when the vertex order differs.
    private static Frame VertexColors(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var package = Provider.LoadPackage(file);
        var index = (int?)req["index"] ?? throw new ArgumentException("index is required.");
        if (index < 0 || index >= package.ExportMapLength) throw new ArgumentOutOfRangeException(nameof(req), $"No export {index} in {file.Path}.");
        var component = package.ExportsLazy[index].Value as UStaticMeshComponent
                        ?? throw new InvalidDataException($"Export {index} of {file.Path} is not a static mesh component.");
        var frame = new Frame();
        var mesh = ComponentMesh(component, out var meshError);
        if (mesh is not null) frame.Header["mesh"] = mesh.GetPathName();
        else if (meshError is not null) frame.Header["meshError"] = meshError;

        var lods = new JArray();
        var count = component.LODData?.Length ?? 0;
        for (var i = 0; i < count; i++)
        {
            var lod = new JObject { ["lod"] = i };
            var colors = component.LODData![i].OverrideVertexColors?.Data;
            if (colors is { Length: > 0 })
            {
                lod["colors"] = Span(frame, colors);
                var resources = mesh?.RenderData?.LODs is { } all && i < all.Length ? all[i] : null;
                var verts = resources?.PositionVertexBuffer?.Verts;
                lod["meshVertices"] = verts?.Length ?? 0;
                if (verts is { Length: > 0 } && verts.Length == colors.Length)
                {
                    var positions = new float[verts.Length * 3];
                    for (var v = 0; v < verts.Length; v++)
                    {
                        positions[v * 3] = (float)verts[v].X;
                        positions[v * 3 + 1] = (float)verts[v].Y;
                        positions[v * 3 + 2] = (float)verts[v].Z;
                    }
                    lod["positions"] = Span(frame, positions);
                    var tangents = resources!.VertexBuffer?.UV;
                    if (tangents is { Length: > 0 } && tangents.Length == verts.Length)
                    {
                        var normals = new float[verts.Length * 3];
                        for (var v = 0; v < verts.Length; v++)
                        {
                            var n = tangents[v].Normal[^1];
                            normals[v * 3] = n.X;
                            normals[v * 3 + 1] = n.Y;
                            normals[v * 3 + 2] = n.Z;
                        }
                        lod["normals"] = Span(frame, normals);
                    }
                }
            }
            lods.Add(lod);
        }
        frame.Header["lods"] = lods;
        return frame;
    }

    /// The mesh a component shows: its own, or the one its template (a Blueprint's component) sets.
    private static UStaticMesh? ComponentMesh(UStaticMeshComponent component, out string? error)
    {
        error = null;
        UObject? current = component;
        for (var depth = 0; depth < 8 && current is UStaticMeshComponent c; depth++)
        {
            try
            {
                if (c.GetLoadedStaticMesh() is { } mesh) return mesh;
                current = c.Template?.Load();
            }
            catch (Exception e)
            {
                error = e.Message;
                return null;
            }
        }
        return null;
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
        var width = decoded.Width;
        var height = decoded.Height;
        // CUE4Parse decodes a cube as one vertical strip of its six faces, which in memory is
        // already the six faces back to back.
        if (texture is UTextureCube && height == width * 6) height = width;
        var slice = width * height * bpp;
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
        frame.Header["width"] = width;
        frame.Header["height"] = height;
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
        var mesh = LoadWithFailures<UStaticMesh>(req, out var heard);
        var readError = string.Join(" | ", heard.Where(h => h.Name == mesh.Name || h.Name == "").Select(h => h.Error));
        var nanite = ((string?)req["nanite"]) switch
        {
            "only" => ENaniteMeshFormat.NaniteOnly,
            "none" => ENaniteMeshFormat.NoNanite,
            "last" => ENaniteMeshFormat.NaniteLast,
            _ => ENaniteMeshFormat.NaniteFirst,
        };
        if (!MeshConverter.TryConvert(mesh, out var dto, Quality(req), nanite, null) || dto is null)
            throw new InvalidDataException($"{mesh.Name} has no readable geometry ({MeshState(mesh)}{(string.IsNullOrEmpty(readError) ? "" : "; read failed: " + readError)}).");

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

    /// Why a static mesh gave no geometry, for the failure message.
    private static string MeshState(UStaticMesh mesh)
    {
        var owner = mesh.Owner;
        var flags = owner is null ? "no package" : string.Join(", ",
            new[] { EPackageFlags.PKG_Cooked, EPackageFlags.PKG_FilterEditorOnly, EPackageFlags.PKG_UnversionedProperties }
                .Where(owner.HasFlags).Select(f => f.ToString()));
        var render = mesh.RenderData is null ? "no render data"
            : $"{mesh.RenderData.LODs?.Length ?? 0} LOD(s), {mesh.RenderData.LODs?.Count(l => !l.SkipLod) ?? 0} with vertices";
        return $"{render}; cooked {mesh.bCooked}; package {flags}";
    }

    /// Like StaticMesh, plus the reference skeleton, per-vertex influences and
    /// morph targets. Influences are stored as counts (u8 per vertex), then
    /// bone indices (u16) and weights (f32) for all influences in order.
    private static Frame SkeletalMesh(JObject req)
    {
        var mesh = LoadWithFailures<USkeletalMesh>(req, out var heard);
        if (!MeshConverter.TryConvert(mesh, out var dto, Quality(req)) || dto is null)
        {
            var readError = string.Join(" | ", heard.Where(h => h.Name == mesh.Name || h.Name == "").Select(h => h.Error));
            var flags = mesh.Owner is null ? "no package" : string.Join(", ",
                new[] { EPackageFlags.PKG_Cooked, EPackageFlags.PKG_FilterEditorOnly, EPackageFlags.PKG_UnversionedProperties }
                    .Where(mesh.Owner.HasFlags).Select(f => f.ToString()));
            throw new InvalidDataException($"{mesh.Name} has no readable geometry ({mesh.LODModels?.Length ?? 0} LOD model(s); package {flags}{(string.IsNullOrEmpty(readError) ? "" : "; read failed: " + readError)}).");
        }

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

    /// Reference skeleton of a USkeleton and the data its class serializes itself:
    /// { bones: [{ name, parent, t, r, s }],
    ///   retargetSources: [{ name, pose, data }] with ten floats (t, r, s) per skeleton bone,
    ///   curves: [{ name, material, morph, maxLod, bones }] }.
    private static Frame SkeletonBones(JObject req)
    {
        var skeleton = LoadExport<USkeleton>(req);
        var frame = new Frame();
        frame.Header["name"] = skeleton.Name;
        if (MeshConverter.TryConvert(skeleton, out var bones, out _))
            frame.Header["bones"] = Bones(bones);
        else
            frame.Header["bones"] = new JArray();

        var sources = new JArray();
        foreach (var (name, source) in skeleton.AnimRetargetSources ?? [])
        {
            var pose = source.ReferencePose ?? [];
            var data = new float[pose.Length * 10];
            for (var i = 0; i < pose.Length; i++)
            {
                var (t, r, s) = (pose[i].Translation, pose[i].Rotation, pose[i].Scale3D);
                float[] row = [t.X, t.Y, t.Z, r.X, r.Y, r.Z, r.W, s.X, s.Y, s.Z];
                row.CopyTo(data, i * 10);
            }
            sources.Add(new JObject { ["name"] = name.Text, ["pose"] = source.PoseName.Text, ["data"] = Span(frame, data) });
        }
        frame.Header["retargetSources"] = sources;

        // Curve names live in smart name containers before UE 5.3 (animation curves, track curves).
        var curves = new JArray();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var mapping in (skeleton.NameMappings ?? []).Values)
        {
            foreach (var (name, meta) in mapping.CurveMetaDataMap ?? [])
            {
                if (!seen.Add(name.Text)) continue;
                curves.Add(new JObject
                {
                    ["name"] = name.Text,
                    ["material"] = meta.Type.bMaterial,
                    ["morph"] = meta.Type.bMorphtarget,
                    ["maxLod"] = meta.MaxLOD,
                    ["bones"] = new JArray((meta.LinkedBones ?? []).Select(b => (JToken)b.Text)),
                });
            }
            foreach (var name in (mapping.GuidMap?.Keys.AsEnumerable() ?? []).Concat(mapping.UidMap?.Values.AsEnumerable() ?? []))
                if (seen.Add(name.Text)) curves.Add(new JObject { ["name"] = name.Text });
        }
        // Packages older than the per-curve LOD read as 0 everywhere; that means no limit.
        if (curves.All(c => ((int?)c["maxLod"] ?? 0) == 0))
            foreach (var c in curves.OfType<JObject>()) c.Remove("maxLod");
        frame.Header["curves"] = curves;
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

    /// Writes bytes into the frame and returns their `[offset, length]` range.
    private static JArray Bytes(Frame frame, byte[] data) => new(frame.Write(data), data.Length);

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
        // A valid additive is rebuilt on its base pose: by AdditiveRebuild when the base is another
        // sequence, by ConvertAnims when it is the reference pose. Anything else keeps the stored deltas.
        var additiveApplied = false;
        string? additiveError = null;
        CAnimSet? set = null;
        FTransform[][]? rebuilt = null;
        if (AdditiveRebuild.Applies(sequence))
        {
            // Additive against another sequence: rebuilt here, on the right base frames.
            try
            {
                rebuilt = AdditiveRebuild.Rebuild(sequence, out set);
                additiveApplied = true;
            }
            catch (Exception e) { additiveError = $"base pose did not convert ({e.Message.Split('\n')[0]})"; }
        }
        if (rebuilt is null) try
        {
            set = AnimConverter.ConvertAnims(sequence);
            additiveApplied = sequence.IsValidAdditive();
        }
        catch (Exception e) when (sequence.IsValidAdditive())
        {
            // The base pose did not read: keep the deltas and let the editor rebuild them.
            additiveError = $"base pose did not convert ({e.Message.Split('\n')[0]})";
            var type = sequence.AdditiveAnimType;
            sequence.AdditiveAnimType = EAdditiveAnimationType.AAT_None;
            try { set = AnimConverter.ConvertAnims(sequence); }
            finally { sequence.AdditiveAnimType = type; }
        }
        var seq = set?.Sequences.FirstOrDefault() ?? throw new InvalidDataException($"{sequence.Name} has no decodable tracks.");
        if (sequence.AdditiveAnimType != EAdditiveAnimationType.AAT_None && !additiveApplied)
            additiveError ??= $"base pose {sequence.RefPoseType} is not usable";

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
                if (rebuilt is not null && f < rebuilt.Length && b < rebuilt[f].Length)
                {
                    q = rebuilt[f][b].Rotation;
                    p = rebuilt[f][b].Translation;
                    s = rebuilt[f][b].Scale3D;
                }
                else track.GetBoneTransform(f, frames, ref q, ref p, ref s);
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
        // Keys sit on both ends of the sequence: N keys span N - 1 frames.
        frame.Header["fps"] = frames > 1 && sequence.SequenceLength > 0 ? (frames - 1) / sequence.SequenceLength : seq.FramesPerSecond;
        frame.Header["length"] = sequence.SequenceLength;
        frame.Header["additiveApplied"] = additiveApplied;
        if (additiveError is not null) frame.Header["additiveError"] = additiveError;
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
    /// The font file a font face keeps inline (UE4 font faces stored inside the font package).
    /// Header: { name, data: [offset, bytes] }.
    private static Frame FontFace(JObject req)
    {
        var face = LoadExport<CUE4Parse.UE4.Assets.Exports.Engine.Font.UFontFace>(req);
        var data = face.FontFaceData?.Data;
        // A face that streams its font (cooked with LoadingPolicy Stream, and every face before
        // inline font data existed) keeps it in a .ufont file beside the package.
        if (data is not { Length: > 0 })
        {
            var file = PackageFile(ReqPath(req));
            var dir = file.Path[..(file.Path.LastIndexOf('/') + 1)];
            foreach (var candidate in new[] { file.PathWithoutExtension + ".ufont", dir + face.Name + ".ufont" })
                if (Provider.TryGetGameFile(candidate, out var ufont) && ufont.Read() is { Length: > 0 } bytes)
                {
                    data = bytes;
                    break;
                }
        }
        if (data is not { Length: > 0 }) throw new InvalidDataException($"{face.Name} has no font data (inline or .ufont).");
        var frame = new Frame();
        frame.Header["name"] = face.Name;
        frame.Header["data"] = new JArray(frame.Write(data), data.Length);
        return frame;
    }

    private static Frame Audio(JObject req)
    {
        var obj = LoadExport<UObject>(req);
        string? format;
        byte[]? data;
        if (obj is UPrismSoundWave wave && wave.JoinLegacy(out var legacyFormat) is { } joined)
        {
            format = legacyFormat;
            data = SoundDecoder.Decompress(true, ref format, joined);
        }
        else SoundDecoder.Decode(obj, true, out format, out data);
        if (data is null || data.Length == 0) throw new InvalidDataException($"{obj.Name} has no audio data.");
        var frame = new Frame();
        frame.Header["name"] = obj.Name;
        frame.Header["format"] = format?.ToLowerInvariant() ?? "";
        frame.Header["data"] = new JArray(frame.Write(data), data.Length);
        return frame;
    }

    /// What Prism needs to rebuild a material's graph that only CUE4Parse can read: the package
    /// bytes (.uasset and .uexp back to back, `bytes`) and name map, the referenced textures, and
    /// with `switches` (default true) the static switch defaults and, for every other set of
    /// switch values an instance uses, the packages of instances that compiled it.
    private static Frame MaterialSource(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var material = LoadExport<UObject>(req);
        var log = new List<string>();
        var frame = new Frame();
        frame.Header["name"] = material.Name;
        if (MaterialDecompiler.MaterialPermutations.PackageBytes(Provider, file.PathWithoutExtension) is not { } own)
            throw new InvalidDataException($"{file.Path} is not a readable package.");
        frame.Header["bytes"] = new JArray(frame.Write(own.Bytes), own.Bytes.Length);
        frame.Header["names"] = new JArray(own.Names.Select(n => (JToken)n));
        // Interpolated UVs below this count are customized UVs the vertex shader computes.
        frame.Header["numCustomizedUVs"] = material.GetOrDefault("NumCustomizedUVs", 0);
        frame.Header["textures"] = new JArray(MaterialDecompiler.MaterialTextures.Referenced(material).Select(t => (JToken)t));
        if (req.Value<bool?>("switches") ?? true)
        {
            try { frame.Header["switches"] = MaterialDecompiler.MaterialPermutations.Sources(Provider, material, b => frame.Write(b), log); }
            catch (Exception e) { log.Add("static switches: " + e.Message); }
        }
        try { if (MaterialDecompiler.MaterialPermutations.Landscapes(Provider, material, b => frame.Write(b), log) is { } maps) frame.Header["landscapes"] = maps; }
        catch (Exception e) { log.Add("landscapes: " + e.Message); }
        if (log.Count > 0) frame.Header["log"] = new JArray(log.Take(20).Select(l => (JToken)l));
        return frame;
    }
}
