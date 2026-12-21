#!/usr/bin/env bash
# Builds Prism for macOS (or Linux): the CUE4Parse NativeAOT bridge and the Rust app.
# On macOS the output is dist/Prism.app with the bridge inside Contents/Frameworks.
#
# Requirements: .NET 10 SDK, Xcode command line tools (macOS) or clang (Linux),
# and the Rust toolchain (rustup).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
DIST="$ROOT/dist"

case "$(uname -s)-$(uname -m)" in
  Darwin-arm64)  RID="osx-arm64";  LIB="prism_bridge.dylib" ;;
  Darwin-x86_64) RID="osx-x64";    LIB="prism_bridge.dylib" ;;
  Linux-x86_64)  RID="linux-x64";  LIB="prism_bridge.so" ;;
  Linux-aarch64) RID="linux-arm64"; LIB="prism_bridge.so" ;;
  *) echo "Unsupported platform: $(uname -s)-$(uname -m)"; exit 1 ;;
esac
RID="${RID_OVERRIDE:-$RID}"

echo "==> Publishing CUE4Parse bridge ($RID)"
dotnet publish "$ROOT/bridge/PrismBridge/PrismBridge.csproj" -c Release -r "$RID" -o "$DIST/bridge-$RID"

echo "==> Building Prism (release)"
(cd "$ROOT/app" && cargo build --release)
TARGET="${CARGO_TARGET_DIR:-$ROOT/app/target}"

if [[ "$(uname -s)" == "Darwin" ]]; then
  APP="$DIST/Prism.app"
  rm -rf "$APP"
  mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks"
  cp "$TARGET/release/prism" "$APP/Contents/MacOS/Prism"
  # The bridge and the native libraries it loads (SkiaSharp, CUE4Parse natives) stay together.
  find "$DIST/bridge-$RID" -maxdepth 1 \( -name "*.dylib" -o -name "*.so" \) -exec cp {} "$APP/Contents/Frameworks/" \;
  mkdir -p "$APP/Contents/Resources"
  cp -R "$ROOT/plugins" "$APP/Contents/Resources/plugins"
  iconutil -c icns "$ROOT/assets/logo/prism.iconset" -o "$APP/Contents/Resources/AppIcon.icns"
  cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>Prism</string>
  <key>CFBundleDisplayName</key><string>Prism</string>
  <key>CFBundleIdentifier</key><string>dev.prism.app</string>
  <key>CFBundleExecutable</key><string>Prism</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0.0</string>
  <key>LSMinimumSystemVersion</key><string>11.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
  # Ad-hoc sign so Gatekeeper lets the local build run.
  codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true
  echo "==> Done: $APP"
else
  OUT="$DIST/Prism"
  mkdir -p "$OUT"
  cp "$TARGET/release/prism" "$OUT/Prism"
  find "$DIST/bridge-$RID" -maxdepth 1 \( -name "*.dylib" -o -name "*.so" \) -exec cp {} "$OUT/" \;
  rm -rf "$OUT/plugins" && cp -R "$ROOT/plugins" "$OUT/plugins"
  echo "==> Done: $OUT/Prism"
fi
