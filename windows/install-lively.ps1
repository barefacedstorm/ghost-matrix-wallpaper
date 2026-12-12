# Ghost Matrix 3D Wallpaper v2.0 — Windows Installer (Lively Wallpaper / Wallpaper Engine)
$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$WebDir   = Join-Path $RepoRoot "web"
if (-not (Test-Path (Join-Path $WebDir "index.html"))) {
    # Support running from an extracted Windows release archive where web\ is next to this script
    $WebDir = Join-Path $PSScriptRoot "web"
}
if (-not (Test-Path (Join-Path $WebDir "index.html"))) {
    Write-Error "Could not find web\index.html near $PSScriptRoot"
    exit 1
}

$DestDir = Join-Path $env:LOCALAPPDATA "Lively Wallpaper\Library\wallpapers\ghost-matrix-3d"

Write-Host "==> Installing Ghost Matrix 3D Wallpaper v2.0 to $DestDir ..."
New-Item -ItemType Directory -Force -Path $DestDir | Out-Null
Copy-Item -Path (Join-Path $WebDir "*") -Destination $DestDir -Recurse -Force

$lively = Get-Command livelycu -ErrorAction SilentlyContinue
if (-not $lively) {
    Write-Host ""
    Write-Host "Lively Wallpaper CLI not found. You have two easy options:"
    Write-Host "  1) Standalone EXE (no Lively needed): download GhostMatrixWallpaper.exe from Releases"
    Write-Host "  2) Lively Wallpaper (free, open-source):"
    Write-Host "       winget install rocksdanister.LivelyWallpaper"
    Write-Host "     Then open Lively -> Add Wallpaper -> select:"
    Write-Host "       $DestDir\index.html"
    Write-Host ""
    Write-Host "  (Customizable in Lively via LivelyProperties.json: Theme, FPS Cap, Quality, City, Clouds, Hard Reboot 5-10 min)"
} else {
    & livelycu setwp --file (Join-Path $DestDir "index.html")
    Write-Host "Done! Ghost Matrix 3D Wallpaper v2.0 is now active in Lively Wallpaper."
}
