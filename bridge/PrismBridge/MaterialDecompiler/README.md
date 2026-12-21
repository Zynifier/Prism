# Material source data

The material decompiler lives in Prism (`app/src/material/`). The bridge supplies only what needs
CUE4Parse, through the `material_source` request:

- `MaterialPermutations.cs` reads the material's package bytes and name map, the static switch
  defaults (from the switch nodes the cook kept, including those of called functions), and the
  instances that compiled other switch values. Instances are found through the asset registry's
  referencers. Each instance's switch values are its root's defaults, then the overrides down
  its parent chain. Each distinct set of values sends the packages of up to two instances that
  carry their own shader map.
- `MaterialTextures.cs` rebuilds the material's referenced-texture list that texture indices name.
