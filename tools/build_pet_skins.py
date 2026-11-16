#!/usr/bin/env python3
"""Builds components/apps/pet_skins_gen.c from the PNG skins in tools/pet_skins/.

Standard library only (Python 3.8+). See tools/pet_skins/README.md for how to add a skin.

    python tools/build_pet_skins.py

Rules enforced here (the script stops with a message that names the file):
  * every skin has every animation frame listed in ANIMS, 32x32, RGBA PNG;
  * every icon in ICONS exists in the skin folder or in _common/, 16x16;
  * all pet frames of one skin together use at most 15 opaque colours (one shared palette);
    each icon has its own palette of at most 15 colours; index 0 is always transparent;
  * a pixel with alpha < 128 is transparent, otherwise it is opaque (no partial alpha in I4).
"""
import os
import struct
import sys
import zlib

ANIMS = [("idle", 2), ("blink", 1), ("walk", 4), ("sit", 1), ("eat", 2), ("happy", 2), ("hungry", 2),
         ("yawn", 1), ("lie", 1), ("sleep", 2), ("stretch", 1)]
ICONS = ["heart", "spark", "zz", "onigiri", "fish", "mochi", "plant", "lamp_on", "lamp_off"]
PET_PX = 32
ICON_PX = 16
MAX_COLORS = 15
ALPHA_CUT = 128

ROOT = os.path.dirname(os.path.abspath(__file__))
SKIN_DIR = os.path.join(ROOT, "pet_skins")
COMMON = "_common"
ORDER_FILE = os.path.join(SKIN_DIR, "order.txt")
OUT_C = os.path.join(ROOT, "..", "components", "apps", "pet_skins_gen.c")


class SkinError(Exception):
    pass


# ---- minimal PNG codec (8-bit, non-interlaced) ----

