// Water (owner: "can we add a water material for the water in the games similar to the elders scrolls IV : Oblivion
// 2006"; "Both levels"). The game's water is a flat, dark, translucent sheet (mission 1's river below the Treneska
// bridge: four DrawIndexedVertices at y 0.256, one 64x64 near-uniform texture, blend INVSRCALPHA / SRCALPHA, z write on -
// NOTES-lighting.md v16): no waves, no reflection, no highlight. Those draws get a pixel shader of their own here, paired
// with the vs_3_0 build of the game's own vertex program (it passes the view position in TEXCOORD4 and the fog in
// TEXCOORD7.x, nv2a_vsh.cpp), so the position and depth stay the game's:
//  - LIGHTING MED and up: ripples (a few travelling waves made in the shader), Fresnel (dark and see-through looking
//    down, reflective toward the far side), the sky's colour from the fog, the world light's glint and the lights'
//    reflections (floodlights, lamps, gunfire, explosions: the 8 strongest world lights) on the ripples;
//  - ULTRA: the scene reflected (the frame copied before the first water draw, its depth as well, a ray marched in
//    screen space) and soft shores (the depth under the water: shallow water shows more of the bottom).
// A water draw is known by its state (that blend, z write, one plain texture stage, world space, no normals) and then by
// its vertices: the first time it is converted, all within 5 cm of one height and over 4 m across. BLACK_PPL_WATER=0 off;
// tests: BLACK_PPL_WATER_SIZE (ripple length, m), _WAVES (their strength), _REFL (reflection), _SEE (see-through).
#include "d3d/ppl.h"

#include "common.h"
#include "d3d/host.h"
#include "d3d/shader_cache.h"
#include "d3d/state.h"
#include "d3d/vshader.h"
#include "d3d/xd3d.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace xd3d {

void ppl_depth_capture_current(); // device.cpp: the scene's depth now (ULTRA), as at a clear

namespace {

std::unordered_map<uint64_t, uint8_t> g_known; // draw key -> 1 water, 2 not water
IDirect3DPixelShader9 *g_wps;
bool g_wps_failed;
IDirect3DTexture9 *g_col;   // the frame before the first water draw (ULTRA)
uint32_t g_col_w, g_col_h;
D3DFORMAT g_col_fmt;
bool g_col_failed;
uint32_t g_pre_frame, g_copy_frame; // the frame of the last copy try / good copy
uint32_t g_stat[3];                // water draws drawn with the shader, frames copied, draws learnt as water

float env_num(const char *name, float def)
{
    const char *e = getenv(name);
    return e && *e ? (float)atof(e) : def;
}

bool water_off()
{
    static const bool off = getenv("BLACK_PPL_WATER") && getenv("BLACK_PPL_WATER")[0] == '0';
    return off;
}

// the game's water state: alpha blend with the alpha inverted (INVSRCALPHA / SRCALPHA), z write, a pixel shader with one
// plain texture stage, a world-space draw without normals or blend weights
bool water_state(const VertexShader *vs)
{
    if (!vs || !g_st.pixel_shader) return false;
    const uint32_t *rs = render_state();
    if (!rs[XRS_ALPHABLENDENABLE] || rs[XRS_SRCBLEND] != 0x303 || rs[XRS_DESTBLEND] != 0x302 || !rs[XRS_ZWRITEENABLE]) return false;
    if (rs[XRS_PSTEXTUREMODES] != 1) return false;
    bool pos3 = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const VertexElement &e = vs->elements[i];
        if (e.reg == 0 && (e.xtype == 0x32 || e.xtype == 0x42)) pos3 = true;
        if (e.reg == 1 || e.reg == 2 || e.reg == 4) return false; // blend weights, normals, indices
    }
    return pos3 && ppl_draw_in_world_space();
}

