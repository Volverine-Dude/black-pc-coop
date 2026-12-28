// LIGHTING ULTRA's screen-space shadow mask (owner: "the ppl LIGHTING engine doesnt seems to support overlapping lights
// and shadows creating constant switch in lighting, killing the immersion"; "its cost a lot on performance at 4K").
// Was: every lit pixel of every draw traced its rays through the last frame's depth itself (ppl.cpp pplSsVis) - one ray
// for the world light OR the one lamp (whichever took more there: the shadow jumped between them), one per slot light -
// and filtered the 9 tested lights' cubes (pplLsSoft: 5 taps each, the wall test and the level shadow), at 3840x2160
// and again for each pixel drawn over. Now one full-screen pass a frame, at the depth copy's size (half the screen),
// does it all once per texel into 4 RGBA16F targets:
//   0: r the world light's visibility; g the share of the baked light the lamps' screen-space shadows take - every
//      tested lamp (up to 10, with their fades) adds its own: lamp x falloff x facing x brightness x its wall test x
//      (1 - its ray's visibility) - so two lamps give two shadows (they overlap, none switches off); b the slot lights'
//      visibility (the player's flash, gunfire, explosions, fires), weighted by their light; a the view depth
//   1, 2: the tested lights' wall tests 0-3, 4-7 (pplLsSoft, as the lit shader did)
//   3: r wall test 8, g the level shadow of all tested lamps (ENVT: 1 - what their cubes' blockers take), b wall test 9,
//      a where mission 6's sun reaches (the sun map; 1 elsewhere)
// in the depth copy's frame; the lit pixel shader reprojects into it (as the traces did) and blends the 4 texels around
// whose depth is its own. Pattern from deferred shadow masks rendered at half size and upsampled across depth (e.g.
// DigitalRune's ShadowMaskRenderer). BLACK_PPL_SSMASK=0: the per-pixel traces and taps as before.
#include "d3d/ppl.h"

#include "common.h"
#include "d3d/draw.h"
#include "d3d/host.h"
#include "d3d/shader_cache.h"
#include "d3d/pshader.h"
#include "d3d/xd3d.h"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace xd3d {

