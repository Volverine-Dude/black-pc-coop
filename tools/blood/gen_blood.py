"""(v1, kept as the helpers gen_blood2.py imports: noise, DXT5 encoder, PNG previews. The splatters in the loader come
from gen_blood2.py.)
Generate the 4 blood-splatter tiles for row 7 of the game's "bulletholes" atlas.

Our own art, made from a fixed seed (same output every run), so nothing game-derived is shipped.
Integer-hash value noise only, so the same algorithm can be ported to C++ in the loader if wanted.

Usage: python gen_blood.py [GlobData.bin]
Writes next to this script:
  blood_tiles_4x.png        the 4 tiles, 4x, on a checkerboard (raw generator output)
  blood_on_wall_4x.png      the 4 tiles after DXT5 round trip, over a grey wall, as the game blends them
  sheet_with_blood_2x.png   the whole atlas with row 7 filled (needs GlobData.bin)
  blood_row7_dxt5.inc       the 4096 DXT5 bytes of row 7 as a C array (for the loader)
"""
import math, os, struct, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import dxt_decode as dxt  # noqa: E402

T = 32            # tile size
MARGIN = 2        # keep clear of the tile edge (bilinear bleed into the neighbour tile)


# ---------------------------------------------------------------- noise
def hash_u32(x):
    x &= 0xFFFFFFFF
    x ^= x >> 16; x = (x * 0x7FEB352D) & 0xFFFFFFFF
    x ^= x >> 15; x = (x * 0x846CA68B) & 0xFFFFFFFF
    x ^= x >> 16
    return x


def rnd(seed, i):
    """uniform 0..1 from (seed, i)"""
    return hash_u32(seed * 0x9E3779B1 + i * 0x85EBCA77) / 4294967296.0


def vnoise(seed, x, y):
    """smooth value noise, about 0..1"""
    xi, yi = math.floor(x), math.floor(y)
    fx, fy = x - xi, y - yi
    fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy)

    def h(a, b):
        return hash_u32(seed ^ hash_u32((a & 0xFFFF) | ((b & 0xFFFF) << 16))) / 4294967296.0
    top = h(xi, yi) + (h(xi + 1, yi) - h(xi, yi)) * fx
    bot = h(xi, yi + 1) + (h(xi + 1, yi + 1) - h(xi, yi + 1)) * fx
    return top + (bot - top) * fy


def fbm(seed, x, y, octaves=3):
    v, a, f, n = 0.0, 1.0, 1.0, 0.0
    for o in range(octaves):
        v += a * vnoise(seed + o * 101, x * f, y * f); n += a
        a *= 0.5; f *= 2.0
    return v / n


def smoothstep(e0, e1, x):
    t = min(1.0, max(0.0, (x - e0) / (e1 - e0)))
    return t * t * (3 - 2 * t)


