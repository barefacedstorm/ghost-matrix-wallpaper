#!/usr/bin/env bash
set -euo pipefail

systemctl --user disable --now matrix-wallpaper.service 2>/dev/null || true
rm -f "${HOME}/.config/systemd/user/matrix-wallpaper.service"
rm -f "${HOME}/.local/bin/matrix-wallpaper"
systemctl --user daemon-reload 2>/dev/null || true
echo "Uninstalled Ghost Matrix Wallpaper."
