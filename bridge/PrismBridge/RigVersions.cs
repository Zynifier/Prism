using CUE4Parse.FileProvider.Objects;
using CUE4Parse.UE4.Assets;
using CUE4Parse.UE4.Assets.Exports.ControlRig;
using CUE4Parse.UE4.Assets.Objects;
using CUE4Parse.UE4.IO.Objects;
using CUE4Parse.UE4.Objects.Core.Serialization;
using CUE4Parse.UE4.Objects.RigVM;
using CUE4Parse.UE4.Objects.UObject;
using CUE4Parse.UE4.Readers;
using CUE4Parse.UE4.Versions;

namespace PrismBridge;

public static unsafe partial class Bridge
{
    // Fortnite 27.11 predates the rig serialization defaults CUE4Parse uses for UE 5.4.
    // Try that known layout only when the default read is incomplete. Do not change versions
    // on the mounted provider: other requests and dependency loads share it.
    private static IPackage ReadCookedPackage(GameFile file)
    {
        var provider = Provider;
        var original = provider.LoadPackage(file);
        if (file is not FIoStoreEntry entry || original is not IoPackage io || !io.Summary.bUnversioned ||
            entry.IsOptionalSegmentPackage || provider.Versions.Game != EGame.GAME_UE5_4)
            return original;

        var versions = provider.Versions.CustomVersions?.Versions ?? [];
        var rig = !versions.Any(v => v.Key == FControlRigObjectVersion.GUID);
        var vm = !versions.Any(v => v.Key == FRigVMObjectVersion.GUID);
        if (!rig && !vm) return original;

        var exports = new List<(int Index, string Type, string Name)>();
        for (var i = 0; i < io.ExportMapLength - io.OptionalSegmentExportCount; i++)
        {
            var export = io.ResolvePackageIndex(new FPackageIndex(io, i + 1));
            var type = export?.Class?.Name.Text;
            if (export is not null && type is "RigHierarchy" or "RigVM" or "ControlRigBlueprintGeneratedClass" or "RigVMBlueprintGeneratedClass")
                exports.Add((i, type, export.Name.Text));
        }
        if (exports.Count == 0) return original;

        var baseline = ReadRigExports(io, exports);
        if (baseline.All(complete => complete)) return original;

        try
        {
            var overrides = versions.ToList();
            if (rig) overrides.Add(new(FControlRigObjectVersion.GUID, (int)FControlRigObjectVersion.Type.RigHierarchyControlPreferredRotationOrderFlag));
            if (vm) overrides.Add(new(FRigVMObjectVersion.GUID, (int)FRigVMObjectVersion.Type.VMMemoryStorageStructSerialized));

            // Use a separate archive for each realm. The editor companion keeps its own versions.
            var archive = entry.CreateReader();
            archive.Versions = (VersionContainer)archive.Versions.Clone();
            archive.Versions.CustomVersions = new FCustomVersionContainer(overrides);

            var (bulk, optionalBulk) = PayloadReaders(entry);
            IoOptionalSegment? optional = null;
            if (io.HasOptionalSegment)
            {
                if (!provider.Files.TryGetOptionalSegmentPackage(entry.ChunkId.AsPackageId(), out var segment) ||
                    segment is not FIoStoreEntry companion) return original;
                var (companionBulk, companionOptionalBulk) = PayloadReaders(companion);
                var reader = companion.CreateReader();
                reader.Versions = (VersionContainer)reader.Versions.Clone();
                optional = new IoOptionalSegment(reader, companionBulk, companionOptionalBulk, companion.IoStoreReader.ContainerHeader);
            }

            var retry = new IoPackage(archive, entry.IoStoreReader.ContainerHeader, bulk, optionalBulk, provider, optional, io.ArchiveName);
            var restored = ReadRigExports(retry, exports);
            var improved = false;
            for (var i = 0; i < baseline.Length; i++)
            {
                if (baseline[i] && !restored[i]) return original;
                improved |= !baseline[i] && restored[i];
            }
            return improved ? retry : original;
        }
        catch (Exception)
        {
            return original;
        }

        (Func<FByteBulkDataHeader?, FArchive?>?, Func<FByteBulkDataHeader?, FArchive?>?) PayloadReaders(GameFile asset)
        {
            provider.Files.FindPayloads(asset, out _, out var bulk, out var optionalBulk);
            return (bulk.Count > 0 ? header => bulk[0].SafeCreateReader(header) : null,
                optionalBulk.Count > 0 ? header => optionalBulk[0].SafeCreateReader(header) : null);
        }
    }

    private static bool[] ReadRigExports(IoPackage package, List<(int Index, string Type, string Name)> exports)
    {
        FailureSink.EnsureInstalled();
        var heard = new List<(string Type, string Name, bool InProperties, string Error)>();
        var previous = FailureSink.Current;
        FailureSink.Current = heard;
        try
        {
            var complete = new bool[exports.Count];
            for (var i = 0; i < exports.Count; i++)
            {
                var entry = exports[i];
                try
                {
                    complete[i] = package.ExportsLazy[entry.Index].Value switch
                    {
                        URigHierarchy { Elements: { } elements } => Array.TrueForAll(elements, element => element is not null),
                        URigVM { ByteCodeStorage: not null } => true,
                        URigVMBlueprintGeneratedClass { VM.ByteCodeStorage: not null } => true,
                        _ => false,
                    };
                }
                catch (Exception) { }
            }
            for (var i = 0; i < exports.Count; i++)
                if (heard.Any(e => e.Type == exports[i].Type && e.Name == exports[i].Name)) complete[i] = false;
            return complete;
        }
        finally
        {
            FailureSink.Current = previous;
        }
    }
}
