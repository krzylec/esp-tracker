# Pet backgrounds

A background is a folder of PNG layers. `tools/build_pet_bgs.py` turns all backgrounds into `components/apps/pet_bgs_gen.c`
(compact I4/I8 data plus a table). The firmware discovers backgrounds from that table, so nothing else is edited.
The generated file is committed; the firmware builds without Python.

## Add a background

1. Create `tools/pet_bgs/<name>/` (lowercase letters, digits, `_`) with the layer PNGs and a `bg.txt` (below).
2. Run `python tools/build_pet_bgs.py` (Python 3.8+, standard library only). It prints the colour count per layer and stops with the
   name of the offending file on any problem.
3. Rebuild and flash. The background appears in the panel / Settings lists and in `/api/diag` (`pet.bg_name`).

`tools/pet_bgs/order.txt` is the background index stored on the device. The script appends new folders to it; never reorder or
delete lines of released backgrounds.

## bg.txt

One line per layer, bottom to top (at most 8):

    layer <stem> depth=<0..100> drift=<signed art px per minute, 0 = still> front=<0|1>
    window=<0|1>        optional, default 1

* `depth`: how far the layer follows the board tilt. 0 never moves, 100 moves the full +-12 screen px (+-4 art px). Larger = nearer.
* `drift`: ambient sideways movement, -300..300 art px per minute. A drifting layer is shown twice side by side and wraps, so it must
  tile horizontally (pixel column 163 continues into column 0). A layer with `drift=0` never wraps.
* `front=1`: drawn above the pet and the room props (below the food buttons), never clickable (touches reach the cat and the lamp).
  The first layer cannot be a front layer.
* `window=1` keeps the app's own little window prop, `window=0` hides it because the scene has its own sky.

Files per layer: `<stem>_day.png` and `<stem>_night.png`, or just `<stem>.png` for both. The variant follows the app's scheduled
night (21:00-07:00), not the manual lamp.

## Image rules

* RGBA PNG, exactly 164x164 art pixels. The firmware shows it at x3 (492 px), centred with a 13 px margin each side so the +-12 px
  parallax never reveals an edge.
* The first layer is fully opaque (no pixel with alpha < 128). Other layers use transparency freely.
* A pixel is either transparent (alpha < 128) or opaque: no partial alpha.
* At most 15 opaque colours per layer variant (stored as I4). Up to 255 are accepted (stored as I8, twice the flash); prefer 15.

## Tips

* Geometry: cat feet and rug at screen y about 300-340; the screen is round, content lives inside radius 233; the window prop sits
  at screen (184..284, 52..124).
* Keep the middle calm and low-contrast so the cat reads; put the detail near the edges and far away.
* Pastel, dark-leaning palettes suit the AMOLED; the night variant should be clearly darker.
* Few layers are cheaper: every moving layer is redrawn at full screen size. Use `depth=0` for the sky and keep drift layers sparse.
* Memory: each layer costs 164 x 164 x 4 = 107 KB PSRAM (the first layer 54 KB as RGB565), only for the current day/night variant.
