# Pet skins

A skin is a folder of PNG files. `tools/build_pet_skins.py` turns all skins into `components/apps/pet_skins_gen.c`
(compact I4 data plus a table). The firmware discovers skins from that table, so nothing else is edited.
The generated file is committed; the firmware builds without Python.

## Add a skin

1. Copy an existing folder: `tools/pet_skins/cat` -> `tools/pet_skins/<name>` (lowercase letters, digits, `_`).
2. Redraw the PNGs (keep file names, sizes and the colour limit below).
3. Run `python tools/build_pet_skins.py` (Python 3.8+, standard library only). It prints the colour count per skin and stops with the
   name of the offending file on any problem.
4. Rebuild the firmware and flash. The new skin appears in the skin lists (panel, Settings) and in `/api/diag` (`pet.skin_name`).

`tools/pet_skins/order.txt` is the skin index stored on the device. The script appends new folders to it; never reorder or
delete lines of released skins, or saved choices will point to another skin.

## Required files

Pet frames, 32x32 RGBA, drawn **facing right** (the firmware mirrors them for the left, never draw a left set):

| Animation | Files | Used for |
|-----------|-------|----------|
| idle | `idle_0`, `idle_1` | pause, front view |
| blink | `blink_0` | eyes closed, part of the idle sequence |
| walk | `walk_0` .. `walk_3` | side-view walk cycle (125 ms per frame) |
| sit | `sit_0` | sitting, side view |
| eat | `eat_0`, `eat_1` | chewing, alternate every frame; food is drawn at the mouth (about x=16, y=17 of 32) |
| happy | `happy_0`, `happy_1` | hop after eating / stroking |
| hungry | `hungry_0`, `hungry_1` | pause when fullness is low |
| yawn | `yawn_0` | at the bed, before lying down |
| lie | `lie_0` | lying down, eyes still open |
| sleep | `sleep_0`, `sleep_1` | asleep, alternate slowly (breathing); no dimming needed, the room dims itself |
| stretch | `stretch_0` | on waking |

Keep the feet on the bottom row (y=30..31): the firmware places every frame by its centre, so a frame that sits
higher or lower would jump when the animation changes.

Icons, 16x16 RGBA: `heart`, `spark`, `zz`, `onigiri`, `fish`, `mochi`, `plant`, `lamp_on`, `lamp_off`.
They are shared from `tools/pet_skins/_common/`; put a file with the same name in a skin folder to override it for that skin.

## Colour rules

- A pixel with alpha below 128 is transparent, anything else is opaque (no soft edges).
- All pet frames of one skin together may use at most **15 opaque colours** (one shared palette, index 0 is transparent).
- Each icon may use at most 15 colours of its own.
- A different palette on the same drawings is enough for a recolour (see `tabby`).

## Changing the frame list

Adding an animation or icon is a code change, not a skin change: update `ANIMS` / `ICONS` in `tools/build_pet_skins.py`,
the enums in `components/apps/pet_skins.h` (same order) and the behaviour in `pet_actor.c`, then add the PNGs to every skin.
A `_Static_assert` in the generated file fails the build if the counts differ.
