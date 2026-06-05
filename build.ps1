# Build the VisionBarcode reference GUI (x64).
# Usage:  powershell -ExecutionPolicy Bypass -File build.ps1
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Definition
$build = Join-Path $root "build"
if (-not (Test-Path $build)) { New-Item -ItemType Directory $build | Out-Null }

cmake -S $root -B $build -A x64
if ($?) { cmake --build $build --config Release }
if ($?) {
    $exe = Join-Path $build "Release\VisionBarcodeGui.exe"
    Write-Host ""
    Write-Host "Built: $exe"
    Write-Host "Run it directly (VisionBarcodeC.dll is copied next to the exe)."
}