namespace {
constexpr int kMk = 4;      // targets
IDirect3DTexture9 *g_mk[kMk]; // A16B16G16R16F, the depth copy's size
uint32_t g_mk_w, g_mk_h, g_mk_frame;
float g_mk_rows[3][4];      // the frame it is in (world -> clip x, y, w)
bool g_mk_valid, g_mk_failed;
IDirect3DPixelShader9 *g_mk_ps, *g_mk_sun_ps; // (the second: LIGHTING MED / HIGH, the sun's part alone)
bool g_mk_sun_failed;

// MK_LAMP(q, h, c, o, oc): tested light q (cube sampler s1+q): its wall test into o.oc, its level shadow into envk, and
// (a lamp: brightness LB[h].c > 0) its screen-space shadow's share into T
#define MK_LAMP(q, h, c, o, oc)                                                                                                \
    "    { float z; float v = LsSoft(C" #q ", LP[" #q "], LT[" #h "]." #c ", Pw, N, rc, z); " #o "." #oc " = v;\n"                               \
    "      envk *= 1 - EnvK(v, z, LP[" #q "], LB[" #h "]." #c ", Pw, N);\n"                                                    \
    "      float3 d = LP[" #q "].xyz - Pw; float d2 = dot(d, d); float r = LR[" #h "]." #c ";\n"                               \
    "      float f = saturate(1 - d2 / (r * r)); f *= f;\n"                                                                    \
    "      float s = K.x * saturate(2 * f * saturate(dot(N, d) * rsqrt(max(d2, 1e-6)) * 4) * LB[" #h "]." #c " * v);\n"        \
    "      [branch] if (cast && CQ.x <= 0 && s > 0.01) { float t = RAY(Pw, LP[" #q "].xyz, jit); t = K.y > 0 ? t >= K.y : t; T += s * (1 - t); }\n" \
    "    }\n"

const char *kMaskPS =
    "sampler2D Z : register(s0);\n"
    "samplerCUBE C0 : register(s1); samplerCUBE C1 : register(s2); samplerCUBE C2 : register(s3); samplerCUBE C3 : register(s4);\n"
    "samplerCUBE C4 : register(s5); samplerCUBE C5 : register(s6); samplerCUBE C6 : register(s7); samplerCUBE C7 : register(s8);\n"
    "samplerCUBE C8 : register(s9); samplerCUBE C9 : register(s10);\n"
    "float4 PV[3] : register(c0);\n"  // the depth's frame: world -> clip x, y, w
    "float4 IA : register(c3);\n"     // world = IA (x w) + IB (y w) + IC w + ID (x, y: clip / w); ID = the eye
    "float4 IB : register(c4);\n"
    "float4 IC : register(c5);\n"
    "float4 ID : register(c6);\n"
    "float4 SS : register(c7);\n"     // x: the lamps' size (m, their penumbrae), y: ray length (m), z: thickness (m), w: a far glint's reach / reach
    "float4 SUN : register(c8);\n"    // world, toward the world light; w: 1 traced
    "float4 LP[10] : register(c9);\n" // the tested lights' cubes: world position, reach (0: none)
    "float4 LB[3] : register(c19);\n" // their brightness x fade (0: not a lamp - no level / screen-space shadow)
    "float4 LR[3] : register(c22);\n" // their lights' reach
    "float4 SL[4] : register(c25);\n" // the slot lights that light: world position, reach
    "float4 SW : register(c29);\n"    // their brightness (0: none)
    "float4 K : register(c30);\n"
    // stage 2: the clustered lights' texture (s11: lists, world positions, shadow-atlas tiles) and the atlas (s12) - the level
    // shadow of every lamp past the tested ones
    "sampler2D CLT : register(s11); sampler2D AT : register(s12);\n"
    "float4 CP : register(c31);\n"   // P00, P11, the depth slice's scale and bias
    "float4 CQ : register(c32);\n"   // x: on
    "float2 ClUV(float a) { float y = floor(a / 1024); return float2((a - y * 1024 + 0.5) / 1024, (y + 0.5) / 64); }\n"
    // the atlas, filtered: the 4 texels around the direction compared with ref, blended bilinearly (was one texel: stairs on
    // walls); zo: the nearest texel's distance (m)
    "float AtVis(float3 d, float t, float ref, out float zo) {\n"
    "  d /= abs(d.x) + abs(d.y) + abs(d.z) + 1e-9;\n"
    "  float2 e = d.z >= 0 ? d.xy : (1 - abs(d.yx)) * (d.xy >= 0 ? 1 : -1);\n"
    "  float ty = floor(t / 16);\n"
    "  float2 p = clamp((e * 0.5 + 0.5) * 512 - 0.5, 0, 510.999); float2 f = frac(p);\n"
    "  float2 o = (float2(t - ty * 16, ty) * 512 + p - f + 0.5) / 8192; const float s = 1.0 / 8192;\n"
    "  float4 z = float4(tex2Dlod(AT, float4(o, 0, 0)).r, tex2Dlod(AT, float4(o + float2(s, 0), 0, 0)).r,\n"
    "                    tex2Dlod(AT, float4(o + float2(0, s), 0, 0)).r, tex2Dlod(AT, float4(o + float2(s, s), 0, 0)).r);\n"
    "  zo = f.x < 0.5 ? (f.y < 0.5 ? z.x : z.z) : (f.y < 0.5 ? z.y : z.w);\n"
    "  float4 v = z > ref;\n"
    "  return AT_PCF ? lerp(lerp(v.x, v.y, f.x), lerp(v.z, v.w, f.x), f.y) : (zo > ref);\n"
    "}\n"     // x: the lamps' shadow share (LAMPSHADOW), y: hard below (LAMPHARD; 0 soft), z: the level shadow's share (ENVSHADOW), w: its length behind (ENVLEN)
    // mission 6's sun: does it reach Pw past the level (ppl_sun_map; 200 x 100 m round the camera, beyond it: yes)? 9 bilinear
    // comparisons, ~30 cm soft
    "sampler2D SMAP : register(s13); float4 SMR[3] : register(c33); float4 SMK : register(c36);\n" // SMK.x: on
    "float SunMap(float3 Pw, float3 N) {\n"
    "  float4 S = float4(Pw + N * 0.12 + SUN.xyz * 0.12, 1);\n"
    "  float3 q = float3(dot(SMR[0], S), dot(SMR[1], S), dot(SMR[2], S));\n"
    "  float2 e = abs(q.xy - 0.5) * 2; float edge = saturate((max(max(e.x, e.y), abs(q.z - 0.5) * 2) - 0.9) * 10);\n"
    "  float v = 1;\n"
    "  [branch] if (edge < 1) {\n"
    "    float2 t = q.xy * 2048 - 0.5, f = frac(t); float2 b = (t - f + 0.5) / 2048; v = 0;\n"
    "    [loop] for (int y = -1; y < 3; y++) {\n"
    "      float4 z = float4(tex2Dlod(SMAP, float4(b + float2(-1, y) / 2048, 0, 0)).r, tex2Dlod(SMAP, float4(b + float2(0, y) / 2048, 0, 0)).r,\n"
    "                        tex2Dlod(SMAP, float4(b + float2(1, y) / 2048, 0, 0)).r, tex2Dlod(SMAP, float4(b + float2(2, y) / 2048, 0, 0)).r);\n"
    "      v += dot(z >= q.z, float4(1 - f.x, 1, 1, f.x)) * (y < 0 ? 1 - f.y : y > 1 ? f.y : 1);\n"
    "    }\n"
    "    v = lerp(v / 9, 1, edge);\n"
    "  }\n"
    "  return v;\n"
    "}\n"
    // the same past the settled props alone
    "sampler2D KMAP : register(s14); float4 KMR[3] : register(c44);\n"
    "float PropMap(float3 Pw, float3 N) {\n"
    "  float4 S = float4(Pw + N * 0.12 + SUN.xyz * 0.12, 1);\n"
    "  float3 q = float3(dot(KMR[0], S), dot(KMR[1], S), dot(KMR[2], S));\n"
    "  float2 e = abs(q.xy - 0.5) * 2; float edge = saturate((max(max(e.x, e.y), abs(q.z - 0.5) * 2) - 0.9) * 10);\n"
    "  float v = 1;\n"
    "  [branch] if (edge < 1) {\n"
    "    float2 t = q.xy * 2048 - 0.5, f = frac(t); float2 b = (t - f + 0.5) / 2048; v = 0;\n"
    "    [loop] for (int y = -1; y < 3; y++) {\n"
    "      float4 z = float4(tex2Dlod(KMAP, float4(b + float2(-1, y) / 2048, 0, 0)).r, tex2Dlod(KMAP, float4(b + float2(0, y) / 2048, 0, 0)).r,\n"
    "                        tex2Dlod(KMAP, float4(b + float2(1, y) / 2048, 0, 0)).r, tex2Dlod(KMAP, float4(b + float2(2, y) / 2048, 0, 0)).r);\n"
    "      v += dot(z >= q.z, float4(1 - f.x, 1, 1, f.x)) * (y < 0 ? 1 - f.y : y > 1 ? f.y : 1);\n"
    "    }\n"
    "    v = lerp(v / 9, 1, edge);\n"
    "  }\n"
    "  return v;\n"
    "}\n"
    // how much of the sun's light falls on the surface within ~1.2 m of here (0-1; 12 single texels of both maps): between the two
    // a shadow's edge is near, and there the painted light's own edge gives way to it (ppl.cpp kBakeSwap)
    "static const float2 kWP[12] = { float2(-0.326, -0.406), float2(-0.840, -0.074), float2(-0.696, 0.457), float2(-0.203, 0.621),\n"
    "  float2(0.962, -0.195), float2(0.473, -0.480), float2(0.519, 0.767), float2(0.185, -0.893),\n"
    "  float2(0.507, 0.064), float2(0.896, 0.412), float2(-0.322, -0.933), float2(-0.792, -0.598) };\n"
    "float Wide(float3 Pw, float3 N) {\n"
    "  float3 T = normalize(cross(N, abs(N.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0))), B = cross(N, T);\n"
    "  float4 S = float4(Pw + N * 0.12 + SUN.xyz * 0.12, 1); float v = 0;\n"
    "  [loop] for (int i = 0; i < 12; i++) {\n"
    "    float4 q = float4(S.xyz + (T * kWP[i].x + B * kWP[i].y) * 1.2, 1);\n"
    "    float3 a = float3(dot(SMR[0], q), dot(SMR[1], q), dot(SMR[2], q)), b = float3(dot(KMR[0], q), dot(KMR[1], q), dot(KMR[2], q));\n"
    "    float va = tex2Dlod(SMAP, float4(a.xy, 0, 0)).r >= a.z || any(abs(a.xy - 0.5) > 0.49);\n"
    "    float vb = tex2Dlod(KMAP, float4(b.xy, 0, 0)).r >= b.z || any(abs(b.xy - 0.5) > 0.49);\n"
    "    v += va * vb;\n"
    "  }\n"
    "  return v / 12;\n"
    "}\n"
    "float2 Rot(float2 p, float2 rc) { return float2(p.x * rc.x - p.y * rc.y, p.x * rc.y + p.y * rc.x); }\n"
    // as ppl.cpp pplSsVis: the ray stepped through the depth; a step behind the stored surface by less than the
    // thickness is in an object's shadow, near ones count more; depths under 0.9 m (the gun and arms) do not cast
    "float Trace(float3 Pw, float3 Lw, float jit) {\n"
    "  float3 d = Lw - Pw; float dl = length(d);\n"
    "  float len = min(dl - 0.25, SS.y);\n"
    "  float occ = 0;\n"
    "  [branch] if (len > 0.1) {\n"
    "    d /= dl;\n"
    "    float st = len / SS_STEPS;\n"
    "    [loop] for (int i = 0; i < SS_STEPS; i++) {\n"
    "      float t = 0.06 + (i + jit) * st;\n"
    "      float4 S = float4(Pw + d * t, 1);\n"
    "      float w = dot(PV[2], S);\n"
    "      float2 uv = float2(dot(PV[0], S), dot(PV[1], S)) / max(w, 0.2) * float2(0.5, -0.5) + 0.5;\n"
    "      [branch] if (w < 0.2 || any(abs(uv - 0.5) > 0.5)) break;\n"
    "      float zs = tex2Dlod(Z, float4(uv, 0, 0)).r;\n"
    "      float dz = w - zs;\n"
    "      occ += saturate((dz - 0.03 - 0.012 * w) * 12) * saturate((SS.z - dz) * 6) * (zs > 0.9) * saturate(1.25 - t / SS.y);\n"
    "    }\n"
    "  }\n"
    "  return saturate(1 - occ * 0.6);\n"
    "}\n"
    // as ppl.cpp pplLsSoft: the centre tap, then a cross turned per pixel as wide as the penumbra the centre's blocker
    // gives; past its reach (a far glint) one tap
    "float4 ST[4] : register(c40);\n" // the slot lights' maps: where drawn from, tile (-1: not drawn yet, no light; -2: no test)
    "float4 LT[3] : register(c37);\n" // the tested lights' atlas tiles (-1: none): the walls past the cube's reach
    "float LsSoft(samplerCUBE c, float4 lp, float tl, float3 Pw, float3 Nw, float2 rc, out float zo) {\n"
    "  float3 sd = Pw - lp.xyz; float sl = length(sd);\n"
    "  float v = 1; zo = 1;\n"
    "  [branch] if (lp.w > 0 && sl < lp.w) {\n"
    "    float3 sn = sd / max(sl, 1e-4);\n"
    "    float cs = saturate(dot(Nw, -sn)); float slope = min(sqrt(1 - cs * cs) / max(cs, 0.25), 4);\n"
    "    float ref = (sl - 0.1 - 0.03 * sl) / lp.w;\n"
    "    float z0 = texCUBElod(c, float4(sd, 0)).r; zo = z0;\n"
    "    float db = min(z0 * lp.w, sl);\n"
    "    float pen = clamp(SS.x * (sl - db) / max(db, 0.1), 0.006 * sl, 0.04 * sl);\n"
    "    float3 t1 = normalize(cross(sn, abs(sn.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0))); float3 t2 = cross(sn, t1);\n"
    "    float rb = ref - slope * pen / lp.w;\n"
    "    float3 o1 = (t1 * rc.x + t2 * rc.y) * pen, o2 = (t2 * rc.x - t1 * rc.y) * pen;\n"
    "    v = ((z0 > ref) + (texCUBElod(c, float4(sd + o1, 0)).r > rb) + (texCUBElod(c, float4(sd - o1, 0)).r > rb)\n"
    "        + (texCUBElod(c, float4(sd + o2, 0)).r > rb) + (texCUBElod(c, float4(sd - o2, 0)).r > rb)) * 0.2;\n"
    "  } else if (lp.w > 0 && sl < lp.w * SS.w) {\n"
    "    float za; [branch] if (tl >= 0 && CQ.x > 0) {\n" // (the margin as ppl.cpp cl_body's: by the slant)
    "      float cs = saturate(-dot(Nw, sd) / max(sl, 1e-3));\n"
    "      v = AtVis(sd, tl, sl - 0.1 - (0.03 + 0.009 * min(sqrt(1 - cs * cs) / max(cs, 0.2), 5)) * sl, za);\n"
    "    }\n"
    "    else v = texCUBElod(c, float4(sd, 0)).r > 0.999;\n"
    "  }\n"
    "  return v;\n"
    "}\n"
    // the sun's ray to the soldiers (their middles, radius): the one it passes nearest; hits count inside his sphere only, so what
    // is painted (trees, walls) never casts from the picture. No soldier on the way: no ray
    "float4 MV[8] : register(c47);\n"
    "float SunRay(float3 Pw, float jit) {\n"
    "  float4 b = 0; float bd = 1;\n"
    "  [unroll] for (int m = 0; m < 8; m++) {\n"
    "    float3 e = MV[m].xyz - Pw; e -= SUN.xyz * clamp(dot(e, SUN.xyz), 0, SS.y);\n"
    "    float q = MV[m].w > 0 ? dot(e, e) / (MV[m].w * MV[m].w) : 9; b = q < bd ? MV[m] : b; bd = min(bd, q);\n"
    "  }\n"
    "  float occ = 0;\n"
    "  [branch] if (bd < 1) {\n"
    // (the steps go to the stretch inside his sphere. A hit: 5 to 60 cm behind what shows there - it was 3 cm + 1.2 cm a metre away
    // to 45 cm, at full weight 21 to 28 cm at 8 m and never past 10 m: soldiers in the sunlit street cast nothing)
    "    float tc = dot(b.xyz - Pw, SUN.xyz), th = sqrt(max(1 - bd, 0)) * b.w;\n"
    "    float t0 = max(tc - th, 0.06), st = max(min(tc + th, SS.y) - t0, 0) / SS_STEPS;\n"
    "    [loop] for (int i = 0; i < SS_STEPS; i++) {\n"
    "      float t = t0 + (i + jit) * st;\n"
    "      float4 S = float4(Pw + SUN.xyz * t, 1);\n"
    "      float w = dot(PV[2], S);\n"
    "      float2 uv = float2(dot(PV[0], S), dot(PV[1], S)) / max(w, 0.2) * float2(0.5, -0.5) + 0.5;\n"
    "      float zs = tex2Dlod(Z, float4(uv, 0, 0)).r;\n"
    "      float dz = w - zs;\n"
    "      occ += saturate((dz - 0.03 - 0.003 * w) * 16) * saturate((SS.z + 0.15 - dz) * 6) * (zs > 0.9)\n"
    "           * (w > 0.2 && all(abs(uv - 0.5) < 0.5));\n"
    "    }\n"
    "  }\n"
    "  return saturate(1 - occ * 0.6);\n"
    "}\n"
    // as ppl.cpp pplEnvK: the share of the baked light a tested lamp's level shadow takes here
    "float EnvK(float vis, float z, float4 lp, float b, float3 Pw, float3 Nw) {\n"
    "  float3 sd = Pw - lp.xyz; float sl = length(sd); float r2 = lp.w * lp.w;\n"
    "  float f = saturate(1 - sl * sl / max(r2, 1e-4)); f *= f;\n"
    "  float fac = saturate(dot(Nw, -sd / max(sl, 1e-4)) * 4);\n"
    "  return K.z * saturate(2 * f * b * fac) * (1 - vis) * saturate(K.w - (sl - z * lp.w)) * (sl < lp.w);\n"
    "}\n"
    "#ifdef FLAT\n"
    "#define RAY(a, b, c) 1\n"
    "#else\n"
    "#define RAY(a, b, c) Trace(a, b, c)\n"
    "#endif\n"
    "#ifdef SUNONLY\n" // (LIGHTING MED / HIGH: r the sun's shadow, g Wide, b the sun past the level, a the depth)
    "float4 main(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {\n"
    "  float w = tex2Dlod(Z, float4(uv, 0, 0)).r;\n"
    "  float2 n = float2(uv.x * 2 - 1, 1 - uv.y * 2) * w;\n"
    "  float3 Pw = IA.xyz * n.x + IB.xyz * n.y + IC.xyz * w + ID.xyz;\n"
    "  float3 N = cross(ddx(Pw), ddy(Pw)); N *= rsqrt(max(dot(N, N), 1e-12));\n"
    "  N = dot(N, ID.xyz - Pw) < 0 ? -N : N;\n"
    "  float4 o = float4(1, 1, 1, w);\n"
    "  [branch] if (w > 0.05 && w < 2000) {\n"
    "    float jit = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715))));\n"
    "    float lv = 1, pv = 1;\n"
    "    [branch] if (SMK.x > 0) lv = SunMap(Pw, N);\n"
    "    [branch] if (SMK.y > 0 && lv > 0.01) pv = PropMap(Pw, N);\n"
    "    [branch] if (w > 0.9 && SUN.w > 0 && lv > 0.01) { float t = SunRay(Pw, jit); pv = min(K.y > 0 ? t >= K.y : t, pv); }\n"
    "    o.r = SMK.y > 0 ? 1 - (1 - pv) * lv : pv; o.b = lv;\n"
    "    [branch] if (SMK.z > 0 && dot(N, SUN.xyz) > 0.05) o.g = Wide(Pw, N);\n"
    "  }\n"
    "  return o;\n"
    "}\n"
    "#else\n"
    "struct MkOut { float4 c0 : COLOR0; float4 c1 : COLOR1; float4 c2 : COLOR2; float4 c3 : COLOR3; };\n"
    "MkOut main(float2 uv : TEXCOORD0, float2 vpos : VPOS) {\n"
    "  float w = tex2Dlod(Z, float4(uv, 0, 0)).r;\n"
    "  float2 n = float2(uv.x * 2 - 1, 1 - uv.y * 2) * w;\n"
    "  float3 Pw = IA.xyz * n.x + IB.xyz * n.y + IC.xyz * w + ID.xyz;\n"
    "  float3 N = cross(ddx(Pw), ddy(Pw)); N *= rsqrt(max(dot(N, N), 1e-12));\n" // (the depth's own facets)
    "  N = dot(N, ID.xyz - Pw) < 0 ? -N : N;\n"
    "  MkOut o;\n"
    "  o.c0 = float4(1, 0, 1, w); o.c1 = 1; o.c2 = 1; o.c3 = 1;\n"
    "  [branch] if (w > 0.05 && w < 2000) {\n"
    "    float jit = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715))));\n"
    "    float2 rc; sincos(jit * 6.2831853, rc.y, rc.x);\n"
    "    bool cast = w > 0.9;\n" // (the gun and arms: wall tests only)
    // the sun's light where the level lets it through (c3.a) - and there alone the shadow of what is not in the baked light: the
    // settled props' (their map) and soldiers' and falling things' (the ray), in or out as the lamps' (owner "hard shadows").
    // Mission 6's map (SMK.y 0) holds the props too
    "    float lv = 1, pv = 1;\n"
    "    [branch] if (SMK.x > 0) lv = SunMap(Pw, N);\n"
    "    [branch] if (SMK.y > 0 && lv > 0.01) pv = PropMap(Pw, N);\n"
    "    o.c3.a = lv;\n"
    "    [branch] if (cast && SUN.w > 0 && lv > 0.01) { float t = SunRay(Pw, jit); pv = min(K.y > 0 ? t >= K.y : t, pv); }\n"
    "    o.c0.r = SMK.y > 0 ? 1 - (1 - pv) * lv : pv;\n"
    "    [branch] if (SMK.z > 0 && dot(N, SUN.xyz) > 0.05) o.c3.b = Wide(Pw, N);\n"
    "    float T = 0, envk = 1;\n"
    MK_LAMP(0, 0, x, o.c1, x) MK_LAMP(1, 0, y, o.c1, y) MK_LAMP(2, 0, z, o.c1, z) MK_LAMP(3, 0, w, o.c1, w)
    MK_LAMP(4, 1, x, o.c2, x) MK_LAMP(5, 1, y, o.c2, y) MK_LAMP(6, 1, z, o.c2, z) MK_LAMP(7, 1, w, o.c2, w)
    "#ifndef FLAT\n" // (Wine's compiler: mask_job)
    "    [branch] if (CQ.x > 0) {\n" // every other lamp in this texel's region: its atlas map's level shadow
    "      float2 nd = float2(uv.x * 2 - 1, 1 - uv.y * 2);\n"
    "      float2 ct = clamp(floor((nd * float2(0.5, -0.5) + 0.5) * float2(32, 18)), 0, float2(31, 17));\n"
    "      float cz = clamp(floor(log(max(w, 0.05)) * CP.z + CP.w), 0, 15);\n"
    "      float4 hd = tex2Dlod(CLT, float4(ClUV(2048 + ct.x + 32 * (ct.y + 18 * cz)), 0, 0));\n"
    "      float4 bs = 0; float3 bp0 = 0, bp1 = 0, bp2 = 0;\n" // the 3 strongest lamps' shares (and the 4th's, w), their positions
    "      [loop] for (int lj = 0; lj < 64; lj += 4) {\n"
    "        if (lj >= hd.y) break;\n"
    "        float4 ids = tex2Dlod(CLT, float4(ClUV(11264 + (hd.x + lj) * 0.25), 0, 0));\n"
    "        [loop] for (int lu = 0; lu < 4; lu++) {\n"
    "          if (lj + lu >= hd.y) break;\n"
    "          float id = ids.x; ids = ids.yzwx;\n"
    "          float4 Wd = tex2Dlod(CLT, float4(ClUV(id * 4 + 2), 0, 0)), Xd = tex2Dlod(CLT, float4(ClUV(id * 4 + 3), 0, 0));\n"
    "          float3 sd = Pw - Wd.xyz; float sl = length(sd);\n"
    "          float fq = saturate(1 - sl * sl / (Xd.x * Xd.x)); fq *= fq;\n"
    "          float pre = 2 * fq * saturate(dot(N, -sd) / max(sl, 1e-4) * 4) * Xd.y * max(K.x, K.z);\n"
    // (a lamp too faint here - facing away, at the edge of its reach - reads no atlas: its share would be < 0.5 %)
    "          [branch] if (Xd.y > 0 && Wd.w >= 0 && sl < Xd.x && pre > 0.005) {\n" // (the atlas in metres; 60000: nothing within reach)
    "            float zm; float vis = AtVis(sd, floor(Wd.w), sl - 0.1 - 0.03 * sl, zm);\n"
    "            if (Xd.z < 0.5) envk *= 1 - EnvK(vis, min(zm / Xd.x, 1), float4(Wd.xyz, Xd.x), Xd.y * Xd.w, Pw, N);\n"
    // stage 3: its screen-space shadow's share here (as the tested lamps': falloff x facing x brightness x its wall test,
    // fading in with its map) - the 3 strongest at this texel get a ray (was: the 8 nearest tested lamps, for the screen)
    "            float f = saturate(1 - sl * sl / (Xd.x * Xd.x)); f *= f;\n"
    "            float s = K.x * saturate(2 * f * saturate(dot(N, -sd) / max(sl, 1e-4) * 4) * Xd.y * vis * (Wd.w - floor(Wd.w)) / 0.99);\n"
    "            [flatten] if (s > bs.z) {\n"
    "              bs.w = bs.z;\n"
    "              [flatten] if (s > bs.x) bs.xyz = float3(s, bs.xy), bp2 = bp1, bp1 = bp0, bp0 = Wd.xyz;\n"
    "              else [flatten] if (s > bs.y) bs.yz = float2(s, bs.y), bp2 = bp1, bp1 = Wd.xyz;\n"
    "              else bs.z = s, bp2 = Wd.xyz;\n"
    "            } else bs.w = max(bs.w, s);\n"
    "          }\n"
    "        }\n"
    "      }\n"
    // their rays; the third's weight eases out as the fourth comes level (a lamp entering the 3 does not pop its shadow in)
    "      [branch] if (cast && bs.x > 0.01) { float t = Trace(Pw, bp0, jit); t = K.y > 0 ? t >= K.y : t; T += bs.x * (1 - t); }\n"
    "      [branch] if (cast && bs.y > 0.01) { float t = Trace(Pw, bp1, jit); t = K.y > 0 ? t >= K.y : t; T += bs.y * (1 - t); }\n"
    "      [branch] if (cast && bs.z > 0.01) { float t = Trace(Pw, bp2, jit); t = K.y > 0 ? t >= K.y : t; T += bs.z * (1 - t) * saturate((bs.z - bs.w) / max(bs.z * 0.5, 1e-4)); }\n"
    "    }\n"
    "#endif\n"
    "    o.c0.g = saturate(T); o.c3.g = envk;\n"
    "    float num = 0, den = 0, wn = 0;\n"
    "    [unroll] for (int i = 0; i < 4; i++) {\n"
    "      float3 d = SL[i].xyz - Pw; float a = saturate(1 - dot(d, d) / (SL[i].w * SL[i].w)); a *= a * SW[i];\n"
    "      [branch] if (cast && a > 0.005) {\n"
    // (its wall test; the shares weighted by each light's own here: their sum is right, whichever of them a wall stops)
    "        float wv = ST[i].w < -1.5;\n"
    "        [branch] if (ST[i].w >= 0) {\n"
    "          float3 sd = Pw - ST[i].xyz; float sl = length(sd), za, cs = saturate(-dot(N, sd) / max(sl, 1e-3));\n"
    "          wv = AtVis(sd, ST[i].w, sl - 0.1 - (0.03 + 0.009 * min(sqrt(1 - cs * cs) / max(cs, 0.2), 5)) * sl, za);\n"
    "        }\n"
    "        num += a * RAY(Pw, SL[i].xyz, jit); wn += a * wv; den += a;\n"
    "      }\n"
    "    }\n"
    "    o.c0.b = den > 0 ? num / den : 1; o.c3.r = den > 0 ? wn / den : 1;\n"
    "  }\n"
    "  return o;\n"
    "}\n"
    "#endif\n";

// the inverse of the depth frame's rows: world = A (x w) + B (y w) + C w + D
bool invert_rows(const float r[3][4], float out[4][4])
{
    const float a = r[0][0], b = r[0][1], c = r[0][2], d = r[1][0], e = r[1][1], f = r[1][2], g = r[2][0], h = r[2][1], i = r[2][2];
    const float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    if (!(fabsf(det) > 1e-12f)) return false;
    const float m[3][3] = {{A / det, -(b * i - c * h) / det, (b * f - c * e) / det},
                           {B / det, (a * i - c * g) / det, -(a * f - c * d) / det},
                           {C / det, -(a * h - b * g) / det, (a * e - b * d) / det}}; // M^-1 (rows: world x, y, z)
    memset(out, 0, sizeof(float) * 16);
    for (int k = 0; k < 3; k++) {
        out[0][k] = m[k][0], out[1][k] = m[k][1], out[2][k] = m[k][2];
        out[3][k] = -(m[k][0] * r[0][3] + m[k][1] * r[1][3] + m[k][2] * r[2][3]);
    }
    return true;
}
} // namespace

