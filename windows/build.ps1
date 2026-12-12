# Build Standalone Windows GhostMatrixWallpaper.exe (Zero Third-Party Wallpaper Apps Needed)
# Requires .NET 8 SDK: https://dotnet.microsoft.com/download/dotnet/8.0
$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot  = Split-Path -Parent $ScriptDir
$ProjFile  = Join-Path $ScriptDir "GhostMatrixWallpaper\GhostMatrixWallpaper.csproj"
$WebDir    = Join-Path $RepoRoot "web"
$OutDir    = Join-Path $ScriptDir "publish\GhostMatrixWallpaper"

if (-not (Get-Command dotnet -ErrorAction SilentlyContinue)) {
    Write-Error "dotnet SDK 8.0+ not found. Install via: winget install Microsoft.DotNet.SDK.8"
    exit 1
}

Write-Host "==> Building standalone GhostMatrixWallpaper.exe (win-x64)..."
if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }

& dotnet publish $ProjFile `
    -c Release `
    -r win-x64 `
    --self-contained true `
    -p:PublishSingleFile=true `
    -p:IncludeNativeLibrariesForSelfExtract=true `
    -p:EnableCompressionInSingleFile=true `
    -o $OutDir

Write-Host "==> Bundling WebGL2 wallpaper engine..."
$OutWeb = Join-Path $OutDir "web"
New-Item -ItemType Directory -Force -Path $OutWeb | Out-Null
Copy-Item -Path (Join-Path $WebDir "index.html") -Destination $OutWeb -Force
Copy-Item -Path (Join-Path $WebDir "LivelyInfo.json") -Destination $OutWeb -Force
Copy-Item -Path (Join-Path $WebDir "LivelyProperties.json") -Destination $OutWeb -Force
Copy-Item -Path (Join-Path $WebDir "project.json") -Destination $OutWeb -Force

Write-Host ""
Write-Host "Built successfully: $OutDir\GhostMatrixWallpaper.exe"
Write-Host "Double-click GhostMatrixWallpaper.exe to run (uses system tray icon, zero Lively/Steam required)."
