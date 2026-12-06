# Ghost Matrix 3D Wallpaper — Windows Installer (Lively Wallpaper)
$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$WebDir   = Join-Path $RepoRoot "web"
$DestDir  = Join-Path $env:LOCALAPPDATA "Lively Wallpaper\Library\wallpapers\ghost-matrix-3d"

if (-not (Test-Path (Join-Path $WebDir "index.html"))) {
    Write-Error "Could not find web\index.html at $WebDir"
    exit 1
}

Write-Host "==> Installing Ghost Matrix 3D Wallpaper to $DestDir ..."
New-Item -ItemType Directory -Force -Path $DestDir | Out-Null
Copy-Item -Path (Join-Path $WebDir "*") -Destination $DestDir -Recurse -Force

$lively = Get-Command livelycu -ErrorAction SilentlyContinue
if (-not $lively) {
    Write-Host ""
    Write-Host "Lively Wallpaper CLI not found. Install Lively Wallpaper (free, open-source):"
    Write-Host "  winget install rocksdanister.LivelyWallpaper"
    Write-Host ""
    Write-Host "Then open Lively Wallpaper -> Add Wallpaper -> select:"
    Write-Host "  $DestDir\index.html"
} else {
    & livelycu setwp --file (Join-Path $DestDir "index.html")
    Write-Host "Done! Ghost Matrix 3D Wallpaper is now active in Lively Wallpaper."
}
