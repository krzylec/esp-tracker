# Publish a signed firmware release to GitHub.
# Usage: .\tools\release.ps1 -Notes "What changed"   (key path from -KeyPath or env ESP_TRACKER_SIGNING_KEY)
param(
    [string]$KeyPath = $env:ESP_TRACKER_SIGNING_KEY,
    [string]$Notes = ""
)
$ErrorActionPreference = 'Stop'

function Fail([string]$msg) { Write-Error $msg; exit 1 }

$root = Split-Path -Parent $PSScriptRoot
# Release builds go to their own folder with ESP_TRACKER_RELEASE=1, which keeps the local secrets.local (Wi-Fi) out of the binary.
$bin = Join-Path $root 'build_release\esp-tracker.bin'
$sig = "$bin.sig"
$scan = Join-Path $PSScriptRoot 'leak_scan.py'

if (-not $KeyPath) { Fail 'Signing key not set: pass -KeyPath or set ESP_TRACKER_SIGNING_KEY.' }
if (-not (Test-Path -LiteralPath $KeyPath)) { Fail "Signing key file not found: $KeyPath" }
if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { Fail 'GitHub CLI (gh) not found in PATH.' }
& gh auth status *> $null
if ($LASTEXITCODE -ne 0) { Fail 'gh is not logged in (run: gh auth login).' }

$cmake = Get-Content -Raw -LiteralPath (Join-Path $root 'CMakeLists.txt')
if ($cmake -notmatch 'set\(PROJECT_VER\s+"([^"]+)"\)') { Fail 'PROJECT_VER not found in CMakeLists.txt.' }
$ver = $Matches[1]

# Gate 1: the leak scanner's own tests must pass, then the unpushed history and working tree must be clean.
Push-Location (Join-Path $root 'tools')
& py -I -B -c "import sys,unittest; sys.path.insert(0,'.'); import test_leak_scan; sys.exit(not unittest.TextTestRunner(verbosity=0).run(unittest.defaultTestLoader.loadTestsFromModule(test_leak_scan)).wasSuccessful())"
$testsOk = $LASTEXITCODE
Pop-Location
if ($testsOk -ne 0) { Fail 'Leak scanner tests failed; nothing was built or published.' }
& py -I -B $scan --git
if ($LASTEXITCODE -ne 0) { Fail 'Leak scan of the repository found problems; nothing was published.' }

# Build the release binary without local secrets.
$env:ESP_TRACKER_RELEASE = '1'
try { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'idf.ps1') -B build_release build }
finally { Remove-Item Env:\ESP_TRACKER_RELEASE -ErrorAction SilentlyContinue }
if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $bin)) { Fail "Release build failed: $bin" }

# Gate 2: the binary itself (the Wi-Fi seed, the panel TLS key and signing key must not be inside it).
& py -I -B $scan $bin
if ($LASTEXITCODE -ne 0) { Fail 'Leak scan of the firmware binary found problems; nothing was published.' }

# The version string is embedded in esp_app_desc_t, so it must appear in the image.
$bytes = [System.IO.File]::ReadAllBytes($bin)
$text = [System.Text.Encoding]::ASCII.GetString($bytes)
if (-not $text.Contains($ver)) { Fail "Version $ver not found in $bin; rebuild first." }

& py -I -B (Join-Path $PSScriptRoot 'sign_firmware.py') sign --key $KeyPath --in $bin --out $sig
if ($LASTEXITCODE -ne 0) { Fail 'Signing failed.' }

# Gate 3: the signature file too, then ask before anything goes public.
& py -I -B $scan $bin $sig
if ($LASTEXITCODE -ne 0) { Fail 'Leak scan of the release files found problems; nothing was published.' }
$tag = "v$ver"
$answer = Read-Host "Publish $tag to GitHub now (public)? Type yes to continue"
if ($answer -ne 'yes') { Fail 'Cancelled, nothing was published.' }
if (-not $Notes) { $Notes = "ESP Tracker $ver" }
& gh release create $tag $bin $sig --title "ESP Tracker $ver" --notes $Notes
if ($LASTEXITCODE -ne 0) { Fail 'gh release create failed.' }
Write-Host "Released $tag ($bin, $sig)"
