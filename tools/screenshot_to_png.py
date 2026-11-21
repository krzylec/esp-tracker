# Converts the BMP from GET /api/screenshot to PNG (stdlib only): python tools/screenshot_to_png.py in.bmp out.png
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
off = struct.unpack_from('<I', d, 10)[0]
w, h = struct.unpack_from('<ii', d, 18)
rows = []
stride = (w * 3 + 3) & ~3
for y in range(h - 1, -1, -1):  # BMP rows are bottom-up
    r = d[off + y * stride: off + y * stride + w * 3]
    px = bytearray(len(r))
    px[0::3], px[1::3], px[2::3] = r[2::3], r[1::3], r[0::3]
    rows.append(b'\x00' + bytes(px))
raw = zlib.compress(b''.join(rows))
def chunk(t, c): return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))
open(sys.argv[2], 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', raw) + chunk(b'IEND', b''))
