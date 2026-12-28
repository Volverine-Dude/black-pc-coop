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
#include "d3d/draw.h"
#include "d3d/host.h"
#include "d3d/shader_cache.h"
#include "d3d/pshader.h"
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

std::unordered_map<uint64_t, uint8_t> g_known; // draw key -> 1 water, 2 not water, 3 water in several sheets (mission 7's sewer, under the floor)
bool g_sheets; // the draw being set up is one of those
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
    "float4 wN : register(c187);\n"     // x: how many; yzw: the sun's colour (ppl.cpp g_skysun_col: mission 6's sun)
    "float4 wSM[3] : register(c220); sampler2D wSMap : register(s12);\n" // mission 6's sun map (ppl_sun_map): world -> u, v, depth; row 0 all 0: none
    "float4 wDisc : register(c223);\n" // mission 6's sun as wide as it shows: half its width, its top (tangents from the camera), z: how bright inside; x 0: a point
    "sampler2D wTex : register(s0);\n"
    "sampler2D wNrm : register(s13);\n"   // the wave normals (make_waves): x / z slope in r / g, 0.5 = flat, +-2 at 0 / 1
    "sampler2D wCol : register(s14);\n"
    "sampler2D wDepth : register(s15);\n"
    "struct PSIn { float4 d0 : COLOR0; float4 t0 : TEXCOORD0; float4 t4 : TEXCOORD4; float4 t7 : TEXCOORD7; };\n"
    "float2 toUV(float3 P) { return float2(0.5 + 0.5 * P.x / (P.z * wProj.x), 0.5 - 0.5 * P.y / (P.z * wProj.y)); }\n"
    // owner: "water seems to be many small square of texture": one square tile, laid out in rows by every layer, all three lined
    // up. Now each layer is turned its own way and cut into triangles of about a tile; each corner takes the wave map from its
    // own random place, the three blended (by-example noise / hex tiling; the weights keep the waves' height) - no repeat
    "float2 wHash(float2 p) { float3 q = frac(p.xyx * float3(0.1031, 0.1030, 0.0973)); q += dot(q, q.yzx + 33.33); return frac((q.xx + q.yz) * q.zy); }\n"
    "float2 wWaves(float2 p, float4 L, float2 mv) {\n" // L: cos, sin of the layer's turn, tiles a unit, strength; mv: its drift
    "  float2 uv = float2(dot(p, L.xy), dot(p, float2(-L.y, L.x))) * L.z + mv;\n"
    "  float2 dx = ddx(uv), dy = ddy(uv);\n"
    "  float2 sk = float2(uv.x - 0.57735027 * uv.y, 1.15470054 * uv.y) * 1.3;\n"
    "  float2 b = floor(sk), f = sk - b; float z = 1 - f.x - f.y; float o = z < 0;\n"
    "  float3 w = float3(abs(z), lerp(f.yx, 1 - f.yx, o)); w *= w; w /= sqrt(dot(w, w));\n"
    "  float2 g = (tex2Dgrad(wNrm, uv + wHash(b + o), dx, dy).rg * 2 - 1) * w.x\n"
    "           + (tex2Dgrad(wNrm, uv + wHash(b + float2(o, 1 - o)), dx, dy).rg * 2 - 1) * w.y\n"
    "           + (tex2Dgrad(wNrm, uv + wHash(b + float2(1 - o, o)), dx, dy).rg * 2 - 1) * w.z;\n"
    "  return (g.x * L.xy + g.y * float2(-L.y, L.x)) * L.w;\n"
    "}\n"
    "float4 main(PSIn I) : COLOR0 {\n"
    "  float3 V = I.t4.xyz;\n"
    "  float3 Pw = float3(dot(wVW[0].xyz, V) + wVW[0].w, dot(wVW[1].xyz, V) + wVW[1].w, dot(wVW[2].xyz, V) + wVW[2].w);\n"
    "  float t = wUp.w;\n"
    // owner: "can we change the surface material of the water, its kinda slimmy ... crysis surface water material stills looks
    // good": the surface is a tiling wave-spectrum normal map (make_waves) in three layers - about 10, 3.6 and 1.3 m across,
    // drifting different ways - instead of six smooth sines (a slow gel-like swell). The mip-mapped map calms the far water.
    "  float2 p = Pw.xz * wPar.x;\n"
    "  float2 g = wWaves(p, float4(0.940, 0.342, 0.31, 2), t * float2(0.013, 0.007))\n"
    "           + wWaves(p, float4(0.819, -0.574, 0.83, 1.2), t * float2(-0.021, 0.017))\n"
    "           + wWaves(p, float4(0.259, 0.966, 2.3, 0.7), t * float2(0.043, -0.031));\n"
    "  float s = wPar.y * saturate(60 / max(V.z, 1));\n" // calmer far away (no shimmer); 60 m (was 30: the docks' far water went mirror-flat)
    // livelier and calmer patches, tens of metres across, wandering slowly
    "  s *= 1 + 0.25 * sin(Pw.x * 0.11 + 2 * sin(Pw.z * 0.07 + t * 0.05)) * sin(Pw.z * 0.13 + 2 * sin(Pw.x * 0.05 - t * 0.04));\n"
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
    // mission 7's sewer seen through the floor grates: the floor the player stands on lies over it. The frame shows that floor from
    // above, the water faces its dark underside - no screen reflection there - and the lamps up there reach it through the grate only
    "  float under_floor = saturate((wDeep.w - 0.05 - Pw.y) * 10);\n"
    "  [branch] if (wPar.w * (1 - under_floor) > 0) {\n" // ULTRA: the scene in the water, marched along R through the depth copied before the water
    "    float3 P = V; float st = 0.2 + V.z * 0.012; float hit = 0; float3 hc = sky; float2 last = toUV(V);\n"
    "    [unroll] for (int k = 0; k < 16; k++) {\n" // (16 longer steps, was 24: the docks' water covers half the screen)
    "      P += R * st; st *= 1.25;\n"
    "      float2 uv = toUV(P);\n"
    "      float in_s = (P.z > 0.3) * (uv.x > 0) * (uv.x < 1) * (uv.y > 0) * (uv.y < 1);\n"
    "      float sz = tex2Dlod(wDepth, float4(uv, 0, 0)).r;\n"
    // (what lies in front of the water - the floor and its grates over mission 7's sewer, the gun - shows the eye its other side:
    // the water does not mirror it)
    "      float h = in_s * (hit == 0) * (P.z > sz + 0.03) * (P.z < sz + 1.5 + st) * (sz > V.z - 0.3);\n"
    "      float edge = saturate(min(min(uv.x, 1 - uv.x), min(uv.y, 1 - uv.y)) * 12);\n"
    "      if (h > 0) { hc = tex2Dlod(wCol, float4(uv, 0, 0)).rgb; hit = edge; }\n"
    "      if (in_s > 0 && hit == 0) last = uv;\n"
    "    }\n"
    // no hit: what the frame shows where the ray last was on screen (the far bank, or the sky as it leaves at the top) -
    // the bright fog colour there made light patches between the hits
    "    float3 miss = tex2Dlod(wCol, float4(clamp(last, 0.002, 0.998), 0, 0)).rgb;\n"
    "    miss = tex2Dlod(wDepth, float4(clamp(last, 0.002, 0.998), 0, 0)).r > V.z - 0.3 ? miss : sky;\n"
    "    refl = lerp(lerp(miss, hc, hit), sky, under_floor);\n"
    "  }\n"
    // the world light's glint and the lights' reflections on the ripples
    "  float sv = 1;\n" // the sun's glint not under a roof or behind a wall
    "  [branch] if (dot(wSM[0].xyz, wSM[0].xyz) > 0) {\n"
    "    float4 S = float4(Pw + float3(0, 0.15, 0), 1); float3 q = float3(dot(wSM[0], S), dot(wSM[1], S), dot(wSM[2], S));\n"
    "    float2 e = abs(q.xy - 0.5) * 2; float edge = saturate((max(max(e.x, e.y), abs(q.z - 0.5) * 2) - 0.9) * 10);\n"
    "    float2 st = q.xy * 2048 - 0.5, f = frac(st); float2 b = (st - f + 0.5) / 2048;\n"
    "    float4 z = float4(tex2Dlod(wSMap, float4(b, 0, 0)).r, tex2Dlod(wSMap, float4(b + float2(1.0 / 2048, 0), 0, 0)).r,\n"
    "                      tex2Dlod(wSMap, float4(b + float2(0, 1.0 / 2048), 0, 0)).r, tex2Dlod(wSMap, float4(b + 1.0 / 2048, 0, 0)).r) >= q.z;\n"
    "    sv = lerp(lerp(lerp(z.x, z.y, f.x), lerp(z.z, z.w, f.x), f.y), 1, edge);\n"
    "  }\n"
    // owner (mission 6): "can we make the light as big as the sun" - its streak was a point's, half as wide as the glow's white. The
    // ripples now mirror the whole disc: the lobe is taken from the disc's point nearest to where they look (the far water then
    // shows a band as wide as the sun, broken up towards the camera), dimmer to its rim so the water does not go one white sheet
    "  float sr = saturate(dot(R, wSun.xyz)), sg = 4;\n"
    "  [branch] if (wDisc.x > 0) {\n"
    "    float3 sH = normalize(cross(wUp.xyz, wSun.xyz)), sU = cross(wSun.xyz, sH);\n"
    "    float2 q = float2(dot(R, sH) / wDisc.x, dot(R, sU) / wDisc.y) / max(dot(R, wSun.xyz), 0.05);\n"
    "    q.y = max(q.y, 0); float qr = length(q); float2 c1 = q / max(qr, 1);\n" // (its lower half is behind the hills)
    "    sr = dot(R, normalize(wSun.xyz + sH * (c1.x * wDisc.x) + sU * (c1.y * wDisc.y))) * (dot(R, wSun.xyz) > 0.05);\n"
    "    float rim = saturate(1 - dot(c1, c1)); sg = wDisc.z * (0.25 + 0.75 * rim);\n"
    "  }\n"
    "  float3 spec = sv * wSun.w * (pow(saturate(sr), 260) * sg + pow(saturate(dot(R, wSun.xyz)), 28) * 0.15) * wN.yzw;\n"
    "  [unroll] for (int j = 0; j < 8; j++) {\n"
    "    float3 Ld = wL[2 * j].xyz - V; float dl = length(Ld); float3 L = Ld / max(dl, 0.01);\n"
    "    float rr = dot(R, L); float on = j < wN.x;\n"
    // (the docks: floodlights a few metres off - their wide glow (pow 24 x 0.25, out to 2.5 reaches) paled the whole water by
    // the quay; now a quarter of it, out to 1.5 reaches; the sharp streak stays)
    "    float att = 1 / (1 + (dl / (abs(wL[2 * j].w) * 1.5 + 0.1)) * (dl / (abs(wL[2 * j].w) * 1.5 + 0.1)));\n"
    "    spec += on * wL[2 * j + 1].rgb * att * (pow(saturate(rr), 300) * 3 + pow(saturate(rr), 24) * 0.06);\n"
    "  }\n"
    "  spec *= 1 - 0.7 * under_floor;\n"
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

