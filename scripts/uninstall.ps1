param(
    [string]$ArkBinDir = "D:\Steam\steamapps\common\ARK\ShooterGame\Binaries\Win64"
)

$ErrorActionPreference = "Stop"

$FilesToRemove = @(
    "xinput1_3.dll",
    "version.dll",
    "ark_dlss.ini",
    "ark_dlss.log",
    "ark_dlss_inspect.log",
    "ark_dlss_pdb_symbols.log"
)

foreach ($name in $FilesToRemove) {
    $fullPath = Join-Path $ArkBinDir $name
    if (Test-Path $fullPath) {
        Remove-Item -Path $fullPath -Force
        Write-Host "Removed: $fullPath" -ForegroundColor Green
    } else {
        Write-Host "Not present: $fullPath" -ForegroundColor DarkGray
    }
}

$slDir = Join-Path $ArkBinDir "ark_dlss_sl"
if (Test-Path $slDir) {
    Remove-Item -Path $slDir -Recurse -Force
    Write-Host "Removed directory: $slDir" -ForegroundColor Green
}

Write-Host "`nUninstall complete. ARK Win64 folder is clean." -ForegroundColor Cyan
