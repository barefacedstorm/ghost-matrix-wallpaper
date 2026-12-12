# Ghost Matrix 3D Wallpaper v2.0

<img width="768" height="432" alt="Ghost Matrix 3D Wallpaper v2.0 in Motion — 3D Glyph Megacity, Volumetric Clouds, Haunted Matrix Face & Hard Reboot Wormhole" src="assets/preview.webp" />

*Live capture from the v2.0 engine: 3D pure-glyph Matrix Megacity flythrough, glowing volumetric clouds, haunted 3D Matrix faces, and periodic Hard Reboot wormhole plunge.*

A free, cross-platform, hardware-accelerated **3D Matrix Megacity & Haunted Rain** live wallpaper for **Linux, Windows, and macOS** — engineered for **zero memory leaks**, **flat RAM**, **consistent frame pacing**, and **low CPU/GPU load**.

---

## Features (1:1 Parity Across Linux, Windows & macOS)

- **Pure-Glyph 3D Matrix Megacity Flythrough:** Continuously flies through towering city streets, rooftop setbacks, holographic signs, and beacon spires built *exclusively* out of glowing Matrix glyphs (7 procedural architectural glyph textures, zero solid geometry blocks).
- **Procedural Volumetric Gradient Clouds & Cosmic Aurora Sky:** Smoothly weaves through multi-layered FBM gradient cloud banks under a subtle cosmic twilight night sky.
- **Authentic Film Matrix Rain & Haunted Ghosts:**
  - Horizontally-mirrored half-width Katakana + `日`, numerals, and symbols actively morphing in 3D space.
  - Sculpted 3D Matrix faces (**Neo, Morpheus, Agent Smith, Trinity**) periodically coalesce from the rain, turn in 3D to lock eyes with the viewer, and shatter back into code.
  - Corrupted ghost whispers, horizontal signal tears, and subtle CRT scanlines.
- **Periodic "Hard Reboot" & 30-Second 3D Glyph Reassembly:**
  - Randomly triggers every **5 to 10 minutes** (synchronized across all monitors, or triggered on demand):
    1. **System Fault Panic** — signal tearing, jitter, and kernel exception banner.
    2. **Ground Pan & Plunge** — camera pitches straight down and accelerates into the street floor.
    3. **3D Matrix Wormhole Tunnel** — hurtles through a twisting helical code tunnel.
    4. **CRT Power-Off Collapse** — phosphor collapse line into hard blackout.
    5. **Matrix OS Cold Reboot Console** — live BIOS/kernel recovery stream.
    6. **30-Second 3D World-Space Glyph Reassembly** — every glyph flies back into place across the newly seeded city over 30 seconds before normal flight resumes.
- **Zero Memory Leaks & Low-Load Power Architecture:**
  - **Linux:** Native Wayland C daemon using a pre-allocated **3-slot persistent OpenGL ES 3 VBO ring** (`glBufferSubData`, zero per-frame GPU buffer orphaning), bounded thread pool, ~39 MB flat RSS, and automatic AC/battery Eco throttling (30 FPS on battery).
  - **Windows & macOS:** Zero-GC **WebGL2 (`#version 300 es`)** engine with pre-allocated typed pools (zero per-frame JS heap allocations), capped smart DPR/resolution, `30 / 45 / 60 FPS` frame pacer, WebGL context-loss recovery, and **0% CPU/GPU auto-pause** when your screen is locked, asleep, or covered by a fullscreen app/game.

---

## Free Download & Installation

Grab the latest ready-to-run archive for your OS from the **[Releases](../../releases)** page (all archives include `SHA256SUMS.txt` verification):

| Platform | Download Package | Notes |
| --- | --- | --- |
| **Windows 10 / 11 (Standalone)** | `ghost-matrix-wallpaper-windows-x64.zip` | Zero third-party apps needed — unzip & run `GhostMatrixWallpaper.exe` |
| **Windows (Lively / Wallpaper Engine)** | `ghost-matrix-wallpaper-windows-lively-web.zip` | Lightweight ~40 KB package with live Lively & Wallpaper Engine settings |
| **macOS 12+ (Apple Silicon & Intel)** | `ghost-matrix-wallpaper-macos-universal.zip` | Universal `.app` with Menu Bar controls, Low Power & sleep auto-pause |
| **Linux (Wayland x86_64)** | `ghost-matrix-wallpaper-linux-x86_64.tar.gz` | Native C GPU+CPU daemon (`wlr-layer-shell`), multi-monitor + `web/` fallback |

