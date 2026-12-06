# Ghost Matrix 3D Wallpaper

<img width="2560" height="1600" alt="Screenshot_2026-12-06_15-44-57" src="https://github.com/user-attachments/assets/547db285-63e9-4d33-80a8-2c247ddc9960" />

A cross-platform, haunted **3D purple Matrix rain** live wallpaper for **Linux, Windows, and macOS**.

### Features
- **3D Camera Flight:** Flies continuously through 165 dense 3D columns of falling purple Matrix rain while weaving, pitching, and banking around the glyphs.
- **Authentic Film Character Set:** Horizontally-mirrored half-width Katakana + `日`, numerals, and Matrix symbols actively morphing in real time.
- **Dynamic 3D Extruded Glyphs:** Rear bevel layers pull toward the vanishing point as glyphs rush past.
- **Haunted "Ghosts in the Machine":**
  - Sculpted 3D faces (**Neo, Morpheus, Agent Smith, Trinity**) periodically coalesce from the rain, **turn in 3D to stare directly at you**, creep closer, and shatter back into rain.
  - Subliminal peripheral phantom flashes, horizontal signal tears, chromatic crimson-magenta ghost echoes, micro-blackouts, subtle CRT scanlines, and corrupted ghost whispers.
- **Zero GPU VRAM overhead on Linux:** Native Wayland C daemon renders via `wl_shm` + Cairo (`~1% CPU`, `0 MB GPU VRAM`).

---

## Installation

### Linux (Wayland: Pop!_OS COSMIC, Hyprland, Sway, River, etc.)
Native C daemon using `wlr-layer-shell` (`BACKGROUND` layer, multi-monitor, click-through, auto-starts via systemd):

```bash
# Ubuntu / Pop!_OS / Debian build dependencies:
sudo apt install build-essential pkg-config wayland-protocols libwayland-dev libcairo2-dev libpango1.0-dev

# Build, install, and start:
./linux/install.sh
```

**Controls:**
```bash
systemctl --user stop matrix-wallpaper    # Pause
systemctl --user start matrix-wallpaper   # Resume
./linux/uninstall.sh                      # Remove
```

*(On X11, GNOME, or KDE Plasma without `wlr-layer-shell`, you can also use `web/index.html` via Hidamari or KDE's Smart Video/Web Wallpaper plugin.)*

---

### Windows (Lively Wallpaper or Wallpaper Engine)
1. **Lively Wallpaper (free, open-source):**
   - Install via `winget install rocksdanister.LivelyWallpaper` (or Microsoft Store).
   - Run `windows\install-lively.ps1` in PowerShell — **or** drag and drop `web\index.html` directly into Lively Wallpaper (`web\LivelyInfo.json` is included).
2. **Wallpaper Engine (Steam):**
   - Open Wallpaper Engine → **Open Wallpaper** → select `web\index.html` (`web\project.json` is included).

---

### macOS
- **Option A — Native macOS App (no third-party apps needed):**
  ```bash
  ./macos/build.sh
  open macos/GhostMatrixWallpaper.app
  ```
  Pins a click-through `WKWebView` at desktop level behind your icons on all displays.
- **Option B — Plash (free on Mac App Store / GitHub):**
  - Open **Plash** → **Add Website** → point it to `web/index.html`.

---

## Automated GitHub Releases
Pushing a version tag (e.g. `git tag v1.0.0 && git push origin v1.0.0`) triggers [release.yml](.github/workflows/release.yml) to build and attach ready-to-download packages for:
- `ghost-matrix-wallpaper-linux-x86_64.tar.gz`
- `ghost-matrix-wallpaper-windows-web.zip`
- `ghost-matrix-wallpaper-macos.zip`

## License
MIT