const char *kWaterPS =
    "float4 fogColor : register(c18);\n"
    "float4 wVW[3] : register(c162);\n" // view -> world rows
    "float4 wUp : register(c165);\n"    // the view-space up; w: time (s)
    "float4 wSun : register(c166);\n"   // the world light: view-space direction, strength
    "float4 wDeep : register(c167);\n"  // the water's own colour; w: how much of what is below shows looking straight down
    "float4 wPar : register(c168);\n"   // x: 1 / ripple length (1/m), y: ripple strength, z: reflection, w: screen reflection on
    "float4 wProj : register(c169);\n"  // x, y: 1 / P00, 1 / P11
    "float4 wRef : register(c170);\n"   // x: refraction (screen offset a unit of slope), y: murk (how fast the depth takes the light), z: the game's fog is on for this draw
    "float4 wL[16] : register(c171);\n" // 8 world lights: view position, reach; colour
    "float4 wN : register(c187);\n"     // x: how many
    "sampler2D wTex : register(s0);\n"
    "sampler2D wNrm : register(s13);\n"   // the wave normals (make_waves): x / z slope in r / g, 0.5 = flat, +-2 at 0 / 1
    "sampler2D wCol : register(s14);\n"
    "sampler2D wDepth : register(s15);\n"
    "struct PSIn { float4 d0 : COLOR0; float4 t0 : TEXCOORD0; float4 t4 : TEXCOORD4; float4 t7 : TEXCOORD7; };\n"
    "float2 toUV(float3 P) { return float2(0.5 + 0.5 * P.x / (P.z * wProj.x), 0.5 - 0.5 * P.y / (P.z * wProj.y)); }\n"
    "float4 main(PSIn I) : COLOR0 {\n"
    "  float3 V = I.t4.xyz;\n"
    "  float3 Pw = float3(dot(wVW[0].xyz, V) + wVW[0].w, dot(wVW[1].xyz, V) + wVW[1].w, dot(wVW[2].xyz, V) + wVW[2].w);\n"
    "  float t = wUp.w;\n"
    // owner: "can we change the surface material of the water, its kinda slimmy ... crysis surface water material stills looks
    // good": the surface is a tiling wave-spectrum normal map (make_waves) in three layers - about 10, 3.6 and 1.3 m across,
    // drifting different ways - instead of six smooth sines (a slow gel-like swell). The mip-mapped map calms the far water.
    "  float2 p = Pw.xz * wPar.x;\n"
    "  float2 g = (tex2D(wNrm, p * 0.31 + t * float2(0.013, 0.007)).rg * 2 - 1) * 2\n"
    "           + (tex2D(wNrm, p * 0.83 + float2(0.37, 0.11) + t * float2(-0.021, 0.017)).rg * 2 - 1) * 1.2\n"
    "           + (tex2D(wNrm, p * 2.3 + float2(0.71, 0.53) + t * float2(0.043, -0.031)).rg * 2 - 1) * 0.7;\n"
    "  float s = wPar.y * saturate(60 / max(V.z, 1));\n" // calmer far away (no shimmer); 60 m (was 30: the docks' far water went mirror-flat)
    "  float3 Nw = normalize(float3(-g.x * s, 1, -g.y * s));\n"
    "  float3 N = normalize(wVW[0].xyz * Nw.x + wVW[1].xyz * Nw.y + wVW[2].xyz * Nw.z);\n"
    "  float3 E = normalize(-V);\n"
    "  float ndv = saturate(dot(N, E));\n"
    // Fresnel, at most 0.6: owner "check the water in the Vratska docks" - looked at from the quay (a low angle) the water
    // became a whole mirror of the floodlit fog and walls, pale as ice (the game's own water there is dark grey-blue)
    "  float fr = min(0.02 + 0.98 * pow(1 - ndv, 5), 0.6);\n"
    "  float3 R = reflect(-E, N);\n"
    // the sky without screen reflections (HIGH): the fog's colour, darkened - the night mist is pale blue, and the river
    // reflecting it whole looked like a glowing sheet
    "  float3 sky = fogColor.rgb * (0.2 + 0.2 * saturate(dot(R, wUp.xyz)));\n"
    "  float3 refl = sky;\n"
    "  float see = wDeep.w;\n"
    "  [branch] if (wPar.w > 0) {\n" // ULTRA: the scene in the water, marched along R through the depth copied before the water
    "    float3 P = V; float st = 0.2 + V.z * 0.012; float hit = 0; float3 hc = sky; float2 last = toUV(V);\n"
    "    [unroll] for (int k = 0; k < 16; k++) {\n" // (16 longer steps, was 24: the docks' water covers half the screen)
    "      P += R * st; st *= 1.25;\n"
    "      float2 uv = toUV(P);\n"
    "      float in_s = (P.z > 0.3) * (uv.x > 0) * (uv.x < 1) * (uv.y > 0) * (uv.y < 1);\n"
    "      float sz = tex2Dlod(wDepth, float4(uv, 0, 0)).r;\n"
    "      float h = in_s * (hit == 0) * (P.z > sz + 0.03) * (P.z < sz + 1.5 + st);\n"
    "      float edge = saturate(min(min(uv.x, 1 - uv.x), min(uv.y, 1 - uv.y)) * 12);\n"
    "      if (h > 0) { hc = tex2Dlod(wCol, float4(uv, 0, 0)).rgb; hit = edge; }\n"
    "      if (in_s > 0 && hit == 0) last = uv;\n"
    "    }\n"
    // no hit: what the frame shows where the ray last was on screen (the far bank, or the sky as it leaves at the top) -
    // the bright fog colour there made light patches between the hits
    "    float3 miss = tex2Dlod(wCol, float4(clamp(last, 0.002, 0.998), 0, 0)).rgb;\n"
    "    refl = lerp(miss, hc, hit);\n"
    "  }\n"
    // the world light's glint and the lights' reflections on the ripples
    "  float3 spec = wSun.w * (pow(saturate(dot(R, wSun.xyz)), 400) * 4 + pow(saturate(dot(R, wSun.xyz)), 40) * 0.15) * float3(0.9, 0.95, 1);\n"
    "  [unroll] for (int j = 0; j < 8; j++) {\n"
    "    float3 Ld = wL[2 * j].xyz - V; float dl = length(Ld); float3 L = Ld / max(dl, 0.01);\n"
    "    float rr = dot(R, L); float on = j < wN.x;\n"
    // (the docks: floodlights a few metres off - their wide glow (pow 24 x 0.25, out to 2.5 reaches) paled the whole water by
    // the quay; now a quarter of it, out to 1.5 reaches; the sharp streak stays)
    "    float att = 1 / (1 + (dl / (abs(wL[2 * j].w) * 1.5 + 0.1)) * (dl / (abs(wL[2 * j].w) * 1.5 + 0.1)));\n"
    "    spec += on * wL[2 * j + 1].rgb * att * (pow(saturate(rr), 300) * 3 + pow(saturate(rr), 24) * 0.06);\n"
    "  }\n"
    "  float4 tx = tex2D(wTex, I.t0.xy) * I.d0;\n"
    // the game's own water is the base (its texture and its see-through alpha: dark at the Vratska docks, where the haze lies
    // a few centimetres under the sheet - taken as clear shallow water, the harbour turned pale): ripples, reflections and
    // glints go on top of it (the blend keeps tx.a of what is under: INVSRCALPHA / SRCALPHA)
    "  float3 under = tx.rgb;\n"
    // (all of tx.a: what the game shows through its water stays whole - mission 6's opaque underlay with the low sun's
    // glittering band, drawn just before the water sheet; the reflection replaced part of it and washed the band out)
    "  float a = tx.a;\n"
    // owner: "add the Crysis refraction and depth colour too" (ULTRA): what is under the water - the frame copied before it,
    // looked at through the ripples (a sample that lands on something in front of the water takes the one straight below),
    // dimmed by the water it is seen through: red goes first, then green (clear at the shore, murky blue-green deep down).
    // The water then gives the whole colour itself (alpha 0: nothing of the game's blend); the shallow edge is the soft shore.
    "  [branch] if (wPar.w > 0) {\n"
    "    float2 uv0 = toUV(V);\n"
    "    float sz0 = tex2Dlod(wDepth, float4(uv0, 0, 0)).r;\n"
    "    float3 tilt = N - wUp.xyz;\n"
    "    float2 ruv = uv0 + float2(tilt.x, -tilt.y) * wRef.x * saturate((sz0 - V.z) / 1.5);\n"
    "    float szr = tex2Dlod(wDepth, float4(ruv, 0, 0)).r;\n"
    "    float keep = szr > V.z;\n"
    "    ruv = lerp(uv0, ruv, keep); szr = lerp(sz0, szr, keep);\n"
    "    float d = max(szr - V.z, 0);\n"
    // (murky: the docks' seabed lies ~10 m down, drawn in the pale fog colour - (0.45, 0.11, 0.08) a metre let a third of its
    // green and half its blue through: the harbour looked pale blue, the game's own water there is dark)
    "    float3 T = exp(-d * float3(0.7, 0.4, 0.32) * wRef.y);\n"
    "    under = tx.rgb * (1 - tx.a) + (tex2Dlod(wCol, float4(ruv, 0, 0)).rgb * T + wDeep.rgb * (1 - T)) * tx.a;\n"
    "    a = 0;\n"
    "  }\n"
    "  float3 c = under * (1 - fr) + refl * float3(0.8, 0.85, 0.9) * fr * wPar.z + spec;\n"
    // the game's fog only when the draw has it on (as the lit pass's pplFog): applied always, the docks' far water took the
    // pale floodlit haze's colour - the game's own water there is not fogged
    "  c = lerp(fogColor.rgb, c, wRef.z > 0 ? I.t7.x : 1);\n"
    // ULTRA: never darker than the game's own water here (its sheet over what it covers) - mission 6's sun band under the
    // water stays as bright as the game makes it (the screen reflection cannot show the sun's disc itself)
    "  [branch] if (wPar.w > 0) {\n"
    "    float3 gs = lerp(fogColor.rgb, tx.rgb, wRef.z > 0 ? I.t7.x : 1);\n"
    "    c = max(c, gs * (1 - tx.a) + tex2Dlod(wCol, float4(toUV(V), 0, 0)).rgb * tx.a);\n"
    "  }\n"
    // tests: BLACK_PPL_WATER_DBG=1 - four strips across the screen: what is under the water, the reflection (x Fresnel), the
    // glints, the fog's share (and the alpha in red)
    "  if (wRef.w > 1.5) { const float3 Y = float3(0.3, 0.59, 0.11);\n" // =2: red what is under, green the reflection, blue the glints
    "    c = float3(dot(under * (1 - fr), Y), dot(refl * float3(0.8, 0.85, 0.9) * fr * wPar.z, Y), dot(spec, Y)); a = 0; }\n"
    "  else if (wRef.w > 0) { float sx = toUV(V).x;\n"
    "    c = sx < 0.25 ? under * (1 - fr) : sx < 0.5 ? refl * fr : sx < 0.75 ? spec : float3(a, 1 - (wRef.z > 0 ? I.t7.x : 1), wPar.w);\n"
    "    a = 0; }\n"
    "  return float4(c, a);\n"
    "}\n";

