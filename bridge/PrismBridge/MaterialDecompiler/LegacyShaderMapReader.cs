// Reads the inline shader maps a cooked pre-4.25 material keeps, straight from its package bytes.
//
// CUE4Parse does not read them before UE 4.25, so this works on the raw file (header + exports,
// in which every offset the cooker wrote is absolute). It finds each map by its FriendlyName
// FString followed by a uniform expression set, checks the set by the "Compiling <name>:"
// DebugDescription that ends its compilation output, then walks the shaders: every shader
// starts with its type name and the absolute offset of its end, so a shader whose fields are
// not all understood is still skipped exactly. Of each shader it keeps what the pixel shader
// analysis needs: the material uniform buffer slot (the first field FMaterialShader writes)
// and the code (FShaderResource, the last thing the shader writes; zlib-compressed when its
// stored size differs from the uncompressed one).
//
// Layout notes (UE 4.16, Fortnite 1.7.2; later 4.x builds are tried with the variants below):
//   FUniformExpressionSet: vectors, scalars, 2D textures, cube textures, parameter collections,
//   four per-frame arrays; 4.17+ insert external textures, 4.20+ volume textures.
//   Expression nodes are an FName type followed by their fields; constants carry a value-type
//   byte and folded math / length a value-type uint32.
using System.Buffers.Binary;
using System.IO.Compression;
using System.Text;
using CUE4Parse.UE4.Objects.Core.Math;
using CUE4Parse.UE4.Objects.Core.Misc;

namespace PrismBridge.MaterialDecompiler;

public static class LegacyShaderMapReader
{
    /// <summary>Set layouts tried, oldest first.</summary>
    private enum SetLayout { UE416, UE417, UE420 }

    private sealed class Cursor(byte[] data, string[] names)
    {
        public readonly byte[] Data = data;
        public readonly string[] Names = names;
        public int Pos;

        public bool Has(int n) => Pos >= 0 && Pos + n <= Data.Length;
        private void Need(int n)
        {
            if (!Has(n)) throw new InvalidDataException("read past the end");
        }
        public int I32() { Need(4); var v = BinaryPrimitives.ReadInt32LittleEndian(Data.AsSpan(Pos)); Pos += 4; return v; }
        public uint U32() => (uint)I32();
        public ushort U16() { Need(2); var v = BinaryPrimitives.ReadUInt16LittleEndian(Data.AsSpan(Pos)); Pos += 2; return v; }
        public byte U8() { Need(1); return Data[Pos++]; }
        public float F32() { Need(4); var v = BinaryPrimitives.ReadSingleLittleEndian(Data.AsSpan(Pos)); Pos += 4; return v; }
        public bool Bool()
        {
            var v = U32();
            if (v > 1) throw new InvalidDataException($"invalid bool {v}");
            return v == 1;
        }
        public string Name()
        {
            var index = I32();
            var number = I32();
            if (index < 0 || index >= Names.Length || number < 0 || number > 1 << 20) throw new InvalidDataException($"invalid name {index}");
            return number == 0 ? Names[index] : $"{Names[index]}_{number - 1}";
        }
        public FLinearColor Color() => new(F32(), F32(), F32(), F32());
        public FGuid Guid()
        {
            Need(16);
            var g = new FGuid(U32(), U32(), U32(), U32());
            return g;
        }
        public string? FString()
        {
            var len = I32();
            if (len == 0) return "";
            if (len > 0)
            {
                if (len > 1 << 20) throw new InvalidDataException("string too long");
                Need(len);
                var s = Encoding.Latin1.GetString(Data, Pos, len - 1);
                Pos += len;
                return s;
            }
            var chars = -len;
            if (chars > 1 << 20) throw new InvalidDataException("string too long");
            Need(chars * 2);
            var u = Encoding.Unicode.GetString(Data, Pos, (chars - 1) * 2);
            Pos += chars * 2;
            return u;
        }
    }

