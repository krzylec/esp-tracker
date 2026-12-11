# Generates the Polish glyph fonts of the device UI (components/launcher/fonts/ui_font_pl_<size>.c).
# Each font holds only the Polish letters (and their Latin-1 / Latin Extended-A neighbours that the ranges cover) and falls back
# to LVGL's built-in Montserrat of the same size for ASCII, the degree sign and the LV_SYMBOL icons, so the fonts stay small.
# Same source and options as LVGL's built-in fonts: Montserrat-Medium.ttf from the LVGL component, 4 bpp, no compression.
# Needs Node.js; lv_font_conv is fetched by npx into the npm cache. Run from the repository root:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_fonts.ps1
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$ttf = Join-Path $root 'managed_components\lvgl__lvgl\scripts\generators\built_in_font\Montserrat-Medium.ttf'
if (-not (Test-Path $ttf)) { Write-Error "Montserrat-Medium.ttf not found in $ttf (run a build first so the LVGL component is fetched)" }
$outDir = Join-Path $root 'components\launcher\fonts'
New-Item -ItemType Directory -Force $outDir | Out-Null

# Óó, ĄąĆć, Ęę, ŁłŃń, Śś, ŹźŻż
$ranges = '0xD3,0xF3,0x104-0x107,0x118-0x119,0x141-0x144,0x15A-0x15B,0x179-0x17C'
$sizes = @(14, 20, 28, 48)   # UI_FONT_S/M/L/XL in components/launcher/include/ui_theme.h

function Get-Metric([string]$text, [string]$field) {
    if ($text -notmatch "\.$field = (\d+)") { Write-Error "no $field found" }
    return $Matches[1]
}

Push-Location $root
try {
    foreach ($size in $sizes) {
        $name = "ui_font_pl_$size"
        $out = "components\launcher\fonts\$name.c"
        $ttfRel = 'managed_components\lvgl__lvgl\scripts\generators\built_in_font\Montserrat-Medium.ttf'
        & npx --yes lv_font_conv@1.5.3 --no-compress --no-prefilter --bpp 4 --size $size --format lvgl `
            --font $ttfRel -r $ranges --lv-font-name $name --lv-fallback "lv_font_montserrat_$size" -o $out
        if ($LASTEXITCODE -ne 0) { Write-Error "lv_font_conv failed for size $size" }

        # Labels take their line metrics from this (primary) font: copy them from the built-in font so switching the theme fonts does
        # not move any layout. Accents and the ogonek reach a pixel or two past the line box, which LVGL still draws.
        $builtin = [IO.File]::ReadAllText((Join-Path $root "managed_components\lvgl__lvgl\src\font\lv_font_montserrat_$size.c"))
        $outAbs = Join-Path $root $out
        $src = [IO.File]::ReadAllText($outAbs)   # UTF-8 (Windows PowerShell 5.1 Get-Content would read ANSI)
        $src = $src -replace '\.line_height = \d+', ".line_height = $(Get-Metric $builtin 'line_height')"
        $src = $src -replace '\.base_line = \d+', ".base_line = $(Get-Metric $builtin 'base_line')"
        # ESP-IDF's LVGL component exposes "lvgl.h" only
        $src = $src -replace '(?s)#ifdef LV_LVGL_H_INCLUDE_SIMPLE\r?\n#include "lvgl.h"\r?\n#else\r?\n#include "lvgl/lvgl.h"\r?\n#endif', '#include "lvgl.h"'
        [IO.File]::WriteAllText($outAbs, $src)   # UTF-8 without BOM
        Write-Host "generated $out"
    }
} finally {
    Pop-Location
}