IDirect3DTexture9 *g_nrm; // the wave normals (make_waves)
bool g_nrm_failed;

// A tiling 256 x 256 map of wave slopes (r: x, g: z; 0.5 flat, 0 / 1 = -2 / +2), with mips: 96 plane waves whose wave
// numbers are whole numbers of the tile (so it repeats seamlessly), from all directions, amplitude ~ 1 / k^1.9 (a wave
// spectrum: long waves tall, short ones low), random phases; scaled to an rms slope of 0.22. Made once (managed pool).
bool make_waves(IDirect3DDevice9 *d)
{
    if (g_nrm) return true;
    if (g_nrm_failed) return false;
    constexpr int N = 256, K = 96;
    struct Wave { float kx, ky, a, ph; } w[K];
    uint32_t r = 0x2545F491u;
    auto rnd = [&]() { r = r * 1664525u + 1013904223u; return (float)(r >> 8) / 16777216.0f; };
    for (int i = 0; i < K; i++) {
        const float k = 2.0f + 38.0f * rnd() * rnd();
        const float an = 6.2831853f * rnd();
        w[i].kx = std::round(k * std::cos(an)), w[i].ky = std::round(k * std::sin(an));
        if (w[i].kx == 0 && w[i].ky == 0) w[i].kx = 1;
        const float kk = std::sqrt(w[i].kx * w[i].kx + w[i].ky * w[i].ky);
        w[i].a = (0.5f + rnd()) / std::pow(kk, 1.9f), w[i].ph = 6.2831853f * rnd();
    }
    std::vector<float> sx((size_t)N * N), sy((size_t)N * N);
    double sum = 0;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float gx = 0, gy = 0;
            for (int i = 0; i < K; i++) {
                const float ph = 6.2831853f * (w[i].kx * x + w[i].ky * y) / N + w[i].ph;
                const float c = std::cos(ph) * w[i].a * 6.2831853f;
                gx += c * w[i].kx, gy += c * w[i].ky;
            }
            sx[(size_t)y * N + x] = gx, sy[(size_t)y * N + x] = gy;
            sum += gx * gx + gy * gy;
        }
    const float scale = 0.22f / (float)std::sqrt(sum / ((double)N * N) + 1e-12);
    for (size_t i = 0; i < sx.size(); i++) sx[i] *= scale, sy[i] *= scale;
    if (FAILED(d->CreateTexture(N, N, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_nrm, nullptr))) {
        g_nrm = nullptr, g_nrm_failed = true;
        logf("[water] no texture for the wave normals - the water stays flat");
        return false;
    }
    int n = N;
    for (DWORD lv = 0; lv < g_nrm->GetLevelCount(); lv++) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_nrm->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < n; y++) {
                uint32_t *row = (uint32_t *)((uint8_t *)lr.pBits + (size_t)y * lr.Pitch);
                for (int x = 0; x < n; x++) {
                    auto q = [](float v) { return (uint32_t)std::min(255.0f, std::max(0.0f, 127.5f + v * 63.75f)); };
                    row[x] = 0xFF000000u | q(sx[(size_t)y * n + x]) << 16 | q(sy[(size_t)y * n + x]) << 8 | 0xFFu;
                }
            }
            g_nrm->UnlockRect(lv);
        }
        if (n == 1) break;
        const int h = n / 2; // the next level: 2 x 2 averages (slopes average)
        for (int y = 0; y < h; y++)
            for (int x = 0; x < h; x++) {
                const size_t a = (size_t)(2 * y) * n + 2 * x, b2 = a + n;
                sx[(size_t)y * h + x] = 0.25f * (sx[a] + sx[a + 1] + sx[b2] + sx[b2 + 1]);
                sy[(size_t)y * h + x] = 0.25f * (sy[a] + sy[a + 1] + sy[b2] + sy[b2 + 1]);
            }
        n = h;
    }
    logf("[water] wave normals ready (%dx%d, %d waves, %u levels)", N, N, K, (unsigned)g_nrm->GetLevelCount());
    return true;
}

} // namespace

