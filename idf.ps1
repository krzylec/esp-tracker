# Runs idf.py inside the ESP-IDF environment (Git Bash is not supported by ESP-IDF):
#   powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 build
# Locations come from the environment, with the installer defaults as fallback:
#   IDF_PATH         ESP-IDF checkout (default C:\esp\esp-idf)
#   IDF_PYTHON_DIR   Python folder to put on PATH (default %LOCALAPPDATA%\Programs\Python\Python311)
$idfArgs = $args
$args = @()
$idfRoot = if ($env:IDF_PATH) { $env:IDF_PATH } else { 'C:\esp\esp-idf' }
if (-not (Test-Path "$idfRoot\export.ps1")) {
    Write-Error "ESP-IDF not found in '$idfRoot'. Install ESP-IDF 5.5.x or set IDF_PATH."
    exit 1
}
$pyDir = if ($env:IDF_PYTHON_DIR) { $env:IDF_PYTHON_DIR } else { "$env:LOCALAPPDATA\Programs\Python\Python311" }
if (Test-Path "$pyDir\python.exe") { $env:PATH = "$pyDir;" + $env:PATH }
. "$idfRoot\export.ps1"
python "$env:IDF_PATH\tools\idf.py" @idfArgs
exit $LASTEXITCODE