def read_png(path):
    """Returns (w, h, rows) where rows is a list of lists of (r, g, b, a)."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SkinError("%s: not a PNG file" % path)
    pos, idat, plte, trns, ihdr = 8, b"", None, None, None
    while pos + 8 <= len(data):
        ln, typ = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif typ == b"PLTE":
            plte = body
        elif typ == b"tRNS":
            trns = body
        elif typ == b"IDAT":
            idat += body
        elif typ == b"IEND":
            break
    if not ihdr:
        raise SkinError("%s: missing IHDR" % path)
    w, h, depth, ctype, _, _, interlace = ihdr
    if depth != 8 or interlace != 0 or ctype not in (0, 2, 3, 4, 6):
        raise SkinError("%s: use an 8-bit non-interlaced PNG (RGBA recommended)" % path)
    bpp = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * bpp
    if len(raw) != (stride + 1) * h:
        raise SkinError("%s: corrupt image data" % path)
    prev = bytearray(stride)
    rows = []
    for y in range(h):
        ft = raw[y * (stride + 1)]
        cur = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = cur[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if ft == 1:
                cur[i] = (cur[i] + a) & 255
            elif ft == 2:
                cur[i] = (cur[i] + b) & 255
            elif ft == 3:
                cur[i] = (cur[i] + ((a + b) >> 1)) & 255
            elif ft == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                cur[i] = (cur[i] + pr) & 255
            elif ft != 0:
                raise SkinError("%s: bad PNG filter" % path)
        prev = cur
        row = []
        for x in range(w):
            p = cur[x * bpp:(x + 1) * bpp]
            if ctype == 6:
                row.append((p[0], p[1], p[2], p[3]))
            elif ctype == 2:
                row.append((p[0], p[1], p[2], 255))
            elif ctype == 0:
                row.append((p[0], p[0], p[0], 255))
            elif ctype == 4:
                row.append((p[0], p[0], p[0], p[1]))
            else:
                if plte is None or p[0] * 3 + 2 >= len(plte):
                    raise SkinError("%s: bad palette index" % path)
                al = trns[p[0]] if trns and p[0] < len(trns) else 255
                row.append((plte[p[0] * 3], plte[p[0] * 3 + 1], plte[p[0] * 3 + 2], al))
        rows.append(row)
    return w, h, rows


def write_png(path, rows):
    h, w = len(rows), len(rows[0])
    raw = b"".join(b"\x00" + bytes(v for px in row for v in px) for row in rows)

    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xffffffff)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


# ---- skins ----

def frame_names():
    return ["%s_%d" % (a, i) for a, n in ANIMS for i in range(n)]


def load_image(path, px):
    w, h, rows = read_png(path)
    if (w, h) != (px, px):
        raise SkinError("%s: size is %dx%d, expected %dx%d" % (path, w, h, px, px))
    return rows


def colors_of(rows):
    return {p[:3] for row in rows for p in row if p[3] >= ALPHA_CUT}


def make_palette(colors, what):
    cols = sorted(colors)
    if len(cols) > MAX_COLORS:
        raise SkinError("%s uses %d colours, the limit is %d (+ transparent). Reduce the palette." % (what, len(cols), MAX_COLORS))
    return cols


def pack_i4(rows, pal):
    index = {c: i + 1 for i, c in enumerate(pal)}
    out = bytearray()
    for row in rows:
        idx = [index[p[:3]] if p[3] >= ALPHA_CUT else 0 for p in row]
        for x in range(0, len(idx), 2):
            out.append((idx[x] << 4) | idx[x + 1])
    return bytes(out)


def pal_bytes(pal):
    # lv_color32_t memory order: blue, green, red, alpha. Entry 0 is transparent.
    out = bytearray(4 * 16)
    for i, (r, g, b) in enumerate(pal):
        out[(i + 1) * 4:(i + 2) * 4] = bytes((b, g, r, 255))
    return bytes(out)


def c_array(name, data):
    lines = ["static const uint8_t %s[] __attribute__((aligned(4))) = {" % name]
    for i in range(0, len(data), 16):
        lines.append("    " + ",".join("0x%02x" % v for v in data[i:i + 16]) + ",")
    lines.append("};")
    return "\n".join(lines)


def skin_names():
    found = sorted(d for d in os.listdir(SKIN_DIR)
                   if os.path.isdir(os.path.join(SKIN_DIR, d)) and not d.startswith(("_", ".")))
    order = []
    if os.path.exists(ORDER_FILE):
        with open(ORDER_FILE, encoding="utf-8") as f:
            order = [ln.strip() for ln in f if ln.strip() and not ln.startswith("#")]
    for n in order:
        if n not in found:
            raise SkinError("order.txt lists '%s' but there is no such folder (a stored skin index would shift)" % n)
    added = [n for n in found if n not in order]
    if added:  # new skins go to the end so that skin indexes saved on devices stay valid
        order += added
        with open(ORDER_FILE, "w", encoding="utf-8", newline="\n") as f:
            f.write("# Skin order = skin index stored in NVS. Never reorder or delete lines of released skins.\n")
            f.write("\n".join(order) + "\n")
        print("order.txt: appended", ", ".join(added))
    return order


def build_skin(name):
    if not name or not all(c.islower() or c.isdigit() or c == "_" for c in name) or name[0].isdigit():
        raise SkinError("skin folder '%s': use lowercase letters, digits and _ (not starting with a digit)" % name)
    base = os.path.join(SKIN_DIR, name)
    frames = {fn: load_image(os.path.join(base, fn + ".png"), PET_PX) if os.path.exists(os.path.join(base, fn + ".png"))
              else None for fn in frame_names()}
    missing = [fn for fn, r in frames.items() if r is None]
    if missing:
        raise SkinError("skin '%s' lacks frames: %s" % (name, ", ".join(m + ".png" for m in missing)))
    pal = make_palette(set().union(*(colors_of(r) for r in frames.values())), "skin '%s' (all pet frames together)" % name)
    out = [c_array("%s_pal" % name, pal_bytes(pal))]
    for i, fn in enumerate(frame_names()):
        out.append(c_array("%s_f%02d" % (name, i), pack_i4(frames[fn], pal)))
    for i, ic in enumerate(ICONS):
        path = os.path.join(base, ic + ".png")
        if not os.path.exists(path):
            path = os.path.join(SKIN_DIR, COMMON, ic + ".png")
        if not os.path.exists(path):
            raise SkinError("icon '%s.png' is in neither skin '%s' nor %s/" % (ic, name, COMMON))
        rows = load_image(path, ICON_PX)
        ipal = make_palette(colors_of(rows), path)
        out.append(c_array("%s_i%d" % (name, i), pal_bytes(ipal) + pack_i4(rows, ipal)))
    known = {fn + ".png" for fn in frame_names()} | {ic + ".png" for ic in ICONS}
    for f in sorted(os.listdir(base)):
        if f not in known:
            print("warning: %s/%s is not a known frame or icon and is ignored" % (name, f))
    ref = ("    {\"%s\", %s_pal,\n     {%s},\n     {%s}}," %
           (name, name, ", ".join("%s_f%02d" % (name, i) for i in range(len(frame_names()))),
            ", ".join("%s_i%d" % (name, i) for i in range(len(ICONS)))))
    return "\n".join(out), ref, len(pal)


def main():
    try:
        names = skin_names()
        if not names:
            raise SkinError("no skins in %s" % SKIN_DIR)
        parts, refs = [], []
        for n in names:
            body, ref, ncol = build_skin(n)
            parts.append(body)
            refs.append(ref)
            print("skin %-12s %2d pet colours" % (n, ncol))
    except (SkinError, OSError, zlib.error) as e:
        print("ERROR:", e)
        return 1
    text = ("// Generated by tools/build_pet_skins.py from tools/pet_skins/ - do not edit by hand.\n"
            "// Pet frames: I4 pixels (512 bytes) sharing one 64-byte BGRA palette per skin; icons: palette + I4 pixels.\n"
            "#include \"pet_skins.h\"\n\n"
            "_Static_assert(PET_F_COUNT == %d && PET_I_COUNT == %d,\n"
            "               \"pet_frame_t / pet_icon_t in pet_skins.h differ from ANIMS / ICONS in tools/build_pet_skins.py\");\n\n"
            % (len(frame_names()), len(ICONS)))
    text += "\n\n".join(parts) + "\n\nconst pet_skin_t pet_skin_table[] = {\n" + "\n".join(refs) + "\n};\n"
    text += "const int pet_skin_table_count = %d;\n" % len(names)
    with open(OUT_C, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("wrote", os.path.normpath(OUT_C), "(%d skins)" % len(names))
    return 0


if __name__ == "__main__":
    sys.exit(main())
