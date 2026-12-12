// Streamed sound wave layouts CUE4Parse does not read.
//
// Before UE 4.19 a cooked streamed chunk held its flags, the bulk data and one size; CUE4Parse
// always reads a second size (AudioDataSize), runs off the chunk table and the wave ends up with
// no audio. This reader tries CUE4Parse's layout first and falls back to the older one, keeping
// the chunks itself; Audio() joins them like SoundDecoder does for the newer layout.
using CUE4Parse.UE4.Assets.Exports.Sound;
using CUE4Parse.UE4.Assets.Objects;
using CUE4Parse.UE4.Assets.Readers;
using CUE4Parse.UE4.Objects.UObject;

namespace PrismBridge;

public sealed class UPrismSoundWave : USoundWave
{
    /// Audio format and chunk bytes read with the pre-4.19 layout; null when CUE4Parse's read worked.
    public string? LegacyFormat { get; private set; }
    public List<byte[]>? LegacyChunks { get; private set; }

    protected override void SerializeCookedPlatformData(FAssetArchive Ar)
    {
        var start = Ar.Position;
        try
        {
            base.SerializeCookedPlatformData(Ar);
            if (RunningPlatformData is { } data && Plausible(data)) return;
        }
        catch (Exception)
        {
            // Read again below with the older layout.
        }

        Ar.Position = start;
        var count = Ar.Read<int>();
        var format = Ar.ReadFName();
        if (count < 0 || count > 1 << 16) throw new InvalidDataException($"{Name}: {count} streamed chunks");
        var chunks = new List<byte[]>(count);
        for (var i = 0; i < count; i++)
        {
            _ = Ar.Read<int>(); // bCooked
            var bulk = new FByteBulkData(Ar);
            var size = Ar.Read<int>();
            var bytes = bulk.Data ?? [];
            chunks.Add(size >= 0 && size < bytes.Length ? bytes[..size] : bytes);
        }
        LegacyFormat = format.Text;
        LegacyChunks = chunks;
    }

    private static bool Plausible(FStreamedAudioPlatformData data) =>
        data.NumChunks >= 0 && data.Chunks.Length == data.NumChunks &&
        data.Chunks.All(c => c.BulkData?.Data is { } bytes && c.AudioDataSize >= 0 && c.AudioDataSize <= bytes.Length);

    /// The joined audio of a wave read with the older layout, or null.
    public byte[]? JoinLegacy(out string format)
    {
        format = LegacyFormat ?? "";
        if (LegacyChunks is not { Count: > 0 } chunks) return null;
        var all = new byte[chunks.Sum(c => c.Length)];
        var offset = 0;
        foreach (var chunk in chunks)
        {
            Buffer.BlockCopy(chunk, 0, all, offset, chunk.Length);
            offset += chunk.Length;
        }
        return all;
    }
}
