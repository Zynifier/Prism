# Prism

Prism is part 1 of a two-part toolchain: a fast, cross-platform (Windows + macOS)
desktop app that browses Unreal Engine game containers (`.pak` / `.utoc`) with
[CUE4Parse](https://github.com/FabianFG/CUE4Parse) and exports assets for the
Unreal Editor-side importer (part 2).

## Architecture

```
Prism/
├── app/      Rust + egui application (UI, file index, export jobs, settings)
├── bridge/   C# CUE4Parse bridge, compiled with .NET NativeAOT into a native
│             shared library (prism_bridge.dll / .dylib) with a small C ABI
├── build.ps1 Windows build
└── build.sh  macOS / Linux build
```

* **No .NET runtime needed at run time.** The bridge is AOT-compiled to native
  code; the Rust app loads it with `libloading` and talks to it over a C ABI
  (`prism_load`, `prism_list_files`, `prism_asset_info`, `prism_asset_json`,
  `prism_export`, …). Strings cross the boundary as UTF-8 and are freed with
  `prism_free`.
* **Every bridge call runs on a worker thread**, so the UI never blocks.
* **The file index is a single string buffer plus offsets** (a million files fit
  in a few dozen MB). Search is a linear scan over a lowercase copy of that buffer
  on a background thread. Every list and tree is virtualized, so only visible rows
  are laid out.
* The release profile uses thin LTO, `codegen-units = 1` and stripped binaries.

## Features

* **Home**: the loaded profile with stats, live export progress, and every profile
  ordered by last opened, each with Load and Edit.
* **Files**: a folder tree, a virtualized asset list, and global search
  (<kbd>Ctrl/Cmd</kbd>+<kbd>F</kbd>). Arrow keys move the selection, Enter opens it,
  and Backspace goes up a folder.
  * The list holds every file inside the mounted containers, including non-asset
    files. Loose files on disk are excluded.
  * The detail panel shows the asset type, path, package path, and the
    **redirected path** produced by your redirect rules.
  * **Export to UE** exports a file or a whole folder.
  * **Double-click** an asset to open the JSON viewer. It has a raw view with
    syntax highlighting, line numbers and find, and a collapsible tree view. You
    can copy the JSON or save it with "Save as".
* **Settings**
  * **Profiles** has two tabs:
    * **General**: name, game directory, engine version, and mappings.
    * **AES** (always the last tab): the main key and dynamic keys. Containers
      that could not be mounted are listed with one-click "Add".
  * **Asset Settings** has three tabs:
    * **Generic**: export folder, save on import, import references, and more.
    * **Levels**: actors, sublevels, terrain, foliage, and more.
    * **Blueprints**: logic, variables, components, and more.
  * **Redirection** covers asset path redirects (longest prefix wins, with a live
    tester), property redirects (optionally per class), and class redirects.
  * **Themes**: *OLED Dark* (pitch black, white accents) and *Light*. Switching
    cross-fades. You can also turn animations and the cursor "flashlight" glow on
    or off, and set the UI scale.

Settings are saved automatically to:

* Windows: `%APPDATA%\Prism\config.json`
* macOS: `~/Library/Application Support/Prism/config.json`

## Export layout (contract for part 2)

Exports go to `<Export folder>/<Profile name>/`:

```
raw/<RedirectedPath>.uasset|.uexp|.ubulk|...   raw package parts
json/<RedirectedPath>.json                      parsed exports
.prism/jobs/<millis>-<name>.json                job manifest
.prism/latest.txt                               path of the newest manifest
```

Each manifest records the following:

* For each item: `source` (container path), `uePath` (original package path),
  `targetPath` (after path redirects), `files` (relative to the profile folder),
  `references`, and `depth`.
* The full asset settings (Generic, Levels, Blueprints).
* The enabled property and class redirects.

The importer applies these in the editor.

## Building

### Windows

Requirements:

* .NET 10 SDK
* Visual Studio 2022 with the *Desktop development with C++* workload, which
  NativeAOT needs for linking
* Rust (via rustup)

```powershell
.\build.ps1
```

The output is `dist\Prism\Prism.exe`, with `prism_bridge.dll` next to it.

### macOS

Requirements:

* .NET 10 SDK
* Xcode command line tools
* Rust

```bash
./build.sh
```

The output is `dist/Prism.app`, with the bridge in `Contents/Frameworks`. Build
on the Mac you target, because NativeAOT does not cross-compile between
operating systems. Run with `RID_OVERRIDE=osx-x64` to build the bridge for an
Intel Mac on Apple Silicon.

### Bridge lookup

Prism looks for the bridge in these places:

* `PRISM_BRIDGE`, a file or a folder
* next to the executable
* `./bridge/` under the executable's folder
* `../Frameworks/` (inside a macOS app bundle)

## Notes

* **Compression codecs.** On first load Prism downloads the Oodle and zlib-ng
  codecs into the app data folder. They are needed for most compressed UE4.27+
  and UE5 games.
  * The prebuilt Oodle download is Windows-only. On macOS, games that use Oodle
    show a "Codec warning" in the status bar until a native Oodle library is
    available.
  * Files that use other compression formats still work.
* **Mappings.** Unversioned UE5 games need a `.usmap` mappings file, which you
  set under Profiles → General.

## Logo

The mark is a faceted prism: one beam enters the left face and leaves the right
face as three diverging rays. It is generated from code, so both variants stay
pixel-identical apart from color:

```bash
cargo run --release --manifest-path tools/logo/Cargo.toml
```

Output in `assets/logo/`:

* `prism-dark.svg` (OLED dark: black tile, white mark) is Prism's app icon. It
  is also embedded as `prism.ico` (Windows) and `prism.iconset` (macOS).
* `prism-light.svg` (light: white tile, black mark) is reserved for Refraction,
  the Unreal Editor plugin.
* `prism-mark-*.svg` hold the mark alone on a transparent background.
* `png/` holds rasterized sizes from 32 to 1024 px.

## Discord Rich Presence

Prism can show the loaded profile and what you are doing as your Discord
activity. While you use the app, it shows the light logo. After 10 minutes
without input, it switches to the dark logo with the status "Idle". It switches
back as soon as you return.

Presence uses Prism's built-in Discord application (`DISCORD_APP_ID` in
`app/src/rpc.rs`), so users set nothing up. Its Art Assets are `prism_light`
(active) and `prism_dark` (idle), uploaded from `assets/logo/png/prism-*-1024.png`.
The application id is public, so shipping it in the binary is safe. Never ship
the application's client secret or a bot token. Presence can be turned off, or
the profile name hidden, under Settings → Discord.

Presence runs on a background thread and reconnects automatically if Discord
starts after Prism or restarts.
