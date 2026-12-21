// Editor-only companions: the optional segment (".o.uasset") that UEFN builds
// ship beside cooked packages. The editor wrote it, so its properties are
// numbered through the whole class and need the editor's layout (editor
// mappings, prepared by Prism) rather than the game's. The cooked exports are
// read with the game's mappings as usual; only the companion's exports are
// read under the editor mappings. Prism merges the two (app/src/companion.rs).

using System.Buffers.Binary;
using CUE4Parse.FileProvider;
using CUE4Parse.FileProvider.Objects;
using CUE4Parse.MappingsProvider;
using CUE4Parse.UE4.Assets;
using CUE4Parse.UE4.Assets.Exports;
using CUE4Parse.UE4.Assets.Exports.EdGraph;
using CUE4Parse.UE4.Assets.Exports.Material;
using CUE4Parse.UE4.Assets.Objects.Properties;
using CUE4Parse.UE4.Assets.Readers;
using CUE4Parse.UE4.Exceptions;
using CUE4Parse.UE4.Objects.Core.i18N;
using CUE4Parse.UE4.Objects.Core.Misc;
using CUE4Parse.UE4.Objects.Engine.EdGraph;
using CUE4Parse.UE4.Objects.UObject;
using CUE4Parse.UE4.Versions;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;
using Serilog;
using Serilog.Core;
using Serilog.Events;

namespace PrismBridge;

/// The file provider, with the mappings it answers swappable for the current thread.
/// A package asks its provider for mappings each time one of its exports is read, so
/// the companion's exports read under the editor layout while the override is on.
internal sealed class PrismProvider : DefaultFileProvider, IFileProvider
{
    [ThreadStatic] private static TypeMappings? _override;

    public PrismProvider(string directory, SearchOption option, VersionContainer versions, StringComparer comparer)
        : base(directory, option, versions, comparer) { }

    TypeMappings? IFileProvider.MappingsForGame => _override ?? MappingsContainer?.MappingsForGame;

    /// Packages this thread is constructing. Reading a package's export map resolves the classes
    /// of its exports, which loads the packages they come from; two Blueprints whose exports are
    /// instances of each other's classes (a widget and the widgets it lists) loaded each other
    /// forever. A package already being loaded is refused instead: the import keeps the name the
    /// importing package gives it, as any import of a package that cannot be loaded does.
    [ThreadStatic] private static HashSet<string>? _loading;

    /// Packages loaded during the current request, by path (null for one that failed to load).
    /// Nothing else keeps a loaded package, so without this every package a Blueprint imports
    /// was read again for each export that named one of its classes, and again for each of those
    /// packages' own imports: a widget whose list entries came from a large widget family took
    /// longer than any request may. Read with the game's own mappings only.
    [ThreadStatic] private static Dictionary<string, IPackage?>? _requestCache;

    /// Keeps the packages loaded until the returned scope ends; the bridge opens one per request.
    public static IDisposable CacheRequestPackages()
    {
        var previous = _requestCache;
        _requestCache = new Dictionary<string, IPackage?>(StringComparer.OrdinalIgnoreCase);
        return new Scope(() => _requestCache = previous);
    }

    /// Packages kept between requests, most recently used last. An import asks for the same
    /// package several times (its exports, then each export's decoded payload, and the resolver
    /// its references), and dependency loads reach the same engine and parent packages over and
    /// over; parsing each once is most of the time an import spends in the bridge. Only packages
    /// read with the game's own mappings are kept. Bounded by count, since a package grows as its
    /// exports are read.
    private readonly LinkedList<(string Path, IPackage Package)> _shared = new();
    private readonly Dictionary<string, LinkedListNode<(string Path, IPackage Package)>> _sharedIndex = new(StringComparer.OrdinalIgnoreCase);
    private readonly object _sharedLock = new();
    public int SharedCapacity { get; set; } = 64;

