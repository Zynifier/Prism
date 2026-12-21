# Material decompiler

Rebuilds material expression graphs from the shaders cooked into UE4 packages. The bridge's
`material_source` request supplies the package bytes and static switch data; everything else
happens here.

- `legacy.rs` reads the inline shader maps (UE 4.16 to 4.20 layouts): uniform expression sets and
  the compressed DXBC of each shader.
- `dxbc.rs` decodes the base pass pixel shader into a per-pin dataflow graph. It is ported from
  FModel's MaterialPixelShaderAnalyzer (https://github.com/FNExperiments/FModel, commit 7098e455),
  which is licensed under the GNU General Public License v3; this port is a derivative work under
  that license.
- `graph.rs` turns the dataflow graph into Unreal material expressions. It takes off the engine's
  own code around the pins (GBuffer normal encoding, tangent-to-world, normal map unpacking,
  emissive clamp, translucent fog) and maps instructions to expressions, with Custom expressions
  for those that have none.
- `merger.rs` folds the graphs of a material's switch permutations into one, with
  StaticSwitchParameter nodes where they differ. With any permutation's switch values, the merged
  graph computes exactly that permutation.
- `mod.rs` ties it together and answers `material_graph` requests.
