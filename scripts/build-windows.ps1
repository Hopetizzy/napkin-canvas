# Builds target/release/napkin.exe on Windows 10/11 x86-64.
# Requires Blood (https://blood-lang.org) and a C compiler (Clang or MSVC Build Tools).
$ErrorActionPreference = "Stop"

Set-Location (Join-Path $PSScriptRoot "..")

$BloodBin = Join-Path $env:USERPROFILE ".blood\bin"
if (Test-Path $BloodBin) {
    $env:PATH = "$BloodBin;$env:PATH"
}

if (-not (Get-Command blood -ErrorAction SilentlyContinue)) {
    Write-Error "Blood is not installed. Download blood-0.0.19-windows-x86_64.zip (or newer) from https://github.com/anomalyco/blood/releases and add it to PATH."
    exit 1
}

New-Item -ItemType Directory -Force -Path "target\release" | Out-Null

if (-not (Test-Path ".blood\pkgs")) {
    blood pkg fetch
}

blood build --release pkg/napkin -o target/release/napkin.exe
Write-Host "Built target\release\napkin.exe"
