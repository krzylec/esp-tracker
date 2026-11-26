# Converts the BMP from GET /api/screenshot to PNG (stdlib only): python tools/screenshot_to_png.py in.bmp out.png
import struct, sys, zlib


def chunk(t, c):
    return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))


def convert(src, dst):
    with open(src, 'rb') as f:
        d = f.read()
    if len(d) < 30 or d[:2] != b'BM':
        sys.exit('not a BMP file: ' + src)
    off = struct.unpack_from('<I', d, 10)[0]
    w, h = struct.unpack_from('<ii', d, 18)
    bpp = struct.unpack_from('<H', d, 28)[0]
    comp = struct.unpack_from('<I', d, 30)[0] if len(d) >= 34 else 0
    if bpp not in (16, 24, 32) or w <= 0 or h == 0 or w > 8192 or abs(h) > 8192:
        sys.exit('unsupported BMP: %dx%d, %d bpp' % (w, h, bpp))
    if comp not in (0, 3):  # BI_RGB or BI_BITFIELDS (RGB565 masks assumed below)
        sys.exit('unsupported BMP compression %d' % comp)
    top_down = h < 0
    h = abs(h)
    bytespp = bpp // 8
    stride = (w * bytespp + 3) & ~3
    if off + stride * h > len(d):
        sys.exit('BMP data truncated')
    order = range(h) if top_down else range(h - 1, -1, -1)  # BMP rows are bottom-up unless the height is negative
    rows = []
    for y in order:
        r = d[off + y * stride: off + y * stride + w * bytespp]
        px = bytearray(w * 3)
        if bpp == 16:  # RGB565 (also the BI_BITFIELDS layout the firmware emits)
            for x in range(w):
                v = r[2 * x] | (r[2 * x + 1] << 8)
                px[3 * x] = ((v >> 11) & 31) * 255 // 31
                px[3 * x + 1] = ((v >> 5) & 63) * 255 // 63
                px[3 * x + 2] = (v & 31) * 255 // 31
        else:
            px[0::3], px[1::3], px[2::3] = r[2::bytespp], r[1::bytespp], r[0::bytespp]
        rows.append(b'\x00' + bytes(px))
    raw = zlib.compress(b''.join(rows))
    with open(dst, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', raw) + chunk(b'IEND', b''))


if len(sys.argv) != 3:
    sys.exit('usage: python tools/screenshot_to_png.py in.bmp out.png')
try:
    convert(sys.argv[1], sys.argv[2])
except OSError as e:
    sys.exit('cannot read/write file: %s' % e)
