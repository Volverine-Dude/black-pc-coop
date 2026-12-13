"""Blood splatters v2 (owner 20261212 after -205: "more detailed and messier", higher resolution, 30 % bigger in game).

Our own art, fixed seeds, pure Python. Each splatter is built at full resolution from pieces stamped into a thickness
field (only over each piece's bounding box, so it stays fast):
  - the POOL: merged metaballs with a domain-warped (noise-pushed) edge, small gaps, clotted darker patches
  - STREAKS: tapered, wobbling lines thrown out of the pool, ending in a bead
  - TEARDROPS: drops with a tail pointing back to the pool (the way flying drops land)
  - DROPLETS: scattered, every size, stretched along their flight
  - MIST: hundreds of 1-3 px specks
Then thickness -> alpha and depth -> colour (dark red: thin ~82, thick ~32), a lighter thin rim, fine mottling.

Usage: python gen_blood2.py
Writes next to this script (copy the two .inc files to loader/src; blood2_row7_hires_dxt5.inc as
blood_row7_hires_dxt5.inc):
  blood2_tiles.png            the 4 tiles at full size on a checkerboard
  blood2_on_wall.png          after the DXT5 round trip, over a grey wall, lit as the game does
  blood2_row7_hires_dxt5.inc  kBloodRow7HiDxt5: 4 x 256 px = 1024 x 256 DXT5 (262144 bytes), for the loader's 8x sheet
  blood_row7_dxt5.inc         the same splatters box-filtered to 32 px (the game's own sheet, the fallback)
"""
import math, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_blood as g1      # noqa: E402  (noise, DXT5 encoder, PNG / preview helpers)
import dxt_decode as dxt    # noqa: E402

N = 256          # tile size
MARGIN = 14      # clear border (px): bilinear and mip filtering must not bleed into the neighbour tile
rnd, fbm, smoothstep = g1.rnd, g1.fbm, g1.smoothstep


class Field:
    def __init__(self):
        self.th = [0.0] * (N * N)     # thickness 0..1 (coverage)
        self.dp = [0.0] * (N * N)     # depth 0..1 (how much blood: colour)

    def put(self, i, t, d):
        if t > self.th[i]:
            self.th[i] = t
        if t * d > self.dp[i]:
            self.dp[i] = t * d

    def disc(self, cx, cy, r, depth, sx=1.0, ux=1.0, uy=0.0, soft=0.7):
        """a soft disc (an ellipse stretched sx times along (ux, uy))"""
        R = r * max(1.0, sx) + soft + 1
        x0, x1 = max(MARGIN, int(cx - R)), min(N - 1 - MARGIN, int(cx + R) + 1)
        y0, y1 = max(MARGIN, int(cy - R)), min(N - 1 - MARGIN, int(cy + R) + 1)
        for y in range(y0, y1 + 1):
            ey = y - cy
            for x in range(x0, x1 + 1):
                ex = x - cx
                a = (ex * ux + ey * uy) / sx
                b = -ex * uy + ey * ux
                d = math.sqrt(a * a + b * b)
                if d < r + soft:
                    t = 1.0 - smoothstep(r - soft, r + soft, d)
                    self.put(y * N + x, t, depth)