// BLACK_PPL_SSMASK=0, or a device without 4 render targets at once / RGBA16F targets: the per-pixel traces and taps
bool ppl_mask_on()
{
    static int on = -1;
    if (on >= 0) return on != 0;
    if (getenv("BLACK_PPL_SSMASK") && getenv("BLACK_PPL_SSMASK")[0] == '0') return (on = 0) != 0;
    IDirect3DDevice9 *d = host3d::dev();
    if (!d) return false; // (asked again later)
    D3DCAPS9 caps = {};
    IDirect3D9 *d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp = {};
    D3DDISPLAYMODE dm = {};
    bool ok = SUCCEEDED(d->GetDeviceCaps(&caps)) && caps.NumSimultaneousRTs >= kMk && SUCCEEDED(d->GetDirect3D(&d3d)) && d3d &&
              SUCCEEDED(d->GetCreationParameters(&cp)) && SUCCEEDED(d->GetDisplayMode(0, &dm)) &&
              SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, dm.Format, D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F));
    if (d3d) d3d->Release();
    logf("[ppl] shadow mask: %s (%lu render targets at once)", ok ? "on" : "not supported here - the per-pixel traces", caps.NumSimultaneousRTs);
    on = ok ? 1 : 0;
    return ok;
}

static std::function<void(ShaderBuild &)> mask_job(int steps, bool sunonly = false)
{
    std::string src = std::string(sunonly ? "#define SUNONLY 1\n" : "") + kMaskPS;
    char v[16];
    snprintf(v, sizeof v, "%d", steps);
    for (size_t q; (q = src.find("SS_STEPS")) != std::string::npos;) src.replace(q, 8, v);
    const char *pcf = getenv("BLACK_PPL_ATPCF") && getenv("BLACK_PPL_ATPCF")[0] == '0' ? "false" : "true"; // (tests: =0 one atlas tap)
    for (size_t q; (q = src.find("AT_PCF")) != std::string::npos;) src.replace(q, 6, pcf);
    return [src](ShaderBuild &r) {
        r.ok = compile_cached(src, "ppl_mask_ps", {"ps_3_0"}, r.code, r.errors);
        if (r.ok) return;
        // Wine's compiler (Proton) has no texCUBElod and builds no loop it cannot unroll: the mask failed there, and with it every wall
        // test and the sun's map - light shone through walls. (Its test runs passed: their store held this shader from Windows' compiler.)
        // Unrolled it was 15000 instructions; without the lists' lamps (its light pass has none: ppl_sm3_flat) and the lamps' and
        // gunfire's rays 3500, all the wall tests and the sun's and props' maps kept.
        r.flat = true, r.errors.clear();
        r.ok = compile_cached("#define FLAT 1\n#define loop unroll\n"
                              "#define texCUBElod(s, c) texCUBEgrad(s, (c).xyz, float3(0, 0, 0), float3(0, 0, 0))\n" + src, "ppl_mask_ps", {"ps_3_0"}, r.code, r.errors);
    };
}

