// The level's painted light, sharpened (owner: "can we also make all baked shadow ... 3x more sharp"). The light maps are
// small (128 or 256 texels square, ~20 to an area, P8, one level), so a shadow's edge in them is a metre of blur. Each is
// made again once, 4 x as fine, on the GPU: where the texels around a point (2.5 of them) hold an edge, the smooth value
// between its two sides is steepened. An even slope (a lamp's pool) is no edge - no step between two neighbours is a third
// of the change around it - and stays as it was (steepened, it got rings). The result lies between the darkest and the brightest texel there: nothing is darker or
// brighter than it was painted. No sun direction is needed, so it works in every mission, indoors too.
// The maps are packed with hundreds of pieces edge to edge: each is sharpened from its own texels only. Which texels are a
// piece's comes from the triangles drawn with the map (their second coordinates), joined where they share a corner; a texel
// no triangle has used yet stays plain. New triangles, new contents or a lost device: the map is made again.
// LIGHTING LOW and up. BLACK_PPL_SHARPBAKE=0 off; =<steepness> (default 4). BLACK_PPL_SHARPBAKE_LOG=1: each map made.
#include "d3d/ppl.h"

#include "common.h"
#include "d3d/draw.h"
#include "d3d/host.h"
#include "d3d/nv2a_vsh.h"
#include "d3d/shader_cache.h"
#include "d3d/state.h"
#include "d3d/vshader.h"
#include "d3d/xd3d.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xd3d {