    private bool TryShared(string path, out IPackage package)
    {
        lock (_sharedLock)
        {
            if (_sharedIndex.TryGetValue(path, out var node))
            {
                _shared.Remove(node);
                _shared.AddLast(node);
                package = node.Value.Package;
                return true;
            }
        }
        package = null!;
        return false;
    }

    private void KeepShared(string path, IPackage package)
    {
        if (SharedCapacity <= 0) return;
        lock (_sharedLock)
        {
            if (_sharedIndex.ContainsKey(path)) return;
            _sharedIndex[path] = _shared.AddLast((path, package));
            while (_shared.Count > SharedCapacity)
            {
                _sharedIndex.Remove(_shared.First!.Value.Path);
                _shared.RemoveFirst();
            }
        }
    }

    /// Forgets every kept package (after the game's read settings change).
    public void ClearShared()
    {
        lock (_sharedLock)
        {
            _shared.Clear();
            _sharedIndex.Clear();
        }
    }

    public override IPackage LoadPackage(GameFile file)
    {
        var gameMappings = _override is null;
        var cache = gameMappings ? _requestCache : null;
        if (cache is not null && cache.TryGetValue(file.Path, out var known))
            return known ?? throw new InvalidOperationException($"{file.Path} could not be loaded.");
        if (gameMappings && TryShared(file.Path, out var shared))
        {
            if (cache is not null) cache[file.Path] = shared;
            return shared;
        }

        var loading = _loading ??= new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (!loading.Add(file.Path))
            throw new InvalidOperationException($"{file.Path} is already being loaded (its imports lead back to it).");
        try
        {
            var package = base.LoadPackage(file);
            if (cache is not null) cache[file.Path] = package;
            if (gameMappings) KeepShared(file.Path, package);
            return package;
        }
        catch when (cache is not null)
        {
            cache[file.Path] = null;
            throw;
        }
        finally
        {
            loading.Remove(file.Path);
        }
    }

    public static IDisposable UseMappings(TypeMappings? mappings)
    {
        var previous = _override;
        _override = mappings;
        return new Scope(() => _override = previous);
    }

    private sealed class Scope(Action restore) : IDisposable
    {
        public void Dispose() => restore();
    }
}

public static unsafe partial class Bridge
{
    /// Editor mappings loaded with the game, or null when the build has none.
    private static TypeMappings? _editorMappings;

    /// The package's companion exports, read with the editor layout, as a JSON array, and
    /// which of them failed to read (by position, true when it failed inside its properties).
    /// Null when the package has no companion or no editor layout is known.
    internal static (string Json, JObject Failed)? ReadCompanion(IPackage package)
    {
        if (_editorMappings is null || package is not IoPackage io || !io.HasOptionalSegment) return null;

        FailureSink.EnsureInstalled();
        var first = Math.Max(0, package.ExportMapLength - io.OptionalSegmentExportCount);
        var exports = new List<UObject>();
        var failed = new JObject();
        var heard = new List<(string Type, string Name, bool InProperties, string Error)>();
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        try
        {
            using var _ = PrismProvider.UseMappings(_editorMappings);
            for (var i = first; i < package.ExportMapLength; i++)
            {
                var before = heard.Count;
                UObject export;
                try { export = package.ExportsLazy[i].Value; }
                catch (Exception) { continue; }

                // The compiled shader maps are most of a material and nothing reads them.
                if (export is UMaterialInterface material) material.LoadedMaterialResources?.Clear();
                var index = exports.Count;
                exports.Add(export);
                for (var at = before; at < heard.Count; at++)
                {
                    if (heard[at].Type != export.ExportType || heard[at].Name != export.Name) continue;
                    failed[index.ToString()] = ((bool?)failed[index.ToString()] ?? false) || heard[at].InProperties;
                }
            }
            return (JsonConvert.SerializeObject(exports, CompactJson), failed);
        }
        finally
        {
            FailureSink.Current = previous;
        }
    }

