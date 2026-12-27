$ErrorActionPreference = "Stop"

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $ProjectRoot "build"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    Write-Error "Visual Studio 2022 Build Tools not found. Install via:`nwinget install Microsoft.VisualStudio.2022.BuildTools --override `"--quiet --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended`""
}

$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    Write-Error "MSVC x64 C++ Build Tools workload is missing inside Visual Studio."
}

$vsDevCmd = Join-Path $vsPath "Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path $vsDevCmd)) {
    Write-Error "VsDevCmd.bat not found at $vsDevCmd"
}

Write-Host "Using Visual Studio at: $vsPath" -ForegroundColor Cyan

# Check CMake (either in PATH or bundled with Visual Studio)
$cmakeCmd = Get-Command cmake -ErrorAction SilentlyContinue
if (-not $cmakeCmd) {
    $bundledCmake = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if (Test-Path $bundledCmake) {
        $cmakeExe = "`"$bundledCmake`""
    } else {
        Write-Error "CMake not found. Install via: winget install Kitware.CMake"
    }
} else {
    $cmakeExe = "cmake"
}

$cmd = "`"$vsDevCmd`" -arch=amd64 -host_arch=amd64 && $cmakeExe -S `"$ProjectRoot`" -B `"$BuildDir`" -A x64 && $cmakeExe --build `"$BuildDir`" --config Release"
Write-Host "Running CMake configure & Release build..." -ForegroundColor Cyan
cmd.exe /c $cmd

if ($LASTEXITCODE -ne 0) {
    Write-Error "Build failed with exit code $LASTEXITCODE"
}

Write-Host "`nBuild succeeded!" -ForegroundColor Green
Write-Host "  Mod DLL       : $BuildDir\Release\xinput1_3.dll"
Write-Host "  PDB Inspector : $BuildDir\Release\ark_pdb_inspector.exe"