    /// <summary>
    /// Every inline shader map of the material `friendlyName` in `file` (the package header and
    /// its exports back to back, as stored). Maps that fail to read are left out.
    /// </summary>
    public static List<FMaterialShaderMapLegacy> ReadAll(byte[] file, string[] names, string friendlyName, List<string>? log = null)
    {
        var result = new List<FMaterialShaderMapLegacy>();
        var needle = new byte[4 + friendlyName.Length + 1];
        BinaryPrimitives.WriteInt32LittleEndian(needle, friendlyName.Length + 1);
        Encoding.Latin1.GetBytes(friendlyName, needle.AsSpan(4));
        var anchor = Encoding.Latin1.GetBytes($"Compiling {friendlyName}: ");

        var at = 0;
        while ((at = file.AsSpan(at).IndexOf(needle) is var i && i >= 0 ? at + i : -1) >= 0)
        {
            var start = at;
            at += needle.Length;
            // The compilation output follows the name: a vector expression count, then (when
            // there is one) an FName naming an FMaterialUniformExpression class.
            var c = new Cursor(file, names) { Pos = start + needle.Length };
            if (!LooksLikeSet(c)) continue;
            foreach (var layout in new[] { SetLayout.UE416, SetLayout.UE417, SetLayout.UE420 })
            {
                c.Pos = start + needle.Length;
                try
                {
                    var set = ReadSet(c, layout);
                    if (!SkipToAnchor(c, anchor)) continue;
                    var map = new FMaterialShaderMapLegacy
                    {
                        FriendlyName = friendlyName,
                        ShaderPlatform = start >= 4 ? BinaryPrimitives.ReadInt32LittleEndian(file.AsSpan(start - 4)) : -1,
                    };
                    map.MaterialCompilationOutput.UniformExpressionSet = set;
                    map.DebugDescription = c.FString() ?? "";
                    ReadShaders(c, map, log);
                    result.Add(map);
                    at = Math.Max(at, c.Pos);
                    break;
                }
                catch (Exception e)
                {
                    log?.Add($"{friendlyName} @{start} ({layout}): {e.Message}");
                }
            }
        }
        return result;
    }

    private static bool LooksLikeSet(Cursor c)
    {
        if (!c.Has(12)) return false;
        var save = c.Pos;
        try
        {
            var count = c.I32();
            if (count is < 0 or > 4096) return false;
            if (count == 0) return true;
            return c.Name().StartsWith("FMaterialUniformExpression", StringComparison.Ordinal);
        }
        catch (Exception) { return false; }
        finally { c.Pos = save; }
    }

    private static FUniformExpressionSetLegacy ReadSet(Cursor c, SetLayout layout)
    {
        var set = new FUniformExpressionSetLegacy
        {
            UniformVectorExpressions = ReadExpressions(c),
            UniformScalarExpressions = ReadExpressions(c),
            Uniform2DTextureExpressions = ReadExpressions(c),
            UniformCubeTextureExpressions = ReadExpressions(c),
        };
        if (layout >= SetLayout.UE420) set.UniformVolumeTextureExpressions = ReadExpressions(c);
        if (layout >= SetLayout.UE417) set.UniformExternalTextureExpressions = ReadExpressions(c);
        var collections = c.I32();
        if (collections is < 0 or > 64) throw new InvalidDataException($"{collections} parameter collections");
        set.ParameterCollections = new FGuid[collections];
        for (var i = 0; i < collections; i++) set.ParameterCollections[i] = c.Guid();
        if (layout < SetLayout.UE420)
            for (var i = 0; i < 4; i++) ReadExpressions(c); // per-frame (previous) scalar/vector expressions
        return set;
    }

    private static FMaterialUniformExpressionLegacy[] ReadExpressions(Cursor c)
    {
        var count = c.I32();
        if (count is < 0 or > 4096) throw new InvalidDataException($"{count} uniform expressions");
        var result = new FMaterialUniformExpressionLegacy[count];
        for (var i = 0; i < count; i++) result[i] = ReadExpression(c, 0);
        return result;
    }