// The wave map as it is now (owner: "is there a way make the water more normal procedural ?"): the tile's waves summed on the
// GPU once a frame, each running at its own speed (deep water: long waves faster), so the surface changes shape instead of
// a still picture sliding. 64 waves, most of them along one wind; 16-bit floats (the 8-bit map's steps showed as facets
// close by). Same scale and rms slope as make_waves, which stays as the fallback.
constexpr int kWv = 64, kWvN = 256;
IDirect3DTexture9 *g_wv_tex;
IDirect3DPixelShader9 *g_wv_ps;
bool g_wv_failed;
uint32_t g_wv_frame;
const char *kWavePS =
    "float4 kx[16] : register(c0); float4 ky[16] : register(c16); float4 ph[16] : register(c32); float4 am[16] : register(c48);\n"
    "float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
    "  float2 g = 0;\n"
    "  [unroll] for (int i = 0; i < 16; i++) {\n"
    "    float4 q = abs(frac(kx[i] * uv.x + ky[i] * uv.y + ph[i]) * 2 - 1);\n"
    "    q = (q * q * (3 - 2 * q) * 2 - 1) * am[i];\n" // (a cosine, within 1 %)
    "    g += float2(dot(q, kx[i]), dot(q, ky[i]));\n"
    "  }\n"
    "  return float4(g * 0.25 + 0.5, 1, 1);\n" // (as make_waves: 0 / 1 = -2 / +2)
    "}\n";