    /// Registers the readers for editor data that CUE4Parse reads differently or not at all.
    internal static void RegisterEditorReaders()
    {
        // Every graph node derives from EdGraphNode, where the search for a reader ends up.
        ObjectTypeRegistry.RegisterClass("EdGraphNode", typeof(UPrismGraphNode));
        // Streamed sound waves cooked before UE 4.19 (see SoundLayouts.cs).
        ObjectTypeRegistry.RegisterClass("SoundWave", typeof(UPrismSoundWave));
        foreach (var type in new[]
                 {
                     "NiagaraDataInterfaceCurve", "NiagaraDataInterfaceVector2DCurve", "NiagaraDataInterfaceVectorCurve",
                     "NiagaraDataInterfaceVector4Curve", "NiagaraDataInterfaceColorCurve"
                 })
        {
            ObjectTypeRegistry.RegisterClass(type, typeof(UPrismNiagaraCurve));
        }
    }

    /// Hears CUE4Parse's "Could not read X named Y correctly" for whichever read is listening on this thread.
    internal sealed class FailureSink : ILogEventSink
    {
        [ThreadStatic] public static List<(string Type, string Name, bool InProperties, string Error)>? Current;
        private static bool _installed;
        private static readonly object InstallLock = new();

        public static void EnsureInstalled()
        {
            lock (InstallLock)
            {
                if (_installed) return;
                Log.Logger = new LoggerConfiguration().MinimumLevel.Error().WriteTo.Sink(new FailureSink()).CreateLogger();
                // CUE4Parse keeps the logger it saw when first used, so give it this one explicitly.
                CUE4Parse.CUE4ParseLog.UseLogger(Log.Logger);
                _installed = true;
            }
        }

        public void Emit(LogEvent logEvent)
        {
            if (Current is not { } heard || logEvent.Level < LogEventLevel.Error) return;
            if (!logEvent.MessageTemplate.Text.StartsWith("Could not read {0} named {1} correctly", StringComparison.Ordinal))
            {
                heard.Add(("", "", false, logEvent.RenderMessage() + (logEvent.Exception is { } other ? ": " + other.Message : "")));
                return;
            }
            if (!logEvent.Properties.TryGetValue("0", out var type) || type is not ScalarValue { Value: string typeName }) return;
            var name = logEvent.Properties.TryGetValue("1", out var n) && n is ScalarValue { Value: string s } ? s : "";
            // Properties are read by UObject.DeserializeProperties*; a failure under them has one on its stack.
            var inProperties = logEvent.Exception?.ToString().Contains("DeserializeProperties", StringComparison.Ordinal) == true;
            heard.Add((typeName, name, inProperties, logEvent.Exception?.Message ?? ""));
        }
    }
}

/// A Niagara curve data interface whose lookup table is dropped when its size does not match
/// its sample count: a mismatched layout reads neighbouring bytes as a huge table.
public sealed class UPrismNiagaraCurve : UObject
{
    public override void Deserialize(FAssetArchive Ar, long validPos)
    {
        try { base.Deserialize(Ar, validPos); }
        finally { RemoveInvalidLookupTable(); }
    }

    private void RemoveInvalidLookupTable()
    {
        var samplesMinusOne = GetOrDefault<float>("LUTNumSamplesMinusOne", -1);
        var channels = ExportType switch
        {
            "NiagaraDataInterfaceCurve" => 1,
            "NiagaraDataInterfaceVector2DCurve" => 2,
            "NiagaraDataInterfaceVectorCurve" => 3,
            "NiagaraDataInterfaceColorCurve" or "NiagaraDataInterfaceVector4Curve" => 4,
            _ => 0,
        };
        if (channels == 0) return;
        Properties.RemoveAll(p =>
            p.Name.Text == "ShaderLUT" && p.Tag is ArrayProperty { Value.Properties.Count: > 4096 } table &&
            (!float.IsFinite(samplesMinusOne) || samplesMinusOne < 0 || samplesMinusOne != MathF.Truncate(samplesMinusOne) ||
             ((double)samplesMinusOne + 1) * channels != table.Value.Properties.Count));
    }
}

