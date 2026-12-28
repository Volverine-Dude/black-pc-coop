// owner: "is it possible to recreate the shadows instead using the original one with more defined edges", "the shadows layer also
// manage shadows indoors". The painted light maps hold what a tool cast long ago, 0.25 - 1.2 m a texel. The same light is cast
// again here, 8 or 16 x as fine: rays from each point of a surface to the level's sun and lamps, against the part's own triangles.
// What is cast only says where an edge runs; how bright each side is stays the painting's: around a point the painting is
// taken as a * light + b (a guided filter), and where that fits (r2) the fine light takes the blurred one's place. It stays
// between the darkest and the brightest texel there, so a wrong lamp or a missing wall leaves the painting's soft edge and
// nothing worse. Where no light explains it, a plain edge (one side dark, the other bright) is steepened; a small dim patch is
// not - steepening those made the black spots of the first version.
// Part files (levels\level_NN\Unit_MM.bin): meshes at 16 byte steps: 0x1000x01, light map, texture (offsets from the mesh),
// 0, then 48 bytes a strip: box max, 0, box min, 0, 6, index count, indices (offset), 0; then the corners (28 bytes: place,
// colour, texture place, light map place). Light maps: header 128 bytes (+12 format, +20 colours' offset, +56 size), swizzled P8.
#include "d3d/ppl_recast.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace recast {
namespace {

V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V operator*(V a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V norm(V a) { const float l = sqrtf(dot(a, a)); return l > 1e-12f ? a * (1 / l) : V{0, 1, 0}; }
float sat(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
float smooth(float a, float b, float x) { x = sat((x - a) / (b - a)); return x * x * (3 - 2 * x); }

bool read_file(const std::wstring &fn, std::vector<uint8_t> &d)
{
    HANDLE h = CreateFileW(fn.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const DWORD n = GetFileSize(h, nullptr);
    DWORD got = 0;
    bool ok = n != INVALID_FILE_SIZE && n >= 4096 && n < 64u << 20;
    if (ok) d.resize(n), ok = ReadFile(h, d.data(), n, &got, nullptr) && got == n;
    CloseHandle(h);
    return ok;
}

struct File {
    std::vector<uint8_t> d;
    uint32_t u(size_t o) const { uint32_t v; memcpy(&v, &d[o], 4); return v; }
    float f(size_t o) const { float v; memcpy(&v, &d[o], 4); return v; }
};

bool light_map(const File &F, size_t t, Map &m)
{
    if (t < 128 || t + 128 > F.d.size()) return false;
    const uint32_t fmt = F.u(t + 12), pal = F.u(t + 20) + 0x40, n = F.u(t + 56);
    if ((n != 128 && n != 256) || F.u(t + 60) != n || (fmt >> 8 & 0xFF) != 0x0B || (fmt >> 16 & 0xF) != 1) return false;
    if (pal > 0x100000 || t + 128 + n * n > F.d.size() || t + pal + 1024 > F.d.size()) return false;
    uint32_t mo[256];
    for (uint32_t i = 0; i < n; i++) { mo[i] = 0; for (int b = 0; b < 8; b++) mo[i] |= (i >> b & 1) << (2 * b); }
    m.w = m.h = (int)n, m.px.resize(n * n);
    for (uint32_t y = 0; y < n; y++) for (uint32_t x = 0; x < n; x++) m.px[y * n + x] = F.u(t + pal + 4 * F.d[t + 128 + (mo[x] | mo[y] << 1)]);
    m.key = key_of(m.px.data(), m.px.size());
    return true;
}

uint32_t mix(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint32_t r = 0;
    for (int s = 0; s < 32; s += 8) r |= (((a >> s & 255) + (b >> s & 255) + (c >> s & 255) + (d >> s & 255) + 2) >> 2) << s;
    return r;
}

// 4 x 4 texels to 16 bytes: the light (alpha) in 8 steps between the block's darkest and brightest - an edge needs no more -, the tint in 4
void pack(const uint32_t *px, int pitch, uint8_t *o)
{
    int a0 = 0, a1 = 255, lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            const uint32_t p = px[y * pitch + x];
            const int a = p >> 24;
            a0 = std::max(a0, a), a1 = std::min(a1, a);
            for (int e = 0; e < 3; e++) { const int v = p >> (8 * e) & 255; lo[e] = std::min(lo[e], v), hi[e] = std::max(hi[e], v); }
        }
    uint64_t ai = 0;
    uint32_t ci = 0;
    auto q565 = [](const int *v) { return (uint32_t)((v[2] * 31 + 127) / 255 << 11 | (v[1] * 63 + 127) / 255 << 5 | (v[0] * 31 + 127) / 255); };
    const uint32_t c0 = q565(hi), c1 = q565(lo);
    int d[3], e0[3], len = 0;
    for (int e = 0; e < 3; e++) {
        const int sh = e == 0 ? 0 : e == 1 ? 5 : 11, n = e == 1 ? 63 : 31, q0 = (c0 >> sh & n) * 255 / n, q1 = (c1 >> sh & n) * 255 / n;
        e0[e] = q0, d[e] = q1 - q0, len += d[e] * d[e];
    }
    for (int i = 0; i < 16; i++) {
        const uint32_t p = px[(i >> 2) * pitch + (i & 3)];
        if (a0 > a1) {
            const int s = ((a0 - (int)(p >> 24)) * 14 + (a0 - a1)) / (2 * (a0 - a1)); // 0: a0 .. 7: a1
            ai |= (uint64_t)(s == 0 ? 0 : s == 7 ? 1 : s + 1) << (3 * i);
        }
        if (len) {
            int t = 0;
            for (int e = 0; e < 3; e++) t += ((int)(p >> (8 * e) & 255) - e0[e]) * d[e];
            const int s = std::min(std::max((t * 6 + len) / (2 * len), 0), 3);
            ci |= (uint32_t)(s == 0 ? 0 : s == 3 ? 1 : s + 1) << (2 * i);
        }
    }
    o[0] = (uint8_t)a0, o[1] = (uint8_t)a1;
    for (int i = 0; i < 6; i++) o[2 + i] = (uint8_t)(ai >> (8 * i));
    o[8] = (uint8_t)c0, o[9] = (uint8_t)(c0 >> 8), o[10] = (uint8_t)c1, o[11] = (uint8_t)(c1 >> 8);
    memcpy(o + 12, &ci, 4);
}

} // namespace

void unpack(const uint8_t *q, int w, int h, std::vector<uint32_t> &px)
{
    px.resize((size_t)w * h);
    for (int by = 0; by < h; by += 4)
        for (int bx = 0; bx < w; bx += 4, q += 16) {
            uint64_t ai = 0;
            uint32_t ci, c0 = q[8] | q[9] << 8, c1 = q[10] | q[11] << 8;
            for (int i = 0; i < 6; i++) ai |= (uint64_t)q[2 + i] << (8 * i);
            memcpy(&ci, q + 12, 4);
            for (int i = 0; i < 16; i++) {
                const int s = ai >> (3 * i) & 7, t = ci >> (2 * i) & 3;
                uint32_t r = (uint32_t)(s == 0 ? q[0] : s == 1 ? q[1] : q[0] > q[1] ? (q[0] * (8 - s) + q[1] * (s - 1)) / 7 : s == 7 ? 255 : s == 6 ? 0 : (q[0] * (6 - s) + q[1] * (s - 1)) / 5) << 24;
                for (int e = 0; e < 3; e++) {
                    const int sh = e == 0 ? 0 : e == 1 ? 5 : 11, n = e == 1 ? 63 : 31, v0 = (c0 >> sh & n) * 255 / n, v1 = (c1 >> sh & n) * 255 / n;
                    r |= (uint32_t)(t == 0 ? v0 : t == 1 ? v1 : t == 2 ? (2 * v0 + v1) / 3 : (v0 + 2 * v1) / 3) << (8 * e);
                }
                px[(size_t)(by + (i >> 2)) * w + bx + (i & 3)] = r;
            }
        }
}

uint64_t key_of(const uint32_t *px, size_t n)
{
    uint64_t k = 0xCBF29CE484222325ull ^ n;
    for (size_t i = 0; i < n; i++) k = (k ^ px[i]) * 0x9E3779B97F4A7C15ull, k ^= k >> 32;
    return k;
}

void World::split(std::vector<V> &cen, std::vector<int> &ix, int k, int first, int n)
{
    V lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f}, cl = lo, ch = hi;
    auto grow = [](V &l, V &h, V p) {
        l = {std::min(l.x, p.x), std::min(l.y, p.y), std::min(l.z, p.z)};
        h = {std::max(h.x, p.x), std::max(h.y, p.y), std::max(h.z, p.z)};
    };
    for (int i = first; i < first + n; i++) {
        const Tri &t = tris[ix[i]];
        grow(lo, hi, t.a), grow(lo, hi, t.b), grow(lo, hi, t.c), grow(cl, ch, cen[ix[i]]);
    }
    nodes[k].lo = lo, nodes[k].hi = hi;
    if (n <= 4) { nodes[k].left = first, nodes[k].n = n; return; }
    const V d = ch - cl;
    const int ax = d.x > d.y ? (d.x > d.z ? 0 : 2) : (d.y > d.z ? 1 : 2);
    const int m = first + n / 2;
    std::nth_element(ix.begin() + first, ix.begin() + m, ix.begin() + first + n, [&](int a, int b) { return (&cen[a].x)[ax] < (&cen[b].x)[ax]; });
    const int l = (int)nodes.size();
    nodes.resize(l + 2);
    nodes[k].left = l, nodes[k].n = 0;
    split(cen, ix, l, first, m - first), split(cen, ix, l + 1, m, first + n - m);
}

bool World::load(const std::vector<std::wstring> &files)
{
    tris.clear(), nodes.clear(), maps.clear();
    for (size_t fi = 0; fi < files.size(); fi++) {
        File F;
        if (!read_file(files[fi], F.d)) { if (!fi) return false; continue; }
        const size_t N = F.d.size() & ~(size_t)15;
        std::unordered_map<size_t, int> known; // light map's offset -> maps, -1 none
        for (size_t h = 0; h + 64 <= N; h += 16) {
            if ((F.u(h) & 0xFFFFF0FFu) != 0x1000001u || F.u(h + 12) || F.u(h + 48) != 6) continue;
            int k = 0;
            for (; k < 64; k++) {
                const size_t j = h + 16 + 48 * k;
                if (j + 48 > N || F.u(j + 32) != 6 || F.u(j + 36) < 3 || F.u(j + 36) >= 30000 || F.u(j + 12) || F.u(j + 28) || F.u(j + 44)) break;
                if (!(F.f(j) >= F.f(j + 16) && F.f(j + 4) >= F.f(j + 20) && F.f(j + 8) >= F.f(j + 24))) break;
            }
            if (!k) continue;
            const size_t vb = h + 16 + 48 * k, i0 = h + 16 + (int32_t)F.u(h + 16 + 40) + 0; // (offsets count from their own record)
            if (i0 <= vb || i0 >= N) continue;
            const uint32_t nv = (uint32_t)((i0 - vb) / 28);
            if (nv < 3 || nv >= 40000) continue;
            const size_t lm = h + (int32_t)F.u(h + 4);
            int map = -1, w = 1;
            if (!fi) {
                auto e = known.emplace(lm, -1);
                if (e.second) {
                    Map m;
                    if (light_map(F, lm, m)) e.first->second = (int)maps.size(), maps.push_back(std::move(m));
                }
                map = e.first->second;
                if (map >= 0) w = maps[map].w;
            }
            auto place = [&](uint32_t v) { const size_t o = vb + v * 28; return V{F.f(o), F.f(o + 4), F.f(o + 8)}; };
            bool good = true;
            for (uint32_t v = 0; v < nv && good; v++) {
                const V p = place(v);
                good = fabsf(p.x) < 5000 && fabsf(p.y) < 5000 && fabsf(p.z) < 5000 && fabsf(F.f(vb + v * 28 + 20)) < 8 && fabsf(F.f(vb + v * 28 + 24)) < 8;
            }
            if (!good) continue;
            for (int q = 0; q < k; q++) {
                const size_t j = h + 16 + 48 * q, ib = j + (int32_t)F.u(j + 40);
                const uint32_t n = F.u(j + 36);
                if (ib <= vb || ib + n * 2 > N) continue;
                const uint16_t *ix = (const uint16_t *)&F.d[ib];
                for (uint32_t t = 0; t + 2 < n; t++) {
                    uint32_t a = ix[t], b = ix[t + 1], c = ix[t + 2];
                    if (a >= nv || b >= nv || c >= nv || a == b || b == c || a == c) continue;
                    if (t & 1) std::swap(b, c);
                    Tri T;
                    T.a = place(a), T.b = place(b), T.c = place(c), T.map = map;
                    const uint32_t v[3] = {a, b, c};
                    for (int e = 0; e < 3; e++) T.uv[e * 2] = F.f(vb + v[e] * 28 + 20) * w, T.uv[e * 2 + 1] = F.f(vb + v[e] * 28 + 24) * w;
                    tris.push_back(T);
                }
            }
        }
        if (!fi && maps.empty()) return false;
    }
    std::vector<V> cen(tris.size());
    std::vector<int> ix(tris.size());
    for (size_t i = 0; i < tris.size(); i++) cen[i] = (tris[i].a + tris[i].b + tris[i].c) * (1 / 3.0f), ix[i] = (int)i;
    nodes.reserve(tris.size()), nodes.resize(1);
    split(cen, ix, 0, 0, (int)ix.size());
    { // the triangles in the leaves' order
        std::vector<Tri> s(tris.size());
        for (size_t i = 0; i < ix.size(); i++) s[i] = tris[ix[i]];
        tris.swap(s);
    }
    for (size_t i = 0; i < tris.size(); i++) {
        const Tri &t = tris[i];
        if (t.map < 0) continue;
        // (a few tiny ones have broken places in the map, right across it - 290 texels for 10 cm: they cast, but have no light of their own)
        const float *u = t.uv, side = std::max({hypotf(u[2] - u[0], u[3] - u[1]), hypotf(u[4] - u[2], u[5] - u[3]), hypotf(u[0] - u[4], u[1] - u[5])});
        const float len = sqrtf(std::max({dot(t.b - t.a, t.b - t.a), dot(t.c - t.b, t.c - t.b), dot(t.a - t.c, t.a - t.c)}));
        if (side < 8 || side < 100 * len) maps[t.map].tris.push_back((int)i);
    }
    return true;
}

bool World::hit(V o, V d, float tmin, float tmax) const
{
    const V inv{1 / (fabsf(d.x) > 1e-9f ? d.x : 1e-9f), 1 / (fabsf(d.y) > 1e-9f ? d.y : 1e-9f), 1 / (fabsf(d.z) > 1e-9f ? d.z : 1e-9f)};
    int st[64], s = 0;
    st[s++] = 0;
    while (s) {
        const Node &n = nodes[st[--s]];
        float t0 = (n.lo.x - o.x) * inv.x, t1 = (n.hi.x - o.x) * inv.x, a = std::min(t0, t1), b = std::max(t0, t1);
        t0 = (n.lo.y - o.y) * inv.y, t1 = (n.hi.y - o.y) * inv.y, a = std::max(a, std::min(t0, t1)), b = std::min(b, std::max(t0, t1));
        t0 = (n.lo.z - o.z) * inv.z, t1 = (n.hi.z - o.z) * inv.z, a = std::max(a, std::min(t0, t1)), b = std::min(b, std::max(t0, t1));
        if (b < std::max(a, tmin) || a > tmax) continue;
        if (!n.n) { st[s++] = n.left, st[s++] = n.left + 1; continue; }
        for (int i = n.left; i < n.left + n.n; i++) {
            const Tri &t = tris[i];
            const V e1 = t.b - t.a, e2 = t.c - t.a, p = cross(d, e2);
            const float det = dot(e1, p);
            if (fabsf(det) < 1e-10f) continue;
            const float id = 1 / det;
            const V q = o - t.a;
            const float u = dot(q, p) * id;
            if (u < 0 || u > 1) continue;
            const V r = cross(q, e1);
            const float v = dot(d, r) * id;
            if (v < 0 || u + v > 1) continue;
            const float h = dot(e2, r) * id;
            if (h > tmin && h < tmax) return true;
        }
    }
    return false;
}

void World::make(size_t mi, const float sun[4], const float (*lamps)[4], int nlamps, int up, std::vector<uint8_t> &out, Stats *stats) const
{
    const Map &m = maps[mi];
    const int w = m.w, h = m.h, U = 4, W = w * U, H = h * U, S = up / U; // S x S finest texels in one that is cast
    const V L{sun[0], sun[1], sun[2]};
    auto wrap = [](int a, int n) { return ((a % n) + n) % n; };
    auto chan = [&](int k, int e) { return (float)(m.px[k] >> (8 * e) & 0xFF); }; // 0 blue, 1 green, 2 red, 3 alpha
    auto lit = [](const float c[4]) { return c[3] / 255 * (1 - (c[2] * .299f + c[1] * .587f + c[0] * .114f) / 255); };

    // the pieces: triangles that share a corner in the map
    std::unordered_map<uint64_t, int> corner;
    std::vector<int> par, piece(m.tris.size());
    auto root = [&](int a) { while (par[a] != a) a = par[a] = par[par[a]]; return a; };
    for (size_t k = 0; k < m.tris.size(); k++) {
        int c[3];
        for (int j = 0; j < 3; j++) {
            const float *u = tris[m.tris[k]].uv + j * 2;
            auto e = corner.emplace((uint64_t)(uint32_t)(int)lroundf(u[0] * 64) << 32 | (uint32_t)(int)lroundf(u[1] * 64), (int)par.size());
            if (e.second) par.push_back((int)par.size());
            c[j] = e.first->second;
        }
        par[root(c[1])] = root(c[0]), par[root(c[2])] = root(c[0]), piece[k] = c[0];
    }
    for (int &p : piece) p = root(p);

    // each fine texel's triangle: the one it lies in, or the nearest within 0.75 texel
    std::vector<int> tr(W * H, -1);
    std::vector<uint8_t> away(W * H, 255);
    for (size_t k = 0; k < m.tris.size(); k++) {
        const float *u = tris[m.tris[k]].uv, ar = (u[2] - u[0]) * (u[5] - u[1]) - (u[4] - u[0]) * (u[3] - u[1]), sg = ar < 0 ? -1.0f : 1.0f;
        if (fabsf(ar) < 1e-5f) continue;
        float ex[3], ey[3], ec[3];
        for (int j = 0; j < 3; j++) {
            const float *a = u + j * 2, *b = u + (j + 1) % 3 * 2, dx = b[0] - a[0], dy = b[1] - a[1], l = std::max(hypotf(dx, dy), 1e-6f);
            ex[j] = -dy / l * sg, ey[j] = dx / l * sg, ec[j] = -(ex[j] * a[0] + ey[j] * a[1]);
        }
        const int x0 = (int)floorf((std::min({u[0], u[2], u[4]}) - .75f) * U), x1 = (int)floorf((std::max({u[0], u[2], u[4]}) + .75f) * U);
        const int y0 = (int)floorf((std::min({u[1], u[3], u[5]}) - .75f) * U), y1 = (int)floorf((std::max({u[1], u[3], u[5]}) + .75f) * U);
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                const float X = (x + .5f) / U, Y = (y + .5f) / U;
                const float in = std::min({ex[0] * X + ey[0] * Y + ec[0], ex[1] * X + ey[1] * Y + ec[1], ex[2] * X + ey[2] * Y + ec[2]});
                if (in < -.75f) continue;
                const uint8_t d = in >= 0 ? 0 : (uint8_t)(1 - in * 250);
                const int q = wrap(y, H) * W + wrap(x, W);
                if (d < away[q]) away[q] = d, tr[q] = (int)k;
            }
    }
    std::vector<uint8_t>().swap(away);

