#!/usr/bin/env python3
"""Builds components/apps/pet_bgs_gen.c from the layer folders in tools/pet_bgs/.

Standard library only (Python 3.8+). See tools/pet_bgs/README.md for how to add a background.

    python tools/build_pet_bgs.py

Rules enforced here (the script stops with a message that names the file):
  * bg.txt: optional `window=0|1`, then `layer <stem> depth=0..100 drift=-300..300 front=0|1` bottom to top, 1..8 layers;
  * every layer has <stem>_day.png and <stem>_night.png (or just <stem>.png for both), RGBA, exactly 164x164;
  * the first layer is fully opaque and not a front layer;
  * per variant at most 15 opaque colours (I4) or, failing that, 255 (I8); index 0 is always transparent;
  * a pixel with alpha < 128 is transparent, otherwise opaque (no partial alpha).
"""
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_pet_skins import read_png, c_array  # noqa: E402  (shared minimal PNG reader)

ART_PX = 164
MAX_LAYERS = 8
MAX_COLORS_I4 = 15
MAX_COLORS_I8 = 255
DRIFT_MAX = 300
ALPHA_CUT = 128

ROOT = os.path.dirname(os.path.abspath(__file__))
BG_DIR = os.path.join(ROOT, "pet_bgs")
ORDER_FILE = os.path.join(BG_DIR, "order.txt")
OUT_C = os.path.join(ROOT, "..", "components", "apps", "pet_bgs_gen.c")


class BgError(Exception):
    pass


def ident_ok(name):
    return bool(name) and all(c.islower() or c.isdigit() or c == "_" for c in name) and not name[0].isdigit()


def bg_names():
    found = sorted(d for d in os.listdir(BG_DIR)
                   if os.path.isdir(os.path.join(BG_DIR, d)) and not d.startswith(("_", ".")))
    order = []
    if os.path.exists(ORDER_FILE):
        with open(ORDER_FILE, encoding="utf-8") as f:
            order = [ln.strip() for ln in f if ln.strip() and not ln.startswith("#")]
    for n in order:
        if n not in found:
            raise BgError("order.txt lists '%s' but there is no such folder (a stored background index would shift)" % n)
    added = [n for n in found if n not in order]
    if added:  # new backgrounds go to the end so that indexes saved on devices stay valid
        order += added
        with open(ORDER_FILE, "w", encoding="utf-8", newline="\n") as f:
            f.write("# Background order = index stored in NVS. Never reorder or delete lines of released backgrounds.\n")
            f.write("\n".join(order) + "\n")
        print("order.txt: appended", ", ".join(added))
    return order


def parse_bg_txt(name):
    path = os.path.join(BG_DIR, name, "bg.txt")
    if not os.path.exists(path):
        raise BgError("%s is missing" % path)
    window, layers = 1, []
    with open(path, encoding="utf-8") as f:
        for no, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            where = "%s:%d" % (path, no)
            parts = line.split()
            if parts[0].startswith("window="):
                if parts[0] not in ("window=0", "window=1") or len(parts) != 1:
                    raise BgError("%s: use window=0 or window=1" % where)
                window = int(parts[0][7:])
                continue
            if parts[0] != "layer" or len(parts) != 5:
                raise BgError("%s: expected 'layer <stem> depth=N drift=N front=N'" % where)
            stem = parts[1]
            if not ident_ok(stem):
                raise BgError("%s: stem '%s' must be lowercase letters, digits, _" % (where, stem))
            kv = {}
            for p in parts[2:]:
                k, _, v = p.partition("=")
                try:
                    kv[k] = int(v)
                except ValueError:
                    raise BgError("%s: '%s' is not key=integer" % (where, p))
            if set(kv) != {"depth", "drift", "front"}:
                raise BgError("%s: need exactly depth, drift and front" % where)
            if not 0 <= kv["depth"] <= 100:
                raise BgError("%s: depth must be 0..100" % where)
            if abs(kv["drift"]) > DRIFT_MAX:
                raise BgError("%s: drift must be within +-%d art px per minute" % (where, DRIFT_MAX))
            if kv["front"] not in (0, 1):
                raise BgError("%s: front must be 0 or 1" % where)
            if any(l["stem"] == stem for l in layers):
                raise BgError("%s: layer '%s' listed twice" % (where, stem))
            layers.append(dict(stem=stem, **kv))
    if not 1 <= len(layers) <= MAX_LAYERS:
        raise BgError("%s: 1..%d layers expected, found %d" % (path, MAX_LAYERS, len(layers)))
    if layers[0]["front"]:
        raise BgError("%s: the first layer is the opaque back layer and cannot be front=1" % path)
    return window, layers


def layer_file(name, stem, variant):
    base = os.path.join(BG_DIR, name)
    for fn in ("%s_%s.png" % (stem, variant), "%s.png" % stem):
        if os.path.exists(os.path.join(base, fn)):
            return os.path.join(base, fn)
    raise BgError("layer '%s' of '%s': neither %s_%s.png nor %s.png exists" % (stem, name, stem, variant, stem))


