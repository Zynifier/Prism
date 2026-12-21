// The "scan" request: reads one package the way an import would and reports what failed.
//
// For each package it times the export list (the JSON Refraction builds properties from) and
// collects every read failure CUE4Parse reports while reading it, then runs the decoder each
// export's class needs (texture, mesh, animation, audio, ...) and records the outcome. Material
// graphs are left to Prism, which decompiles them in Rust. Prism's
// headless `--scan` mode sends this for every package of a game to find what doesn't import.
using System.Diagnostics;
using System.Text;
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Assets.Exports.Animation;
using CUE4Parse.UE4.Assets.Exports.Engine.Font;
using CUE4Parse.UE4.Assets.Exports.Material;
using CUE4Parse.UE4.Assets.Exports.SkeletalMesh;
using CUE4Parse.UE4.Assets.Exports.Sound;
using CUE4Parse.UE4.Assets.Exports.StaticMesh;
using CUE4Parse.UE4.Assets.Exports.Texture;
using CUE4Parse.UE4.Objects.Engine.VectorField;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace PrismBridge;

public static unsafe partial class Bridge
{
    /// The decoder an import runs for an export of this class, or null when properties are all.
    private static string? DecodeOpFor(UObject obj) => obj switch
    {
        UTexture => "texture",
        UStaticMesh => "static_mesh",
        USkeletalMesh => "skeletal_mesh",
        USkeleton => "skeleton",
        UAnimSequence => "anim",
        USoundWave => "audio",
        UVectorFieldStatic => "vector_field",
        UFontFace => "font_face",
        UMaterial => "material_graph", // a material function keeps its expressions and has no shader map
        _ => null,
    };

    private static Frame Scan(JObject req)
    {
        var file = PackageFile(ReqPath(req));
        var decode = (bool?)req["decode"] ?? true;
        var frame = new Frame();
        frame.Header["path"] = file.PathWithoutExtension;

        FailureSink.EnsureInstalled();
        var heard = new List<(string Type, string Name, bool InProperties, string Error)>();
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        var watch = Stopwatch.StartNew();
        var exports = new JArray();
        var objects = new List<UObject>();
        try
        {
            var package = Provider.LoadPackage(file);
            var count = package is CUE4Parse.UE4.Assets.IoPackage io && io.HasOptionalSegment
                ? package.ExportMapLength - io.OptionalSegmentExportCount
                : package.ExportMapLength;
            for (var i = 0; i < count; i++)
            {
                try
                {
                    var obj = package.ExportsLazy[i].Value;
                    objects.Add(obj);
                    exports.Add(new JObject { ["name"] = obj.Name, ["type"] = obj.ExportType });
                }
                catch (Exception e)
                {
                    exports.Add(new JObject { ["index"] = i, ["error"] = Message(e) });
                }
            }
            var json = JsonConvert.SerializeObject(objects, CompactJson);
            frame.Header["jsonBytes"] = Encoding.UTF8.GetByteCount(json);
        }
        catch (Exception e)
        {
            frame.Header["error"] = Message(e);
        }
        finally
        {
            FailureSink.Current = previous;
        }
        frame.Header["packageMs"] = watch.Elapsed.TotalMilliseconds;
        frame.Header["exports"] = exports;
        frame.Header["readFailures"] = new JArray(heard.Select(h => new JObject
        {
            ["type"] = h.Type, ["name"] = h.Name, ["inProperties"] = h.InProperties, ["error"] = h.Error,
        }));

        var decodes = new JArray();
        if (decode)
        {
            foreach (var obj in objects)
            {
                if (DecodeOpFor(obj) is not { } op) continue;
                var one = new JObject { ["op"] = op, ["path"] = file.PathWithoutExtension, ["export"] = obj.Name };
                var entry = new JObject { ["export"] = obj.Name, ["type"] = obj.ExportType, ["op"] = op };
                if (op == "material_graph")
                {
                    // Decompiled by Prism (Rust), which asks for the material's source data itself.
                    entry["deferred"] = true;
                    decodes.Add(entry);
                    continue;
                }
                watch.Restart();
                try
                {
                    var result = op switch
                    {
                        "texture" => Texture(one),
                        "static_mesh" => StaticMesh(one),
                        "skeletal_mesh" => SkeletalMesh(one),
                        "skeleton" => SkeletonBones(one),
                        "anim" => Animation(one),
                        "audio" => Audio(one),
                        "vector_field" => VectorField(one),
                        _ => FontFace(one),
                    };
                    entry["ok"] = true;
                    entry["bytes"] = result.Length;
                    if (result.Header["warning"] is { } warning) entry["warning"] = warning;
                }
                catch (Exception e)
                {
                    entry["ok"] = false;
                    entry["error"] = Message(e);
                }
                entry["ms"] = watch.Elapsed.TotalMilliseconds;
                decodes.Add(entry);
            }
        }
        frame.Header["decodes"] = decodes;
        return frame;
    }

    private static string Message(Exception e) =>
        e.InnerException is null ? $"{e.GetType().Name}: {e.Message}" : $"{e.GetType().Name}: {e.Message} ({e.InnerException.Message})";
}