float water_speed()
{
    static const float v = env_num("BLACK_PPL_WATER_SPEED", 1.3f); // (owner: "the water needs to have 30 % more motions")
    return v;
}

bool wave_pass(IDirect3DDevice9 *d)
{
    static const bool off = getenv("BLACK_PPL_WATER_ANIM") && getenv("BLACK_PPL_WATER_ANIM")[0] == '0';
    if (off || g_wv_failed) return false;
    static float kx[kWv], ky[kWv], am[kWv];
    static double ph0[kWv], om[kWv];
    if (!g_wv_ps) {
        std::vector<uint8_t> code;
        std::string errors;
        if (!compile_cached(kWavePS, "ppl_wave_ps", {"ps_3_0"}, code, errors) || FAILED(d->CreatePixelShader((const DWORD *)code.data(), &g_wv_ps))) {
            g_wv_ps = nullptr, g_wv_failed = true;
            logf("[water] the wave pass failed - the still wave map: %s", errors.c_str());
            return false;
        }
        uint32_t r = 0x2545F491u;
        auto rnd = [&]() { r = r * 1664525u + 1013904223u; return (float)(r >> 8) / 16777216.0f; };
        double sum = 0;
        const double tile = 3.0 / 0.31; // (m: the largest layer's)
        for (int i = 0; i < kWv; i++) {
            const float k = 2.0f + 30.0f * rnd() * rnd(), an = 1.9f * (rnd() + rnd() - 1.0f); // (round the wind, up to ~110 degrees off it)
            kx[i] = std::round(k * std::cos(an)), ky[i] = std::round(k * std::sin(an));
            if (kx[i] == 0 && ky[i] == 0) kx[i] = 1;
            const float kk = std::sqrt(kx[i] * kx[i] + ky[i] * ky[i]);
            am[i] = (0.5f + rnd()) / std::pow(kk, 1.9f);
            ph0[i] = rnd();
            om[i] = std::sqrt(9.81 * 6.283185307 * kk / tile) / 6.283185307; // turns a second
            sum += 0.5 * am[i] * am[i] * kk * kk;
        }
        const float scale = 0.22f / (float)std::sqrt(sum);
        for (float &a : am) a *= scale;
        logf("[water] waves made on the GPU each frame (%d, a %dx%d map)", kWv, kWvN, kWvN);
    }
    if (!g_wv_tex && FAILED(d->CreateTexture(kWvN, kWvN, 0, D3DUSAGE_RENDERTARGET | D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_wv_tex, nullptr))) {
        g_wv_tex = nullptr, g_wv_failed = true;
        logf("[water] no texture for the moving waves - the still wave map");
        return false;
    }
    IDirect3DSurface9 *dst = nullptr, *old_rt = nullptr, *old_z = nullptr;
    if (FAILED(g_wv_tex->GetSurfaceLevel(0, &dst))) return false;
    float c[64][4];
    memcpy(c[0], kx, sizeof kx), memcpy(c[16], ky, sizeof ky), memcpy(c[48], am, sizeof am);
    static const float pace = env_num("BLACK_PPL_WATER_PACE", 0.45f); // x a real sea's speed (1 looked restless for a river and a harbour)
    const double t = g_frame_count.load() / 60.0 * water_speed() * pace;
    for (int i = 0; i < kWv; i++) {
        const double q = ph0[i] - om[i] * t;
        c[32 + i / 4][i % 4] = (float)(q - std::floor(q));
    }
    D3DVIEWPORT9 old_vp;
    DWORD old_sc = 0;
    d->GetRenderTarget(0, &old_rt), d->GetDepthStencilSurface(&old_z), d->GetViewport(&old_vp), d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_sc);
    d->SetTexture(13, nullptr);
    d->SetRenderTarget(0, dst), d->SetDepthStencilSurface(nullptr);
    const D3DVIEWPORT9 vp = {0, 0, (DWORD)kWvN, (DWORD)kWvN, 0.0f, 1.0f};
    d->SetViewport(&vp);
    for (D3DRENDERSTATETYPE rs : {D3DRS_SCISSORTESTENABLE, D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE, D3DRS_SRGBWRITEENABLE})
        d->SetRenderState(rs, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE), d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetVertexShader(nullptr), d->SetPixelShader(g_wv_ps);
    d->SetPixelShaderConstantF(0, &c[0][0], 64);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    const float e = kWvN - 0.5f;
    const float quad[4][6] = {{-0.5f, -0.5f, 0, 1, 0, 0}, {e, -0.5f, 0, 1, 1, 0}, {-0.5f, e, 0, 1, 0, 1}, {e, e, 0, 1, 1, 1}};
    const bool ok = SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]));
    d->SetRenderTarget(0, old_rt), d->SetDepthStencilSurface(old_z), d->SetViewport(&old_vp), d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_sc);
    if (old_rt) old_rt->Release();
    if (old_z) old_z->Release();
    dst->Release();
    forget_sent_state(); // (the draw sends its shaders, constants and states again)
    if (ok) g_wv_frame = g_frame_count.load();
    return ok;
}

} // namespace