// Before the draw's state is applied (draw.cpp, D3DDevice_DrawIndexedVertices): on ULTRA, the first water draw of a frame
// copies the frame and its depth - the water's surroundings without it.
void ppl_water_pre(const VertexShader *vs, uint64_t key)
{
    if (water_off() || !ppl_ultra()) return;
    auto it = g_known.find(key);
    if (it == g_known.end() || it->second != 1) return;
    const uint32_t f = g_frame_count.load();
    if (g_pre_frame == f || !water_state(vs)) return;
    g_pre_frame = f;
    IDirect3DDevice9 *d = host3d::dev();
    IDirect3DSurface9 *rt = nullptr;
    if (!g_col_failed && SUCCEEDED(d->GetRenderTarget(0, &rt)) && rt) {
        D3DSURFACE_DESC rd;
        if (SUCCEEDED(rt->GetDesc(&rd))) {
            if (g_col && (g_col_w != rd.Width || g_col_h != rd.Height || g_col_fmt != rd.Format)) g_col->Release(), g_col = nullptr;
            if (!g_col && FAILED(d->CreateTexture(rd.Width, rd.Height, 1, D3DUSAGE_RENDERTARGET, rd.Format, D3DPOOL_DEFAULT, &g_col, nullptr))) {
                g_col = nullptr, g_col_failed = true;
                logf("[water] no texture for the frame copy (%ux%u, format %d): no screen reflections", rd.Width, rd.Height, (int)rd.Format);
            }
            g_col_w = rd.Width, g_col_h = rd.Height, g_col_fmt = rd.Format;
            IDirect3DSurface9 *dst = nullptr;
            if (g_col && SUCCEEDED(g_col->GetSurfaceLevel(0, &dst))) {
                host3d::end_scene(); // (StretchRect outside a scene; the draw opens the next)
                if (SUCCEEDED(d->StretchRect(rt, nullptr, dst, nullptr, D3DTEXF_NONE))) g_copy_frame = f, g_stat[1]++;
                else {
                    static int nl;
                    if (nl++ < 5) logf("[water] the frame copy failed (StretchRect)");
                }
                dst->Release();
            }
        }
        rt->Release();
    }
    host3d::begin_scene();
    ppl_depth_capture_current(); // (it resets the port's state caches: the draw sends everything again)
}

