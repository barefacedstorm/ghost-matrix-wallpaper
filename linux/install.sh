#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="${HOME}/.local/bin"
SYSTEMD_DIR="${HOME}/.config/systemd/user"
FORCE_BUILD=0

for arg in "$@"; do
    case "$arg" in
        --build|--from-source) FORCE_BUILD=1 ;;
        -h|--help)
            echo "Usage: $0 [--build]"
            echo "  --build   Force compiling from source even if a compatible prebuilt binary is present"
            exit 0
            ;;
    esac
done

NEED_BUILD=1
if [ "$FORCE_BUILD" -eq 0 ] && [ -x "$SCRIPT_DIR/matrix-wallpaper" ]; then
    if "$SCRIPT_DIR/matrix-wallpaper" --help >/dev/null 2>&1; then
        echo "==> Using compatible prebuilt matrix-wallpaper binary (pass --build to recompile)..."
        NEED_BUILD=0
    else
        echo "==> Prebuilt binary requires different system libraries; compiling locally from source..."
    fi
fi

if [ "$NEED_BUILD" -eq 1 ]; then
    echo "==> Checking build dependencies..."
    MISSING=()
    for cmd in gcc pkg-config wayland-scanner; do
        command -v "$cmd" >/dev/null 2>&1 || MISSING+=("$cmd")
    done
    if [ "${#MISSING[@]}" -gt 0 ]; then
        echo "Missing required build tools: ${MISSING[*]}"
        echo ""
        echo "Install dependencies for your distro:"
        echo "  Ubuntu / Pop!_OS / Debian:"
        echo "    sudo apt install build-essential pkg-config wayland-protocols libwayland-dev libcairo2-dev libpango1.0-dev libegl-dev libgles-dev"
        echo "  Fedora:"
        echo "    sudo dnf install gcc make pkgconf-pkg-config wayland-devel wayland-protocols-devel cairo-devel pango-devel mesa-libEGL-devel mesa-libGLES-devel"
        echo "  Arch / CachyOS / EndeavourOS:"
        echo "    sudo pacman -S base-devel pkgconf wayland wayland-protocols cairo pango libglvnd"
        exit 1
    fi

    if ! pkg-config --exists wayland-egl egl glesv2 2>/dev/null; then
        echo "Note: EGL/GLES3 dev headers not found — building multi-core CPU renderer."
        echo "      Install libegl-dev libgles-dev (or mesa-libEGL-devel mesa-libGLES-devel) for GPU acceleration."
    fi

    echo "==> Building matrix-wallpaper..."
    make -C "$SCRIPT_DIR"
fi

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
Nice=0

[Install]
WantedBy=graphical-session.target
EOF

echo "==> Enabling and starting systemd user service..."
systemctl --user daemon-reload
systemctl --user enable --now matrix-wallpaper.service
systemctl --user restart matrix-wallpaper.service

echo ""
echo "Done! Ghost Matrix 3D Wallpaper v2.0 is now running."
echo "  Pause/Stop:         systemctl --user stop matrix-wallpaper"
echo "  Resume/Start:       systemctl --user start matrix-wallpaper"
echo "  Trigger Reboot Now: systemctl --user kill -s USR2 matrix-wallpaper"
echo "  Live FPS Stats:     matrix-wallpaper --stats"
echo "  Uninstall:          ${SCRIPT_DIR}/uninstall.sh"