/// An editor graph node with its pins. The pins follow the properties in their own format,
/// and are read whenever the package has that format: optional segments are flagged as
/// filtering editor-only data while carrying it, so CUE4Parse's own node skipped them.
public class UPrismGraphNode : UObject
{
    private SerializedPin?[] _pins = [];
    private bool _hasPins;
    private bool _incompleteProperties;

    public override void Deserialize(FAssetArchive Ar, long validPos)
    {
        var start = Ar.Position;
        try
        {
            base.Deserialize(Ar, validPos);
        }
        catch (Exception e) when (Ar.HasUnversionedProperties &&
                                  e is ParserException or ArgumentException or IndexOutOfRangeException or EndOfStreamException)
        {
            _incompleteProperties = true;
            if (!ReadPins(Ar, start, -1, validPos)) throw;
            return;
        }

        var propertiesEnd = Ar.Position;
        if (!ReadPins(Ar, start, propertiesEnd, validPos)) Ar.Position = propertiesEnd;
    }

    private bool ReadPins(FAssetArchive Ar, long start, long propertiesEnd, long end)
    {
        if (FBlueprintsObjectVersion.Get(Ar) < FBlueprintsObjectVersion.Type.EdGraphPinOptimized) return false;
        _hasPins = GraphPinReader.TryRead(Ar, start, propertiesEnd, end, GetPathName(), out _pins);
        return _hasPins;
    }

    protected override void WriteJson(JsonWriter writer, JsonSerializer serializer)
    {
        base.WriteJson(writer, serializer);
        if (_incompleteProperties)
        {
            writer.WritePropertyName("EditorPropertiesIncomplete");
            writer.WriteValue(true);
        }
        if (!_hasPins) return;
        writer.WritePropertyName("Pins");
        writer.WriteStartArray();
        foreach (var pin in _pins)
        {
            if (pin is null) writer.WriteNull();
            else pin.Write(writer, serializer);
        }
        writer.WriteEndArray();
    }
}

/// A pin as written by its owning node (UEdGraphPin::Serialize).
internal sealed class SerializedPin : UEdGraphPinReference
{
    public readonly FName PinName;
    public readonly FText? PinFriendlyName;
    public readonly int SourceIndex = -1;
    public readonly string PinToolTip;
    public readonly EEdGraphPinDirection Direction;
    public readonly FEdGraphPinType PinType;
    public readonly string DefaultValue;
    public readonly string AutogeneratedDefaultValue;
    public readonly FPackageIndex DefaultObject;
    public readonly FText DefaultTextValue;
    public readonly UEdGraphPinReference?[] LinkedTo;
    public readonly UEdGraphPinReference?[] SubPins;
    public readonly UEdGraphPinReference? ParentPin;
    public readonly UEdGraphPinReference? ReferencePassThroughConnection;
    public readonly FGuid PersistentGuid;
    public readonly uint BitField;

    public SerializedPin(FAssetArchive Ar, bool editorFields, long end) : base(Ar)
    {
        PinName = FFrameworkObjectVersion.Get(Ar) >= FFrameworkObjectVersion.Type.PinsStoreFName ? Ar.ReadFName() : new FName(Ar.ReadFString());
        if (editorFields) PinFriendlyName = new FText(Ar);
        if (FUE5MainStreamObjectVersion.Get(Ar) >= FUE5MainStreamObjectVersion.Type.EdGraphPinSourceIndex) SourceIndex = Ar.Read<int>();
        PinToolTip = Ar.ReadFString();
        Direction = Ar.Read<EEdGraphPinDirection>();
        PinType = new FEdGraphPinType(Ar);
        DefaultValue = Ar.ReadFString();
        AutogeneratedDefaultValue = Ar.ReadFString();
        DefaultObject = new FPackageIndex(Ar);
        DefaultTextValue = new FText(Ar);
        LinkedTo = GraphPinReader.ReadReferences(Ar, end);
        SubPins = GraphPinReader.ReadReferences(Ar, end);
        ParentPin = GraphPinReader.ReadReference(Ar);
        ReferencePassThroughConnection = GraphPinReader.ReadReference(Ar);
        if (!editorFields) return;
        PersistentGuid = Ar.Read<FGuid>();
        BitField = Ar.Read<uint>();
    }