// After a draw's vertices were converted (draw.cpp): a draw in the water's state is learnt once by its vertices
void ppl_water_learn(const VertexShader *vs, const float *verts, uint32_t stride_bytes, uint32_t n, uint64_t key)
{
    if (water_off() || !verts || n < 3 || !ppl_med()) return;
    if (g_known.find(key) != g_known.end() || !water_state(vs)) return;
    int pe = -1;
    for (uint32_t i = 0; i < vs->num_elements; i++)
        if (vs->elements[i].reg == 0) pe = (int)i;
    if (pe < 0) return;
    const uint32_t sf = stride_bytes / 4;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t v = 0; v < n; v++) {
        const float *q = verts + (size_t)v * sf + pe * 4;
        for (int c = 0; c < 3; c++) lo[c] = std::fmin(lo[c], q[c]), hi[c] = std::fmax(hi[c], q[c]);
    }
    const bool water = hi[1] - lo[1] < 0.05f && std::fmax(hi[0] - lo[0], hi[2] - lo[2]) > 4.0f;
    if (g_known.size() > 4096) g_known.clear();
    g_known[key] = water ? 1 : 2;
    if (water) g_stat[2]++;
    static int nl;
    if (nl++ < 40)
        logf("[water] draw %016llx in the water's state: %s (height %.2f-%.2f, %.0f x %.0f m, %u vertices, texture %p)", (unsigned long long)key,
             water ? "WATER" : "not flat - left as it is", lo[1], hi[1], hi[0] - lo[0], hi[2] - lo[2], n, (const void *)g_st.textures[0]);
}