// Before the draw's state is applied (draw.cpp, D3DDevice_DrawIndexedVertices): on ULTRA, the first water draw of a frame
// copies the frame and its depth - the water's surroundings without it.
void ppl_water_pre(const VertexShader *vs, uint64_t key)
{
    if (water_off() || !ppl_med() || !ppl_sm3_on()) return;
    auto it = g_known.find(key);
    if (it == g_known.end() || it->second == 2) return;
    const uint32_t f = g_frame_count.load();
    if (g_pre_frame == f || !water_state(vs)) return;
    g_pre_frame = f;
    IDirect3DDevice9 *d = host3d::dev();
    wave_pass(d);
    if (!ppl_ultra()) return;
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
void ppl_water_learn(const VertexShader *vs, const float *verts, uint32_t stride_bytes, uint32_t n, uint64_t key, uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base)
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
    // One height - or several flat sheets in one mesh (mission 7: the water under the floor grates, 152 vertices from -31.5 to
    // -23.5 m): then nearly all of its area lies in level triangles. (The shader works from each point's own place.)
    float level = 0.0f, area = 0.0f;
    if (hi[1] - lo[1] >= 0.05f && idx && (prim == 5 || prim == 6)) {
        for (uint32_t i = 0; i + 2 < count; i += prim == 5 ? 3 : 1) {
            const uint32_t t[3] = {(uint32_t)idx[i] - base, (uint32_t)idx[i + 1] - base, (uint32_t)idx[i + 2] - base};
            if (t[0] >= n || t[1] >= n || t[2] >= n || t[0] == t[1] || t[1] == t[2] || t[0] == t[2]) continue;
            const float *a = verts + (size_t)t[0] * sf + pe * 4, *b = verts + (size_t)t[1] * sf + pe * 4, *c = verts + (size_t)t[2] * sf + pe * 4;
            const float e[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, g[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            const float x = e[1] * g[2] - e[2] * g[1], y = e[2] * g[0] - e[0] * g[2], z = e[0] * g[1] - e[1] * g[0], s = sqrtf(x * x + y * y + z * z);
            area += s;
            if (std::fmax(std::fmax(a[1], b[1]), c[1]) - std::fmin(std::fmin(a[1], b[1]), c[1]) < 0.05f) level += s;
        }
    }
    const bool water = (hi[1] - lo[1] < 0.05f || (area > 0.0f && level > 0.95f * area)) && std::fmax(hi[0] - lo[0], hi[2] - lo[2]) > 4.0f;
    if (water && hi[1] - lo[1] >= 0.05f) { // its sheets' heights
        std::vector<float> ys;
        for (uint32_t v = 0; v < n; v++) {
            const float y = verts[(size_t)v * sf + pe * 4 + 1];
            bool have = false;
            for (float o : ys) have |= fabsf(o - y) < 0.05f;
            if (!have) ys.push_back(y);
        }
        std::string t;
        char b[32];
        for (size_t i = 0; i < ys.size() && i < 16; i++) snprintf(b, sizeof b, " %.2f", ys[i]), t += b;
        logf("[water] %zu sheets at%s", ys.size(), t.c_str());
    }
    if (g_known.size() > 4096) g_known.clear();
    g_known[key] = water ? hi[1] - lo[1] < 0.05f ? 1 : 3 : 2;
    if (water) g_stat[2]++;
    static int nl;
    if (nl++ < 40)
        logf("[water] draw %016llx in the water's state: %s (height %.2f-%.2f, %.0f x %.0f m, %u vertices, texture %p, %.0f%% of it level)", (unsigned long long)key,
             water ? "WATER" : "not flat - left as it is", lo[1], hi[1], hi[0] - lo[0], hi[2] - lo[2], n, (const void *)g_st.textures[0], area > 0.0f ? 100.0f * level / area : 100.0f);
}

static void water_job(ShaderBuild &r) { r.ok = compile_cached(kWaterPS, "ppl_water_ps", {"ps_3_0"}, r.code, r.errors); }
void ppl_water_prepare() // from the menu on
{
    ShaderBuild r;
    if (g_wps || g_wps_failed || water_off() || !ppl_med() || !ppl_sm3_on() || shader_job_known("ppl_water_ps")) return;
    (void)shader_job("ppl_water_ps", water_job, r, JobWait::Early);
}

// A known water draw (LIGHTING MED and up, shader model 3): its pixel shader, or null (the draw stays the game's)
IDirect3DPixelShader9 *ppl_water_shader(const VertexShader *vs, uint64_t key)
{
    if (water_off() || !ppl_med() || !ppl_sm3_on() || g_wps_failed) return nullptr;
    auto it = g_known.find(key);
    if (it == g_known.end() || it->second == 2 || !water_state(vs)) return nullptr;
    g_sheets = it->second == 3;
    if (!g_wps) {
        ShaderBuild r; // (built beside the game: the game's own water until it is there)
        if (!shader_job("ppl_water_ps", water_job, r, ps_level_coming_up() ? JobWait::Wait : JobWait::None)) return nullptr;
        const std::vector<uint8_t> &code = r.code;
        const std::string &errors = r.errors;
        if (!r.ok ||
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
    memcpy(k[3], up, 12), k[3][3] = (float)(f % 216000) / 60.0f * water_speed();
    memcpy(k[4], sun, 16);
    k[5][0] = 0.010f, k[5][1] = 0.030f, k[5][2] = 0.028f, k[5][3] = g_sheets ? ppl_floor_below() : -1e6f; // (ULTRA: the colour deep water turns to; w: the floor over the sewer)
    (void)see;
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
    extern float g_skysun_col[3]; // (ppl.cpp: mission 6's sun; else a cool white as before)
    memcpy(&k[25][1], g_skysun_col, 12);
    d->SetPixelShaderConstantF(162, &k[0][0], 9);
    d->SetPixelShaderConstantF(171, &k[9][0], 17);
    float sm[3][4] = {};
    IDirect3DTexture9 *smt = ppl_sun_map_now(sm);
    d->SetPixelShaderConstantF(220, &sm[0][0], 3); // (c220-c223: no other shader's)
    float disc[4] = {};
    ppl_sun_disc(disc);
    d->SetPixelShaderConstantF(223, disc, 1);
    if (smt) ppl_stage_bind(d, 12, smt, 3);
    const bool moving = g_wv_tex && f - g_wv_frame <= 1;
    ppl_stage_bind(d, 13, moving ? g_wv_tex : make_waves(d) ? g_nrm : nullptr, 4);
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
    if (g_wv_tex) g_wv_tex->Release(), g_wv_tex = nullptr;
}

} // namespace xd3d
