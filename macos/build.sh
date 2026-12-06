#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
APP_DIR="$SCRIPT_DIR/GhostMatrixWallpaper.app"

mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"

echo "==> Compiling GhostMatrixWallpaper.app..."
swiftc -O "$SCRIPT_DIR/GhostMatrixWallpaper.swift" \
    -framework Cocoa -framework WebKit \
    -o "$APP_DIR/Contents/MacOS/GhostMatrixWallpaper"

cp "$REPO_ROOT/web/index.html" "$APP_DIR/Contents/Resources/index.html"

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
    <key>CFBundleVersion</key>
    <string>1.0.0</string>
    <key>LSUIElement</key>
    <true/>
</dict>
</plist>
EOF

echo "Built $APP_DIR"
echo "Run with: open \"$APP_DIR\""