namespace {

const int kUp = 4, kLevels = 3; // 4 x as fine; levels down to the map's own size (further away it is the game's map)

struct Bake {
    int w = 0, h = 0;
    std::vector<uint32_t> node;   // per texel: corner node + 1 (its piece, through parent); kWeak: only touched, not covered
    std::vector<uint32_t> parent; // union-find over the corners
    std::unordered_map<uint64_t, uint32_t> corner; // a corner's place (1/64 texel) -> node
    std::unordered_set<uint64_t> meshes;
    IDirect3DTexture9 *id = nullptr, *dst = nullptr;
    bool dirty = false, bad = false;
    uint32_t made = 0, since = 0; // since: the frame its first new triangle came in
};
const uint32_t kWeak = 0x80000000u;

std::unordered_map<IDirect3DBaseTexture9 *, Bake> g_bk;
std::mutex g_lost_m;
std::vector<IDirect3DBaseTexture9 *> g_lost; // textures released or filled again since (any thread)
std::atomic<bool> g_lost_any{false};
std::unordered_set<uint64_t> g_seen; // meshes learned with their texture: a draw seen before stops here
IDirect3DPixelShader9 *g_ps;
bool g_failed;
int g_dirty;

float steep()
{
    static const float k = getenv("BLACK_PPL_SHARPBAKE") ? (float)atof(getenv("BLACK_PPL_SHARPBAKE")) : 4.0f;
    return k;
}
bool log_on() { static const bool on = getenv("BLACK_PPL_SHARPBAKE_LOG") != nullptr; return on; }

uint32_t root(Bake &b, uint32_t n)
{
    while (b.parent[n] != n) n = b.parent[n] = b.parent[b.parent[n]];
    return n;
}

void drop(Bake &b)
{
    if (b.dst) b.dst->Release(), stage1_forget(); // (a new texture may get its address)
    if (b.id) b.id->Release();
    b.dst = b.id = nullptr;
    if (b.dirty) g_dirty--;
    b.dirty = false;
}

void take_lost()
{
    if (!g_lost_any.load(std::memory_order_acquire)) return;
    std::vector<IDirect3DBaseTexture9 *> l;
    {
        std::lock_guard<std::mutex> k(g_lost_m);
        l.swap(g_lost);
        g_lost_any = false;
    }
    for (IDirect3DBaseTexture9 *t : l) {
        auto it = g_bk.find(t);
        if (it != g_bk.end()) drop(it->second), g_bk.erase(it), g_seen.clear();
    }
}

// where the vertex program takes the second texture coordinates from: element index and components, or -1
int uv_source(const VertexShader *vs, int swz[2])
{
    static std::unordered_map<const VertexShader *, std::array<int, 4>> known; // element, u, v, the program's sum
    uint32_t sum = vs->program_insts;
    for (uint32_t i = 0; i < vs->program_insts * 4; i++) sum = sum * 31 + vs->program[i];
    auto it = known.find(vs);
    if (it != known.end() && it->second[3] == (int)sum) {
        swz[0] = it->second[1], swz[1] = it->second[2];
        return it->second[0];
    }
    std::array<int, 4> r = {-1, 0, 1, (int)sum};
    for (uint32_t i = 0; i < vs->program_insts; i++) {
        VshInst in;
        vsh_decode(vs->program + i * 4, in);
        if (!in.out_orb || in.out_address != VSH_OT0 + 1 || !in.out_o_mask) {
            if (in.final) break;
            continue;
        }
        const bool ilu = in.out_mux != 0;
        const VshSrc &s = ilu ? in.c : in.a;
        r[0] = -1;
        if ((ilu ? in.ilu == ILU_MOV : in.mac == MAC_MOV) && s.mux == MUX_V && !s.neg)
            for (uint32_t e = 0; e < vs->num_elements; e++)
                if (vs->elements[e].reg == in.v) r[0] = (int)e, r[1] = s.swz[0], r[2] = s.swz[1];
        if (in.final) break;
    }
    known[vs] = r;
    if (log_on() && known.size() <= 40) logf("[sharpbake] vertex shader %p (%u instructions): light map place from element %d, components %d %d", (const void *)vs, vs->program_insts, r[0], r[1], r[2]);
    swz[0] = r[1], swz[1] = r[2];
    return r[0];
}

// LP: loop, or unroll for Wine's compiler (it has no loops; the Windows one runs out of registers unrolled)
const char *kPS =
    "sampler2D S : register(s0); sampler2D I : register(s1);\n"
    "float4 Z : register(c0); float4 K : register(c1);\n"
    "float idof(float4 t) { return floor(t.b * 255 + 0.5) + floor(t.g * 255 + 0.5) * 256; }\n"
    "float lit(float4 t) { return t.a * (1 - dot(t.rgb, float3(0.299, 0.587, 0.114))); }\n"
    "float bs(float x) { x = abs(x); float y = max(2 - x, 0); float o = saturate(1 - x); return (y * y * y - 4 * o * o * o) / 6; }\n"
    "float4 main(float2 uv : TEXCOORD0) : COLOR {\n"
    "  float2 q = uv * Z.xy - 0.5, b = floor(q), f = q - b;\n"
    "  float me = idof(tex2Dlod(I, float4((floor(uv * Z.xy) + 0.5) * Z.zw, 0, 0)));\n"
    "  float4 pl = 0, C = 0, D = 0; float cw = 0, dw = 0, sv = 0;\n"
    "  [LP] for (int j = 0; j < 6; j++) { [LP] for (int i = 0; i < 6; i++) {\n"
    "    float2 o = float2(i, j) - 2, e = o - f; float4 p = float4((b + o + 0.5) * Z.zw, 0, 0);\n"
    "    float4 t = tex2Dlod(S, p), n = tex2Dlod(I, p);\n"
    "    float wb = saturate(1 - abs(e.x)) * saturate(1 - abs(e.y)), wc = bs(e.x) * bs(e.y), m = (abs(idof(n) - me) < 0.5) * (n.r > 0.5);\n"
    "    pl += t * wb; C += t * (wb * m); cw += wb * m; D += t * (wc * m); dw += wc * m; sv += lit(t) * (wc * m);\n"
    "  } }\n"
    "  if (me < 0.5 || dw < 0.0005) return pl;\n"
    "  sv /= dw; float4 c = cw > 0.05 ? C / max(cw, 0.05) : D / dw; float v = lit(c), md = 0.5 * (v + sv), lo = md, hi = md, big = 0;\n"
    "  [LP] for (int l = 0; l < 6; l++) { [LP] for (int k = 0; k < 6; k++) {\n"
    "    float2 o = float2(k, l) - 2, e = o - f; float4 p = float4((b + o + 0.5) * Z.zw, 0, 0);\n"
    "    float4 n = tex2Dlod(I, p); float m = (abs(idof(n) - me) < 0.5) * (n.r > 0.5), s = lit(tex2Dlod(S, p)), x = (s - md) * saturate(3 - length(e)) * m;\n"
    "    float4 px = p + float4(Z.z, 0, 0, 0), py = p + float4(0, Z.w, 0, 0), nx = tex2Dlod(I, px), ny = tex2Dlod(I, py);\n" // the greatest step between two neighbours
    "    float dx = abs(lit(tex2Dlod(S, px)) - s) * (abs(idof(nx) - me) < 0.5) * (nx.r > 0.5) * saturate(3 - length(e + float2(0.5, 0)));\n"
    "    float dy = abs(lit(tex2Dlod(S, py)) - s) * (abs(idof(ny) - me) < 0.5) * (ny.r > 0.5) * saturate(3 - length(e + float2(0, 0.5)));\n"
    "    big = max(big, max(dx, dy) * m);\n"
    "    lo = min(lo, md + x); hi = max(hi, md + x);\n"
    "  } }\n"
    "  float st = hi - lo, ds = max(st, 0.002), u = saturate(((md - lo) / ds - 0.5) * K.x + 0.5); u = lerp(u, u * u * (3 - 2 * u), 0.5);\n"
    "  float g = saturate((st / max(hi, 0.03) - K.y) * K.z) * saturate(st / K.w - 1) * saturate((big / ds - 0.35) / 0.15);\n"
    "  c.a = saturate(c.a * max(lerp(v, lo + u * st, g), 0) / max(v, 0.002));\n"
    "  return c;\n"
    "}\n";

// tests, BLACK_PPL_SHARPBAKE_DUMP=<folder>: a made map, its source and its pieces (the BAKELOG files' layout: format, w, h, pitch, rows, data)
void dump_one(const char *dir, const char *kind, int k, UINT w, UINT h, const D3DLOCKED_RECT &lr)
{
    char fn[400];
    snprintf(fn, sizeof fn, "%s/%03d_%s.bin", dir, k, kind);
    if (FILE *f = fopen(fn, "wb")) {
        const uint32_t hd[5] = {(uint32_t)D3DFMT_A8R8G8B8, w, h, (uint32_t)lr.Pitch, h};
        fwrite(hd, 4, 5, f), fwrite(lr.pBits, lr.Pitch, h, f), fclose(f);
    }
}
void dump(IDirect3DDevice9 *d, IDirect3DBaseTexture9 *src, Bake &b, IDirect3DSurface9 *made)
{
    static const char *dir = getenv("BLACK_PPL_SHARPBAKE_DUMP");
    static std::unordered_map<IDirect3DBaseTexture9 *, int> num;
    if (!dir) return;
    const int k = num.emplace(src, (int)num.size()).first->second;
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(((IDirect3DTexture9 *)src)->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) dump_one(dir, "src", k, b.w, b.h, lr), ((IDirect3DTexture9 *)src)->UnlockRect(0);
    if (SUCCEEDED(b.id->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) dump_one(dir, "id", k, b.w, b.h, lr), b.id->UnlockRect(0);
    IDirect3DSurface9 *sys = nullptr;
    if (SUCCEEDED(d->CreateOffscreenPlainSurface(b.w * kUp, b.h * kUp, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr))) {
        if (SUCCEEDED(d->GetRenderTargetData(made, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) dump_one(dir, "made", k, b.w * kUp, b.h * kUp, lr), sys->UnlockRect();
        sys->Release();
    }
}

// The id texture: g, b the piece's number, r 1 where the texel is wholly the piece's
bool write_ids(IDirect3DDevice9 *d, Bake &b)
{
    if (!b.id && FAILED(d->CreateTexture(b.w, b.h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &b.id, nullptr))) { b.id = nullptr; return false; }
    D3DLOCKED_RECT lr;
    if (FAILED(b.id->LockRect(0, &lr, nullptr, 0))) return false;
    static std::vector<uint32_t> num; // the root's piece number
    num.assign(b.parent.size(), 0);
    uint32_t pieces = 0;
    for (int y = 0; y < b.h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)lr.pBits + y * lr.Pitch);
        for (int x = 0; x < b.w; x++) {
            const uint32_t n = b.node[y * b.w + x];
            if (!n) { row[x] = 0; continue; }
            uint32_t &k = num[root(b, (n & ~kWeak) - 1)];
            if (!k) k = ++pieces;
            row[x] = 0xFF000000u | (n & kWeak ? 0u : 0xFF0000u) | (k & 0xFFFF);
        }
    }
    b.id->UnlockRect(0);
    if (log_on()) logf("[sharpbake] %dx%d: %u pieces from %u meshes", b.w, b.h, pieces, (unsigned)b.meshes.size());
    return true;
}

} // namespace

bool ppl_bake_on() { return steep() > 0.0f && ppl_level() > 0 && !g_failed; }

void ppl_bake_lost(IDirect3DBaseTexture9 *t)
{
    std::lock_guard<std::mutex> k(g_lost_m);
    g_lost.push_back(t);
    g_lost_any.store(true, std::memory_order_release);
}

// the sharpened map to bind in t's place, or null
IDirect3DBaseTexture9 *ppl_baked(IDirect3DBaseTexture9 *t)
{
    if (!t || !ppl_bake_on()) return nullptr;
    static const int blink = getenv("BLACK_PPL_SHARPBAKE_BLINK") ? atoi(getenv("BLACK_PPL_SHARPBAKE_BLINK")) : 0; // tests: on and off every so many frames
    if (blink > 0 && (g_frame_count.load() / blink & 1)) return nullptr;
    take_lost();
    auto it = g_bk.find(t);
    if (it == g_bk.end() || !it->second.made) return nullptr;
    return it->second.dst;
}

static uint64_t seen_key(uint64_t mesh)
{
    return (mesh * 1000003ull ^ (uint64_t)(uintptr_t)g_st.textures[1]) * 1000003ull ^ g_st.textures[1]->Data;
}

// this draw's corners are needed (the first time a mesh comes with a light map): it takes the converted path once. Asking
// the geometry cache for its copy on every draw cost LOW 0.6 ms a frame
bool ppl_bake_wants(const VertexShader *vs, uint32_t prim, uint64_t mesh)
{
    if (!ppl_bake_on() || !vs || !vs->program || (prim != 5 && prim != 6) || !g_st.textures[1]) return false;
    take_lost();
    if (g_seen.count(seen_key(mesh))) return false;
    int sw[2];
    return uv_source(vs, sw) >= 0;
}

// a draw with a light map on its second stage: its triangles' places in the map, once a mesh
void ppl_bake_learn(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base, uint64_t mesh)
{
    if (!ppl_bake_on() || !vs || !vs->program || !conv || !idx || n < 3 || count < 3 || (prim != 5 && prim != 6) || !g_st.textures[1]) return;
    int sw[2];
    const int ue = uv_source(vs, sw);
    if (ue < 0) return;
    take_lost();
    const uint64_t key = seen_key(mesh);
    if (g_seen.count(key)) return;
    IDirect3DBaseTexture9 *src = host_texture(g_st.textures[1], g_st.palettes[1]);
    if (!src) return;
    if (g_seen.size() > 60000) g_seen.clear();
    g_seen.insert(key);
    auto it = g_bk.find(src);
    if (it == g_bk.end()) {
        Bake b;
        D3DSURFACE_DESC sd = {};
        b.bad = src->GetType() != D3DRTYPE_TEXTURE || src->GetLevelCount() != 1 || FAILED(((IDirect3DTexture9 *)src)->GetLevelDesc(0, &sd)) || sd.Format != D3DFMT_A8R8G8B8 ||
                sd.Pool != D3DPOOL_MANAGED || sd.Width > 256 || sd.Height > 256 || sd.Width < 32 || sd.Height < 32;
        b.w = (int)sd.Width, b.h = (int)sd.Height;
        if (!b.bad) b.node.assign((size_t)b.w * b.h, 0);
        if (log_on()) logf("[sharpbake] map %p: %ux%u format %u pool %u levels %u, usable %d", (void *)src, sd.Width, sd.Height, (unsigned)sd.Format, (unsigned)sd.Pool, (unsigned)src->GetLevelCount(), !b.bad);
        it = g_bk.emplace(src, std::move(b)).first;
    }
    Bake &b = it->second;
    if (b.bad) return;
    auto uv = [&](uint32_t v, float o[2]) {
        const float *p = conv + (size_t)v * sf + ue * 4;
        o[0] = p[sw[0]] * b.w, o[1] = p[sw[1]] * b.h;
    };
    if (!b.meshes.insert(key).second) return;
    std::vector<float> P(n * 2);
    std::vector<uint32_t> N(n);
    for (uint32_t v = 0; v < n; v++) {
        uv(v, &P[v * 2]);
        const float x = P[v * 2], y = P[v * 2 + 1];
        if (!std::isfinite(x) || !std::isfinite(y) || fabsf(x) > 4.0f * b.w || fabsf(y) > 4.0f * b.h) { // tiled: a detail texture, no light map
            if (log_on()) logf("[sharpbake] map %p: a corner at %.1f %.1f texels - tiled, left alone", (void *)src, x, y);
            drop(b), b.bad = true, b.made = 0;
            return;
        }
        const uint64_t c = (uint64_t)(uint32_t)(int32_t)lroundf(x * 64) << 32 | (uint32_t)(int32_t)lroundf(y * 64);
        auto e = b.corner.emplace(c, (uint32_t)b.parent.size());
        if (e.second) b.parent.push_back((uint32_t)b.parent.size());
        N[v] = e.first->second;
    }
    bool fresh = false;
    const uint32_t tris = prim == 5 ? count / 3 : count - 2;
    for (uint32_t t = 0; t < tris; t++) {
        const uint32_t a = prim == 5 ? t * 3 : t;
        const uint32_t i0 = idx[a] - base, i1 = idx[a + 1] - base, i2 = idx[a + 2] - base;
        if (i0 >= n || i1 >= n || i2 >= n || i0 == i1 || i1 == i2 || i0 == i2) continue;
        const uint32_t r0 = root(b, N[i0]);
        b.parent[root(b, N[i1])] = r0;
        b.parent[root(b, N[i2])] = r0;
        const float *p[3] = {&P[i0 * 2], &P[i1 * 2], &P[i2 * 2]};
        const float ar = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) - (p[2][0] - p[0][0]) * (p[1][1] - p[0][1]);
        float ex[3], ey[3], ec[3]; // signed distance to each side, inside positive
        for (int k = 0; k < 3; k++) {
            const float *u = p[k], *v = p[(k + 1) % 3];
            const float dx = v[0] - u[0], dy = v[1] - u[1], l = std::max(hypotf(dx, dy), 1e-6f), sg = ar < 0 ? -1.0f : 1.0f;
            ex[k] = -dy / l * sg, ey[k] = dx / l * sg, ec[k] = -(ex[k] * u[0] + ey[k] * u[1]);
        }
        const int x0 = (int)floorf(std::min({p[0][0], p[1][0], p[2][0]}) - 0.02f), x1 = (int)floorf(std::max({p[0][0], p[1][0], p[2][0]}) + 0.02f);
        const int y0 = (int)floorf(std::min({p[0][1], p[1][1], p[2][1]}) - 0.02f), y1 = (int)floorf(std::max({p[0][1], p[1][1], p[2][1]}) + 0.02f);
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                const float cx = x + 0.5f, cy = y + 0.5f;
                float in = 1e9f;
                for (int k = 0; k < 3; k++) in = std::min(in, ex[k] * cx + ey[k] * cy + ec[k]);
                if (in < -0.71f) continue;
                const bool strong = in > -0.03f && fabsf(ar) > 1e-4f;
                uint32_t &c = b.node[(size_t)(((y % b.h) + b.h) % b.h) * b.w + ((x % b.w) + b.w) % b.w];
                if (c && !(c & kWeak)) continue; // another triangle's already
                if (c && !strong) continue;
                c = (N[i0] + 1) | (strong ? 0 : kWeak), fresh = true;
            }
    }
    if (fresh && !b.dirty) b.dirty = true, b.since = g_frame_count.load(), g_dirty++;
}