    private static void WriteReference(JsonWriter writer, JsonSerializer serializer, UEdGraphPinReference? reference)
    {
        if (reference is null)
        {
            writer.WriteNull();
            return;
        }
        writer.WriteStartObject();
        writer.WritePropertyName("OwningNode");
        serializer.Serialize(writer, reference.OwningNode);
        writer.WritePropertyName("PinId");
        writer.WriteValue(reference.PinId.ToString(EGuidFormats.UniqueObjectGuid));
        writer.WriteEndObject();
    }

    public void Write(JsonWriter writer, JsonSerializer serializer)
    {
        writer.WriteStartObject();
        writer.WritePropertyName("PinId");
        writer.WriteValue(PinId.ToString(EGuidFormats.UniqueObjectGuid));
        writer.WritePropertyName("PinName");
        writer.WriteValue(PinName.Text);
        if (PinFriendlyName is not null)
        {
            writer.WritePropertyName("PinFriendlyName");
            serializer.Serialize(writer, PinFriendlyName);
        }
        writer.WritePropertyName("SourceIndex");
        writer.WriteValue(SourceIndex);
        writer.WritePropertyName("PinToolTip");
        writer.WriteValue(PinToolTip);
        writer.WritePropertyName("Direction");
        writer.WriteValue(Direction.ToString());
        writer.WritePropertyName("PinType");
        serializer.Serialize(writer, PinType);
        writer.WritePropertyName("DefaultValue");
        writer.WriteValue(DefaultValue);
        writer.WritePropertyName("AutogeneratedDefaultValue");
        writer.WriteValue(AutogeneratedDefaultValue);
        writer.WritePropertyName("DefaultObject");
        serializer.Serialize(writer, DefaultObject);
        writer.WritePropertyName("DefaultTextValue");
        serializer.Serialize(writer, DefaultTextValue);
        writer.WritePropertyName("LinkedTo");
        writer.WriteStartArray();
        foreach (var r in LinkedTo) WriteReference(writer, serializer, r);
        writer.WriteEndArray();
        writer.WritePropertyName("SubPins");
        writer.WriteStartArray();
        foreach (var r in SubPins) WriteReference(writer, serializer, r);
        writer.WriteEndArray();
        writer.WritePropertyName("ParentPin");
        WriteReference(writer, serializer, ParentPin);
        writer.WritePropertyName("ReferencePassThroughConnection");
        WriteReference(writer, serializer, ReferencePassThroughConnection);
        writer.WritePropertyName("PersistentGuid");
        writer.WriteValue(PersistentGuid.ToString(EGuidFormats.UniqueObjectGuid));
        writer.WritePropertyName("BitField");
        writer.WriteValue(BitField);
        writer.WriteEndObject();
    }
}

/// Finds and reads the pin array after a node's properties. When the properties could not be
/// read (unversioned data under an unknown layout) the array is searched for: the owning-node
/// format repeats the node's index and the pin's GUID before every pin.
internal static class GraphPinReader
{
    private const int ReferenceSize = sizeof(int) + 16;
    private const int OwningHeaderSize = sizeof(int) * 2 + ReferenceSize * 2;
    private const int MaxExportBytes = 512 * 1024;

