# Prism

Prism opens a shipped Unreal Engine game and rebuilds its assets in your own
Unreal project.

It has two parts:

* **Prism**, a desktop app for Windows and macOS. It mounts the game's `.pak`
  and `.utoc` containers with [CUE4Parse](https://github.com/FabianFG/CUE4Parse),
  lets you browse and search every file, and decodes assets.
* **Refraction**, an Unreal Editor 5.4 plugin. It takes assets from Prism and
  creates them in the open project, with their references.

Every setting lives in Prism. The editor side only adds a right-click entry on
assets and folders.

## How it works

1. Load a game profile in Prism.
2. Open your project in Unreal Editor 5.4 with Refraction installed. Prism's
   status bar shows `Refraction: <project> (UE 5.4)` once the editor connects.
3. Pick an asset or folder in Prism's file browser and click **Export to UE**,
   or right-click in the editor's Content Browser:
   * **Refract** on assets re-imports them from the game.
   * **Refract Folder...** on a folder shows how many packages the game has
     there and imports them.
4. The import runs in the background. The editor stays usable, and a
   notification shows progress with a Cancel button. Prism's Home page shows
   the same progress.

If no editor is connected, Export to UE writes the raw packages and their JSON
to the export folder instead. The JSON has the editor companion merged in, the
same export list Refraction would get.

## What gets imported

Refraction rebuilds each asset from the engine's own reflection data. Every
property the editor's class has is filled in from the game's data, including
structs, arrays, maps, sets, enums, text, soft references and instanced
subobjects. Data that is not stored as properties gets a dedicated builder:

| Asset | What is rebuilt |
|---|---|
| Textures (2D, cube, array, volume, light profile) | Source pixels from every mip and slice; HDR stays float |
| Static meshes | LODs, UV channels, colors, sections, materials, sockets, collision |
| Skeletal meshes, skeletons, physics assets | Reference skeleton, skin weights, morph targets, bodies and constraints, and which bodies don't collide |
| Animation sequences, montages, composites, blend spaces | Bone tracks and curves (additives rebuilt on their base pose, or on the reference pose when cooking dropped the base), notifies, sections, slots, samples; frame rates the project rate does not divide are resampled to it |
| Sound waves, sound cues | PCM audio (Bink, Opus, Vorbis, ADPCM and RAD are decoded with the editor's own decoders), cue graphs |
| Materials, material functions, instances, parameter collections | Full graph when editor data is present, with function calls refreshed from the functions they call and a marked reroute for any node this engine has no class for; otherwise a graph of every cached parameter wired to its output. Instances keep their Nanite override material and texture streaming data |
| Blueprints, widget and animation blueprints | Parent class, variables, components, widget trees, class defaults, functions and event graphs rebuilt from the compiled script; anim graphs with their nodes, settings, cached poses, state machines (states, conduits, transitions) and variable bindings |
| Control Rigs | Native Control Rig Blueprints with hierarchy, control settings, member variables and editable RigVM graphs rebuilt from compiled instructions |
| Data tables, curve tables, string tables, user-defined structs and enums | Rows, curves, entries, members and defaults |
| Niagara systems, emitters and scripts | Settings, renderers, parameters and the compiled script data; on UEFN builds also the script graphs, nodes, pins and module stacks |
| Cascade particle systems, vector fields | Modules, including the distributions that cooking strips, and field data |
| Fonts and font faces | Font data and settings |
| Maps | World, level, actors and components, filtered by the Levels settings; actor labels, foliage, instanced mesh instances and their custom data, vertex colors painted on placed meshes, and brush and volume shapes (rebuilt from their collision) |

Anything else, such as data assets, curves, physical materials and behavior
trees, comes through the property importer.

When the game uses a class or struct the project doesn't have, Refraction
works around it:

* **Classes.** It reads the class's parent chain from the game's mappings file
  and uses the nearest engine class. If there is no mappings entry, it picks one
  from how the object is referenced.
* **Data table row structs.** A game-only row struct is rebuilt as a
  user-defined struct (with its enums) under the **Native types folder** set in
  Asset Settings → Tables, so no column is lost.

### Editor data on UEFN builds

UEFN builds ship an editor-only companion beside many packages: an optional
segment with what the editor saved and the cook stripped, such as Niagara
script graphs, version data and graph pins. Prism reads it and merges it into
the cooked exports before Refraction sees them:

* Editor exports update the cooked export with the same path and type, filling
  in the fields the cook removed. Exports only the editor has are added.
* Graph pins (not properties, so normally lost) arrive as a `Pins` list on each
  node, and Refraction rebuilds the pins and their links.
* An export whose editor data could not be read in the right layout keeps its
  cooked properties and is flagged `EditorCompanionIgnored`.

Reading the companion needs the editor's property layout, which the game's
mappings don't have. Prism builds **editor mappings** for it when a profile
loads:

1. A hand-made `<mappings>.editor.usmap` next to the mappings file, if there is
   one.
2. Otherwise mappings generated from the UEFN editor binary
   (`Binaries/Win64/UnrealEditor*.exe` or `.dll`, found above the game's
   `Content/Paks`). They are cached in Prism's data folder and rebuilt when the
   binary changes.
3. Otherwise an engine schema dumped from your own editor, placed next to the
   mappings file (or a folder above it) as `EngineSchema-5.4.json`:

   ```powershell
   UnrealEditor-Cmd.exe MyProject.uproject -run=RefractionSchemaDump -out=EngineSchema-5.4.json
   ```

The Home page shows which source was used.

### Limits

* **Cooked graphs.** Cooking strips material, Niagara, Blueprint and Control Rig
  editor graphs:
  * Materials without editor data get a parameter graph, not the authored one.
  * Niagara scripts are imported without their module stacks, except on UEFN
    builds (see [Editor data on UEFN builds](#editor-data-on-uefn-builds)).
    Calls to modules the game doesn't ship are taken out so the rest compiles.
  * Blueprint event graphs and functions are rebuilt from the compiled script
    (the **Logic** setting). Calls into game code the project lacks, and
    nodes that then don't compile, are taken out; the import log lists what
    was left out per Blueprint. Node layout is generated, comments and
    reroutes are gone, and macros and collapsed graphs come back expanded.
  * Control Rig graphs are rebuilt from RigVM instructions (the **Logic**
    setting). The importer reconnects supported units and branches and restores
    defaults from cooked registers. It generates the layout; it cannot recover
    the original comments, collapsed graphs or other editor-only structure.
    The import log reports unsupported instructions and missing units or links.
    A graph that compiles is not a guarantee of identical animation.
  * Animation blueprint anim graphs are rebuilt from the nodes the compiler
    leaves in the class (the **Animation graphs** setting): node settings, including
    the ones folded into class data, pose links, cached poses, state machines
    with their states, conduits and transitions, and node inputs read straight
    from a variable. Variables of a game class the project lacks are added to
    the Blueprint so the graph still compiles, and a blend by enum whose enum
    is missing becomes a blend by int. Inputs computed by Blueprint logic,
    transition rules bound in game code, custom transition blend graphs and
    anim layer graphs are not rebuilt; the import log counts them. Layout is
    generated.
* **Meshes without geometry.** A static mesh Prism cannot decode is reported as
  failed and saved with a placeholder box, so loading it later doesn't assert.
* **Painted vertex colors.** Colors painted on a placed mesh are moved onto the
  rebuilt mesh by vertex position when the map loads. When the game's mesh
  itself could not be decoded there are no positions to match against, and the
  editor drops the colors if the vertex counts differ.
* **CUE4Parse format support.** Assets CUE4Parse cannot read are reported as
  failed:
  * static and skeletal meshes from very old engines (UE 4.16);
  * static meshes from some pre-release UE 5.4 builds.
* **World Partition.** External actors are stored outside the map package and
  are not imported.
* **Plugins.** Classes from plugins have to be enabled in your project to be
  created.
* **Engine version.** Refraction targets Unreal Engine 5.4.

## Game plugins

Prism's parser and importer treat every Unreal game the same way. When a game
writes data in a way the files themselves don't reveal, the fix goes in a
**game plugin**, a JSON file in a `plugins` folder, never in code:

```json
{
  "id": "example-game-1.0",
  "name": "Example Game 1.0",
  "description": "Why this game needs these fixes.",
  "match": { "project": ["ExampleGame"], "versions": ["GAME_UE4_16"] },
  "fixes": { "versionOptions": { "StaticMesh.HasLODsShareStaticLighting": false } }
}
```

* A plugin with `match` turns on by itself for profiles whose game project
  (the folder above `Content/Paks`) and engine version it lists. A plugin
  without one is used only by profiles that turn it on. A profile can turn any
  plugin on or off (`plugins_on` / `plugins_off`).
* `fixes` goes to the bridge when the game loads. The switches it knows are
  listed in `bridge/PrismBridge/GameFixes.cs`: CUE4Parse version options,
  custom versions for unversioned packages, map struct types, and the
  alternative static and skeletal mesh layouts.
* Plugins are read from the `plugins` folder shipped with Prism and from
  `<data folder>/plugins`. A plugin there replaces a shipped one with the same id.

The Home page lists the plugins the loaded profile uses.

## Prism features

* **Files**: a folder tree, a virtualized list of every file in the mounted
  containers, and global search (<kbd>Ctrl/Cmd</kbd>+<kbd>F</kbd>). The detail
  panel shows the asset type, package path and the redirected path your rules
  produce.
* **JSON viewer**: double-click an asset to see its parsed exports as
  highlighted text with find, or as a collapsible tree.
* **Home**: the loaded profile, import progress, and recent profiles.
* **Settings**:
  * **Profiles**: game directory, engine version, mappings file, and AES keys.
    Containers that failed to mount are listed with a one-click "Add".
  * **Asset Settings**: Generic, Textures, Meshes, Animation, Audio, Materials,
    Tables, Levels, Blueprints and Blacklist.
  * **Redirection**: path redirects (longest prefix wins, with a live tester),
    property redirects and class redirects, each scoped to a profile if you want.
  * **Refraction**: connection status, server port, and **Install into
    project**, which copies the packaged plugin into a project's `Plugins`
    folder.
  * **Themes** and **Discord**.

Settings are saved automatically:

* Windows: `%APPDATA%\Prism\config.json`
* macOS: `~/Library/Application Support/Prism/config.json`

Start Prism with `--profile <name>` to load a profile on launch.

## Building

### Windows

Requirements:

* .NET 10 SDK
* Visual Studio 2022 or later with *Desktop development with C++* (NativeAOT
  links with MSVC)
* Rust (rustup)
* Unreal Engine 5.4, only for packaging the plugin

```powershell
.\build.ps1
```

This produces `dist\Prism\Prism.exe` with `prism_bridge.dll` next to it.

To package Refraction into `dist\Refraction` as well:

```powershell
.\build.ps1 -PackagePlugin -EngineDir "C:\Program Files\Epic Games\UE_5.4"
```

### macOS

Requirements: .NET 10 SDK, Xcode command line tools and Rust.

```bash
./build.sh
```

This produces `dist/Prism.app`, with the bridge in `Contents/Frameworks`.

NativeAOT doesn't cross-compile between operating systems, so build on the Mac
you target. To build the bridge for Intel on an Apple Silicon Mac, set
`RID_OVERRIDE=osx-x64`.

### Installing Refraction

Use Settings → Refraction → **Install into project** in Prism. You can also copy
`dist/Refraction` into `<YourProject>/Plugins/Refraction` yourself.

C++ projects can build the plugin from source instead: copy
`refraction/Refraction` into the project's `Plugins` folder and build the
project.

### Headless imports

The plugin includes a commandlet, which is useful for testing and batch jobs:

```powershell
UnrealEditor-Cmd.exe MyProject.uproject -run=RefractionImport -paths="/Game/A;/Game/B" -unattended
```

References are imported when Import references is on in Prism. Add `-depth=N`
to limit how many levels are followed (`-depth=0` imports only the listed
paths). Prism must be running with a profile loaded.

## Repository layout

```
app/          Rust + egui desktop app: UI, file index, mappings, editor mappings,
              companion merge, dependency resolution, export, import server
bridge/       C# bridge over CUE4Parse (parsing and decoding only), compiled
              with NativeAOT into prism_bridge
  IlFix/      Patches CUE4Parse before AOT compilation (see below)
refraction/   Refraction, the Unreal Editor plugin (C++)
plugins/      Game plugins: per-game fixes as JSON (see Game plugins)
tools/logo/   Generates the logo files in assets/logo
assets/       Logo and icons
build.ps1     Windows build
build.sh      macOS / Linux build
```

## Architecture

### Bridge

* CUE4Parse and CUE4Parse-Conversion are compiled ahead of time to a native
  library, so no .NET runtime is needed at run time.
* The Rust app loads the library and calls it over a small C ABI.
* Requests are JSON. Replies are `PRB1` frames: a JSON header followed by
  binary data such as pixels, vertices, animation keys or PCM.
* The bridge only parses and decodes: package exports, raw package parts,
  file bytes, a package's references, and decoded textures, meshes,
  animations and audio. The editor only creates objects.
* Everything else is Rust. Prism answers folder listings from its own file
  index, class chains and struct layouts from its own `.usmap` reader
  (`app/src/game.rs`), walks dependencies itself over the bridge's
  `package_refs` reply, merges editor companions (`app/src/companion.rs`),
  writes exports to disk (`app/src/export.rs`) and downloads the codecs
  (`app/src/codecs.rs`).

#### IlFix

NativeAOT can't resolve some generic virtual method delegates in CUE4Parse. The
build runs `IlFix` with Mono.Cecil first, retargeting them to their base
methods. Behavior is unchanged.

### Import server

Prism listens on `127.0.0.1` (port 47311 by default) and writes a discovery file
next to its config, `refraction.json`, with the port and a random token.

* Refraction sends that token with every request. Requests from browsers are
  refused.
* One `resolve` call returns the whole dependency closure in import order.
  Prism walks it depth first, dependencies before dependents, and survives
  reference cycles.
* Package replies that carry an editor companion are merged in Rust
  (`app/src/companion.rs`) before they are returned, so Refraction only ever
  sees one export list.
* Refraction fetches packages and their decoded payloads on worker threads
  while the game thread builds earlier ones.

### Refraction

* Each import is a session that walks the packages in order.
* For every export it creates the object, applies the properties, runs the
  asset's builder if it has one, and finishes with the editor's own rebuild
  steps.
* Work is split into slices of about 12 ms per frame, so the editor stays
  responsive. Imports started meanwhile are queued.
* Packages are saved in one batch at the end, unless *Keep packages dirty* is
  set.

## Notes

* **Compression codecs.** On first load Prism downloads the Oodle and zlib-ng
  codecs into its data folder and hands them to the bridge. Most compressed
  UE 4.27+ and UE 5 games need them. Prebuilt libraries exist for Windows
  (both) and Linux (Oodle) only, so on macOS games that use Oodle show a codec
  warning.
* **Mappings.** Unversioned UE 5 games need a `.usmap` mappings file, set under
  Profiles → General. Refraction also uses it to find parent classes and to
  rebuild game-only structs.
* **Dependency advisory.** CUE4Parse depends on SixLabors.ImageSharp 3.1.12,
  which has published security advisories. Prism only decodes images from game
  files you choose to load.

## Logo

The mark is a faceted prism: one beam enters the left face and leaves the right
face as three diverging rays. It is generated from code:

```bash
cargo run --release --manifest-path tools/logo/Cargo.toml
```

The output goes to `assets/logo/`:

* `prism-dark.svg` is Prism's app icon (also `prism.ico`). `prism-macos.svg`
  and `prism.iconset` hold the macOS version, sized to Apple's icon grid.
* `prism-light.svg` is Refraction's icon.
* `prism-mark-*.svg` hold the mark on a transparent background.
* `png/` holds sizes from 32 to 1024 px.

## Discord Rich Presence

Prism can show the loaded profile and what you're doing as your Discord
activity. After 10 minutes without input it switches to *Idle*. You can turn it
off, or hide the profile name, under Settings → Discord.

It uses Prism's own Discord application, whose id is public and lives in
`app/src/rpc.rs`. Never add the application's client secret or a bot token to
the repository.