    private static readonly string[] FoldedMathOps = ["Add", "Sub", "Mul", "Div", "Dot", "Cross"];
    private static readonly string[] TrigMathOps = ["Sin", "Cos", "Tan", "Asin", "Acos", "Atan", "Atan2"];

    private static FMaterialUniformExpressionLegacy ReadExpression(Cursor c, int depth)
    {
        if (depth > 256) throw new InvalidDataException("expression tree too deep");
        var e = new FMaterialUniformExpressionLegacy { TypeName = c.Name() };
        void Child(string slot) => e.Operands.Add(new(slot, ReadExpression(c, depth + 1)));
        void Param()
        {
            e.ParameterName = c.Name();
            e.ParameterAssociation = 2; // global
            e.ParameterIndex = -1;
            e.Values.Add(new("Parameter", e.ParameterName));
        }
        void TextureBase()
        {
            e.TextureIndex = c.I32();
            e.SamplerSource = c.I32();
            e.Values.Add(new("Texture Index", e.TextureIndex.ToString()));
        }
        switch (e.TypeName)
        {
            case "FMaterialUniformExpressionConstant":
                e.ConstantValue = c.Color();
                c.U8(); // value type
                e.Values.Add(new("Value", e.ConstantValue.Value.ToString()));
                break;
            case "FMaterialUniformExpressionTime": e.OpName = "Time"; break;
            case "FMaterialUniformExpressionRealTime": e.OpName = "RealTime"; break;
            case "FMaterialUniformExpressionVectorParameter":
                Param();
                e.VectorDefault = c.Color();
                break;
            case "FMaterialUniformExpressionScalarParameter":
                Param();
                e.ScalarDefault = c.F32();
                break;
            case "FMaterialUniformExpressionTexture":
            case "FMaterialUniformExpressionFlipBookTextureParameter":
                TextureBase();
                break;
            case "FMaterialUniformExpressionTextureParameter":
                Param();
                TextureBase();
                break;
            case "FMaterialUniformExpressionExternalTexture":
                e.TextureIndex = c.I32();
                c.Guid();
                break;
            case "FMaterialUniformExpressionExternalTextureParameter":
                e.ParameterName = c.Name();
                e.TextureIndex = c.I32();
                c.Guid();
                break;
            case "FMaterialUniformExpressionSine":
                Child("X");
                e.OpName = c.Bool() ? "Cos" : "Sin";
                break;
            case "FMaterialUniformExpressionTrigMath":
            {
                Child("X");
                Child("Y");
                var op = c.U8();
                e.OpName = op < TrigMathOps.Length ? TrigMathOps[op] : $"Trig{op}";
                break;
            }
            case "FMaterialUniformExpressionSquareRoot": e.OpName = "Sqrt"; Child("X"); break;
            case "FMaterialUniformExpressionLength":
                e.OpName = "Length";
                Child("X");
                c.U32(); // value type
                break;
            case "FMaterialUniformExpressionLogarithm2": e.OpName = "Log2"; Child("X"); break;
            case "FMaterialUniformExpressionLogarithm10": e.OpName = "Log10"; Child("X"); break;
            case "FMaterialUniformExpressionFoldedMath":
            {
                Child("A");
                Child("B");
                var op = c.U8();
                e.OpName = op < FoldedMathOps.Length ? FoldedMathOps[op] : $"Math{op}";
                c.U32(); // value type
                break;
            }
            case "FMaterialUniformExpressionPeriodic": e.OpName = "Periodic"; Child("X"); break;
            case "FMaterialUniformExpressionAppendVector":
                e.OpName = "Append";
                Child("A");
                Child("B");
                e.NumComponentsA = (int)c.U32();
                break;
            case "FMaterialUniformExpressionMin": e.OpName = "Min"; Child("A"); Child("B"); break;
            case "FMaterialUniformExpressionMax": e.OpName = "Max"; Child("A"); Child("B"); break;
            case "FMaterialUniformExpressionClamp": e.OpName = "Clamp"; Child("Input"); Child("Min"); Child("Max"); break;
            case "FMaterialUniformExpressionSaturate": e.OpName = "Saturate"; Child("Input"); break;
            case "FMaterialUniformExpressionComponentSwizzle":
            {
                e.OpName = "Swizzle";
                Child("X");
                var s = new List<int>();
                for (var i = 0; i < 4; i++)
                {
                    var v = (sbyte)c.U8();
                    if (v is >= 0 and < 4) s.Add(v);
                }
                c.U8(); // number of elements
                e.Swizzle = s.ToArray();
                break;
            }
            case "FMaterialUniformExpressionFloor": e.OpName = "Floor"; Child("X"); break;
            case "FMaterialUniformExpressionCeil": e.OpName = "Ceil"; Child("X"); break;
            case "FMaterialUniformExpressionRound": e.OpName = "Round"; Child("X"); break;
            case "FMaterialUniformExpressionTruncate": e.OpName = "Truncate"; Child("X"); break;
            case "FMaterialUniformExpressionSign": e.OpName = "Sign"; Child("X"); break;
            case "FMaterialUniformExpressionFrac": e.OpName = "Frac"; Child("X"); break;
            case "FMaterialUniformExpressionFmod": e.OpName = "Fmod"; Child("A"); Child("B"); break;
            case "FMaterialUniformExpressionAbs": e.OpName = "Abs"; Child("X"); break;
            case "FMaterialUniformExpressionTextureProperty":
            {
                e.OpName = "TextureProperty";
                Child("Texture");
                var p = (sbyte)c.U8();
                e.Values.Add(new("Property", p == 0 ? "TextureSize" : "TexelSize"));
                break;
            }
            default:
                throw new NotSupportedException($"unknown uniform expression {e.TypeName}");
        }
        return e;
    }