    // the map's own texels: whose they are, their light
    std::vector<int> id(w * h, -1);
    std::vector<float> li(w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int best = -1, bn = 7, seen[16], cnt[16], ns = 0;
            for (int j = 0; j < U; j++)
                for (int i = 0; i < U; i++) {
                    const int t = tr[(y * U + j) * W + x * U + i];
                    if (t < 0) continue;
                    int s = 0;
                    while (s < ns && seen[s] != piece[t]) s++;
                    if (s == ns) seen[ns] = piece[t], cnt[ns++] = 0;
                    if (++cnt[s] > bn) bn = cnt[s], best = piece[t];
                }
            const int k = y * w + x;
            id[k] = best;
            const float c[4] = {chan(k, 0), chan(k, 1), chan(k, 2), chan(k, 3)};
            li[k] = lit(c);
        }

    // where an edge is near (3 texels, in the piece): only there is anything cast
    struct Fit { float lo[4], hi[4], a[4], l[4], b0, b1, g, step, ex, pp; }; // a, l: the painting per sun light and per lamp light; b0, b1: darkest and brightest light; g: how far the cast light is taken; step: a plain edge
    std::vector<int> fit(w * h, -1);
    std::vector<Fit> F;
    std::vector<uint8_t> need(w * h, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int k = y * w + x, p = id[k];
            if (p < 0) continue;
            Fit f = {};
            for (int e = 0; e < 4; e++) f.lo[e] = 255, f.hi[e] = 0;
            f.b0 = 1, f.b1 = 0;
            for (int j = -3; j <= 3; j++)
                for (int i = -3; i <= 3; i++) {
                    if (i * i + j * j > 9) continue;
                    const int q = wrap(y + j, h) * w + wrap(x + i, w);
                    if (id[q] != p) continue;
                    for (int e = 0; e < 4; e++) f.lo[e] = std::min(f.lo[e], chan(q, e)), f.hi[e] = std::max(f.hi[e], chan(q, e));
                    f.b0 = std::min(f.b0, li[q]), f.b1 = std::max(f.b1, li[q]);
                }
            if (f.b1 - f.b0 < .02f || f.b1 - f.b0 < .15f * f.b1) continue;
            fit[k] = (int)F.size(), F.push_back(f);
            for (int j = -6; j <= 6; j++)
                for (int i = -6; i <= 6; i++) { const int q = wrap(y + j, h) * w + wrap(x + i, w); if (id[q] == p) need[q] = 1; }
        }