    public static bool TryRead(FAssetArchive archive, long start, long propertiesEnd, long end, string nodePath, out SerializedPin?[] pins)
    {
        pins = [];
        if (archive.Owner is null || end <= start || end - start > MaxExportBytes || end > archive.Length) return false;

        // A clone keeps the package realm (name map, flags) of the node's own archive.
        var reader = (FAssetArchive)archive.Clone();
        // Optional segments keep the editor pin fields while flagged as filtering editor-only data.
        var editorFields = !archive.IsFilterEditorOnly || archive.Owner is IoPackage { HasOptionalSegment: true };

        if (propertiesEnd >= start && propertiesEnd <= end - sizeof(int) &&
            (TryReadAt(reader, propertiesEnd, end, editorFields, nodePath, out pins) ||
             TryReadAt(reader, propertiesEnd, end, !editorFields, nodePath, out pins)))
        {
            archive.Position = reader.Position;
            return true;
        }

        if (!archive.HasUnversionedProperties) return false;

        reader.Position = start;
        var data = reader.ReadBytes((int)(end - start));
        for (var offset = 0; offset + OwningHeaderSize <= data.Length; offset++)
        {
            var remaining = data.AsSpan(offset);
            var count = BinaryPrimitives.ReadInt32LittleEndian(remaining);
            if (count <= 0 || count > (remaining.Length - sizeof(int)) / sizeof(int)
                || BinaryPrimitives.ReadInt32LittleEndian(remaining[4..]) != 0
                || !remaining.Slice(8, ReferenceSize).SequenceEqual(remaining.Slice(8 + ReferenceSize, ReferenceSize))) continue;

            var ownerIndex = BinaryPrimitives.ReadInt32LittleEndian(remaining[8..]);
            if (!OwnsPins(reader, ownerIndex, nodePath)) continue;

            var at = start + offset;
            if ((!TryReadAt(reader, at, end, editorFields, nodePath, out var candidate) || reader.Position != end)
                && (!TryReadAt(reader, at, end, !editorFields, nodePath, out candidate) || reader.Position != end)) continue;

            pins = candidate;
            archive.Position = end;
            return true;
        }
        return false;
    }

    private static bool OwnsPins(FAssetArchive archive, int ownerIndex, string path) =>
        ownerIndex > 0 && ownerIndex <= archive.Owner!.ExportMapLength
        && string.Equals(new FPackageIndex(archive, ownerIndex).ResolvedObject?.GetPathName(), path, StringComparison.OrdinalIgnoreCase);

    private static bool TryReadAt(FAssetArchive archive, long at, long end, bool editorFields, string nodePath, out SerializedPin?[] pins)
    {
        archive.Position = at;
        pins = [];
        try
        {
            var count = ReadCount(archive, end);
            if (count == 0) return archive.Position == end;

            var result = new SerializedPin?[count];
            var owner = 0;
            var ids = new HashSet<FGuid>();
            for (var i = 0; i < count; i++)
            {
                if (archive.ReadBoolean()) continue;
                var reference = new UEdGraphPinReference(archive);
                if (owner == 0)
                {
                    owner = reference.OwningNode.Index;
                    if (!OwnsPins(archive, owner, nodePath)) return false;
                }
                if (reference.OwningNode.Index != owner || !reference.PinId.IsValid() || !ids.Add(reference.PinId)) return false;
                var pin = new SerializedPin(archive, editorFields, end);
                if (pin.OwningNode.Index != owner || pin.PinId != reference.PinId ||
                    pin.Direction is not (EEdGraphPinDirection.EGPD_Input or EEdGraphPinDirection.EGPD_Output)) return false;
                if (archive.Position > end) return false;
                result[i] = pin;
            }
            if (owner == 0 || archive.Position > end) return false;
            pins = result;
            return true;
        }
        catch (Exception e) when (e is ParserException or ArgumentException or IndexOutOfRangeException or EndOfStreamException or OverflowException)
        {
            return false;
        }
    }

    private static int ReadCount(FAssetArchive archive, long end)
    {
        var count = archive.Read<int>();
        if (count < 0 || count > (end - archive.Position) / sizeof(int)) throw new ParserException(archive, "Invalid graph pin array length");
        return count;
    }

    public static UEdGraphPinReference? ReadReference(FAssetArchive archive) =>
        archive.ReadBoolean() ? null : new UEdGraphPinReference(archive);

    public static UEdGraphPinReference?[] ReadReferences(FAssetArchive archive, long end)
    {
        var length = ReadCount(archive, end);
        var references = new UEdGraphPinReference?[length];
        for (var i = 0; i < length; i++) references[i] = ReadReference(archive);
        return references;
    }
}