    /// <summary>Moves to the DebugDescription FString ("Compiling name: ...") within the compilation flags that follow the set.</summary>
    private static bool SkipToAnchor(Cursor c, byte[] anchor)
    {
        var start = c.Pos;
        for (var offset = 0; offset <= 256; offset += 4)
        {
            var p = start + offset;
            if (p + 4 + anchor.Length > c.Data.Length) return false;
            var len = BinaryPrimitives.ReadInt32LittleEndian(c.Data.AsSpan(p));
            if (len <= anchor.Length || p + 4 + len > c.Data.Length) continue;
            if (!c.Data.AsSpan(p + 4, anchor.Length).SequenceEqual(anchor)) continue;
            c.Pos = p;
            return true;
        }
        return false;
    }

    private static void ReadShaders(Cursor c, FMaterialShaderMapLegacy map, List<string>? log)
    {
        map.Shaders = ReadInline(c, log);
        var meshMaps = c.I32();
        if (meshMaps is < 0 or > 256) throw new InvalidDataException($"{meshMaps} mesh shader maps");
        var list = new List<FMeshMaterialShaderMapLegacy>(meshMaps);
        for (var i = 0; i < meshMaps; i++)
        {
            var vf = c.Name();
            var shaders = ReadInline(c, log);
            foreach (var s in shaders) s.VertexFactoryTypeName = vf;
            list.Add(new FMeshMaterialShaderMapLegacy { VertexFactoryTypeName = vf, Shaders = shaders });
        }
        map.MeshShaderMaps = list.ToArray();
    }

