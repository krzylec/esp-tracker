# Publish a signed firmware release to GitHub.
# Usage: .\tools\release.ps1 -Notes "What changed"   (key path from -KeyPath or env ESP_TRACKER_SIGNING_KEY)
param(
    [string]$KeyPath = $env:ESP_TRACKER_SIGNING_KEY,
    [string]$Notes = ""
)
$ErrorActionPreference = 'Stop'

function Fail([string]$msg) { Write-Error $msg; exit 1 }

$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root 'build\esp-tracker.bin'
$sig = "$bin.sig"

if (-not $KeyPath) { Fail 'Signing key not set: pass -KeyPath or set ESP_TRACKER_SIGNING_KEY.' }
if (-not (Test-Path -LiteralPath $KeyPath)) { Fail "Signing key file not found: $KeyPath" }
if (-not (Test-Path -LiteralPath $bin)) { Fail "Firmware not built: $bin" }
if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { Fail 'GitHub CLI (gh) not found in PATH.' }
& gh auth status *> $null
if ($LASTEXITCODE -ne 0) { Fail 'gh is not logged in (run: gh auth login).' }

$cmake = Get-Content -Raw -LiteralPath (Join-Path $root 'CMakeLists.txt')
if ($cmake -notmatch 'set\(PROJECT_VER\s+"([^"]+)"\)') { Fail 'PROJECT_VER not found in CMakeLists.txt.' }
$ver = $Matches[1]

# The version string is embedded in esp_app_desc_t, so it must appear in the image.
$bytes = [System.IO.File]::ReadAllBytes($bin)
$text = [System.Text.Encoding]::ASCII.GetString($bytes)
if (-not $text.Contains($ver)) { Fail "Version $ver not found in $bin; rebuild first." }

& py (Join-Path $PSScriptRoot 'sign_firmware.py') sign --key $KeyPath --in $bin --out $sig
if ($LASTEXITCODE -ne 0) { Fail 'Signing failed.' }

$tag = "v$ver"
if (-not $Notes) { $Notes = "ESP Tracker $ver" }
& gh release create $tag $bin $sig --title "ESP Tracker $ver" --notes $Notes
if ($LASTEXITCODE -ne 0) { Fail 'gh release create failed.' }
Write-Host "Released $tag ($bin, $sig)"