# ---------------------------------------------------------------- one splatter
def splatter(seed, S=1, ss=3):
    """returns (32*S)x(32*S) list of (r,g,b,a) - a 'thickness' field turned into colour + alpha.
    The shape is laid out in 32-pixel tile units; S > 1 samples the same shape S times finer (sharper edges, finer
    grain and rim detail) - the high-res copy the loader hands the GPU (S = 4: 128 px tiles)."""
    N = T * S
    aa = 1.0 / S ** 0.7          # edge softness in tile units: sharper at higher resolution
    c = (T - 1) / 2.0
    # 0 close impact (dense, short fine spray all round), 1 exit spray (cone to the right),
    # 2 heavy splash (big uneven pool, few streaks), 3 mist (small core, many fine drops, cone up-left)
    kind = seed % 4
    core_r = [7.2, 5.2, 8.6, 4.4][kind]
    n_spikes = [11, 10, 5, 7][kind]
    n_drops = [14, 22, 9, 34][kind]
    spike_len = [4.5, 9.0, 4.0, 6.0][kind]
    cone_dir = [0.0, 0.15, 0.0, 3.6][kind]          # radians, tile space (+x right, +y down)
    cone_half = [math.pi, 0.75, math.pi, 0.6][kind]  # pi = all round
    # the core sits back from the spray, so the spray has room
    back = [0.0, 3.5, 0.0, 3.0][kind]
    ox = c - math.cos(cone_dir) * back + (rnd(seed, 1) - 0.5) * 1.5
    oy = c - math.sin(cone_dir) * back + (rnd(seed, 2) - 0.5) * 1.5

    def cone_angle(i):
        if cone_half >= math.pi:
            return rnd(seed, i) * 2 * math.pi
        u = rnd(seed, i) * 2 - 1                    # bias toward the cone axis
        return cone_dir + cone_half * u * abs(u) ** 0.3

    spikes = []
    for i in range(n_spikes):
        ang = cone_angle(10 + i)
        ln = core_r * 0.6 + spike_len * (0.3 + 0.7 * rnd(seed, 30 + i) ** 0.7)
        w = 0.8 + 1.0 * rnd(seed, 50 + i) ** 1.5       # mostly thin
        spikes.append((math.cos(ang), math.sin(ang), ln, w))
    drops = []
    room = c - MARGIN - 0.5
    for i in range(n_drops):
        ang = cone_angle(70 + i)
        dist = core_r + 1.0 + (rnd(seed, 90 + i) ** 0.8) * (room + back - core_r - 1.0)
        qx, qy = ox + math.cos(ang) * dist, oy + math.sin(ang) * dist
        if min(qx, qy, T - 1 - qx, T - 1 - qy) < MARGIN + 0.8:
            continue
        rad = 0.55 + 1.0 * rnd(seed, 110 + i) ** 2 * max(0.2, 1.0 - dist / (room + back))
        stretch = 1.0 + 1.6 * rnd(seed, 130 + i) * min(1.0, dist / room)   # flying drops land as ovals
        drops.append((qx, qy, rad, math.cos(ang), math.sin(ang), stretch))

    out = []
    for Y in range(N):
        row = []
        for X in range(N):
            x = (X + 0.5) / S - 0.5   # this pixel's centre in tile units
            y = (Y + 0.5) / S - 0.5
            th = 0.0  # thickness 0..1
            # supersample ss x ss for soft, anti-aliased edges
            for sy in range(ss):
                for sx in range(ss):
                    px = x + ((sx + 0.5) / ss - 0.5) / S
                    py = y + ((sy + 0.5) / ss - 0.5) / S
                    dx, dy = px - ox, py - oy
                    d = math.hypot(dx, dy)
                    ang = math.atan2(dy, dx)
                    # wobbly core edge
                    lob = fbm(seed + 7, math.cos(ang) * 1.8 + 5, math.sin(ang) * 1.8 + 5)
                    edge = core_r * (0.65 + 0.75 * lob * lob)
                    if S > 1:   # a ragged rim, only visible at the higher resolution
                        edge += (fbm(seed + 61, px * 1.7, py * 1.7, 2) - 0.5) * 0.9
                    t = 1.0 - smoothstep(edge - 1.0 * aa, edge + 0.5 * aa, d)
                    # streaks: tapered from the core outwards, a small bead at the end
                    for (ux, uy, ln, w) in spikes:
                        along = dx * ux + dy * uy
                        if along <= 0 or along > ln + 2.0:
                            continue
                        perp = abs(-dx * uy + dy * ux)
                        frac = along / ln
                        if frac <= 1.0:
                            width = w * (1.0 - 0.8 * frac) + 0.15
                            s = (1.0 - smoothstep(width - 0.35 * aa, width + 0.35 * aa, perp)) * (1.0 - 0.2 * frac)
                        else:
                            s = 0.0
                        tipd = math.hypot(dx - ux * (ln + 0.8), dy - uy * (ln + 0.8))
                        bead = w * 0.55
                        s = max(s, (1.0 - smoothstep(bead - 0.35 * aa, bead + 0.35 * aa, tipd)) * 0.8)
                        t = max(t, s)
                    for (qx, qy, r, ux, uy, st) in drops:
                        ex, ey = px - qx, py - qy
                        a_ = (ex * ux + ey * uy) / st     # squash along the flight direction
                        b_ = -ex * uy + ey * ux
                        dd = math.hypot(a_, b_)
                        t = max(t, (1.0 - smoothstep(r - 0.35 * aa, r + 0.35 * aa, dd)) * 0.92)
                    th += t
            th /= ss * ss
            # keep clear of the tile border
            border = min(x, y, T - 1 - x, T - 1 - y)
            if border < MARGIN:
                th = 0.0
            # pooled blood is thicker toward the centre, with a little grain
            grain = fbm(seed + 31, x * 0.45, y * 0.45, 2)
            if S > 1:   # fine grain inside the pool
                grain = 0.7 * grain + 0.3 * fbm(seed + 71, x * 2.2, y * 2.2, 2)
            depth = th * (0.55 + 0.45 * (1.0 - min(1.0, math.hypot(x - ox, y - oy) / (core_r + 2)))) * (0.85 + 0.3 * grain)
            depth = min(1.0, depth)
            a = min(1.0, th * 1.1) * (0.86 + 0.12 * depth)
            # colour: thin = brighter red, thick = near-black red
            # owner 20261212 after the 4x test: "too light, maybe make them darker" (was 118 - 70, 6 - 5, 6 - 4)
            r = 82 - 50 * depth
            g = 4 - 3 * depth
            b = 4 - 3 * depth
            row.append((int(r), int(max(0, g)), int(max(0, b)), int(round(min(1.0, a) * 255))))
        out.append(row)
    return out