def load_layer(path, opaque):
    w, h, rows = read_png(path)
    if (w, h) != (ART_PX, ART_PX):
        raise BgError("%s: size is %dx%d, expected %dx%d" % (path, w, h, ART_PX, ART_PX))
    cols = {p[:3] for row in rows for p in row if p[3] >= ALPHA_CUT}
    if opaque and any(p[3] < ALPHA_CUT for row in rows for p in row):
        raise BgError("%s: the first layer must be fully opaque" % path)
    if len(cols) > MAX_COLORS_I8:
        raise BgError("%s uses %d colours, the limit is %d (+ transparent)" % (path, len(cols), MAX_COLORS_I8))
    return rows, sorted(cols)


def pack(rows, pal):
    """Returns (bpp, bytes): palette block then pixels. I4 when it fits, else I8."""
    bpp = 4 if len(pal) <= MAX_COLORS_I4 else 8
    entries = 16 if bpp == 4 else 256
    index = {c: i + 1 for i, c in enumerate(pal)}
    head = bytearray(4 * entries)  # lv_color32_t memory order: blue, green, red, alpha; entry 0 transparent
    for i, (r, g, b) in enumerate(pal):
        head[(i + 1) * 4:(i + 2) * 4] = bytes((b, g, r, 255))
    px = bytearray()
    for row in rows:
        idx = [index[p[:3]] if p[3] >= ALPHA_CUT else 0 for p in row]
        if bpp == 8:
            px.extend(idx)
        else:
            for x in range(0, len(idx), 2):
                px.append((idx[x] << 4) | idx[x + 1])
    return bpp, bytes(head + px)


def build_bg(name):
    if not ident_ok(name):
        raise BgError("background folder '%s': use lowercase letters, digits and _ (not starting with a digit)" % name)
    window, layers = parse_bg_txt(name)
    arrays, rows_c, used, stats = [], [], set(), []
    for li, l in enumerate(layers):
        var = []
        for v, vname in enumerate(("day", "night")):
            path = layer_file(name, l["stem"], vname)
            if v == 1 and path == layer_file(name, l["stem"], "day"):  # one shared file: share the data too
                var.append(var[0])
                continue
            used.add(os.path.basename(path))
            rows, pal = load_layer(path, li == 0)
            bpp, data = pack(rows, pal)
            sym = "%s_l%d_%s" % (name, li, vname[0])
            arrays.append(c_array(sym, data))
            var.append((sym, bpp))
            stats.append("%s:%d%s" % (os.path.basename(path), len(pal), "" if bpp == 4 else "(I8)"))
        rows_c.append("    {{%s, %s}, {%d, %d}, %d, %d, %d}," % (var[0][0], var[1][0], var[0][1], var[1][1], l["depth"], l["front"], l["drift"]))
    for f in sorted(os.listdir(os.path.join(BG_DIR, name))):
        if f.endswith(".png") and f not in used and not any(f == "%s.png" % l["stem"] for l in layers) \
                and not any(f in ("%s_day.png" % l["stem"], "%s_night.png" % l["stem"]) for l in layers):
            print("warning: %s/%s is not used by bg.txt and is ignored" % (name, f))
    body = "\n\n".join(arrays) + "\n\nstatic const pet_bg_layer_t %s_layers[] = {\n%s\n};" % (name, "\n".join(rows_c))
    ref = "    {\"%s\", %d, %d, %s_layers}," % (name, window, len(layers), name)
    return body, ref, len(layers), stats


def main():
    try:
        names = bg_names()
        if not names:
            raise BgError("no backgrounds in %s" % BG_DIR)
        parts, refs = [], []
        for n in names:
            body, ref, nl, stats = build_bg(n)
            parts.append(body)
            refs.append(ref)
            print("bg %-10s %d layers; colours %s" % (n, nl, " ".join(stats)))
    except (BgError, OSError, zlib.error) as e:
        print("ERROR:", e)
        return 1
    text = ("// Generated by tools/build_pet_bgs.py from tools/pet_bgs/ - do not edit by hand.\n"
            "// Per layer variant: BGRA palette (16 or 256 entries, entry 0 transparent) + I4 / I8 pixels.\n"
            "#include \"pet_bgs.h\"\n\n"
            "_Static_assert(PET_BG_PX == %d && PET_BG_MAX_LAYERS == %d,\n"
            "               \"PET_BG_PX / PET_BG_MAX_LAYERS in pet_bgs.h differ from ART_PX / MAX_LAYERS in tools/build_pet_bgs.py\");\n\n"
            % (ART_PX, MAX_LAYERS))
    text += "\n\n".join(parts) + "\n\nconst pet_bg_def_t pet_bg_table[] = {\n" + "\n".join(refs) + "\n};\n"
    text += "const int pet_bg_table_count = %d;\n" % len(names)
    with open(OUT_C, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("wrote", os.path.normpath(OUT_C), "(%d backgrounds)" % len(names))
    return 0


if __name__ == "__main__":
    sys.exit(main())
