"""Decode an Xbox DXT1/DXT5 texture blob to PNG (pure Python).
Usage: python dxt.py <file> <hexoffset> <width> <height> <fmt 1|5> <out.png> [scale]
"""
import struct, sys, zlib


def c565(v):
    r = (v >> 11) & 31; g = (v >> 5) & 63; b = v & 31
    return (r * 255 // 31, g * 255 // 63, b * 255 // 31)


def color_block(b, dxt1):
    c0, c1, idx = struct.unpack_from('<HHI', b)
    p0, p1 = c565(c0), c565(c1)
    if c0 > c1 or not dxt1:
        p2 = tuple((2 * a + c) // 3 for a, c in zip(p0, p1))
        p3 = tuple((a + 2 * c) // 3 for a, c in zip(p0, p1))
        pal = [p0 + (255,), p1 + (255,), p2 + (255,), p3 + (255,)]
    else:
        p2 = tuple((a + c) // 2 for a, c in zip(p0, p1))
        pal = [p0 + (255,), p1 + (255,), p2 + (255,), (0, 0, 0, 0)]
    return [pal[(idx >> (2 * i)) & 3] for i in range(16)]


def alpha_block(b):
    a0, a1 = b[0], b[1]
    bits = int.from_bytes(b[2:8], 'little')
    if a0 > a1:
        pal = [a0, a1] + [((6 - i) * a0 + (1 + i) * a1) // 7 for i in range(6)]
    else:
        pal = [a0, a1] + [((4 - i) * a0 + (1 + i) * a1) // 5 for i in range(4)] + [0, 255]
    return [pal[(bits >> (3 * i)) & 7] for i in range(16)]


def decode(d, off, w, h, fmt):
    px = [[(0, 0, 0, 0)] * w for _ in range(h)]
    bs = 8 if fmt == 1 else 16
    for by in range(h // 4):
        for bx in range(w // 4):
            blk = d[off:off + bs]; off += bs
            if fmt == 1:
                cols = color_block(blk, True)
            else:
                al = alpha_block(blk[:8]); cols = color_block(blk[8:], False)
                cols = [c[:3] + (a,) for c, a in zip(cols, al)]
            for i, c in enumerate(cols):
                px[by * 4 + i // 4][bx * 4 + i % 4] = c
    return px, off


def write_png(path, px, scale=1, checker=True):
    h, w = len(px), len(px[0])
    rows = []
    for y in range(h * scale):
        row = bytearray([0])
        for x in range(w * scale):
            r, g, b, a = px[y // scale][x // scale]
            if checker:  # composite on a grey checkerboard so alpha is visible
                bg = 90 if ((x // 8) + (y // 8)) % 2 else 140
                r, g, b = [(v * a + bg * (255 - a)) // 255 for v in (r, g, b)]
                row += bytes((r, g, b))
            else:
                row += bytes((r, g, b, a))
        rows.append(bytes(row))
    raw = b''.join(rows)
    ct = 2 if checker else 6

    def chunk(t, data):
        return struct.pack('>I', len(data)) + t + data + struct.pack('>I', zlib.crc32(t + data))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w * scale, h * scale, 8, ct, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b'')
    open(path, 'wb').write(png)


if __name__ == '__main__':
    f, off, w, h, fmt, out = sys.argv[1:7]
    scale = int(sys.argv[7]) if len(sys.argv) > 7 else 1
    d = open(f, 'rb').read()
    px, end = decode(d, int(off, 16), int(w), int(h), int(fmt))
    write_png(out, px, scale)
    write_png(out.replace('.png', '_rgba.png'), px, 1, checker=False)
    print('decoded', w, 'x', h, 'ends at', hex(end))