# ---------------------------------------------------------------- DXT5 encoder (small, range-fit)
def to565(c):
    r, g, b = c
    return ((int(r) * 31 + 127) // 255) << 11 | ((int(g) * 63 + 127) // 255) << 5 | ((int(b) * 31 + 127) // 255)


def enc_color(px):
    """px: 16 (r,g,b,a). endpoints along the principal axis of the visible pixels."""
    vis = [p for p in px if p[3] > 8] or px
    mean = [sum(p[i] for p in vis) / len(vis) for i in range(3)]
    # principal axis by a few power iterations
    cov = [[sum((p[i] - mean[i]) * (p[j] - mean[j]) for p in vis) for j in range(3)] for i in range(3)]
    v = [1.0, 0.3, 0.2]
    for _ in range(8):
        v = [sum(cov[i][j] * v[j] for j in range(3)) for i in range(3)]
        n = math.sqrt(sum(x * x for x in v)) or 1.0
        v = [x / n for x in v]
    proj = [sum((p[i] - mean[i]) * v[i] for i in range(3)) for p in vis]
    lo, hi = min(proj), max(proj)
    c0 = [min(255, max(0, mean[i] + v[i] * hi)) for i in range(3)]
    c1 = [min(255, max(0, mean[i] + v[i] * lo)) for i in range(3)]
    e0, e1 = to565(c0), to565(c1)
    if e0 < e1:
        e0, e1 = e1, e0
    if e0 == e1:
        idx = 0
        return struct.pack('<HHI', e0, e1, idx)
    p0, p1 = dxt.c565(e0), dxt.c565(e1)
    pal = [p0, p1, tuple((2 * a + b) / 3 for a, b in zip(p0, p1)), tuple((a + 2 * b) / 3 for a, b in zip(p0, p1))]
    idx = 0
    for i, p in enumerate(px):
        best = min(range(4), key=lambda k: sum((p[j] - pal[k][j]) ** 2 for j in range(3)))
        idx |= best << (2 * i)
    return struct.pack('<HHI', e0, e1, idx)


def enc_alpha(px):
    al = [p[3] for p in px]
    a0, a1 = max(al), min(al)
    if a0 == a1:
        return bytes([a0, a1]) + b'\0' * 6
    pal = [a0, a1] + [((6 - i) * a0 + (1 + i) * a1) // 7 for i in range(6)]
    bits = 0
    for i, a in enumerate(al):
        best = min(range(8), key=lambda k: abs(a - pal[k]))
        bits |= best << (3 * i)
    return bytes([a0, a1]) + bits.to_bytes(6, 'little')


def encode_dxt5(img):
    h, w = len(img), len(img[0])
    out = bytearray()
    for by in range(h // 4):
        for bx in range(w // 4):
            px = [img[by * 4 + i // 4][bx * 4 + i % 4] for i in range(16)]
            out += enc_alpha(px) + enc_color(px)
    return bytes(out)


# ---------------------------------------------------------------- previews
def write_rgb_png(path, rows):
    h, w = len(rows), len(rows[0])
    raw = b''.join(b'\0' + bytes(v for p in r for v in p) for r in rows)

    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                           + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def checker_rows(img, scale):
    h, w = len(img), len(img[0])
    rows = []
    for y in range(h * scale):
        r = []
        for x in range(w * scale):
            cr, cg, cb, a = img[y // scale][x // scale]
            bg = 90 if ((x // 8) + (y // 8)) % 2 else 140
            r.append(tuple((v * a + bg * (255 - a)) // 255 for v in (cr, cg, cb)))
        rows.append(r)
    return rows


def wall_rows(img, scale, light=(200, 196, 190)):
    """alpha blend over a plaster-grey wall, texture * light tint (the game's vertex colour)"""
    h, w = len(img), len(img[0])
    rows = []
    for y in range(h * scale):
        r = []
        for x in range(w * scale):
            cr, cg, cb, a = img[y // scale][x // scale]
            n = int(18 * fbm(5, x * 0.08, y * 0.08, 3))
            wall = (128 + n, 124 + n, 118 + n)
            lit = [v * l // 255 for v, l in zip((cr, cg, cb), light)]
            r.append(tuple((lv * a + wv * (255 - a)) // 255 for lv, wv in zip(lit, wall)))
        rows.append(r)
    return rows


def main():
    seeds = [0xB100D0, 0xB100D1, 0xB100D2, 0xB100DB]   # % 4 = kinds 0..3
    tiles = [splatter(s) for s in seeds]
    row7 = [sum((tiles[t][y] for t in range(4)), []) for y in range(T)]   # 128 x 32

    write_rgb_png(os.path.join(HERE, 'blood_tiles_4x.png'), checker_rows(row7, 4))

    data = encode_dxt5(row7)
    assert len(data) == 4096, len(data)
    back, _ = dxt.decode(data, 0, 128, 32, 5)
    write_rgb_png(os.path.join(HERE, 'blood_on_wall_4x.png'), wall_rows(back, 4))

    # high-res row (4x): 4 tiles of 128 px = 512 x 128, DXT5 (64 KB) - the loader decodes it into its 512 x 1024 sheet
    hi = [splatter(sd, 4, 2) for sd in seeds]
    row7h = [sum((hi[t][y] for t in range(4)), []) for y in range(T * 4)]
    hdata = encode_dxt5(row7h)
    assert len(hdata) == 65536, len(hdata)
    hback, _ = dxt.decode(hdata, 0, 512, 128, 5)
    write_rgb_png(os.path.join(HERE, 'blood_on_wall_hires.png'), wall_rows(hback, 1))
    with open(os.path.join(HERE, 'blood_row7_hires_dxt5.inc'), 'w') as f:
        f.write('// The blood row at 4x: 4 splatters of 128x128 (512x128 DXT5), the same shapes as blood_row7_dxt5.inc.\n')
        f.write('// Generated by tools/blood/gen_blood.py (our own art, fixed seeds). 32 block rows x 128 blocks x 16 B.\n')
        f.write('static const unsigned char kBloodRow7HiDxt5[65536] = {\n')
        for i in range(0, 65536, 16):
            f.write('    ' + ', '.join('0x%02X' % v for v in hdata[i:i + 16]) + ',\n')
        f.write('};\n')
    with open(os.path.join(HERE, 'blood_row7_dxt5.inc'), 'w') as f:
        f.write('// Row 7 (y 224..255) of the 128x256 DXT5 "bulletholes" atlas: 4 blood splatters, 32x32 each.\n')
        f.write('// Generated by tools/blood/gen_blood.py (our own art, fixed seeds). 8 block rows x 32 blocks x 16 B.\n')
        f.write('static const unsigned char kBloodRow7Dxt5[4096] = {\n')
        for i in range(0, 4096, 16):
            f.write('    ' + ', '.join('0x%02X' % b for b in data[i:i + 16]) + ',\n')
        f.write('};\n')

    glob = sys.argv[1] if len(sys.argv) > 1 else None
    if glob and os.path.exists(glob):
        d = open(glob, 'rb').read()
        assert d[0x8C1C4:0x8C1CF] == b'bulletholes', 'bulletholes header not at 0x8C1C4'
        sheet = bytearray(d[0x8C200:0x8C200 + 32768])
        sheet[28672:32768] = data       # row 7 = the last 4096 bytes (DXT blocks are stored row-major, unswizzled)
        px, _ = dxt.decode(bytes(sheet), 0, 128, 256, 5)
        write_rgb_png(os.path.join(HERE, 'sheet_with_blood_2x.png'), checker_rows(px, 2))
    print('ok: 4 tiles, row 7 =', len(data), 'bytes DXT5')


if __name__ == '__main__':
    main()
