#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
APP_DIR="$SCRIPT_DIR/GhostMatrixWallpaper.app"
BIN_PATH="$APP_DIR/Contents/MacOS/GhostMatrixWallpaper"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

rm -rf "$APP_DIR"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"

echo "==> Compiling GhostMatrixWallpaper.app (Universal Binary: Apple Silicon + Intel)..."
COMMON_FLAGS=(-O -framework Cocoa -framework WebKit -framework CoreGraphics)

if swiftc -target arm64-apple-macos12.0 "${COMMON_FLAGS[@]}" \
        "$SCRIPT_DIR/GhostMatrixWallpaper.swift" -o "$TMP_DIR/arm64" 2>/dev/null && \
   swiftc -target x86_64-apple-macos12.0 "${COMMON_FLAGS[@]}" \
        "$SCRIPT_DIR/GhostMatrixWallpaper.swift" -o "$TMP_DIR/x86_64" 2>/dev/null; then
    lipo -create "$TMP_DIR/arm64" "$TMP_DIR/x86_64" -output "$BIN_PATH"
    echo "    Built Universal Binary (arm64 + x86_64)"
else
    echo "    Universal cross-compile unavailable; compiling for host architecture..."
    swiftc "${COMMON_FLAGS[@]}" "$SCRIPT_DIR/GhostMatrixWallpaper.swift" -o "$BIN_PATH"
fi

if [ -f "$REPO_ROOT/web/index.html" ]; then
    cp "$REPO_ROOT/web/index.html" "$APP_DIR/Contents/Resources/index.html"
elif [ -f "$SCRIPT_DIR/index.html" ]; then
    cp "$SCRIPT_DIR/index.html" "$APP_DIR/Contents/Resources/index.html"
else
    echo "Error: Could not find web/index.html" >&2
    exit 1
fi

cat > "$APP_DIR/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>GhostMatrixWallpaper</string>
    <key>CFBundleIdentifier</key>
    <string>com.ghostmatrix.wallpaper</string>
    <key>CFBundleName</key>
    <string>GhostMatrixWallpaper</string>
    <key>CFBundleDisplayName</key>
    <string>Ghost Matrix 3D Wallpaper</string>
    <key>CFBundleShortVersionString</key>
    <string>2.0.0</string>
    <key>CFBundleVersion</key>
    <string>2.0.0</string>
    <key>LSMinimumSystemVersion</key>
    <string>12.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSSupportsAutomaticGraphicsSwitching</key>
    <true/>
</dict>
</plist>
EOF

# Ad-hoc codesign so macOS launches cleanly without broken signature warnings
if command -v codesign >/dev/null 2>&1; then
    codesign --force --deep --sign - "$APP_DIR" 2>/dev/null || true
fi

echo "Built $APP_DIR"
echo "Run with: open \"$APP_DIR\""