// before a draw's state is applied: one map a frame made (again) - a new one at once, one that only gained triangles after
// half a second of gathering more (each mesh that comes into view adds some: made for each, it was 4 in a row)
void ppl_bake_pass()
{
    if (!g_dirty || !ppl_bake_on()) return;
    static uint32_t last;
    const uint32_t now = g_frame_count.load();
    if (last == now) return;
    IDirect3DBaseTexture9 *pick = nullptr;
    for (auto &kv : g_bk)
        if (kv.second.dirty && (!kv.second.made || now - kv.second.since >= 30)) {
            pick = kv.first;
            if (!kv.second.made) break;
        }
    if (!pick) return;
    last = now;
    IDirect3DDevice9 *d = host3d::dev();
    if (!g_ps) {
        ShaderBuild r;
        if (!shader_job("ppl_sharpbake", [](ShaderBuild &o) { 
                const std::string looped = std::string("#define LP loop\n") + kPS, unrolled = std::string("#define LP unroll\n") + kPS;
                o.ok = compile_cached(looped, "ppl_sharpbake_ps", {"ps_3_0"}, o.code, o.errors);
                if (!o.ok) o.ok = compile_cached(unrolled, "ppl_sharpbake_ps_u", {"ps_3_0"}, o.code, o.errors);
            }, r, JobWait::None)) return;
        if (!r.ok || FAILED(d->CreatePixelShader((const DWORD *)r.code.data(), &g_ps))) {
            g_ps = nullptr, g_failed = true;
            logf("[sharpbake] shader failed - the painted light stays as it is: %s", r.errors.c_str());
            return;
        }
        logf("[sharpbake] the level's light maps are made %d x as fine, steepness %.1f", kUp, steep());
    }
    IDirect3DSurface9 *old_rt = nullptr, *old_z = nullptr;
    D3DVIEWPORT9 old_vp;
    DWORD old_sc = 0;
    d->GetRenderTarget(0, &old_rt), d->GetDepthStencilSurface(&old_z), d->GetViewport(&old_vp), d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_sc);
    for (DWORD st = 0; st < 4; st++) d->SetTexture(st, nullptr);
    d->SetDepthStencilSurface(nullptr);
    for (auto &kv : g_bk) {
        if (kv.first != pick) continue;
        Bake &b = kv.second;
        LARGE_INTEGER t0, t1, tf;
        QueryPerformanceCounter(&t0);
        b.dirty = false, g_dirty--;
        const UINT W = b.w * kUp, H = b.h * kUp;
        if (!write_ids(d, b)) continue;
        if (!b.dst && FAILED(d->CreateTexture(W, H, kLevels, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &b.dst, nullptr))) {
            b.dst = nullptr, b.made = 0;
            static int n;
            if (n++ < 5) logf("[sharpbake] no %ux%u texture: that light map stays as it is", W, H);
            continue;
        }
        IDirect3DSurface9 *lv[kLevels] = {};
        for (int l = 0; l < kLevels; l++) b.dst->GetSurfaceLevel(l, &lv[l]);
        d->SetTexture(0, nullptr), d->SetTexture(1, nullptr);
        d->SetRenderTarget(0, lv[0]);
        const D3DVIEWPORT9 vp = {0, 0, W, H, 0.0f, 1.0f};
        d->SetViewport(&vp);
        for (D3DRENDERSTATETYPE rs : {D3DRS_SCISSORTESTENABLE, D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE,
                                      D3DRS_SRGBWRITEENABLE})
            d->SetRenderState(rs, FALSE);
        d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE), d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF), d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        d->SetVertexShader(nullptr), d->SetPixelShader(g_ps);
        d->SetTexture(0, kv.first), d->SetTexture(1, b.id);
        for (DWORD st = 0; st < 2; st++) {
            d->SetSamplerState(st, D3DSAMP_MINFILTER, D3DTEXF_POINT), d->SetSamplerState(st, D3DSAMP_MAGFILTER, D3DTEXF_POINT), d->SetSamplerState(st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            d->SetSamplerState(st, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP), d->SetSamplerState(st, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            d->SetSamplerState(st, D3DSAMP_SRGBTEXTURE, FALSE), d->SetSamplerState(st, D3DSAMP_MAXMIPLEVEL, 0);
        }
        const float c[2][4] = {{(float)b.w, (float)b.h, 1.0f / b.w, 1.0f / b.h}, {steep(), 0.2f, 1.0f / 0.3f, 0.02f}};
        d->SetPixelShaderConstantF(0, &c[0][0], 2);
        d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        const float x = W - 0.5f, y = H - 0.5f;
        const float quad[4][6] = {{-0.5f, -0.5f, 0, 1, 0, 0}, {x, -0.5f, 0, 1, 1, 0}, {-0.5f, y, 0, 1, 0, 1}, {x, y, 0, 1, 1, 1}};
        const bool ok = SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]));
        d->SetTexture(0, nullptr), d->SetTexture(1, nullptr);
        d->SetRenderTarget(0, old_rt);
        dump(d, kv.first, b, lv[0]);
        for (int l = 1; l < kLevels; l++) d->StretchRect(lv[l - 1], nullptr, lv[l], nullptr, D3DTEXF_LINEAR);
        for (IDirect3DSurface9 *s : lv) if (s) s->Release();
        b.made = ok;
        if (log_on()) {
            QueryPerformanceCounter(&t1), QueryPerformanceFrequency(&tf);
            double mb = 0;
            int maps = 0;
            for (auto &x : g_bk) if (x.second.dst) mb += x.second.w * x.second.h * (kUp * kUp * 4 * 1.3125) / 1048576.0, maps++;
            logf("[sharpbake] frame %u: a %dx%d map made, %.2f ms on the CPU; %d maps, %.0f MB", now, b.w, b.h, (t1.QuadPart - t0.QuadPart) * 1000.0 / tf.QuadPart, maps, mb);
        }
    }
    d->SetRenderTarget(0, old_rt), d->SetDepthStencilSurface(old_z), d->SetViewport(&old_vp), d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_sc);
    if (old_rt) old_rt->Release();
    if (old_z) old_z->Release();
    forget_sent_state();
}

// the made maps are lost with the device (or a new render size): made again
void ppl_bake_release()
{
    for (auto &kv : g_bk) {
        Bake &b = kv.second;
        if (b.dst) b.dst->Release();
        b.dst = nullptr;
        if (b.made && !b.dirty) b.dirty = true, g_dirty++;
        b.made = 0;
    }
    stage1_forget();
}

} // namespace xd3d
