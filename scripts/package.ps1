$ErrorActionPreference = "Stop"

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$BuildScript = Join-Path $PSScriptRoot "build.ps1"
$BuiltInstaller = Join-Path $ProjectRoot "build\Release\ArkDLSS_Installer.exe"
$BuiltPayload = Join-Path $ProjectRoot "build\payload.lzms"
$DistDir = Join-Path $ProjectRoot "dist"
$OutInstaller = Join-Path $DistDir "ArkDLSS_Installer.exe"
$OutPayload = Join-Path $DistDir "ArkDLSS_Payload.lzms"

Write-Host "Building ARK Upscaler & Frame Generation + Single-File Installer..." -ForegroundColor Cyan
& $BuildScript

if (-not (Test-Path $BuiltInstaller)) {
    Write-Error "Built installer not found at $BuiltInstaller"
}
if (-not (Test-Path $BuiltPayload)) {
    Write-Error "Built payload not found at $BuiltPayload"
}

New-Item -ItemType Directory -Path $DistDir -Force | Out-Null
Copy-Item -Path $BuiltInstaller -Destination $OutInstaller -Force
Copy-Item -Path $BuiltPayload -Destination $OutPayload -Force

Write-Host "`nPackage ready!" -ForegroundColor Green
foreach ($f in @($OutInstaller, $OutPayload)) {
    $item = Get-Item $f
    $sizeMB = [math]::Round($item.Length / 1MB, 2)
    $hash = (Get-FileHash -Path $f -Algorithm SHA256).Hash
    Write-Host "  Output : $f"
    Write-Host "  Size   : $sizeMB MB ($($item.Length) bytes)"
    Write-Host "  SHA256 : $hash"
}