    // the light cast: one ray a light and fine texel, 8 places where neighbours differ
    std::vector<float> vis(W * H, -1.0f), lam(W * H, 0.0f); // the sun's, the lamps'
    std::vector<std::vector<int>> near_(m.tris.size());
    std::vector<uint8_t> near_known(m.tris.size(), 0);
    uint32_t rays = 0;
    const float kReach = 10;
    auto cast = [&](int x, int y, float jx, float jy, float &os, float &ol) {
        const int k = tr[y * W + x];
        const Tri &t = tris[m.tris[k]];
        const float *u = t.uv;
        float X = (x + jx) / U, Y = (y + jy) / U;
        X += floorf((std::min({u[0], u[2], u[4]}) + std::max({u[0], u[2], u[4]})) / 2 / w - X / w + .5f) * w; // (the map repeats)
        Y += floorf((std::min({u[1], u[3], u[5]}) + std::max({u[1], u[3], u[5]})) / 2 / h - Y / h + .5f) * h;
        const float ar = (u[2] - u[0]) * (u[5] - u[1]) - (u[4] - u[0]) * (u[3] - u[1]);
        float b1 = std::max(((X - u[0]) * (u[5] - u[1]) - (u[4] - u[0]) * (Y - u[1])) / ar, 0.0f), b2 = std::max(((u[2] - u[0]) * (Y - u[1]) - (X - u[0]) * (u[3] - u[1])) / ar, 0.0f);
        if (b1 + b2 > 1) { const float s = 1 / (b1 + b2); b1 *= s, b2 *= s; }
        const V n = norm(cross(t.b - t.a, t.c - t.a)), P = t.a + (t.b - t.a) * b1 + (t.c - t.a) * b2, O = P + n * .03f;
        if (!near_known[k]) { // the lamps that can reach this triangle
            near_known[k] = 1;
            const V lo{std::min({t.a.x, t.b.x, t.c.x}), std::min({t.a.y, t.b.y, t.c.y}), std::min({t.a.z, t.b.z, t.c.z})};
            const V hi{std::max({t.a.x, t.b.x, t.c.x}), std::max({t.a.y, t.b.y, t.c.y}), std::max({t.a.z, t.b.z, t.c.z})};
            for (int i = 0; i < nlamps; i++) {
                const V q{lamps[i][0], lamps[i][1], lamps[i][2]};
                const V d{std::max({lo.x - q.x, 0.0f, q.x - hi.x}), std::max({lo.y - q.y, 0.0f, q.y - hi.y}), std::max({lo.z - q.z, 0.0f, q.z - hi.z})};
                if (dot(d, d) < kReach * kReach && dot(q - t.a, n) > 0) near_[k].push_back(i);
            }
        }
        float sum = 0, ss = 0;
        const float nl = dot(n, L);
        if (nl > .01f && sun[3] > 0) { rays++; if (!hit(O, L, .02f, 400)) ss = sun[3] * nl; }
        for (int i : near_[k]) {
            const V d = V{lamps[i][0], lamps[i][1], lamps[i][2]} - P;
            const float r2 = dot(d, d), r = sqrtf(r2), c = dot(d, n) / std::max(r, 1e-3f);
            if (r > kReach || c <= .01f) continue;
            const float v = lamps[i][3] * c / (r2 + .3f) * std::min(1.0f, (kReach - r) / 2);
            if (v < .004f) continue;
            rays++;
            if (!hit(O, d * (1 / r), .02f, r - .25f)) sum += v;
        }
        os = std::min(ss, 1.5f) / 1.5f, ol = std::min(sum, 1.5f) / 1.5f;
    };
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (tr[y * W + x] >= 0 && need[y / U * w + x / U]) cast(x, y, .5f, .5f, vis[y * W + x], lam[y * W + x]);
    std::vector<int> sub(W * H, -1); // a texel with an edge: where its S x S finest ones are in subs
    std::vector<uint16_t> subs;      // each one's sun, then each one's lamps (x 65535)
    const int SS = S * S;
    {
        std::vector<int> edge;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const int q = y * W + x;
                if (vis[q] < 0) continue;
                bool e = false;
                for (int j = -1; j <= 1 && !e; j++)
                    for (int i = -1; i <= 1 && !e; i++) {
                        const int p = wrap(y + j, H) * W + wrap(x + i, W);
                        e = vis[p] >= 0 && fabsf(vis[p] - vis[q]) + fabsf(lam[p] - lam[q]) > .012f && piece[tr[p]] == piece[tr[q]];
                    }
                if (e) edge.push_back(q);
            }
        // each finest texel from 4 rays; at 16 x one ray in its middle first, 4 where that differs from the next one's
        for (size_t i = 0; i < edge.size(); i++) sub[edge[i]] = (int)i * 2 * SS;
        subs.resize(edge.size() * 2 * SS);
        auto four = [&](int q, int c, float &a, float &b) {
            static const float kAt[4][2] = {{.125f, .375f}, {.625f, .125f}, {.875f, .625f}, {.375f, .875f}};
            a = b = 0;
            for (int k = 0; k < 4; k++) {
                float s, l;
                cast(q % W, q / W, (c % S + kAt[k][0]) / S, (c / S + kAt[k][1]) / S, s, l);
                a += s * .25f, b += l * .25f;
            }
        };
        std::vector<uint16_t> mid;
        if (S > 2) {
            mid.resize(edge.size() * 2 * SS);
            for (size_t i = 0; i < edge.size(); i++)
                for (int c = 0; c < SS; c++) {
                    float a, b;
                    cast(edge[i] % W, edge[i] / W, (c % S + .5f) / S, (c / S + .5f) / S, a, b);
                    mid[(i * 2) * SS + c] = (uint16_t)(a * 65535 + .5f), mid[(i * 2 + 1) * SS + c] = (uint16_t)(b * 65535 + .5f);
                }
        }
        for (size_t i = 0; i < edge.size(); i++) {
            const int q = edge[i], X = q % W * S, Y = q / W * S, at = sub[q];
            float s = 0, l = 0;
            for (int c = 0; c < SS; c++) {
                float a = 0, b = 0;
                bool more = S == 2;
                if (!more) {
                    a = mid[at + c] / 65535.0f, b = mid[at + SS + c] / 65535.0f;
                    static const int kBy[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                    for (int k = 0; k < 4 && !more; k++) {
                        const int x = wrap(X + c % S + kBy[k][0], W * S), y = wrap(Y + c / S + kBy[k][1], H * S), p = y / S * W + x / S, o = y % S * S + x % S;
                        if (vis[p] < 0 || piece[tr[p]] != piece[tr[q]] || (p != q && sub[p] < 0)) continue;
                        more = abs(mid[sub[p] + o] - mid[at + c]) + abs(mid[sub[p] + SS + o] - mid[at + SS + c]) > 786; // (.012)
                    }
                }
                if (more) four(q, c, a, b);
                s += a, l += b;
                subs[at + c] = (uint16_t)(a * 65535 + .5f), subs[at + SS + c] = (uint16_t)(b * 65535 + .5f);
            }
            vis[q] = s / SS, lam[q] = l / SS;
        }
    }

