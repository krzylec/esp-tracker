# Uruchamia idf.py w srodowisku ESP-IDF:
#   powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 build
$idfArgs = $args
$args = @()
$env:PATH = "C:\Users\user\AppData\Local\Programs\Python\Python311;" + $env:PATH
. C:\esp\esp-idf\export.ps1
python "$env:IDF_PATH\tools\idf.py" @idfArgs
