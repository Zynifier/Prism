# Builds Prism for Windows: the CUE4Parse NativeAOT bridge and the Rust app.
# Output: dist\Prism\Prism.exe (+ prism_bridge.dll next to it).
#
# Requirements: .NET 10 SDK, Visual Studio 2022 "Desktop development with C++"
# workload (needed by NativeAOT), and the Rust toolchain (rustup).

param(
    [string]$Runtime = "win-x64",
    [switch]$SkipBridge,
    # Also build the Refraction editor plugin into dist\Refraction.
    [switch]$PackagePlugin,
    [string]$EngineVersion = "5.4",
    [string]$EngineDir = "C:\Program Files\Epic Games\UE_5.4"
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$dist = Join-Path $root "dist"
$out = Join-Path $dist "Prism"

# NativeAOT locates the MSVC linker through vswhere.
$vsInstaller = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
if (Test-Path $vsInstaller) { $env:PATH = "$vsInstaller;$env:PATH" }

if (-not $SkipBridge) {
    Write-Host "==> Publishing CUE4Parse bridge ($Runtime)" -ForegroundColor Cyan
    dotnet publish "$root\bridge\PrismBridge\PrismBridge.csproj" -c Release -r $Runtime -o "$dist\bridge"
    if ($LASTEXITCODE -ne 0) { throw "Bridge publish failed" }
}

Write-Host "==> Building Prism (release)" -ForegroundColor Cyan
Push-Location "$root\app"
try {
    cargo build --release
    if ($LASTEXITCODE -ne 0) { throw "cargo build failed" }
    $target = if ($env:CARGO_TARGET_DIR) { $env:CARGO_TARGET_DIR } else { Join-Path "$root\app" "target" }
} finally {
    Pop-Location
}

New-Item -ItemType Directory -Force -Path $out | Out-Null
Copy-Item (Join-Path $target "release\prism.exe") (Join-Path $out "Prism.exe") -Force
# The bridge and the native libraries it loads (SkiaSharp, CUE4Parse natives) stay together.
Get-ChildItem "$dist\bridge\*.dll" | Copy-Item -Destination $out -Force
Copy-Item (Join-Path $root "plugins") (Join-Path $out "plugins") -Recurse -Force

if ($PackagePlugin) {
    Write-Host "==> Packaging the Refraction plugin for UE $EngineVersion" -ForegroundColor Cyan
    $uat = Join-Path $EngineDir "Engine\Build\BatchFiles\RunUAT.bat"
    if (-not (Test-Path $uat)) { throw "RunUAT.bat not found under $EngineDir (pass -EngineDir)" }
    & $uat BuildPlugin -Plugin="$root\refraction\Refraction\Refraction.uplugin" -Package="$dist\Refraction" -TargetPlatforms=Win64 -Rocket
    if ($LASTEXITCODE -ne 0) { throw "Refraction plugin build failed" }
}

Write-Host "==> Done: $out\Prism.exe" -ForegroundColor Green