// A known water draw (LIGHTING MED and up, shader model 3): its pixel shader, or null (the draw stays the game's)
IDirect3DPixelShader9 *ppl_water_shader(const VertexShader *vs, uint64_t key)
{
    if (water_off() || !ppl_med() || !ppl_sm3_on() || g_wps_failed) return nullptr;
    auto it = g_known.find(key);
    if (it == g_known.end() || it->second != 1 || !water_state(vs)) return nullptr;
    if (!g_wps) {
        std::vector<uint8_t> code;
        std::string errors;
        if (!compile_cached(kWaterPS, "ppl_water_ps", {"ps_3_0"}, code, errors) ||
            FAILED(host3d::dev()->CreatePixelShader((const DWORD *)code.data(), &g_wps))) {
            g_wps = nullptr, g_wps_failed = true;
            logf("[water] the water shader failed - the game's water stays: %s", errors.c_str());
            return nullptr;
        }
        logf("[water] water shader ready");
    }
    return g_wps;
}

// Its constants (c162-c187) and the ULTRA textures (s14 the frame, s15 the depth) - after the shader is bound
void ppl_water_upload(IDirect3DDevice9 *d)
{
    const uint32_t f = g_frame_count.load();
    static const float size = env_num("BLACK_PPL_WATER_SIZE", 3.0f);   // the longest ripple (m)
    static const float waves = env_num("BLACK_PPL_WATER_WAVES", 1.0f); // x the wave map's slopes (rms 0.22 a layer)
    static const float refl = env_num("BLACK_PPL_WATER_REFL", 0.8f);
    static const float see = env_num("BLACK_PPL_WATER_SEE", 0.35f);    // see-through looking straight down
    float k[26][4] = {};
    float lights[16][4] = {};
    int nl = 0;
    float inv[2] = {1, 1};
    ppl_water_frame(k, lights, &nl, inv);
    float up[4], sun[4];
    ppl_view_up_and_sun(up, sun);
    memcpy(k[3], up, 12), k[3][3] = (float)(f % 216000) / 60.0f;
    memcpy(k[4], sun, 16);
    k[5][0] = 0.010f, k[5][1] = 0.030f, k[5][2] = 0.028f, k[5][3] = see; // (ULTRA: the colour deep water turns to)
    float rows[3][4];
    IDirect3DTexture9 *depth = ppl_ultra() ? ppl_depth_tex(rows) : nullptr;
    const bool ssr = ppl_ultra() && g_col && g_copy_frame == f && depth;
    k[6][0] = 1.0f / std::fmax(size, 0.1f), k[6][1] = waves, k[6][2] = refl, k[6][3] = ssr ? 1.0f : 0.0f;
    k[7][0] = inv[0], k[7][1] = inv[1];
    static const float refr = env_num("BLACK_PPL_WATER_REFR", 0.04f); // the refraction's screen offset a unit of slope
    static const float murk = env_num("BLACK_PPL_WATER_MURK", 1.0f);  // how fast the depth takes the light (x the river's)
    static const float dbg = env_num("BLACK_PPL_WATER_DBG", 0.0f);
    k[8][0] = refr, k[8][1] = murk, k[8][2] = render_state()[XRS_FOGENABLE] ? 1.0f : 0.0f, k[8][3] = dbg;
    memcpy(k[9], lights, sizeof lights);
    k[25][0] = (float)nl;
    d->SetPixelShaderConstantF(162, &k[0][0], 9);
    d->SetPixelShaderConstantF(171, &k[9][0], 17);
    ppl_stage_bind(d, 13, make_waves(d) ? g_nrm : nullptr, 4);
    ppl_stage_bind(d, 14, ssr ? g_col : nullptr, 2);
    ppl_stage_bind(d, 15, ssr ? depth : nullptr, 3);
    g_stat[0]++;
    static uint32_t next;
    if (f >= next) {
        if (next) logf("[water] last minute: %u water draws, %u frame copies, %u draws found to be water (%zu known)", g_stat[0], g_stat[1], g_stat[2], g_known.size());
        memset(g_stat, 0, sizeof g_stat);
        next = f + 3600;
    }
}

void ppl_water_release()
{
    if (g_col) g_col->Release(), g_col = nullptr;
}

} // namespace xd3d
