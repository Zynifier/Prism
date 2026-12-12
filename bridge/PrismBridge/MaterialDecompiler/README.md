# Material decompiler

Rebuilds material expression graphs from the shaders cooked into UE4 packages.

- `LegacyShaderMapReader.cs` reads the inline shader maps (UE 4.16 to 4.20 layouts) out of a
  material package: uniform expression sets and the compressed DXBC of each shader.
- `MaterialPixelShaderAnalyzer.cs` and `MaterialDxil.cs` decode the base pass pixel shader into a
  per-pin dataflow graph. They are vendored from FModel
  (https://github.com/FNExperiments/FModel, commit 7098e455) and are licensed under the GNU
  General Public License v3; the bridge that compiles them is a derivative work under that license.
- `LegacyTypes.cs` holds the shader map types the analyzer reads.
- `MaterialGraphBuilder.cs` turns the dataflow graph into Unreal material expressions: it takes off
  the engine's own code around the pins (GBuffer normal encoding, tangent-to-world, normal map
  unpacking, emissive clamp, translucent fog) and maps instructions to expressions, with Custom
  expressions for those that have none.
- `MaterialTextures.cs` rebuilds the material's referenced-texture list that texture indices name.
- `MaterialGraphJson.cs` dumps the raw dataflow graph for inspection.
- `MaterialPermutations.cs` and `PermutationMerger.cs` rebuild static switch logic. A material's
  own shader map has every switch at its default; an instance that overrides a static parameter
  is cooked with its own shader map (named after the root material) compiled with the other
  branches. The instances are found through the asset registry's referencers, one shader map per
  distinct set of switch values is decompiled, and the graphs are folded into one with
  StaticSwitchParameter nodes where they differ. `PermutationMerger.Verify` checks the result:
  with each permutation's switch values the merged graph computes exactly that permutation.