    // the same light at the painting's size, blurred a little as its tool did
    std::vector<float> vb(w * h, -1.0f), vs(w * h, -1.0f), lb(w * h, 0.0f), ls(w * h, 0.0f);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int k = y * w + x;
            if (id[k] < 0 || !need[k]) continue;
            float s = 0, l = 0;
            int n = 0;
            for (int j = 0; j < U; j++)
                for (int i = 0; i < U; i++) { const int q = (y * U + j) * W + x * U + i; if (tr[q] >= 0 && vis[q] >= 0 && piece[tr[q]] == id[k]) s += vis[q], l += lam[q], n++; }
            if (n) vb[k] = s / n, lb[k] = l / n;
        }
    float g1[5];
    for (int i = 0; i < 5; i++) g1[i] = expf(-(i - 2) * (i - 2) / (2 * .6f * .6f));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int k = y * w + x;
            if (vb[k] < 0) continue;
            float s = 0, sw = 0, l = 0;
            for (int j = -2; j <= 2; j++)
                for (int i = -2; i <= 2; i++) { const int q = wrap(y + j, h) * w + wrap(x + i, w); if (id[q] != id[k] || vb[q] < 0) continue; const float g = g1[i + 2] * g1[j + 2]; s += vb[q] * g, l += lb[q] * g, sw += g; }
            vs[k] = s / sw, ls[k] = l / sw;
        }

    // the painting around each texel against the cast light around it; and is it a plain edge
    std::vector<float> le(li); // the light, smooth along its edges: steepened as painted, the steps of a slanting edge became waves
    double st_g = 0, st_s = 0;
    // how much paint a unit of cast light is worth: one sun and one paint, so it is much the same all over a map (sun 600-700,
    // lamps 350-400 where it can be told). A surface a texel or two wide cannot tell: each stair found its own, 0 or 2500, and
    // a pole's shadow over them was black on one and missing on the next. So: first the map's own, then each place's, held to it
    // by as much as it cannot tell itself
    float typ[2] = {650, 380};
    std::vector<std::pair<float, float>> told[2];
    for (int pass = 0; pass < 2; pass++) {
    if (pass)
        for (int e = 0; e < 2; e++) { // the middle one by weight, with what is known of the others as if 200 places had said so
            auto &t = told[e];
            t.push_back({typ[e], 200.0f});
            std::sort(t.begin(), t.end());
            double all = 0, sum = 0;
            for (auto &q : t) all += q.second;
            for (auto &q : t) if ((sum += q.second) >= all / 2) { typ[e] = q.first; break; }
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int k = y * w + x, p = id[k];
            if (fit[k] < 0) continue;
            Fit &f = F[fit[k]];
            double sw = 0, sv = 0, svv = 0, sl = 0, sll = 0, svl = 0, sp[4] = {}, spv[4] = {}, spl[4] = {}, spp = 0, gx = 0, gy = 0;
            float big = 0;
            for (int j = -4; j <= 4; j++)
                for (int i = -4; i <= 4; i++) {
                    const int q = wrap(y + j, h) * w + wrap(x + i, w);
                    if (id[q] != p) continue;
                    const double g = expf(-(i * i + j * j) / (2 * 1.6f * 1.6f)), v = std::max(vs[q], 0.0f), l = ls[q];
                    sw += g, sv += g * v, svv += g * v * v, sl += g * l, sll += g * l * l, svl += g * v * l;
                    for (int e = 0; e < 4; e++) { const double c = chan(q, e); sp[e] += g * c, spv[e] += g * c * v, spl[e] += g * c * l; if (e == 3) spp += g * c * c; }
                    if (abs(i) <= 2 && abs(j) <= 2) {
                        const int qx = wrap(y + j, h) * w + wrap(x + i + 1, w), qy = wrap(y + j + 1, h) * w + wrap(x + i, w);
                        if (id[qx] == p) gx += g * (li[qx] - li[q]), big = std::max(big, fabsf(li[qx] - li[q]));
                        if (id[qy] == p) gy += g * (li[qy] - li[q]), big = std::max(big, fabsf(li[qy] - li[q]));
                    }
                }
            const double k1 = 2e-5, kh = pass ? 4e-4 : 0, vv = svv / sw - sv * sv / sw / sw, ll = sll / sw - sl * sl / sw / sw, vl = svl / sw - sv * sl / sw / sw, det = (vv + k1) * (ll + k1) - vl * vl;
            double held[2] = {1, 1};
            for (int e = 3; e >= 0; e--) {
                const double cv = spv[e] / sw - sp[e] * sv / sw / sw, cl = spl[e] / sw - sp[e] * sl / sw / sw;
                double a = (cv * (ll + k1) - cl * vl) / det, l = (cl * (vv + k1) - cv * vl) / det;
                if (e == 3) { // light only ever makes it brighter
                    if (a < 0) a = 0, l = std::max(cl / (ll + k1), 0.0);
                    else if (l < 0) l = 0, a = std::max(cv / (vv + k1), 0.0);
                    f.pp = (float)(spp / sw - sp[3] * sp[3] / sw / sw);
                    if (!pass) {
                        if (a * cv + l * cl > .5 * f.pp && f.pp > 1) {
                            if (vv > 9e-4 && a > 0) told[0].push_back({(float)a, 1.0f});
                            if (ll > 9e-4 && l > 0) told[1].push_back({(float)l, 1.0f});
                        }
                        break;
                    }
                    if (a > typ[0]) held[0] = (a * vv + typ[0] * kh) / (vv + kh) / a, a *= held[0];
                    if (l > typ[1]) held[1] = (l * ll + typ[1] * kh) / (ll + kh) / l, l *= held[1];
                    f.ex = (float)std::max(2 * (a * cv + l * cl) - a * a * vv - l * l * ll - 2 * a * l * vl, 0.0); // (what of the painting they explain)
                } else a *= held[0], l *= held[1];
                f.a[e] = f.a[3] > 0 || e == 3 ? (float)a : 0, f.l[e] = f.l[3] > 0 || e == 3 ? (float)l : 0;
            }
            if (!pass) continue;
            // a plain edge: along the slope one side is near the darkest, the other near the brightest. A dim patch or a line has the same on both
            const float gl = (float)sqrt(gx * gx + gy * gy), d = f.b1 - f.b0;
            if (gl > 1e-5f) {
                float s = li[k], t = 1;
                for (int d2 = -1; d2 <= 1; d2 += 2)
                    for (int r = 1; r <= 5; r++) {
                        const float X = x - (float)(gy / gl) * r * d2, Y = y + (float)(gx / gl) * r * d2, fx = X - floorf(X), fy = Y - floorf(Y);
                        float a = 0, b = 0;
                        for (int j = 0; j < 2; j++)
                            for (int i = 0; i < 2; i++) { const int q = wrap((int)floorf(Y) + j, h) * w + wrap((int)floorf(X) + i, w); const float m = (i ? fx : 1 - fx) * (j ? fy : 1 - fy); if (id[q] == p) a += m * li[q], b += m; }
                        if (b < .5f) break;
                        const float g = expf(-r * r / (2 * 2.5f * 2.5f));
                        s += g * a / b, t += g;
                    }
                le[k] = s / t;
                float side[2], room = 1; // (a fade that runs into the end of the surface is no edge)
                for (int s = 0; s < 2; s++) {
                    side[s] = li[k];
                    for (float r = 1; r <= 2.6f; r += .5f) {
                        const int q = wrap(y + (int)lroundf((float)(gy / gl) * (s ? r : -r)), h) * w + wrap(x + (int)lroundf((float)(gx / gl) * (s ? r : -r)), w);
                        if (id[q] != p) { room = std::min(room, sat(r - 1.25f)); break; }
                        side[s] = li[q];
                    }
                }
                f.step = room * smooth(.6f, .85f, (side[1] - side[0]) / d) * sat((d / std::max(f.b1, .03f) - .2f) / .3f) * sat(d / .02f - 1) * sat((big / d - .35f) / .15f);
            }
        }
    }
    // how far the cast light is taken: the share of the painting's variation it explains, over the surface around (texel by
    // texel it went to and fro along one edge: blotches)
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int k = y * w + x;
            if (fit[k] < 0) continue;
            double ex = 0, pp = 0, wt = 0;
            for (int j = -6; j <= 6; j++)
                for (int i = -6; i <= 6; i++) {
                    const int q = wrap(y + j, h) * w + wrap(x + i, w);
                    if (id[q] != id[k] || fit[q] < 0) continue;
                    const Fit &o = F[fit[q]];
                    const double g = expf(-(i * i + j * j) / (2 * 3.0f * 3.0f));
                    ex += g * o.ex, pp += g * o.pp, wt += g;
                }
            Fit &f = F[fit[k]];
            f.g = smooth(.25f, .5f, (float)(ex / std::max(pp, 1e-3))) * smooth(1.0f, 3.0f, (float)sqrt(ex / wt));
            st_g += f.g, st_s += f.step * (1 - f.g);
        }
    if (stats) stats->rays = rays, stats->cast = F.empty() ? 0 : (float)(st_g / F.size()), stats->steep = F.empty() ? 0 : (float)(st_s / F.size());

    if (stats && stats->vis) { *stats->vis = vis; for (int q = 0; q < W * H; q++) (*stats->vis)[q] += lam[q]; }
    if (stats && stats->g) stats->g->assign((size_t)W * H, 0.0f);
    // four rows at a time: made, packed, and halved for the next level
    const int K = up, W8 = w * K, H8 = h * K, nl = levels(up);
    size_t bytes = 0;
    for (int l = 0; l < nl; l++) bytes += (size_t)(W8 >> l) * (H8 >> l);
    out.resize(bytes);
    std::vector<uint32_t> rows((size_t)W8 * 4), half((size_t)(W8 / 2) * (H8 / 2));
    auto bs = [](float x) { x = fabsf(x); const float y = std::max(2 - x, 0.0f), o = std::max(1 - x, 0.0f); return (y * y * y - 4 * o * o * o) / 6; };
    float wx[16][2], wc[16][4];
    for (int i = 0; i < K; i++) { // (a fine texel's place between the map's texels is one of K)
        const float c = (i + .5f) / K - .5f, f = c - floorf(c);
        wx[i][0] = 1 - f, wx[i][1] = f;
        for (int t = 0; t < 4; t++) wc[i][t] = bs(t - 1 - f);
    }
    auto texel = [&](int x, int y, float r[4]) {
            const int o = y / S * W + x / S, by = y / K - (y % K * 2 + 1 < K), bx = x / K - (x % K * 2 + 1 < K), p = tr[o] >= 0 ? piece[tr[o]] : -1;
            const float *fx = wx[x % K], *fy = wx[y % K];
            float pl[4] = {}, c[4] = {}, cw = 0;
            Fit f = {};
            float fw = 0, vl = 0, vw = 0, ll = 0;
            for (int j = 0; j < 2; j++)
                for (int i = 0; i < 2; i++) {
                    const int k = wrap(by + j, h) * w + wrap(bx + i, w);
                    const float g = fx[i] * fy[j];
                    for (int e = 0; e < 4; e++) pl[e] += chan(k, e) * g;
                    if (p < 0 || id[k] != p) continue;
                    cw += g;
                    for (int e = 0; e < 4; e++) c[e] += chan(k, e) * g;
                    if (vs[k] >= 0) vl += vs[k] * g, ll += ls[k] * g, vw += g;
                    if (fit[k] < 0) continue;
                    const Fit &q = F[fit[k]];
                    fw += g, f.b0 += q.b0 * g, f.b1 += q.b1 * g, f.g += q.g * g, f.step += q.step * g;
                    for (int e = 0; e < 4; e++) f.lo[e] += q.lo[e] * g, f.hi[e] += q.hi[e] * g, f.a[e] += q.a[e] * g, f.l[e] += q.l[e] * g;
                }
            auto put = [&](const float v[4]) { for (int e = 0; e < 4; e++) r[e] = v[e]; };
            if (p < 0) return put(pl);
            float sv = 0, sw = 0, sc[4] = {};
            if (fw > 0 || cw < .05f) {
                for (int j = 0; j < 4; j++)
                    for (int i = 0; i < 4; i++) {
                        const int k = wrap(by + j - 1, h) * w + wrap(bx + i - 1, w);
                        if (id[k] != p) continue;
                        const float g = wc[x % K][i] * wc[y % K][j] + 1e-6f;
                        sw += g, sv += le[k] * g;
                        for (int e = 0; e < 4; e++) sc[e] += chan(k, e) * g;
                    }
                if (sw <= 0) return put(pl); // (a sliver with no texel of its own)
            }
            if (cw >= .05f) for (int e = 0; e < 4; e++) c[e] /= cw;
            else for (int e = 0; e < 4; e++) c[e] = sc[e] / sw;
            if (fw <= .05f) return put(c);
            const float n = 1 / fw, v = lit(c), md = sv / sw, d = std::max((f.b1 - f.b0) * n, .002f), lo = f.b0 * n;
            float u = sat(((md - lo) / d - .5f) * 4 + .5f);
            u = .5f * (u + u * u * (3 - 2 * u));
            const float s = f.step, g = vw > .05f && vis[o] >= 0 ? f.g : 0.0f; // (weighted with cw's share: an edge fades out where the piece has none)
            if (stats && stats->g) (*stats->g)[o] = g;
            const float a1 = c[3] * std::max(v + (lo + u * d - v) * s, 0.0f) / std::max(v, .002f);
            float sv8 = vis[o], lv8 = lam[o];
            if (sub[o] >= 0) { // an edge: the sun's as it is, the lamps' smooth over 1 texel (indoors, seen flat along a ceiling, the steps show as a comb)
                float s = 0, t = 0;
                sv8 = subs[sub[o] + y % S * S + x % S] / 65535.0f;
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        const int X = wrap(x + i, W8), Y = wrap(y + j, H8), q = Y / S * W + X / S;
                        if (vis[q] < 0 || piece[tr[q]] != p) continue;
                        const float m = (float)((2 - abs(i)) * (2 - abs(j)));
                        s += m * (sub[q] >= 0 ? subs[sub[q] + SS + Y % S * S + X % S] / 65535.0f : lam[q]), t += m;
                    }
                lv8 = s / t;
            }
            for (int e = 0; e < 4; e++) {
                float q = g > 0 ? c[e] + f.a[e] * n * (sv8 - vl / vw) + f.l[e] * n * (lv8 - ll / vw) : c[e];
                q = std::min(std::max(q, std::min(f.lo[e] * n, c[e])), std::max(f.hi[e] * n, c[e]));
                r[e] = e == 3 ? a1 + (q - a1) * g : c[e] + (q - c[e]) * g;
            }
            r[3] = std::min(std::max(r[3], std::min(f.lo[3] * n, c[3])), std::max(f.hi[3] * n, c[3]));
            // and the light itself: every channel within what is painted around, together they could still be darker than all of it
            const float lr = lit(r), least = std::min(lo, v), most = std::max(f.b1 * n, v);
            if (lr < least || lr > most) r[3] = std::min(r[3] * (lr < least ? least : most) / std::max(lr, .002f), 255.0f);
    };
    auto keep = [&](int x, int y, const float v[4]) {
        uint32_t r = 0;
        for (int e = 0; e < 4; e++) r |= (uint32_t)std::min(std::max(v[e] + .5f, 0.0f), 255.0f) << (8 * e);
        rows[(size_t)(y & 3) * W8 + x] = r;
    };
    for (int y = 0; y < H8; y++) {
        if (S == 4) { // one that was cast is one block of 4 x 4: with no edge in it, its corners say the rest
            if (!(y & 3))
                for (int x = 0; x < W8; x += 4) {
                    float v[4][4], r[4];
                    if (sub[y / 4 * W + x / 4] >= 0) {
                        for (int k = 0; k < 16; k++) texel(x + (k & 3), y + (k >> 2), r), keep(x + (k & 3), y + (k >> 2), r);
                        continue;
                    }
                    for (int k = 0; k < 4; k++) texel(x + (k & 1) * 3, y + (k >> 1) * 3, v[k]);
                    for (int k = 0; k < 16; k++) {
                        const float a = (k & 3) / 3.0f, b = (k >> 2) / 3.0f;
                        for (int e = 0; e < 4; e++) r[e] = (v[0][e] * (1 - a) + v[1][e] * a) * (1 - b) + (v[2][e] * (1 - a) + v[3][e] * a) * b;
                        keep(x + (k & 3), y + (k >> 2), r);
                    }
                }
        } else
            for (int x = 0; x < W8; x++) { float r[4]; texel(x, y, r), keep(x, y, r); }
        if (y & 1)
            for (int x = 0; x < W8; x += 2) {
                const uint32_t *b = &rows[(size_t)(y & 3) * W8 + x], *a = b - W8;
                half[(size_t)(y / 2) * (W8 / 2) + x / 2] = mix(a[0], a[1], b[0], b[1]);
            }
        if ((y & 3) == 3)
            for (int x = 0; x < W8; x += 4) pack(&rows[x], W8, &out[(size_t)(y / 4 * (W8 / 4) + x / 4) * 16]);
    }
    size_t at = (size_t)W8 * H8;
    for (int l = 1, a = W8 / 2, b = H8 / 2; l < nl; l++, a /= 2, b /= 2) {
        if (l > 1)
            for (int y = 0; y < b; y++)
                for (int x = 0; x < a; x++) { const uint32_t *q = &half[(size_t)y * 2 * (a * 2) + x * 2]; half[(size_t)y * a + x] = mix(q[0], q[1], q[a * 2], q[a * 2 + 1]); }
        for (int y = 0; y < b; y += 4)
            for (int x = 0; x < a; x += 4, at += 16) pack(&half[(size_t)y * a + x], a, &out[at]);
    }
}

} // namespace recast
