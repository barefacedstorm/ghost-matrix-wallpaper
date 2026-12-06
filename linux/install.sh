#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="${HOME}/.local/bin"
SYSTEMD_DIR="${HOME}/.config/systemd/user"

echo "==> Checking build dependencies..."
for cmd in gcc pkg-config wayland-scanner; do
    command -v "$cmd" >/dev/null 2>&1 || {
        echo "Missing '$cmd'. On Ubuntu/Pop!_OS/Debian install:"
        echo "  sudo apt install build-essential pkg-config wayland-protocols libwayland-dev libcairo2-dev libpango1.0-dev"
        exit 1
    }
done

echo "==> Building matrix-wallpaper..."
make -C "$SCRIPT_DIR"

mkdir -p "$BIN_DIR" "$SYSTEMD_DIR"
install -m 755 "$SCRIPT_DIR/matrix-wallpaper" "$BIN_DIR/matrix-wallpaper"

cat > "$SYSTEMD_DIR/matrix-wallpaper.service" <<EOF
[Unit]
Description=Ghost Matrix 3D Live Wayland Wallpaper
PartOf=graphical-session.target
After=graphical-session.target

[Service]
Type=simple
ExecStart=${BIN_DIR}/matrix-wallpaper
Restart=on-failure
RestartSec=2
Nice=10

[Install]
WantedBy=graphical-session.target
EOF

echo "==> Enabling and starting systemd user service..."
systemctl --user daemon-reload
systemctl --user enable --now matrix-wallpaper.service

echo ""
echo "Done! Ghost Matrix Wallpaper is now running."
echo "  Stop:  systemctl --user stop matrix-wallpaper"
echo "  Start: systemctl --user start matrix-wallpaper"