// From the menu on: its shader built beside the game
void ppl_mask_prepare()
{
    ShaderBuild r;
    if (ppl_sun_pass_now()) {
        if (!g_mk_sun_ps && !g_mk_sun_failed && !shader_job_known("ppl_mask_sun")) (void)shader_job("ppl_mask_sun", mask_job(ppl_ss_steps(), true), r, JobWait::Early);
        return;
    }
    if (g_mk_ps || g_mk_failed || !ppl_ultra_shader() || !ppl_mask_on() || shader_job_known("ppl_mask_ps")) return;
    (void)shader_job("ppl_mask_ps", mask_job(ppl_ss_steps()), r, JobWait::Early);
}

void ppl_mask_build(const PplMaskIn &in)
{
    g_mk_valid = false;
    if ((in.sunonly ? g_mk_sun_failed : g_mk_failed) || !ppl_mask_on()) return;
    const int nt = in.sunonly ? 1 : kMk; // its targets
    IDirect3DPixelShader9 *&ps = in.sunonly ? g_mk_sun_ps : g_mk_ps;
    float rows[3][4];
    IDirect3DTexture9 *dt = ppl_depth_tex(rows);
    if (!dt) return;
    float inv[4][4];
    if (!invert_rows(rows, inv)) return;
    IDirect3DDevice9 *d = host3d::dev();
    D3DSURFACE_DESC dd;
    if (FAILED(dt->GetLevelDesc(0, &dd))) return;
    if (g_mk[0] && (g_mk_w != dd.Width || g_mk_h != dd.Height)) ppl_mask_release();
    for (int t = 0; t < nt; t++)
        if (!g_mk[t] && FAILED(d->CreateTexture(dd.Width, dd.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_mk[t], nullptr))) {
            (in.sunonly ? g_mk_sun_failed : g_mk_failed) = true;
            logf("[ppl] shadow mask: no A16B16G16R16F target (%ux%u) - the screen-space shadows and lamps' wall tests are off", dd.Width, dd.Height);
            ppl_mask_release();
            return;
        }
    g_mk_w = dd.Width, g_mk_h = dd.Height;
    if (!ps) {
        ShaderBuild r; // (built beside the game: no screen-space shadows until it is there)
        if (!shader_job(in.sunonly ? "ppl_mask_sun" : "ppl_mask_ps", mask_job(in.steps, in.sunonly), r, ps_level_coming_up() ? JobWait::Wait : JobWait::None)) return;
        const std::vector<uint8_t> &code = r.code;
        const std::string &errors = r.errors;
        if (!r.ok || FAILED(d->CreatePixelShader((const DWORD *)code.data(), &ps))) {
            (in.sunonly ? g_mk_sun_failed : g_mk_failed) = true;
            logf("[ppl] shadow mask: the shader failed - the screen-space shadows and lamps' wall tests are off: %s", errors.c_str());
            return;
        }
        logf("[ppl] shadow mask: %ux%u, %d targets, %d steps a ray%s", g_mk_w, g_mk_h, nt, in.steps, r.flat ? " (the unrolled form: wall tests and maps, no lamp rays)" : "");
    }
    IDirect3DSurface9 *target[kMk] = {};
    for (int t = 0; t < nt; t++)
        if (FAILED(g_mk[t]->GetSurfaceLevel(0, &target[t]))) {
            for (IDirect3DSurface9 *s : target) if (s) s->Release();
            return;
        }
    IDirect3DSurface9 *old_rt = nullptr, *old_z = nullptr;
    D3DVIEWPORT9 old_vp;
    DWORD old_scissor = 0;
    d->GetRenderTarget(0, &old_rt);
    d->GetDepthStencilSurface(&old_z);
    d->GetViewport(&old_vp);
    d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_scissor);
    for (DWORD st = 0; st < 16; st++) d->SetTexture(st, nullptr);
    for (int t = 0; t < nt; t++) d->SetRenderTarget(t, target[t]);
    d->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = {0, 0, g_mk_w, g_mk_h, 0.0f, 1.0f};
    d->SetViewport(&vp);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF);
    d->SetRenderState(D3DRS_COLORWRITEENABLE2, 0xF);
    d->SetRenderState(D3DRS_COLORWRITEENABLE3, 0xF);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(ps);
    auto samp = [&](DWORD st, IDirect3DBaseTexture9 *t) {
        d->SetTexture(st, t);
        d->SetSamplerState(st, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d->SetSamplerState(st, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d->SetSamplerState(st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        d->SetSamplerState(st, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d->SetSamplerState(st, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        d->SetSamplerState(st, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
        d->SetSamplerState(st, D3DSAMP_SRGBTEXTURE, FALSE);
    };
    samp(0, dt);
    float c[55][4] = {};
    memcpy(c[0], rows, sizeof rows);
    memcpy(c[3], inv, sizeof inv);
    c[7][0] = in.soft, c[7][1] = in.ss_len, c[7][2] = in.ss_thick, c[7][3] = in.glint_fr;
    memcpy(c[8], in.sun, 16);
    for (int q = 0; q < kMaskLamps; q++) {
        const bool on = in.cube[q] && in.lp[q][3] > 0.0f;
        if (on) memcpy(c[9 + q], in.lp[q], 16), samp(1 + q, in.cube[q]);
        c[19 + q / 4][q % 4] = on ? in.lb[q] : 0.0f;
        c[22 + q / 4][q % 4] = on && in.lr[q] > 0.0f ? in.lr[q] : 1.0f;
        c[37 + q / 4][q % 4] = on ? in.lt[q] : -1.0f;
    }
    for (int i = 0; i < 4; i++) {
        memcpy(c[25 + i], in.sl[i], 16);
        if (!(c[25 + i][3] > 0.0f)) c[25 + i][3] = 1.0f;
        c[29][i] = in.sl[i][3] > 0.0f ? in.sw[i] : 0.0f;
    }
    c[30][0] = in.lampsh, c[30][1] = in.hard, c[30][2] = in.env_share, c[30][3] = in.env_len;
    if (in.atlas) samp(12, in.atlas);
    if (in.cl && in.atlas) { // stage 2
        samp(11, in.cl);
        memcpy(c[31], in.cl_consts, 16), c[32][0] = 1.0f;
    }
    if (in.sunmap) samp(13, in.sunmap), memcpy(c[33], in.sm, sizeof in.sm), c[36][0] = 1.0f;
    if (in.sunmap && in.propmap) samp(14, in.propmap), memcpy(c[44], in.pm, sizeof in.pm), c[36][1] = 1.0f, c[36][2] = in.swap ? 1.0f : 0.0f;
    memcpy(c[40], in.st, sizeof in.st);
    memcpy(c[47], in.mv, sizeof in.mv);
    d->SetPixelShaderConstantF(0, &c[0][0], 55);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    const float x0 = -0.5f, y0 = -0.5f, x1 = (float)g_mk_w - 0.5f, y1 = (float)g_mk_h - 0.5f;
    const float quad[4][6] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
    for (DWORD st = 0; st < 16; st++) d->SetTexture(st, nullptr);
    for (int t = 1; t < nt; t++) d->SetRenderTarget(t, nullptr);
    d->SetRenderTarget(0, old_rt);
    d->SetDepthStencilSurface(old_z);
    d->SetViewport(&old_vp);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_scissor);
    if (old_rt) old_rt->Release();
    if (old_z) old_z->Release();
    for (IDirect3DSurface9 *s : target) if (s) s->Release();
    forget_sent_state(); // every render / sampler / texture state and shader is sent again by the next draw
    memcpy(g_mk_rows, rows, sizeof rows);
    g_mk_valid = true;
    g_mk_frame = g_frame_count.load();
}

IDirect3DTexture9 *ppl_mask_tex(float rows[3][4], float size[4], IDirect3DTexture9 *more[3])
{
    for (int t = 0; t < 3; t++) more[t] = nullptr;
    if (!g_mk_valid || !g_mk[0] || g_frame_count.load() - g_mk_frame > 3) return nullptr;
    memcpy(rows, g_mk_rows, sizeof g_mk_rows);
    size[0] = (float)g_mk_w, size[1] = (float)g_mk_h, size[2] = 1.0f / (float)g_mk_w, size[3] = 1.0f / (float)g_mk_h;
    for (int t = 0; t < 3; t++) more[t] = g_mk[1 + t];
    return g_mk[0];
}

void ppl_mask_release()
{
    for (IDirect3DTexture9 *&t : g_mk) {
        if (t) t->Release();
        t = nullptr;
    }
    g_mk_valid = false;
}

} // namespace xd3d