def splatter(seed):
    f = Field()
    kind = seed % 4
    c = (N - 1) / 2.0
    # 0 close impact (dense, short spray all round), 1 exit spray (cone right), 2 heavy splash, 3 mist (cone up-left)
    pool_r = [34, 24, 42, 18][kind]
    n_balls = [11, 8, 14, 6][kind]
    n_streaks = [16, 14, 9, 10][kind]
    streak_len = [42, 80, 36, 60][kind]
    n_tear = [10, 16, 8, 14][kind]
    n_drops = [70, 90, 50, 120][kind]
    n_mist = [260, 340, 180, 520][kind]
    cone_dir = [0.0, 0.1, 0.0, 3.7][kind]
    cone_half = [math.pi, 0.8, math.pi, 0.75][kind]
    back = [0, 30, 0, 26][kind]
    ox = c - math.cos(cone_dir) * back + (rnd(seed, 1) - 0.5) * 10
    oy = c - math.sin(cone_dir) * back + (rnd(seed, 2) - 0.5) * 10
    room = c - MARGIN - 2

    def cone_angle(i):
        if cone_half >= math.pi:
            return rnd(seed, i) * 2 * math.pi
        u = rnd(seed, i) * 2 - 1
        return cone_dir + cone_half * u * abs(u) ** 0.4

    # ---- the pool: metaballs, domain-warped edge, gaps, clots
    balls = [(ox, oy, pool_r * 0.6)]
    for i in range(n_balls):
        a = rnd(seed, 200 + i) * 2 * math.pi
        if cone_half < math.pi and rnd(seed, 220 + i) < 0.6:
            a = cone_angle(240 + i)
        dd = pool_r * (0.35 + 0.85 * rnd(seed, 260 + i))
        balls.append((ox + math.cos(a) * dd, oy + math.sin(a) * dd, pool_r * (0.16 + 0.34 * rnd(seed, 280 + i) ** 1.3)))
    R = pool_r * 2.8
    x0, x1 = max(MARGIN, int(ox - R)), min(N - 1 - MARGIN, int(ox + R))
    y0, y1 = max(MARGIN, int(oy - R)), min(N - 1 - MARGIN, int(oy + R))
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            # domain warp: the edge wanders, with fine teeth on top
            wx = x + (fbm(seed + 11, x * 0.03, y * 0.03, 3) - 0.5) * pool_r * 1.1 + (fbm(seed + 13, x * 0.09, y * 0.09, 2) - 0.5) * pool_r * 0.3 + (fbm(seed + 14, x * 0.25, y * 0.25, 2) - 0.5) * 4
            wy = y + (fbm(seed + 17, x * 0.03, y * 0.03, 3) - 0.5) * pool_r * 1.1 + (fbm(seed + 19, x * 0.09, y * 0.09, 2) - 0.5) * pool_r * 0.3 + (fbm(seed + 20, x * 0.25, y * 0.25, 2) - 0.5) * 4
            F = 0.0
            for (bx, by, br) in balls:
                d2 = (wx - bx) ** 2 + (wy - by) ** 2 + 1.0
                F += br * br / d2
            if F < 0.55:
                continue
            t = smoothstep(0.85, 1.05, F)
            # small gaps inside (wall texture showing through), only away from the very centre
            gap = fbm(seed + 23, x * 0.09, y * 0.09, 2)
            if gap > 0.74 and F < 1.5:   # only near the edge, small
                t *= 1.0 - smoothstep(0.74, 0.79, gap)
            depth = min(0.9, 0.30 + 0.32 * math.log(max(F, 1.0) + 1.0))
            f.put(y * N + x, t, depth)

    # ---- streaks: tapered, wobbling, ending in a bead
    for i in range(n_streaks):
        a = cone_angle(10 + i)
        ux, uy = math.cos(a), math.sin(a)
        start = pool_r * (0.4 + 0.4 * rnd(seed, 300 + i))
        ln = streak_len * (0.35 + 0.65 * rnd(seed, 30 + i) ** 0.6)
        w0 = 1.6 + 4.2 * rnd(seed, 50 + i) ** 1.6
        steps = int(ln / 1.2) + 1
        wob = 2.0 + 4.0 * rnd(seed, 320 + i)
        for s in range(steps):
            fr = s / max(1, steps - 1)
            along = start + ln * fr
            off = (fbm(seed + 400 + i, fr * 3.0, 0.5, 2) - 0.5) * wob * fr * 2
            px = ox + ux * along - uy * off
            py = oy + uy * along + ux * off
            if min(px, py, N - 1 - px, N - 1 - py) < MARGIN + 2:
                break
            f.disc(px, py, max(0.6, w0 * (1.0 - 0.85 * fr)), 0.75 - 0.35 * fr)
        else:
            f.disc(ox + ux * (start + ln + w0 * 0.6), oy + uy * (start + ln + w0 * 0.6), w0 * 0.75, 0.8)

    # ---- teardrops: a round head, a tail back toward the pool
    for i in range(n_tear):
        a = cone_angle(500 + i)
        ux, uy = math.cos(a), math.sin(a)
        dist = pool_r + 8 + rnd(seed, 520 + i) ** 0.8 * (room + back - pool_r - 14)
        hx, hy = ox + ux * dist, oy + uy * dist
        if min(hx, hy, N - 1 - hx, N - 1 - hy) < MARGIN + 6:
            continue
        hr = 1.8 + 4.0 * rnd(seed, 540 + i) ** 1.5
        f.disc(hx, hy, hr, 0.85, sx=1.25, ux=ux, uy=uy)
        tail = hr * (2.5 + 4.0 * rnd(seed, 560 + i))
        for k in range(1, int(tail / 1.0)):
            fr = k / tail
            f.disc(hx - ux * k, hy - uy * k, max(0.5, hr * (1.0 - fr) * 0.75), 0.7 - 0.3 * fr)

    # ---- droplets: every size, stretched along their flight, more near the pool
    for i in range(n_drops):
        a = cone_angle(600 + i)
        ux, uy = math.cos(a), math.sin(a)
        dist = pool_r * 0.8 + rnd(seed, 620 + i) ** 1.3 * (room + back - pool_r * 0.8)
        qx, qy = ox + ux * dist, oy + uy * dist
        if min(qx, qy, N - 1 - qx, N - 1 - qy) < MARGIN + 3:
            continue
        r = 0.7 + 4.2 * rnd(seed, 640 + i) ** 3 * max(0.25, 1.0 - dist / (room + back))
        sx = 1.0 + 1.8 * rnd(seed, 660 + i) * min(1.0, dist / room)
        f.disc(qx, qy, r, 0.55 + 0.35 * rnd(seed, 680 + i), sx=sx, ux=ux, uy=uy)
        if r > 2.2 and rnd(seed, 700 + i) < 0.5:   # a satellite droplet just beyond
            f.disc(qx + ux * r * 2.4, qy + uy * r * 2.4, r * 0.35, 0.5)

    # ---- mist: tiny specks
    for i in range(n_mist):
        a = cone_angle(1000 + i)
        dist = pool_r * 0.9 + rnd(seed, 1600 + i) ** 0.9 * (room + back - pool_r * 0.9)
        qx, qy = ox + math.cos(a) * dist, oy + math.sin(a) * dist
        if min(qx, qy, N - 1 - qx, N - 1 - qy) < MARGIN + 1:
            continue
        f.disc(qx, qy, 0.45 + 1.0 * rnd(seed, 2200 + i) ** 2, 0.4 + 0.3 * rnd(seed, 2800 + i), soft=0.55)

    # ---- colour
    out = []
    for y in range(N):
        row = []
        for x in range(N):
            i = y * N + x
            t = f.th[i]
            if t <= 0.004:
                row.append((0, 0, 0, 0))
                continue
            d = f.dp[i] / t if t > 0 else 0.0
            mott = fbm(seed + 31, x * 0.11, y * 0.11, 3)
            clot = fbm(seed + 37, x * 0.05, y * 0.05, 2)
            depth = min(1.0, d * (0.62 + 0.7 * mott) + (0.22 if clot > 0.6 and d > 0.5 else 0.0))
            rim = 1.0 - smoothstep(0.35, 0.9, t)            # the thin edge of each shape
            a = min(1.0, t * 1.08) * (0.80 + 0.17 * depth)
            r = 82 - 50 * depth + 18 * rim
            gg = 4 - 3 * depth + 3 * rim
            b = 4 - 3 * depth + 2 * rim
            row.append((int(max(0, min(255, r))), int(max(0, gg)), int(max(0, b)), int(round(max(0.0, min(1.0, a)) * 255))))
        out.append(row)
    return out


