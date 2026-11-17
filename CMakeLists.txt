cmake_minimum_required(VERSION 3.16)
# the Spotify tile was never registered: keep its component out of the build
set(EXCLUDE_COMPONENTS spotify)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(PROJECT_VER "0.41.0")  # 0.39: pet backgrounds with parallax; 0.39.1: smoother cat; 0.39.2: pre-composited pet background; 0.39.3: unscaled cat blits, dirty-rect bg, 16-row draw buffers; 0.39.4: room props baked into the background, tighter walk redraw; 0.39.5: draw buffers back to 8 rows (16 hung after a hardware reset); 0.39.6: radar feed failure diagnostics, boot hang guard (restart + LVGL stack record); 0.40.0: editable zoom presets (2..5), smooth zoom animation, auto zoom; 0.41.0: theme aircraft palettes, satellite + photo-gray map styles, load-once map download, fix: brightness SPI command vs LVGL flush (boot hang)
project(esp-tracker)