---

### Windows

#### Option A — Standalone Native App (Recommended, No Third-Party Software)
1. Download and unzip `ghost-matrix-wallpaper-windows-x64.zip` (or build from source via `.\windows\build.ps1` with .NET 8 SDK).
2. Double-click **`GhostMatrixWallpaper.exe`** (uses Windows' built-in Microsoft Edge WebView2 Runtime).
3. Right-click the **Ghost Matrix tray icon** in the taskbar to control:
   - **Pause / Resume** & **Trigger Hard Reboot Now**
   - **Color Theme** (Ghost Purple, Classic Matrix Green, Cyber Cyan, Crimson Override, Amber Terminal)
   - **Frame Rate Cap** (`30 / 45 / 60 FPS`) & **Visual Quality** (`Eco / Balanced / Full`)
   - **Auto-Pause on Fullscreen**, **Auto-Eco on Battery**, and **Start with Windows**

*(Supports Windows 10, Windows 11 23H2, and Windows 11 24H2 multi-monitor desktops.)*

#### Option B — Lively Wallpaper or Wallpaper Engine
- **Lively Wallpaper (free, open-source):**
  ```powershell
  winget install rocksdanister.LivelyWallpaper
  .\windows\install-lively.ps1
  ```
  *(Or drag `web\index.html` into Lively — all controls appear automatically via `LivelyProperties.json`.)*
- **Wallpaper Engine (Steam):** Open Wallpaper Engine → **Open Wallpaper** → select `web\index.html` (`web\project.json` included).

---

### macOS (Apple Silicon & Intel, macOS 12+)

#### Option A — Native Menu Bar App (Recommended)
- Download and unzip `ghost-matrix-wallpaper-macos-universal.zip`, drag **`GhostMatrixWallpaper.app`** to `/Applications`, and open it (right-click → **Open** on first launch if downloaded from the web).
- Or compile locally from source:
  ```bash
  ./macos/build.sh
  open macos/GhostMatrixWallpaper.app
  ```
- Click the **Ghost Matrix menu bar icon** to adjust Color Theme, FPS Cap (`30 / 45 / 60`), Quality (`Eco / Balanced / Full`), toggle City/Clouds/Hard Reboot, trigger a Hard Reboot immediately, or pause/quit. Automatically pauses during Sleep, Lock Screen, and Fullscreen apps, and switches to 30 FPS Eco in macOS Low Power Mode.

#### Option B — Plash
- Open **Plash** → **Add Website** → point it to `web/index.html`.

---

### Linux (Wayland: Pop!_OS COSMIC, Hyprland, Sway, River, etc.)

```bash
# Install dependencies (if compiling from source):
# Ubuntu / Pop!_OS / Debian:
sudo apt install build-essential pkg-config wayland-protocols libwayland-dev libcairo2-dev libpango1.0-dev libegl-dev libgles-dev

# Fedora:
sudo dnf install gcc make pkgconf-pkg-config wayland-devel wayland-protocols-devel cairo-devel pango-devel mesa-libEGL-devel mesa-libGLES-devel

# Arch Linux:
sudo pacman -S base-devel pkgconf wayland wayland-protocols cairo pango libglvnd

# Install (uses prebuilt binary if compatible, otherwise compiles locally) and start service:
./linux/install.sh
```

**Linux Controls & CLI Options:**
```bash
systemctl --user stop matrix-wallpaper           # Pause / stop
systemctl --user start matrix-wallpaper          # Resume / start
systemctl --user kill -s USR2 matrix-wallpaper   # Trigger synchronized Hard Reboot now
systemctl --user kill -s USR1 matrix-wallpaper   # Reload ~/.config/matrix-theme/colors.conf
matrix-wallpaper --fps=45 --stats                # Custom FPS cap + live per-monitor telemetry
./linux/uninstall.sh                             # Cleanly remove service and binary
```

*(On X11, GNOME, or KDE Plasma without `wlr-layer-shell`, open `web/index.html` via Hidamari or KDE's Smart Video/Web Wallpaper plugin.)*

---

## Automated Cross-Platform Releases

Tagging a release (e.g. `git tag v2.0.0 && git push origin v2.0.0`) runs [.github/workflows/release.yml](.github/workflows/release.yml) to automatically build and publish all four packages + `SHA256SUMS.txt` on GitHub Releases.

## License
MIT
