param(
    [string]$ArkBinDir = "D:\Steam\steamapps\common\ARK\ShooterGame\Binaries\Win64"
)

$ErrorActionPreference = "Stop"

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$SourceDll = Join-Path $ProjectRoot "build\Release\xinput1_3.dll"
$TargetDll = Join-Path $ArkBinDir "xinput1_3.dll"
$LegacyVersionDll = Join-Path $ArkBinDir "version.dll"
$StreamlineSrcDir = Join-Path $ProjectRoot "third_party\streamline\bin\x64"
$StreamlineDstDir = Join-Path $ArkBinDir "ark_dlss_sl"

$StreamlineDlls = @(
    "sl.interposer.dll",
    "sl.common.dll",
    "sl.dlss.dll",
    "sl.dlss_g.dll",
    "sl.pcl.dll",
    "sl.reflex.dll",
    "nvngx_dlss.dll",
    "nvngx_dlssg.dll"
)

if (-not (Test-Path $SourceDll)) {
    Write-Error "Built xinput1_3.dll not found at $SourceDll. Run scripts\build.ps1 first."
}

if (-not (Test-Path $ArkBinDir)) {
    Write-Error "ARK Win64 directory not found: $ArkBinDir"
}

if (Test-Path $LegacyVersionDll) {
    Remove-Item -Path $LegacyVersionDll -Force
    Write-Host "Removed legacy proxy DLL: $LegacyVersionDll" -ForegroundColor Yellow
}

Copy-Item -Path $SourceDll -Destination $TargetDll -Force
Write-Host "Deployed xinput1_3.dll -> $TargetDll" -ForegroundColor Green

if (-not (Test-Path $StreamlineSrcDir)) {
    Write-Error "Streamline SDK binaries not found at $StreamlineSrcDir"
}

New-Item -ItemType Directory -Path $StreamlineDstDir -Force | Out-Null
foreach ($dllName in $StreamlineDlls) {
    $src = Join-Path $StreamlineSrcDir $dllName
    $dst = Join-Path $StreamlineDstDir $dllName
    if (-not (Test-Path $src)) {
        Write-Error "Missing Streamline binary: $src"
    }
    Copy-Item -Path $src -Destination $dst -Force
    Write-Host "Deployed ark_dlss_sl\$dllName" -ForegroundColor Green
}

Write-Host "`nStage 3 deploy complete! (DX11->DX12 Zero-Copy Bridge + DLSS 4.5 + RTX 50 Multi-FG)" -ForegroundColor Cyan
Write-Host "Launch ARK with -NoBattlEye (Anti-Aliasing = Epic), then press F9 to toggle menu." -ForegroundColor Yellow