def box_down(img, k):
    """alpha-weighted k x k box filter"""
    h, w = len(img) // k, len(img[0]) // k
    out = []
    for y in range(h):
        row = []
        for x in range(w):
            sa = sr = sg = sb = 0
            for yy in range(y * k, y * k + k):
                for xx in range(x * k, x * k + k):
                    r, g, b, a = img[yy][xx]
                    sa += a; sr += r * a; sg += g * a; sb += b * a
            n = k * k
            row.append((sr // sa, sg // sa, sb // sa, sa // n) if sa else (0, 0, 0, 0))
        out.append(row)
    return out


def write_inc(path, name, data, comment):
    with open(path, 'w') as fh:
        fh.write(comment)
        fh.write('static const unsigned char %s[%d] = {\n' % (name, len(data)))
        for i in range(0, len(data), 16):
            fh.write('    ' + ', '.join('0x%02X' % v for v in data[i:i + 16]) + ',\n')
        fh.write('};\n')


def main():
    seeds = [0xB100D0, 0xB100D1, 0xB100D2, 0xB100DB]
    tiles = [splatter(s) for s in seeds]
    row = [sum((tiles[t][y] for t in range(4)), []) for y in range(N)]   # 1024 x 256
    g1.write_rgb_png(os.path.join(HERE, 'blood2_tiles.png'), g1.checker_rows(row, 1))
    data = g1.encode_dxt5(row)
    assert len(data) == 1024 * 256, len(data)
    back, _ = dxt.decode(data, 0, 1024, 256, 5)
    g1.write_rgb_png(os.path.join(HERE, 'blood2_on_wall.png'), g1.wall_rows(back, 1))
    write_inc(os.path.join(HERE, 'blood2_row7_hires_dxt5.inc'), 'kBloodRow7HiDxt5', data,
              '// The blood row at 8x: 4 splatters of 256x256 (1024x256 DXT5). Generated by tools/blood/gen_blood2.py\n'
              '// (our own art, fixed seeds): pool, streaks, teardrops, droplets, mist. 64 block rows x 256 blocks x 16 B.\n')
    small = box_down(row, 8)                                             # 128 x 32
    sdata = g1.encode_dxt5(small)
    assert len(sdata) == 4096
    write_inc(os.path.join(HERE, 'blood_row7_dxt5.inc'), 'kBloodRow7Dxt5', sdata,
              '// Row 7 (y 224..255) of the 128x256 DXT5 "bulletholes" atlas: the gen_blood2.py splatters box-filtered to 32x32.\n'
              '// Generated by tools/blood/gen_blood2.py (our own art, fixed seeds). 8 block rows x 32 blocks x 16 B.\n')
    print('ok: 4 tiles of', N, 'px; hi row', len(data), 'bytes, low row', len(sdata), 'bytes')


if __name__ == '__main__':
    main()
