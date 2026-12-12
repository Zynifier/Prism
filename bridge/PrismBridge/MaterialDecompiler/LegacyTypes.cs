// Data model of a cooked pre-4.25 material shader map, as MaterialPixelShaderAnalyzer reads it.
//
// The types and their fields follow FModel's LegacyShaderMap.cs (FNExperiments/FModel, GPL-3.0),
// trimmed to what the analyzer uses. Reading them is done by LegacyShaderMapReader.cs, which
// parses the UE 4.16 - 4.24 layouts straight from a package's bytes.
using CUE4Parse.UE4.Objects.Core.Math;
using CUE4Parse.UE4.Objects.Core.Misc;

namespace PrismBridge.MaterialDecompiler;

public class FMaterialShaderMapLegacy
{
    public int ShaderPlatform;
    public string FriendlyName = "";
    public string DebugDescription = "";
    public FMaterialCompilationOutputLegacy MaterialCompilationOutput = new();
    /// <summary>Material (non-mesh) shaders of the map.</summary>
    public FShaderLegacy[] Shaders = [];
    /// <summary>Mesh material shader maps, keyed by vertex factory type name.</summary>
    public FMeshMaterialShaderMapLegacy[] MeshShaderMaps = [];
}

public class FMeshMaterialShaderMapLegacy
{
    public string VertexFactoryTypeName = "";
    public FShaderLegacy[] Shaders = [];
}

public class FMaterialCompilationOutputLegacy
{
    public FUniformExpressionSetLegacy UniformExpressionSet = new();
}

/// <summary>FUniformExpressionSet (&lt; 4.25): serialized FMaterialUniformExpression trees.</summary>
public class FUniformExpressionSetLegacy
{
    public FMaterialUniformExpressionLegacy[] UniformVectorExpressions = [];
    public FMaterialUniformExpressionLegacy[] UniformScalarExpressions = [];
    public FMaterialUniformExpressionLegacy[] Uniform2DTextureExpressions = [];
    public FMaterialUniformExpressionLegacy[] UniformCubeTextureExpressions = [];
    public FMaterialUniformExpressionLegacy[] UniformVolumeTextureExpressions = [];
    public FMaterialUniformExpressionLegacy[] UniformVirtualTextureExpressions = [];
    public FMaterialUniformExpressionLegacy[] UniformExternalTextureExpressions = [];
    public FMaterialVirtualTextureStackLegacy[] VTStacks = [];
    public FGuid[] ParameterCollections = [];
}

public class FMaterialVirtualTextureStackLegacy
{
    public uint NumLayers;
    public int[] LayerUniformExpressionIndices = [];
    public int PreallocatedStackTextureIndex;
}

/// <summary>One node of a uniform expression tree. TypeName is the engine class name.</summary>
public class FMaterialUniformExpressionLegacy
{
    public string TypeName = "";
    /// <summary>Nested sub-expressions with their slot names ("X", "A", "B", "Input", "Min", "Max", "Texture").</summary>
    public List<KeyValuePair<string, FMaterialUniformExpressionLegacy>> Operands = [];
    /// <summary>Scalar display values (op names, indices, defaults...) keyed by field name.</summary>
    public List<KeyValuePair<string, string>> Values = [];

    public string? ParameterName;
    public int ParameterAssociation = -1;
    public int ParameterIndex;
    public FLinearColor? ConstantValue;
    public float? ScalarDefault;
    public FLinearColor? VectorDefault;
    public int TextureIndex = -1;
    public int TextureLayerIndex = -1;
    public int SamplerSource = -1;
    public bool bVirtualTexture;
    public string? OpName;
    /// <summary>Swizzle components (0..3) of a ComponentSwizzle node.</summary>
    public int[] Swizzle = [];
    /// <summary>Component count of A in an AppendVector node.</summary>
    public int NumComponentsA;

    public override string ToString() => OpName ?? ParameterName ?? TypeName;
}

public struct FShaderUniformBufferParameterLegacy
{
    public ushort BaseIndex;
    public bool bIsBound;
}

public class FMaterialShaderParametersLegacy
{
    public FShaderUniformBufferParameterLegacy MaterialUniformBuffer;
    public FShaderUniformBufferParameterLegacy[] ParameterCollectionUniformBuffers = [];
    public string DebugDescription = "";
    public string VertexFactoryTypeName = "";
}

public struct FShaderTargetLegacy
{
    public uint Frequency;
    public uint Platform;
}

public class FShaderResourceLegacy
{
    public string SpecificTypeName = "";
    public FShaderTargetLegacy Target;
    public FSHAHash OutputHash;
    public uint NumInstructions;
    public byte[] Code = [];
}

public class FShaderLegacy
{
    public string TypeName = "";
    public FMaterialShaderParametersLegacy? MaterialParameters;
    public string VertexFactoryTypeName = "";
    public FShaderTargetLegacy Target;
    public int ResourceIndex = -1;
    public (string Name, FShaderUniformBufferParameterLegacy Parameter)[] UniformBufferParameters = [];
    public FShaderResourceLegacy? Resource;
}