    /// <summary>TShaderMap::SerializeInline: the shaders, then pipelines of shaders.</summary>
    private static FShaderLegacy[] ReadInline(Cursor c, List<string>? log)
    {
        var count = c.I32();
        if (count is < 0 or > 4096) throw new InvalidDataException($"{count} shaders");
        var shaders = new List<FShaderLegacy>(count);
        for (var i = 0; i < count; i++)
        {
            if (ReadShader(c, log) is { } s) shaders.Add(s);
        }
        var pipelines = c.I32();
        if (pipelines is < 0 or > 1024) throw new InvalidDataException($"{pipelines} shader pipelines");
        for (var p = 0; p < pipelines; p++)
        {
            c.Name(); // pipeline type
            var stages = c.I32();
            if (stages is < 0 or > 8) throw new InvalidDataException($"{stages} pipeline stages");
            for (var s = 0; s < stages; s++)
            {
                if (ReadShader(c, log) is { } shader) shaders.Add(shader);
            }
        }
        return shaders.ToArray();
    }

    private static FShaderLegacy? ReadShader(Cursor c, List<string>? log)
    {
        var start = c.Pos;
        var type = c.Name();
        var end = c.I32();
        if (end <= c.Pos || end > c.Data.Length) throw new InvalidDataException($"{type}: end offset {end} out of range");
        var shader = new FShaderLegacy { TypeName = type };
        try
        {
            // FMaterialShader::Serialize writes the material uniform buffer parameter first.
            var baseIndex = c.U16();
            var bound = c.Bool();
            shader.MaterialParameters = new FMaterialShaderParametersLegacy
            {
                MaterialUniformBuffer = new FShaderUniformBufferParameterLegacy { BaseIndex = baseIndex, bIsBound = bound },
            };
            shader.Resource = FindResource(c.Data, c.Names, c.Pos, end, type);
            if (shader.Resource is { } r) shader.Target = r.Target;
        }
        catch (Exception e)
        {
            log?.Add($"{type} @{start}: {e.Message}");
        }
        c.Pos = end;
        return shader;
    }

    /// <summary>
    /// FShaderResource ends the shader: SpecificType name, target, code, output hash, instruction
    /// and sampler counts and the uncompressed size. Found by the code length that makes it end
    /// exactly at the shader's end.
    /// </summary>
    private static FShaderResourceLegacy? FindResource(byte[] d, string[] names, int from, int end, string type)
    {
        const int Trailer = 20 + 4 + 4 + 4;
        for (var p = end - Trailer - 20; p >= from; p--)
        {
            var codeLen = BinaryPrimitives.ReadInt32LittleEndian(d.AsSpan(p + 16));
            if (codeLen <= 0 || p + 20 + codeLen + Trailer != end) continue;
            var nameIndex = BinaryPrimitives.ReadInt32LittleEndian(d.AsSpan(p));
            var number = BinaryPrimitives.ReadInt32LittleEndian(d.AsSpan(p + 4));
            var frequency = BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(p + 8));
            var platform = BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(p + 12));
            if (nameIndex < 0 || nameIndex >= names.Length || number != 0 || frequency > 8 || platform > 64) continue;
            var code = d.AsSpan(p + 20, codeLen).ToArray();
            var trailer = p + 20 + codeLen;
            var hash = new FSHAHash(d.AsSpan(trailer, 20).ToArray());
            var instructions = BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(trailer + 20));
            var uncompressed = BinaryPrimitives.ReadInt32LittleEndian(d.AsSpan(trailer + 28));
            if (uncompressed > 0 && uncompressed != codeLen) code = Inflate(code, uncompressed);
            return new FShaderResourceLegacy
            {
                SpecificTypeName = names[nameIndex],
                Target = new FShaderTargetLegacy { Frequency = frequency, Platform = platform },
                OutputHash = hash,
                NumInstructions = instructions,
                Code = code,
            };
        }
        return null;
    }

    private static byte[] Inflate(byte[] data, int size)
    {
        using var input = new ZLibStream(new MemoryStream(data), CompressionMode.Decompress);
        var output = new byte[size];
        var read = 0;
        while (read < size)
        {
            var n = input.Read(output, read, size - read);
            if (n <= 0) break;
            read += n;
        }
        if (read != size) throw new InvalidDataException($"shader code inflated to {read} of {size} bytes");
        return output;
    }
}
