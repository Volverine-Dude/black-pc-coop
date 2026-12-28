// Draw calls and state application. State lives in the Xbox arrays (render_state(), texture_state())
// because game code writes them directly; it is translated to D3D9 at each draw (with a cache of what
// was last sent).
#include "d3d/draw.h"

#include "d3d/device.h"
#include "d3d/dispatch.h"
#include "d3d/host.h"
#include "d3d/shader_cache.h"
#include "d3d/nv2a_psh.h"
#include "d3d/pshader.h"
#include "d3d/ppl.h"
#include "d3d/pushbuf.h"
#include "d3d/state.h"
#include "d3d/vshader.h"
#include "fov.h"
#include "perf.h"
#include "coop/coop.h"
#include "blood.h"
#include <cmath>
#include <cstdio>

#include <emmintrin.h>
#include <wincodec.h>

#include <cstring>
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace xd3d {

IDirect3DTexture9 *rt_texture_for(const PixelContainer *tex, uint32_t draw_serial, bool linear); // device.cpp
uint32_t g_draw_serial; // increments per draw (render-target snapshots are shared within a draw)
uint32_t backbuffer_data();
uint32_t depthbuffer_data();
// --debug-frame N[-M]: true while frame N (or any frame up to M) is being built
bool debug_frame_active()
{
    uint32_t f = g_frame_count + 1;
    if (!g_cfg.debug_frame) return false;
    return g_cfg.debug_frame_end ? (f >= g_cfg.debug_frame && f <= g_cfg.debug_frame_end) : f == g_cfg.debug_frame;
}

// ---- enum conversions ----

D3DCMPFUNC conv_cmp(uint32_t v) { return (v >= 0x200 && v <= 0x207) ? (D3DCMPFUNC)(v - 0x200 + 1) : D3DCMP_ALWAYS; }

D3DBLEND conv_blend(uint32_t v)
{
    switch (v) {
    case 0: return D3DBLEND_ZERO;
    case 1: return D3DBLEND_ONE;
    case 0x300: return D3DBLEND_SRCCOLOR;
    case 0x301: return D3DBLEND_INVSRCCOLOR;
    case 0x302: return D3DBLEND_SRCALPHA;
    case 0x303: return D3DBLEND_INVSRCALPHA;
    case 0x304: return D3DBLEND_DESTALPHA;
    case 0x305: return D3DBLEND_INVDESTALPHA;
    case 0x306: return D3DBLEND_DESTCOLOR;
    case 0x307: return D3DBLEND_INVDESTCOLOR;
    case 0x308: return D3DBLEND_SRCALPHASAT;
    case 0x8001: case 0x8003: return D3DBLEND_BLENDFACTOR;
    case 0x8002: case 0x8004: return D3DBLEND_INVBLENDFACTOR;
    default: return D3DBLEND_ONE;
    }
}

D3DBLENDOP conv_blendop(uint32_t v)
{
    switch (v) {
    case 0x800A: return D3DBLENDOP_SUBTRACT;
    case 0x800B: return D3DBLENDOP_REVSUBTRACT;
    case 0x8007: return D3DBLENDOP_MIN;
    case 0x8008: return D3DBLENDOP_MAX;
    default: return D3DBLENDOP_ADD;
    }
}

D3DSTENCILOP conv_stencilop(uint32_t v)
{
    switch (v) {
    case 0: return D3DSTENCILOP_ZERO;
    case 0x1E01: return D3DSTENCILOP_REPLACE;
    case 0x1E02: return D3DSTENCILOP_INCRSAT;
    case 0x1E03: return D3DSTENCILOP_DECRSAT;
    case 0x150A: return D3DSTENCILOP_INVERT;
    case 0x8507: return D3DSTENCILOP_INCR;
    case 0x8508: return D3DSTENCILOP_DECR;
    default: return D3DSTENCILOP_KEEP;
    }
}

D3DTEXTUREOP conv_texop(uint32_t v)
{
    static const D3DTEXTUREOP map[] = {
        D3DTOP_DISABLE, D3DTOP_DISABLE, D3DTOP_SELECTARG1, D3DTOP_SELECTARG2, D3DTOP_MODULATE, D3DTOP_MODULATE2X,
        D3DTOP_MODULATE4X, D3DTOP_ADD, D3DTOP_ADDSIGNED, D3DTOP_ADDSIGNED2X, D3DTOP_SUBTRACT, D3DTOP_ADDSMOOTH,
        D3DTOP_BLENDDIFFUSEALPHA, D3DTOP_BLENDCURRENTALPHA, D3DTOP_BLENDTEXTUREALPHA, D3DTOP_BLENDFACTORALPHA,
        D3DTOP_BLENDTEXTUREALPHAPM, D3DTOP_PREMODULATE, D3DTOP_MODULATEALPHA_ADDCOLOR, D3DTOP_MODULATECOLOR_ADDALPHA,
        D3DTOP_MODULATEINVALPHA_ADDCOLOR, D3DTOP_MODULATEINVCOLOR_ADDALPHA, D3DTOP_DOTPRODUCT3, D3DTOP_MULTIPLYADD,
        D3DTOP_LERP, D3DTOP_BUMPENVMAP, D3DTOP_BUMPENVMAPLUMINANCE};
    return v < sizeof map / sizeof map[0] ? map[v] : D3DTOP_MODULATE;
}

D3DTEXTUREADDRESS conv_address(uint32_t v)
{
    switch (v) {
    case 2: return D3DTADDRESS_MIRROR;
    case 3: case 5: return D3DTADDRESS_CLAMP;
    case 4: return D3DTADDRESS_BORDER;
    default: return D3DTADDRESS_WRAP;
    }
}

DWORD conv_colorwrite(uint32_t v)
{
    DWORD r = 0;
    if (v & 0x00010000) r |= D3DCOLORWRITEENABLE_RED;
    if (v & 0x00000100) r |= D3DCOLORWRITEENABLE_GREEN;
    if (v & 0x00000001) r |= D3DCOLORWRITEENABLE_BLUE;
    if (v & 0x01000000) r |= D3DCOLORWRITEENABLE_ALPHA;
    return r;
}

static D3DCULL conv_cull(uint32_t cull)
{
    if (cull == 0) return D3DCULL_NONE;
    return cull == 0x900 ? D3DCULL_CW : D3DCULL_CCW;
}

// ---- defaults (what the original CreateDevice sets up) ----

static float as_float(uint32_t v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static uint32_t f2u(float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

void init_default_states()
{
    uint32_t *rs = render_state();
    rs[XRS_ZFUNC] = 0x203;
    rs[XRS_ALPHAFUNC] = 0x207;
    rs[XRS_SRCBLEND] = 1;
    rs[XRS_DESTBLEND] = 0;
    rs[XRS_ZWRITEENABLE] = 1;
    rs[XRS_SHADEMODE] = 0x1D01;
    rs[XRS_COLORWRITEENABLE] = 0x01010101;
    rs[XRS_STENCILZFAIL] = rs[XRS_STENCILPASS] = rs[XRS_STENCILFAIL] = 0x1E00;
    rs[XRS_STENCILFUNC] = 0x207;
    rs[XRS_STENCILMASK] = rs[XRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    rs[XRS_BLENDOP] = 0x8006;
    rs[XRS_FOGEND] = f2u(1.0f);
    rs[XRS_FOGDENSITY] = f2u(1.0f);
    rs[XRS_LIGHTING] = 1;
    rs[XRS_LOCALVIEWER] = 1;
    rs[XRS_COLORVERTEX] = 1;
    rs[XRS_SPECULARMATERIALSOURCE] = 2;
    rs[XRS_DIFFUSEMATERIALSOURCE] = 1;
    rs[XRS_POINTSIZE] = f2u(1.0f);
    rs[XRS_FILLMODE] = rs[XRS_BACKFILLMODE] = 0x1B02;
    rs[XRS_ZENABLE] = 1;
    rs[XRS_FRONTFACE] = 0x900;
    rs[XRS_CULLMODE] = 0x901;
    rs[XRS_TEXTUREFACTOR] = 0xFFFFFFFF;
    rs[XRS_MULTISAMPLEMASK] = 0xFFFFFFFF;
    for (int s = 0; s < 4; s++) {
        uint32_t *ts = texture_state(s);
        ts[0] = ts[1] = ts[2] = 1;   // ADDRESSU/V/W = WRAP
        ts[3] = ts[4] = 2;           // MAG/MIN = LINEAR
        ts[5] = 0;                   // MIPFILTER = NONE
        ts[8] = 1;                   // MAXANISOTROPY
        ts[12] = s == 0 ? 4 : 1;     // COLOROP: MODULATE / DISABLE
        ts[14] = 2;                  // COLORARG1 = TEXTURE
        ts[15] = 1;                  // COLORARG2 = CURRENT
        ts[16] = s == 0 ? 2 : 1;     // ALPHAOP: SELECTARG1 / DISABLE
        ts[18] = 2;                  // ALPHAARG1 = TEXTURE
        ts[19] = 1;                  // ALPHAARG2 = CURRENT
        ts[20] = 1;                  // RESULTARG = CURRENT
        ts[28] = (uint32_t)s;        // TEXCOORDINDEX
    }
}

// ---- state application ----

extern "C" volatile uint8_t g_fov_viewmodel; // fov.cpp: set while the first-person gun list draws

namespace {

uint32_t g_rs_sent[XRS_MAX];
bool g_rs_valid[XRS_MAX];
uint32_t g_ts_sent[4][32];
bool g_ts_valid[4][32];
IDirect3DBaseTexture9 *g_tex_sent[4];

// The game's state arrays for the draw being set up (render_state() / texture_state() look the address up on every call).
const uint32_t *g_rs_now, *g_ts_now;

template <typename F> void on_change(uint32_t state, F apply)
{
    uint32_t v = g_rs_now[state];
    if (g_rs_valid[state] && g_rs_sent[state] == v) return;
    g_rs_valid[state] = true;
    g_rs_sent[state] = v;
    apply(v);
}

void apply_render_states(IDirect3DDevice9 *d)
{
    g_rs_now = render_state();
    auto set = [&](D3DRENDERSTATETYPE s, DWORD v) { d->SetRenderState(s, v); };
    on_change(XRS_ZENABLE, [&](uint32_t v) { set(D3DRS_ZENABLE, v); });
    on_change(XRS_ZFUNC, [&](uint32_t v) { set(D3DRS_ZFUNC, conv_cmp(v)); });
    on_change(XRS_ZWRITEENABLE, [&](uint32_t v) { set(D3DRS_ZWRITEENABLE, v != 0); });
    on_change(XRS_ALPHATESTENABLE, [&](uint32_t v) { set(D3DRS_ALPHATESTENABLE, v != 0); });
    on_change(XRS_ALPHAFUNC, [&](uint32_t v) { set(D3DRS_ALPHAFUNC, conv_cmp(v)); });
    on_change(XRS_ALPHAREF, [&](uint32_t v) { set(D3DRS_ALPHAREF, v & 0xFF); });
    on_change(XRS_ALPHABLENDENABLE, [&](uint32_t v) { set(D3DRS_ALPHABLENDENABLE, v != 0); });
    on_change(XRS_SRCBLEND, [&](uint32_t v) { set(D3DRS_SRCBLEND, conv_blend(v)); });
    on_change(XRS_DESTBLEND, [&](uint32_t v) { set(D3DRS_DESTBLEND, conv_blend(v)); });
    on_change(XRS_BLENDOP, [&](uint32_t v) { set(D3DRS_BLENDOP, conv_blendop(v)); });
    on_change(XRS_BLENDCOLOR, [&](uint32_t v) { set(D3DRS_BLENDFACTOR, v); });
    on_change(XRS_DITHERENABLE, [&](uint32_t v) { set(D3DRS_DITHERENABLE, v != 0); });
    on_change(XRS_SHADEMODE, [&](uint32_t v) { set(D3DRS_SHADEMODE, v == 0x1D00 ? D3DSHADE_FLAT : D3DSHADE_GOURAUD); });
    on_change(XRS_COLORWRITEENABLE, [&](uint32_t v) { set(D3DRS_COLORWRITEENABLE, conv_colorwrite(v)); });
    on_change(XRS_STENCILENABLE, [&](uint32_t v) { set(D3DRS_STENCILENABLE, v != 0); });
    on_change(XRS_STENCILFUNC, [&](uint32_t v) { set(D3DRS_STENCILFUNC, conv_cmp(v)); });
    on_change(XRS_STENCILREF, [&](uint32_t v) { set(D3DRS_STENCILREF, v); });
    on_change(XRS_STENCILMASK, [&](uint32_t v) { set(D3DRS_STENCILMASK, v); });
    on_change(XRS_STENCILWRITEMASK, [&](uint32_t v) { set(D3DRS_STENCILWRITEMASK, v); });
    on_change(XRS_STENCILFAIL, [&](uint32_t v) { set(D3DRS_STENCILFAIL, conv_stencilop(v)); });
    on_change(XRS_STENCILZFAIL, [&](uint32_t v) { set(D3DRS_STENCILZFAIL, conv_stencilop(v)); });
    on_change(XRS_STENCILPASS, [&](uint32_t v) { set(D3DRS_STENCILPASS, conv_stencilop(v)); });
    on_change(XRS_CULLMODE, [&](uint32_t v) { set(D3DRS_CULLMODE, conv_cull(v)); });
    on_change(XRS_FILLMODE, [&](uint32_t v) {
        set(D3DRS_FILLMODE, v == 0x1B00 ? D3DFILL_POINT : v == 0x1B01 ? D3DFILL_WIREFRAME : D3DFILL_SOLID);
    });
    on_change(XRS_FOGENABLE, [&](uint32_t v) { set(D3DRS_FOGENABLE, v != 0); });
    on_change(XRS_FOGSTART, [&](uint32_t v) { set(D3DRS_FOGSTART, v); });
    on_change(XRS_FOGEND, [&](uint32_t v) { set(D3DRS_FOGEND, v); });
    on_change(XRS_FOGDENSITY, [&](uint32_t v) { set(D3DRS_FOGDENSITY, v); });
    on_change(XRS_FOGCOLOR, [&](uint32_t v) { set(D3DRS_FOGCOLOR, v); });
    on_change(XRS_RANGEFOGENABLE, [&](uint32_t v) { set(D3DRS_RANGEFOGENABLE, v != 0); });
    on_change(XRS_LIGHTING, [&](uint32_t v) { set(D3DRS_LIGHTING, v != 0); });
    on_change(XRS_SPECULARENABLE, [&](uint32_t v) { set(D3DRS_SPECULARENABLE, v != 0); });
    on_change(XRS_LOCALVIEWER, [&](uint32_t v) { set(D3DRS_LOCALVIEWER, v != 0); });
    on_change(XRS_COLORVERTEX, [&](uint32_t v) { set(D3DRS_COLORVERTEX, v != 0); });
    on_change(XRS_SPECULARMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_SPECULARMATERIALSOURCE, v); });
    on_change(XRS_DIFFUSEMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_DIFFUSEMATERIALSOURCE, v); });
    on_change(XRS_AMBIENTMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_AMBIENTMATERIALSOURCE, v); });
    on_change(XRS_EMISSIVEMATERIALSOURCE, [&](uint32_t v) { set(D3DRS_EMISSIVEMATERIALSOURCE, v); });
    on_change(XRS_AMBIENT, [&](uint32_t v) { set(D3DRS_AMBIENT, v); });
    on_change(XRS_NORMALIZENORMALS, [&](uint32_t v) { set(D3DRS_NORMALIZENORMALS, v != 0); });
    on_change(XRS_TEXTUREFACTOR, [&](uint32_t v) { set(D3DRS_TEXTUREFACTOR, v); });
    on_change(XRS_POINTSIZE, [&](uint32_t v) { set(D3DRS_POINTSIZE, v); });
}

template <typename F> void ts_on_change(int s, int t, F apply)
{
    uint32_t v = g_ts_now[s * 32 + t];
    if (g_ts_valid[s][t] && g_ts_sent[s][t] == v) return;
    g_ts_valid[s][t] = true;
    g_ts_sent[s][t] = v;
    apply(v);
}

// BLACK_PPL_BAKELOG=<folder> (tests): each texture seen on stage 1, once: its size and use logged, level 0 written there
// (D3DFORMAT, width, height, pitch, rows; then the rows)
void bake_log(Resource *r, IDirect3DBaseTexture9 *bt)
{
    static const char *dir = getenv("BLACK_PPL_BAKELOG");
    static std::unordered_map<IDirect3DBaseTexture9 *, int> seen;
    if (!dir || !bt || seen.size() > 600 || bt->GetType() != D3DRTYPE_TEXTURE || !seen.emplace(bt, 1).second) return;
    auto *t = (IDirect3DTexture9 *)bt;
    D3DSURFACE_DESC sd;
    if (FAILED(t->GetLevelDesc(0, &sd))) return;
    const uint32_t *ts = texture_state(1);
    logf("[bakelog] stage 1: %08X %ux%u x%u format %u, pool %u, address %u %u filter %u %u %u, tex0 %08X, lit %d", (uint32_t)(uintptr_t)r, sd.Width, sd.Height, t->GetLevelCount(),
         (unsigned)sd.Format, (unsigned)sd.Pool, ts[0], ts[1], ts[3], ts[4], ts[5], (uint32_t)(uintptr_t)g_st.textures[0], (int)ppl_this_draw());
    D3DLOCKED_RECT lr;
    if (sd.Pool != D3DPOOL_MANAGED || FAILED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) return;
    char fn[400];
    snprintf(fn, sizeof fn, "%s/%08X.bin", dir, (uint32_t)(uintptr_t)r);
    if (FILE *f = fopen(fn, "wb")) {
        const bool dx = sd.Format == D3DFMT_DXT1 || sd.Format == D3DFMT_DXT3 || sd.Format == D3DFMT_DXT5;
        const uint32_t hd[3] = {(uint32_t)sd.Format, sd.Width, sd.Height}, rows = dx ? (sd.Height + 3) / 4 : sd.Height, pitch = (uint32_t)lr.Pitch;
        fwrite(hd, 4, 3, f), fwrite(&pitch, 4, 1, f), fwrite(&rows, 4, 1, f);
        fwrite(lr.pBits, lr.Pitch, rows, f);
        fclose(f);
    }
    t->UnlockRect(0);
}

void apply_texture_stages(IDirect3DDevice9 *d, bool fixed_function_pixels)
{
    g_ts_now = texture_state(0);
    for (int s = 0; s < 4; s++) {
        IDirect3DBaseTexture9 *t = nullptr;
        bool baked = false;
        if (Resource *r = g_st.textures[s]) {
            const uint32_t *ts = texture_state(s); // MAGFILTER 3, MINFILTER 4: 2 = LINEAR and up
            t = rt_texture_for((const PixelContainer *)r, g_draw_serial, ts[3] >= 2 || ts[4] >= 2);
            if (debug_frame_active() && (r->Data == backbuffer_data() || r->Data == depthbuffer_data() || t)) {
                uint32_t w, h, dd, l;
                pixel_container_dims((PixelContainer *)r, &w, &h, &dd, &l);
                logf("[rt] frame %u: stage %d samples %s (texture %p data 0x%08x %ux%u fmt 0x%x)", g_frame_count.load(), s,
                     r->Data == backbuffer_data() ? "the BACK BUFFER" : r->Data == depthbuffer_data() ? "the DEPTH BUFFER" : "a render target",
                     r, r->Data, w, h, (((PixelContainer *)r)->Format >> FMT_FORMAT_SHIFT) & 0xFF);
            }
            if (!t) t = host_texture(r, g_st.palettes[s]);
            if (s == 1) bake_log(r, t);
            if (s == 1 && t) // a light map: its finer copy (ppl_bake.cpp)
                if (IDirect3DBaseTexture9 *sharp = ppl_baked(t)) t = sharp, baked = true;
        }
        if (t != g_tex_sent[s]) {
            d->SetTexture(s, t);
            g_tex_sent[s] = t;
        }
        ts_on_change(s, 0, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSU, conv_address(v)); });
        ts_on_change(s, 1, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSV, conv_address(v)); });
        ts_on_change(s, 2, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_ADDRESSW, conv_address(v)); });
        ts_on_change(s, 3, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAGFILTER, v > 3 ? D3DTEXF_LINEAR : v); });
        ts_on_change(s, 4, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MINFILTER, v > 3 ? D3DTEXF_LINEAR : v); });
        ts_on_change(s, 5, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MIPFILTER, v > 2 ? D3DTEXF_LINEAR : v); });
        if (baked) d->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR), g_ts_valid[1][5] = false; // (it has levels, the game's has one)
        ts_on_change(s, 6, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, v); });
        ts_on_change(s, 7, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, v); });
        ts_on_change(s, 8, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, v ? v : 1); });
        ts_on_change(s, 29, [&](uint32_t v) { d->SetSamplerState(s, D3DSAMP_BORDERCOLOR, v); });
        if (!fixed_function_pixels) continue;
        ts_on_change(s, 12, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLOROP, conv_texop(v)); });
        ts_on_change(s, 13, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG0, v); });
        ts_on_change(s, 14, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG1, v); });
        ts_on_change(s, 15, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_COLORARG2, v); });
        ts_on_change(s, 16, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAOP, conv_texop(v)); });
        ts_on_change(s, 17, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG0, v); });
        ts_on_change(s, 18, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG1, v); });
        ts_on_change(s, 19, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_ALPHAARG2, v); });
        ts_on_change(s, 20, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_RESULTARG, v); });
        ts_on_change(s, 21, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, v); });
        ts_on_change(s, 28, [&](uint32_t v) { d->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, v); });
    }
}

// A pixel shader that failed to translate: approximate with "texture stage 0 modulated by diffuse".
void apply_pixel_shader_fallback(IDirect3DDevice9 *d)
{
    static bool noted;
    if (!noted) {
        noted = true;
        logf("[d3d] note: untranslatable pixel shader drawn as texture x diffuse");
    }
    bool tex = g_tex_sent[0] != nullptr;
    d->SetTextureStageState(0, D3DTSS_COLOROP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    // the stage-state cache no longer matches what the device has
    for (int s = 0; s < 2; s++)
        for (int t = 12; t < 21; t++) g_ts_valid[s][t] = false;
}

uint32_t fvf_stride(uint32_t fvf)
{
    uint32_t n = 0;
    switch (fvf & D3DFVF_POSITION_MASK) {
    case D3DFVF_XYZ: n = 12; break;
    case D3DFVF_XYZRHW: n = 16; break;
    case D3DFVF_XYZB1: n = 16; break;
    case D3DFVF_XYZB2: n = 20; break;
    case D3DFVF_XYZB3: n = 24; break;
    case D3DFVF_XYZB4: n = 28; break;
    case D3DFVF_XYZB5: n = 32; break;
    }
    if (fvf & D3DFVF_NORMAL) n += 12;
    if (fvf & D3DFVF_PSIZE) n += 4;
    if (fvf & D3DFVF_DIFFUSE) n += 4;
    if (fvf & D3DFVF_SPECULAR) n += 4;
    uint32_t tc = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < tc; i++) {
        static const uint32_t sizes[4] = {8, 12, 16, 4};
        n += sizes[(fvf >> (16 + 2 * i)) & 3];
    }
    return n;
}

struct Prim {
    D3DPRIMITIVETYPE type;
    uint32_t count;     // primitives
    bool quads;         // QUADLIST: needs index expansion
};

Prim conv_prim(uint32_t xprim, uint32_t verts)
{
    switch (xprim) {
    case XPT_POINTLIST: return {D3DPT_POINTLIST, verts, false};
    case XPT_LINELIST: return {D3DPT_LINELIST, verts / 2, false};
    case XPT_LINELOOP: case XPT_LINESTRIP: return {D3DPT_LINESTRIP, verts > 1 ? verts - 1 : 0, false};
    case XPT_TRIANGLELIST: return {D3DPT_TRIANGLELIST, verts / 3, false};
    case XPT_TRIANGLESTRIP: case XPT_QUADSTRIP: return {D3DPT_TRIANGLESTRIP, verts > 2 ? verts - 2 : 0, false};
    case XPT_TRIANGLEFAN: case XPT_POLYGON: return {D3DPT_TRIANGLEFAN, verts > 2 ? verts - 2 : 0, false};
    case XPT_QUADLIST: return {D3DPT_TRIANGLELIST, verts / 4 * 2, true};
    default: return {D3DPT_TRIANGLELIST, 0, false};
    }
}

std::vector<uint16_t> g_quad_indices;
std::vector<uint16_t> g_tmp_indices;

const uint16_t *quad_indices(uint32_t quads)
{
    if (g_quad_indices.size() < quads * 6) {
        g_quad_indices.resize(quads * 6);
        for (uint32_t q = 0; q < quads; q++) {
            uint16_t b = (uint16_t)(q * 4);
            uint16_t *p = &g_quad_indices[q * 6];
            p[0] = b; p[1] = b + 1; p[2] = b + 2; p[3] = b; p[4] = b + 2; p[5] = b + 3;
        }
    }
    return g_quad_indices.data();
}

// The lowest and highest index of a draw.
void index_range(const uint16_t *idx, uint32_t n, uint32_t *lo, uint32_t *hi)
{
    uint32_t mn = 0xFFFF, mx = 0, i = 0;
    if (n >= 16) { // SSE2 has signed 16-bit min / max only: flip the top bit
        const __m128i flip = _mm_set1_epi16((short)0x8000);
        __m128i a = _mm_xor_si128(_mm_loadu_si128((const __m128i *)idx), flip), b = a;
        for (i = 8; i + 8 <= n; i += 8) {
            const __m128i v = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(idx + i)), flip);
            a = _mm_min_epi16(a, v);
            b = _mm_max_epi16(b, v);
        }
        uint16_t l[8], h[8];
        _mm_storeu_si128((__m128i *)l, _mm_xor_si128(a, flip));
        _mm_storeu_si128((__m128i *)h, _mm_xor_si128(b, flip));
        for (int k = 0; k < 8; k++) {
            if (l[k] < mn) mn = l[k];
            if (h[k] > mx) mx = h[k];
        }
    }
    for (; i < n; i++) {
        if (idx[i] < mn) mn = idx[i];
        if (idx[i] > mx) mx = idx[i];
    }
    *lo = mn;
    *hi = mx;
}

// Two constant registers hold the same bits.
inline bool same_reg(const float *a, const float *b)
{
    return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_loadu_si128((const __m128i *)a), _mm_loadu_si128((const __m128i *)b))) == 0xFFFF;
}

// ---- programmable vertex path: Xbox elements -> one float4 per register ----

// Decode one Xbox D3DVSDT_* element to float4 (missing components default to 0,0,0,1).
void decode_element(uint8_t t, const uint8_t *p, float *o)
{
    o[0] = o[1] = o[2] = 0.0f;
    o[3] = 1.0f;
    uint32_t n = t >> 4;
    auto sext = [](uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); };
    switch (t & 0xF) {
    case 0x2: // FLOATn (0x72 = FLOAT2H: x, y, w)
        if (t == 0x72) {
            memcpy(o, p, 8);
            memcpy(&o[3], p + 8, 4);
        } else if (n >= 1 && n <= 4) {
            memcpy(o, p, n * 4);
        }
        break;
    case 0x0: // D3DCOLOR (ARGB dword) -> RGBA
        if (t == 0x40) {
            uint32_t c;
            memcpy(&c, p, 4);
            o[0] = ((c >> 16) & 255) / 255.0f;
            o[1] = ((c >> 8) & 255) / 255.0f;
            o[2] = (c & 255) / 255.0f;
            o[3] = (c >> 24) / 255.0f;
        }
        break;
    case 0x5: // SHORTn
        for (uint32_t i = 0; i < n; i++) o[i] = (float)((const int16_t *)p)[i];
        break;
    case 0x1: // NORMSHORTn
        for (uint32_t i = 0; i < n; i++) o[i] = ((const int16_t *)p)[i] / 32767.0f;
        break;
    case 0x4: // PBYTEn (unsigned normalized)
        for (uint32_t i = 0; i < n; i++) o[i] = p[i] / 255.0f;
        break;
    case 0x6: { // NORMPACKED3: 11:11:10 signed normalized
        uint32_t v;
        memcpy(&v, p, 4);
        o[0] = sext(v & 0x7FF, 11) / 1023.0f;
        o[1] = sext((v >> 11) & 0x7FF, 11) / 1023.0f;
        o[2] = sext(v >> 22, 10) / 511.0f;
        break;
    }
    }
}

// Decode `count` elements of one type, `sstride` bytes apart, into float4s `ostride` floats apart.
void decode_run(uint8_t t, const uint8_t *p, uint32_t sstride, float *o, uint32_t ostride, uint32_t count)
{
    switch (t) {
    case 0x12: // FLOAT1
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            o[0] = *(const float *)p;
            o[1] = o[2] = 0.0f;
            o[3] = 1.0f;
        }
        return;
    case 0x22: // FLOAT2
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = 0.0f;
            o[3] = 1.0f;
        }
        return;
    case 0x32: // FLOAT3
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = f[2];
            o[3] = 1.0f;
        }
        return;
    case 0x42: // FLOAT4
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            const float *f = (const float *)p;
            o[0] = f[0];
            o[1] = f[1];
            o[2] = f[2];
            o[3] = f[3];
        }
        return;
    case 0x40: // D3DCOLOR (ARGB) -> RGBA
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            uint32_t c = *(const uint32_t *)p;
            constexpr float k = 1.0f / 255.0f;
            o[0] = ((c >> 16) & 255) * k;
            o[1] = ((c >> 8) & 255) * k;
            o[2] = (c & 255) * k;
            o[3] = (c >> 24) * k;
        }
        return;
    case 0x16: // NORMPACKED3: 11:11:10 signed normalized
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) {
            uint32_t c = *(const uint32_t *)p;
            o[0] = ((int32_t)(c << 21) >> 21) * (1.0f / 1023.0f);
            o[1] = ((int32_t)(c << 10) >> 21) * (1.0f / 1023.0f);
            o[2] = ((int32_t)c >> 22) * (1.0f / 511.0f);
            o[3] = 1.0f;
        }
        return;
    default:
        for (uint32_t v = 0; v < count; v++, p += sstride, o += ostride) decode_element(t, p, o);
    }
}

std::vector<float> g_conv; // only grows: a resize per draw zero-filled it every time
std::unordered_map<const VertexShader *, IDirect3DVertexDeclaration9 *> g_decls;
IDirect3DVertexDeclaration9 *g_decl_imm16; // immediate mode: all 16 attributes

IDirect3DVertexDeclaration9 *decl_for(const VertexShader *vs)
{
    auto it = g_decls.find(vs);
    if (it != g_decls.end()) return it->second;
    D3DVERTEXELEMENT9 el[33];
    uint32_t n = 0, seen = 0;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        uint8_t reg = vs->elements[i].reg;
        if (seen & (1u << reg)) continue;
        seen |= 1u << reg;
        el[n] = {0, (WORD)(16 * i), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, reg};
        n++;
    }
    el[n] = D3DDECL_END();
    IDirect3DVertexDeclaration9 *d = nullptr;
    if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[d3d] CreateVertexDeclaration failed for shader %p", vs);
    g_decls[vs] = d;
    return d;
}

IDirect3DVertexDeclaration9 *decl_imm16()
{
    if (!g_decl_imm16) {
        D3DVERTEXELEMENT9 el[17];
        for (BYTE i = 0; i < 16; i++) el[i] = {0, (WORD)(16 * i), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, i};
        el[16] = D3DDECL_END();
        host3d::dev()->CreateVertexDeclaration(el, &g_decl_imm16);
    }
    return g_decl_imm16;
}

// Immediate-mode vertices hold all 16 attribute slots as float4 (256 bytes), but D3D9 vertex strides go up to
// 255: Intel's driver overran its vertex buffer with 256 (a laptop crashed at the start of the first level in
// DrawPrimitiveUP). Draws send only the slots the game wrote or the shader declares, with a declaration per set.
std::unordered_map<uint32_t, IDirect3DVertexDeclaration9 *> g_decl_imm;
std::vector<float> g_imm_pack;

IDirect3DVertexDeclaration9 *decl_imm(uint32_t mask)
{
    IDirect3DVertexDeclaration9 *&d = g_decl_imm[mask];
    if (!d) {
        D3DVERTEXELEMENT9 el[17];
        BYTE n = 0;
        for (BYTE i = 0; i < 16; i++)
            if (mask & (1u << i)) {
                el[n] = {0, (WORD)(16 * n), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, i};
                n++;
            }
        el[n] = D3DDECL_END();
        if (FAILED(host3d::dev()->CreateVertexDeclaration(el, &d))) logf("[d3d] CreateVertexDeclaration failed for immediate mask 0x%x", mask);
    }
    return d;
}

const uint8_t *stream_data(uint32_t stream);

// Convert vertices [first, first+count) of the current streams (or user data for stream 0) for `vs`.
// Returns the stride of the converted vertices (16 bytes per declaration element).
uint32_t convert_vertices(const VertexShader *vs, uint32_t first, uint32_t count, const uint8_t *up, uint32_t up_stride)
{
    perf::Scope perf_scope(perf::kConvert);
    uint32_t ne = vs->num_elements, stride = 16 * ne;
    if (g_conv.size() < (size_t)count * ne * 4) g_conv.resize((size_t)count * ne * 4);
    for (uint32_t e = 0; e < ne; e++) {
        const VertexElement &el = vs->elements[e];
        const uint8_t *base;
        uint32_t s_stride;
        if (up && el.stream == 0) {
            base = up;
            s_stride = up_stride;
        } else {
            base = stream_data(el.stream);
            s_stride = g_st.streams[el.stream].stride ? g_st.streams[el.stream].stride : vs->stream_stride[el.stream];
        }
        float *o = &g_conv[e * 4];
        if (!base) {
            for (uint32_t v = 0; v < count; v++, o += ne * 4) { o[0] = o[1] = o[2] = 0; o[3] = 1; }
            continue;
        }
        decode_run(el.xtype, base + (size_t)first * s_stride + el.offset, s_stride, o, ne * 4, count);
    }
    return stride;
}

// Linear (pitch) textures are addressed with texel coordinates on the NV2A; D3D9 wants 0..1.
void linear_texture_scale(int stage, float *sx, float *sy)
{
    *sx = *sy = 1.0f;
    Resource *r = g_st.textures[stage];
    if (!r) return;
    auto *pc = (PixelContainer *)r;
    if (resource_type(r) != RTYPE_TEXTURE && resource_type(r) != RTYPE_SURFACE) return;
    if (!pc->Size) return; // swizzled: normalized coordinates
    uint32_t w, h, dd, l;
    pixel_container_dims(pc, &w, &h, &dd, &l);
    *sx = 1.0f / (float)w;
    *sy = 1.0f / (float)h;
}

// All 200 registers on every draw (~1.3 ms a frame in busy scenes). Sending only the registers that changed
// since the last upload broke the picture: the device then held values that were never sent to those
// registers (seen with GetVertexShaderConstantF), not explained by the shaders' def constants; not solved yet.
// --bone-scan (black-coop arm aim): find the co-op clone's skinning bones at DRAW time.
// The game fills the D3D shadow (0x27C2A8) itself; scan the 192 registers for bone-like
// groups whose translation lies within 2.5 m of the clone's world position:
//   L43: 3 consecutive regs with unit xyz rows, translation in .w (4x3 row-major)
//   L44: 4 consecutive regs, rows 0-2 unit xyz, translation in reg 3 .xyz (4x4)
// First matching draw: dump all 192 regs once; then a compact summary every ~2 s.
static void bone_scan(void)
{
    if (!g_cfg.bone_scan || !g_coop_clone_on) return;
    const float (*c)[4] = g_st.vs_constants;
    float px = g_coop_clone_pos[0], py = g_coop_clone_pos[1], pz = g_coop_clone_pos[2];
    auto unit = [](const float *v) { float n = v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; return n > 0.9f && n < 1.1f; };
    auto near_clone = [&](float x, float y, float z) { return fabsf(x - px) < 2.5f && fabsf(y - py) < 3.0f && fabsf(z - pz) < 2.5f; };
    char hits[400]; int w = 0, n43 = 0, n44 = 0, first = -1;
    for (int r = 0; r + 2 < 192 && w < 360; r++) {
        if (unit(c[r]) && unit(c[r + 1]) && unit(c[r + 2])) {
            if (near_clone(c[r][3], c[r + 1][3], c[r + 2][3])) { n43++; if (first < 0) first = r; w += snprintf(hits + w, sizeof hits - w, " 43@%d", r); }
            else if (r + 3 < 192 && near_clone(c[r + 3][0], c[r + 3][1], c[r + 3][2])) { n44++; if (first < 0) first = r; w += snprintf(hits + w, sizeof hits - w, " 44@%d", r); }
        }
    }
    // ROUND 3 (owner: "compare draws"): per-draw REGISTER DIFF for one whole frame,
    // ~10 s after the clone went live (parked in view). For every draw: which register
    // ranges changed since the previous draw + the VS handle; a skin palette changes per
    // character. Also the first 3 changed registers' values for offline analysis.
    {
        static uint32_t live_since, diff_frame;
        static float prev[192][4];
        uint32_t frd = g_frame_count.load();
        if (!live_since) live_since = frd;
        if (!diff_frame && frd - live_since >= 660) diff_frame = frd + 1;   // a full frame
        if (diff_frame && frd == diff_frame) {
            char rng[300]; int rw = 0, a = -1, nch = 0, shown = 0;
            char vals[300]; int vw = 0;
            for (int r = 0; r <= 192; r++) {
                bool ch = r < 192 && memcmp(c[r], prev[r], 16) != 0;
                if (ch) {
                    nch++;
                    if (a < 0) a = r;
                    if (shown < 3 && vw < 250) { vw += snprintf(vals + vw, sizeof vals - vw, " c%d(%+.2f %+.2f %+.2f %+.2f)", r, c[r][0], c[r][1], c[r][2], c[r][3]); shown++; }
                } else if (a >= 0) {
                    if (rw < 270) rw += snprintf(rng + rw, sizeof rng - rw, " %d-%d", a, r - 1);
                    a = -1;
                }
            }
            if (nch)
                logf("bonediff: frame %u draw %u vs %08x changed %d:%s |%s", frd, g_st.draws, g_st.vertex_shader, nch, rw ? rng : " -", vals);
            memcpy(prev, c, sizeof prev);
        } else if (diff_frame && frd == diff_frame - 1) {
            memcpy(prev, c, sizeof prev);   // baseline = the last draw of the previous frame
        }
    }
    // bscan78: ZERO world-space hits -> also census MODEL-space bone groups (unit rows,
    // |t| < 2 m) for every draw of ONE frame (~95 s into a run is not needed: the first
    // frame after the clone is live), logging draws with >= 6 such groups.
    {
        static uint32_t census_frame;
        uint32_t frc = g_frame_count.load();
        if (!census_frame) census_frame = frc + 60;            // one frame, 1 s after the clone is live
        if (frc == census_frame) {
            int nl = 0, fl = -1;
            for (int r = 0; r + 2 < 192; r++)
                if (unit(c[r]) && unit(c[r + 1]) && unit(c[r + 2]) &&
                    fabsf(c[r][3]) < 2.0f && fabsf(c[r + 1][3]) < 2.0f && fabsf(c[r + 2][3]) < 2.0f) {
                    nl++; if (fl < 0) fl = r; r += 2;            // non-overlapping groups
                }
            if (nl >= 6)
                logf("bonescan: census frame %u draw %u vs %08x local-bone groups %d from c%d | c0 %+.2f %+.2f %+.2f %+.2f | c3 %+.2f %+.2f %+.2f %+.2f",
                     frc, g_st.draws, g_st.vertex_shader, nl, fl, c[0][0], c[0][1], c[0][2], c[0][3], c[3][0], c[3][1], c[3][2], c[3][3]);
        }
    }
    if (!n43 && !n44) return;
    static int dumped;
    static uint32_t lastlog;
    uint32_t fr = g_frame_count.load();
    if (!dumped) {
        dumped = 1;
        logf("bonescan: FIRST clone-like draw: frame %u vs %08x clone %.1f %.1f %.1f hits:%s", fr, g_st.vertex_shader, px, py, pz, hits);
        for (int r = 0; r < 192; r++)
            logf("bonescan: c%03d %+9.3f %+9.3f %+9.3f %+9.3f", r, c[r][0], c[r][1], c[r][2], c[r][3]);
    } else if (fr - lastlog >= 120) {
        lastlog = fr;
        logf("bonescan: frame %u vs %08x draws %u | 4x3 %d 4x4 %d first r%d |%s", fr, g_st.vertex_shader, g_st.draws, n43, n44, first, hits);
    }
}

// --helmet-scan (black-coop: the floating helmet): coop's skin hook raises
// g_coop_skin_mark when it bends the CLONE's bones; the next upload is the clone's body
// draw. Log the 8 draws before it, that draw, and the 8 after (draw#, VS, c10..c13 =
// model->clip rows, translation in .w) - twice per run. Offline: project each draw's
// origin and match the one sitting on the body's head point = the helmet draw.
static void helmet_scan(void)
{
    if (!g_cfg.helmet_scan) return;
    struct Snap { uint32_t draw, vs; float m[4][4]; };
    static Snap ring[8]; static int rpos, after = -1, shots;
    const float (*c)[4] = g_st.vs_constants;
    Snap cur; cur.draw = g_st.draws; cur.vs = g_st.vertex_shader; memcpy(cur.m, c[10], sizeof cur.m);
    auto put = [](const char *tag, const Snap &s) {
        logf("helmetscan: %s draw %u vs %08x | c10 %+.3f %+.3f %+.3f %+.3f | c11 %+.3f %+.3f %+.3f %+.3f | c12 %+.3f %+.3f %+.3f %+.3f | c13 %+.3f %+.3f %+.3f %+.3f",
             tag, s.draw, s.vs, s.m[0][0], s.m[0][1], s.m[0][2], s.m[0][3], s.m[1][0], s.m[1][1], s.m[1][2], s.m[1][3],
             s.m[2][0], s.m[2][1], s.m[2][2], s.m[2][3], s.m[3][0], s.m[3][1], s.m[3][2], s.m[3][3]);
    };
    if (after >= 0) {
        put("AFTER", cur);
        if (++after >= 8) after = -1;
    } else if (g_coop_skin_mark && shots < 2) {
        g_coop_skin_mark = 0;
        shots++;
        logf("helmetscan: ===== clone body draw (shot %d) =====", shots);
        for (int i = 0; i < 8; i++) put("BEFORE", ring[(rpos + i) % 8]);
        put("BODY", cur);
        after = 0;
    }
    ring[rpos] = cur; rpos = (rpos + 1) % 8;
}

extern float g_vsc_sent[192][4]; // (below, with the shaders last sent)
extern bool g_vsc_ok;

void upload_vs_constants(IDirect3DDevice9 *d)
{
    const bool same_vs = g_vsc_ok; // nothing was bound over the constants since the last draw (c192-c200 below)
    bone_scan();
    if (g_coop_skin_mark == 2) {   // COOP_GUN_MARK: the clone body draw -> keep its model->clip rows
        memcpy((void *)g_clone_mvp, g_st.vs_constants[10], 64);
        g_clone_mvp_ok = 1;
        g_coop_skin_mark = 0;
    }
    helmet_scan();
    // --palette-test <vs>: decisive check (black-coop arm aim, bend84-86 had no visible
    // effect): for draws with that VS handle upload a COPY with +0.5 on the .w lane of
    // c66..c134 (the bdiff80 bone palette). Visible tearing = these registers drive the
    // soldier mesh; nothing = they do not.
    if (g_cfg.palette_vs && g_st.vertex_shader == g_cfg.palette_vs) {
        static float tmp[192][4];
        memcpy(tmp, g_st.vs_constants, sizeof tmp);
        for (int r = 66; r <= 134; r++) tmp[r][3] += 0.5f;
        d->SetVertexShaderConstantF(0, &tmp[0][0], 192);
        g_vsc_ok = false; // (a modified copy went out)
        static uint32_t pn;
        if ((pn++ % 600) == 0) logf("palette-test: draw %u vs %08x c66..c134 .w += 0.5", g_st.draws, g_st.vertex_shader);
    } else {
        const float (*c)[4] = g_st.vs_constants;
        int lo = 0, hi = 191;
        static const bool nocache = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 4); // tests: send every time
        if (g_vsc_ok && !nocache) {
            while (lo < 192 && same_reg(c[lo], g_vsc_sent[lo])) lo++;
            while (hi > lo && same_reg(c[hi], g_vsc_sent[hi])) hi--;
        }
        if (lo < 192) {
            d->SetVertexShaderConstantF(lo, &c[lo][0], hi - lo + 1);
            memcpy(g_vsc_sent[lo], c[lo], (size_t)(hi - lo + 1) * 16);
        }
        g_vsc_ok = true;
        static const bool check = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 8); // tests: does the device hold it?
        if (check) {
            static float cur[192][4];
            static int nm;
            if (SUCCEEDED(d->GetVertexShaderConstantF(0, &cur[0][0], 192)) && memcmp(cur, c, sizeof cur) != 0 && nm++ < 40) {
                int r = 0;
                while (r < 191 && !memcmp(cur[r], c[r], 16)) r++;
                uint32_t a[4], b[4];
                memcpy(a, cur[r], 16), memcpy(b, c[r], 16);
                logf("[draw] vertex constants: c%d device %08x %08x %08x %08x (%g %g %g %g) game %08x %08x %08x %08x (draw %u, sent %d-%d)", r, a[0], a[1], a[2], a[3],
                     cur[r][0], cur[r][1], cur[r][2], cur[r][3], b[0], b[1], b[2], b[3], g_st.draws, lo, hi);
            }
        }
    }
    float k[36] = {};
    host_viewport_transform(k, k + 4);
    for (int s = 0; s < 4; s++) {
        linear_texture_scale(s, &k[8 + s * 4], &k[9 + s * 4]);
        k[10 + s * 4] = k[11 + s * 4] = 1.0f;
    }
    // c198 fog start/end/density, c199 fog-mode weights (linear, exp, exp2, none)
    const uint32_t *rs = render_state();
    memcpy(&k[24], &rs[XRS_FOGSTART], 4);
    memcpy(&k[25], &rs[XRS_FOGEND], 4);
    memcpy(&k[26], &rs[XRS_FOGDENSITY], 4);
    switch (rs[XRS_FOGTABLEMODE]) {
    case D3DFOG_LINEAR: k[28] = 1.0f; break;
    case D3DFOG_EXP: k[29] = 1.0f; break;
    case D3DFOG_EXP2: k[30] = 1.0f; break;
    default: k[31] = 1.0f; break;
    }
    k[32] = k[33] = fov_viewmodel_scale(); // c200: the first-person gun keeps the game's FOV
    // c200.zw: a clip-space shift of the first-person gun (x right, y up, times w): co-op SPRINT lowers it (owner 20261115)
    k[34] = k[35] = 0.0f;
    {
        float b = g_coop_sprint_blend;
        if (g_fov_viewmodel && b > 0.0f) {
            b = b * b * (3.0f - 2.0f * b);
            k[34] = 0.10f * b;
            k[35] = -0.38f * b;
        }
    }
    static float sent[36];
    if (same_vs && !memcmp(sent, k, sizeof k)) return;
    memcpy(sent, k, sizeof k);
    d->SetVertexShaderConstantF(192, k, 9);
}

// Fixed-function path: express the same scaling as a texture transform (when the game sets none).
void apply_fvf_texture_scale(IDirect3DDevice9 *d)
{
    for (int s = 0; s < 4; s++) {
        float sx, sy;
        linear_texture_scale(s, &sx, &sy);
        bool scaled = sx != 1.0f || sy != 1.0f;
        if (texture_state(s)[21] != 0) continue; // game uses its own texture transform
        D3DMATRIX m = {};
        m._11 = sx;
        m._22 = sy;
        m._33 = m._44 = 1.0f;
        d->SetTransform((D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + s), &m);
        d->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, scaled ? D3DTTFF_COUNT2 : D3DTTFF_DISABLE);
    }
}

enum class Path { None, Fvf, Prog };
struct DrawCtx {
    Path path = Path::None;
    uint32_t fvf = 0;
    VertexShader *vs = nullptr;
};

// --debug-draws N: describe the first N draws (vertex data, constants, key states).
std::atomic<int> g_debug_draws{-1};

// The game code above a draw: return addresses into the XBE's game code found on the stack (values right after a
// call instruction), nearest first. A heuristic, like the profiler's: stale values happen.
std::string game_callers(const uint32_t *sp)
{
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    std::string out;
    int found = 0;
    for (const uint32_t *p = sp; p < top && p < sp + 0x800 && found < 10; p++) {   // 10 deep: frame drivers sit ~8 levels up
        uint32_t v = *p;
        if (v < 0x00011005 || v >= xbe_va(0x00269000)) continue; // game code (.text and the libraries before D3D)
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        bool call = c[-5] == 0xE8 || (c[-2] == 0xFF && (c[-1] & 0x38) == 0x10) || (c[-3] == 0xFF && (c[-2] & 0x38) == 0x10) ||
                    (c[-6] == 0xFF && (c[-5] & 0x38) == 0x10);
        if (!call) continue;
        out += (found++ ? " < " : "") + sym_name(v);
    }
    return out;
}

// --debug-frame: save a host texture (level 0, alpha kept) as PNG - used to dump the HUD's
// textures (font atlas hunt). Managed-pool textures lock directly; DXT1/3/5 are decoded.
static void dxt_block(const uint8_t *b, int kind, uint32_t out[16])
{
    const uint8_t *cb = kind == 1 ? b : b + 8;
    uint16_t c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8);
    uint32_t col[4];
    auto exp = [](uint16_t c, int &r, int &g, int &bb) { r = (c >> 11) * 255 / 31; g = ((c >> 5) & 63) * 255 / 63; bb = (c & 31) * 255 / 31; };
    int r0, g0, b0, r1, g1, b1; exp(c0, r0, g0, b0); exp(c1, r1, g1, b1);
    col[0] = 0xFF000000 | (r0 << 16) | (g0 << 8) | b0;
    col[1] = 0xFF000000 | (r1 << 16) | (g1 << 8) | b1;
    if (kind != 1 || c0 > c1) {
        col[2] = 0xFF000000 | (((2 * r0 + r1) / 3) << 16) | (((2 * g0 + g1) / 3) << 8) | ((2 * b0 + b1) / 3);
        col[3] = 0xFF000000 | (((r0 + 2 * r1) / 3) << 16) | (((g0 + 2 * g1) / 3) << 8) | ((b0 + 2 * b1) / 3);
    } else {
        col[2] = 0xFF000000 | (((r0 + r1) / 2) << 16) | (((g0 + g1) / 2) << 8) | ((b0 + b1) / 2);
        col[3] = 0;
    }
    uint32_t idx = cb[4] | (cb[5] << 8) | (cb[6] << 16) | ((uint32_t)cb[7] << 24);
    for (int i = 0; i < 16; i++) out[i] = col[(idx >> (2 * i)) & 3];
    if (kind == 3) for (int i = 0; i < 16; i++) { uint32_t a = (b[i / 2] >> ((i & 1) * 4)) & 15; out[i] = (out[i] & 0xFFFFFF) | ((a * 17) << 24); }
    if (kind == 5) {
        uint8_t a0 = b[0], a1 = b[1]; uint8_t av[8] = {a0, a1};
        if (a0 > a1) for (int i = 1; i < 7; i++) av[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
        else { for (int i = 1; i < 5; i++) av[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5); av[6] = 0; av[7] = 255; }
        uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
        for (int i = 0; i < 16; i++) out[i] = (out[i] & 0xFFFFFF) | ((uint32_t)av[(bits >> (3 * i)) & 7] << 24);
    }
}
static bool save_texture_png(IDirect3DBaseTexture9 *bt, const wchar_t *path)
{
    if (!bt || bt->GetType() != D3DRTYPE_TEXTURE) return false;
    IDirect3DTexture9 *t = (IDirect3DTexture9 *)bt;
    D3DSURFACE_DESC dd;
    if (FAILED(t->GetLevelDesc(0, &dd))) return false;
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) return false;
    UINT w = dd.Width, h = dd.Height;
    std::vector<uint32_t> px((size_t)w * h, 0);
    const uint8_t *src = (const uint8_t *)lr.pBits;
    bool ok = true;
    switch (dd.Format) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8:
        for (UINT y = 0; y < h; y++) memcpy(&px[(size_t)y * w], src + y * lr.Pitch, w * 4);
        if (dd.Format == D3DFMT_X8R8G8B8) for (auto &v : px) v |= 0xFF000000;
        break;
    case D3DFMT_A8: for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) px[y * w + x] = ((uint32_t)src[y * lr.Pitch + x] << 24) | 0xFFFFFF; break;
    case D3DFMT_L8: for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) { uint32_t l = src[y * lr.Pitch + x]; px[y * w + x] = 0xFF000000 | l * 0x010101; } break;
    case D3DFMT_A8L8: for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) { uint32_t l = src[y * lr.Pitch + 2 * x], a = src[y * lr.Pitch + 2 * x + 1]; px[y * w + x] = (a << 24) | l * 0x010101; } break;
    case D3DFMT_A4R4G4B4: for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) { uint16_t v = *(const uint16_t *)(src + y * lr.Pitch + 2 * x); px[y * w + x] = ((uint32_t)((v >> 12) * 17) << 24) | (((v >> 8) & 15) * 17 << 16) | (((v >> 4) & 15) * 17 << 8) | ((v & 15) * 17); } break;
    case D3DFMT_DXT1: case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: {
        int kind = dd.Format == D3DFMT_DXT1 ? 1 : (dd.Format == D3DFMT_DXT2 || dd.Format == D3DFMT_DXT3) ? 3 : 5;
        int bs = kind == 1 ? 8 : 16;
        for (UINT by = 0; by < (h + 3) / 4; by++)
            for (UINT bx = 0; bx < (w + 3) / 4; bx++) {
                uint32_t blk[16]; dxt_block(src + by * lr.Pitch + bx * bs, kind, blk);
                for (int i = 0; i < 16; i++) { UINT x = bx * 4 + (i & 3), y = by * 4 + (i >> 2); if (x < w && y < h) px[y * w + x] = blk[i]; }
            }
        break; }
    default: ok = false; logf("[draw] texture dump: format %u not handled", (unsigned)dd.Format);
    }
    t->UnlockRect(0);
    if (!ok) return false;
    // composite over a dark purple so white-on-alpha glyphs are visible in a viewer
    for (auto &v : px) {
        uint32_t al = v >> 24;
        auto mix = [&](int sh, uint32_t bg) { return ((((v >> sh) & 255) * al + bg * (255 - al)) / 255) << sh; };
        v = 0xFF000000 | mix(16, 40) | mix(8, 0) | mix(0, 60);
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory *f = nullptr; IWICStream *st = nullptr; IWICBitmapEncoder *enc = nullptr; IWICBitmapFrameEncode *fr = nullptr;
    bool done = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h))) {
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        fr->SetPixelFormat(&pf);
        done = SUCCEEDED(fr->WritePixels(h, w * 4, (UINT)(px.size() * 4), (BYTE *)px.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (fr) fr->Release(); if (enc) enc->Release(); if (st) st->Release(); if (f) f->Release();
    return done;
}

void debug_draw(const char *what, const DrawCtx &ctx, uint32_t prim, uint32_t count, const float *verts, uint32_t stride_floats)
{
    if (g_debug_draws < 0) g_debug_draws = (int)g_cfg.debug_draws;
    bool this_frame = debug_frame_active();
    if (g_debug_draws <= 0 && !this_frame) return;
    if (!this_frame) g_debug_draws--;
    // frame ranges trace the 2D/full-screen draws only (fades, post passes, HUD), not the world geometry
    static const bool all_draws = getenv("BLACK_DEBUG_ALLDRAWS") != nullptr; // (tests: a frame range logs the world's indexed draws too)
    if (this_frame && g_cfg.debug_frame_end && !all_draws && !strcmp(what, "DrawIndexedVertices")) return;
    if (this_frame && g_cfg.debug_frame_end) logf("[draw] --- frame %u", g_frame_count.load() + 1);
    const uint32_t *rs = render_state();
    logf("[draw] %s prim %u count %u, %s 0x%x, ps 0x%x, tex0 %p", what, prim, count, ctx.path == Path::Prog ? "vs" : "fvf",
         g_st.vertex_shader, g_st.pixel_shader, g_st.textures[0]);
    if (this_frame) {
        std::string callers = game_callers((const uint32_t *)_AddressOfReturnAddress());
        logf("[draw]   from %s", callers.c_str());
        // HUD draws (UI layer movie, see coop.cpp gates): dump their textures once (font atlas hunt)
        // (now: every texture bound on the debug frame, the HUD ones tagged "hud")
        if (g_tex_sent[0] && !g_cfg.screenshot_dir.empty()) {
            static std::vector<void *> dumped;
            if (std::find(dumped.begin(), dumped.end(), (void *)g_st.textures[0]) == dumped.end()) {
                dumped.push_back((void *)g_st.textures[0]);
                wchar_t name[96];
                bool hud = callers.find("0x000da507") != std::string::npos || callers.find("0x0013c02f") != std::string::npos;
                swprintf(name, 96, L"\\%stex_%08x.png", hud ? L"hud" : L"", (unsigned)(uintptr_t)g_st.textures[0]);
                bool okp = save_texture_png(g_tex_sent[0], (g_cfg.screenshot_dir + name).c_str());
                logf("[draw]   HUD texture %p -> %s", g_st.textures[0], okp ? "saved" : "not saved");
            }
        }
    }
    logf("[draw]   z %u func 0x%x write %u | blend %u 0x%x/0x%x op 0x%x | atest %u func 0x%x ref %u | cull 0x%x | cwrite 0x%x | stencil %u",
         rs[XRS_ZENABLE], rs[XRS_ZFUNC], rs[XRS_ZWRITEENABLE], rs[XRS_ALPHABLENDENABLE], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND],
         rs[XRS_BLENDOP], rs[XRS_ALPHATESTENABLE], rs[XRS_ALPHAFUNC], rs[XRS_ALPHAREF], rs[XRS_CULLMODE], rs[XRS_COLORWRITEENABLE],
         rs[XRS_STENCILENABLE]);
    if (g_st.pixel_shader) { // the combiner program as it is in render states 0-56
        uint32_t n = rs[53] & 0xFF;
        logf("[draw]   psh: combiners 0x%x texmodes 0x%x final 0x%08x 0x%08x c0 0x%08x c1 0x%08x fc0 0x%08x fc1 0x%08x", rs[53],
             rs[XRS_PSTEXTUREMODES], rs[8], rs[9], rs[10], rs[18], rs[43], rs[44]);
        for (uint32_t i = 0; i < n && i < 8; i++)
            logf("[draw]   psh stage %u: rgb in 0x%08x out 0x%08x | alpha in 0x%08x out 0x%08x", i, rs[34 + i], rs[45 + i], rs[i], rs[26 + i]);
    }
    if (!g_st.pixel_shader)
        for (int s = 0; s < 2; s++) {
            const uint32_t *ts = texture_state(s);
            logf("[draw]   stage %d: color op %u args 0x%x 0x%x | alpha op %u args 0x%x 0x%x | tfactor 0x%08x", s, ts[12], ts[14], ts[15],
                 ts[16], ts[18], ts[19], rs[XRS_TEXTUREFACTOR]);
        }
    float vp[8];
    viewport_transform(vp, vp + 4);
    logf("[draw]   viewport scale %g %g %g offset %g %g %g; c58 %g %g %g %g; c59 %g %g %g %g", vp[0], vp[1], vp[2], vp[4], vp[5],
         vp[6], g_st.vs_constants[58][0], g_st.vs_constants[58][1], g_st.vs_constants[58][2], g_st.vs_constants[58][3],
         g_st.vs_constants[59][0], g_st.vs_constants[59][1], g_st.vs_constants[59][2], g_st.vs_constants[59][3]);
    if (ctx.path == Path::Prog) {
        for (int c : {96, 97, 190, 191, 0, 1, 2, 3, 10, 11, 12, 13, 18, 21, 22, 23, 24, 25})
            logf("[draw]   c%d (slot %d) = %g %g %g %g", c - 96, c, g_st.vs_constants[c][0], g_st.vs_constants[c][1],
                 g_st.vs_constants[c][2], g_st.vs_constants[c][3]);
    }
    if (verts && stride_floats == 64) // immediate mode: position and texture coordinates (attributes 0, 9-12)
        for (uint32_t v = 0; v < count && v < 4; v++) {
            const float *a = verts + v * 64;
            logf("[draw]   v%u: pos %g %g %g %g | t0 %g %g %g %g | t1 %g %g %g %g | t2 %g %g %g %g", v, a[0], a[1], a[2], a[3], a[36],
                 a[37], a[38], a[39], a[40], a[41], a[42], a[43], a[44], a[45], a[46], a[47]);
        }
    else if (verts) {
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f; // every vertex's first two floats: the screen box of
        for (uint32_t v = 0; v < count; v++) {                   // pre-transformed (HUD and UI) draws
            const float *a = verts + v * stride_floats;
            x0 = std::min(x0, a[0]), x1 = std::max(x1, a[0]), y0 = std::min(y0, a[1]), y1 = std::max(y1, a[1]);
        }
        if (count) logf("[draw]   box x %g..%g y %g..%g", x0, x1, y0, y1);
    }
    if (verts && stride_floats != 64)
        for (uint32_t v = 0; v < count && v < 3; v++) {
            std::string s;
            for (uint32_t f = 0; f < stride_floats && f < 16; f++) {
                char b[24];
                snprintf(b, sizeof b, "%s%g", (f && f % 4 == 0) ? " | " : (f ? " " : ""), verts[v * stride_floats + f]);
                s += b;
            }
            logf("[draw]   v%u: %s", v, s.c_str());
        }
}

// Set up state for a draw. Returns false (and counts a skipped draw) if it cannot be drawn.
// The shaders and vertex input last sent to the device. Drivers do not all filter repeats, and Intel's spent
// ~2 ms a frame on them. Fullscreen passes change these and restore them with a state block, so these stay valid.
// The game's vertex constants c0-c191 as last sent. Perf (owner: "optimizations are needed"): all 192 went to the driver
// on every draw (~0.65 ms a frame at ~700 draws); now only the span from the first to the last changed register, while
// the same vertex shader stays bound (set_vs: a bind writes the shader's literals over them). The lighting's cube renders
// end with forget_sent_state, which drops this copy; the present and overlay passes restore them with a state block.
float g_vsc_sent[192][4];
bool g_vsc_ok;
IDirect3DPixelShader9 *g_ps_sent = (IDirect3DPixelShader9 *)~0u;
IDirect3DVertexShader9 *g_vs_sent = (IDirect3DVertexShader9 *)~0u;
IDirect3DVertexDeclaration9 *g_decl_sent; // null after SetFVF
DWORD g_fvf_sent = ~0u;                   // ~0 after SetVertexDeclaration
DWORD g_fog_table_sent = ~0u;

// A shader's own literal constants (def) are written into the constant registers when it is bound, over what was
// sent: the constant caches (the game's c0-c191 below, the lighting's) start again after every shader change.
void set_ps(IDirect3DDevice9 *d, IDirect3DPixelShader9 *ps)
{
    if (ps == g_ps_sent) return;
    d->SetPixelShader(g_ps_sent = ps);
    g_psc_ok = false;
    g_ps19 = 0;
    ppl_shader_changed(true);
}

void set_vs(IDirect3DDevice9 *d, IDirect3DVertexShader9 *vs)
{
    if (vs == g_vs_sent) return;
    d->SetVertexShader(g_vs_sent = vs);
    g_vsc_ok = false;
    ppl_shader_changed(false);
}

void set_fvf(IDirect3DDevice9 *d, DWORD fvf)
{
    if (fvf == g_fvf_sent && !g_decl_sent) return;
    d->SetFVF(g_fvf_sent = fvf);
    g_decl_sent = nullptr;
}

void set_decl(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 *decl)
{
    if (decl == g_decl_sent) return;
    d->SetVertexDeclaration(g_decl_sent = decl);
    g_fvf_sent = ~0u;
}

} // namespace

// After a fullscreen pass: set everything again at the next draw instead of trusting the state block's restore
// (a laptop with Intel graphics crashed in a vertex copy inside D3D9 after the cache was added).
void forget_sent_shaders()
{
    g_ps_sent = (IDirect3DPixelShader9 *)~0u;
    g_vs_sent = (IDirect3DVertexShader9 *)~0u;
    g_decl_sent = nullptr;
    g_fvf_sent = ~0u;
}

void stage1_forget() { g_tex_sent[1] = nullptr; }
void forget_sent_state()
{
    forget_sent_shaders();
    memset(g_rs_valid, 0, sizeof g_rs_valid);
    memset(g_ts_valid, 0, sizeof g_ts_valid);
    for (IDirect3DBaseTexture9 *&t : g_tex_sent) t = nullptr; // Reset unbinds every texture
    g_fog_table_sent = ~0u;
    g_vsc_ok = false;  // the game's vertex constants go out whole again
    ppl_forget_sent(); // the lighting's samplers 4-15 and its own constants
}

namespace {

// --skip-caller "S:hex,S:hex,...": a test tool to learn which game code draws what on screen.
// Stage i is active from S_i seconds (after the first draw) until S_{i+1}; while active,
// draws whose game caller chain (return addresses on the stack, as in game_callers)
// contains that address are skipped.
static bool skip_by_caller()
{
    static bool parsed;
    static int n;
    static double at[16];
    static uint32_t addr[16];
    static ULONGLONG t0;
    if (!parsed) {
        parsed = true;
        t0 = GetTickCount64();
        std::string s = narrow(g_cfg.skip_caller);
        const char *q = s.c_str();
        while (*q && n < 16) {
            double sec = strtod(q, (char **)&q);
            if (*q != ':') break;
            q++;
            addr[n] = (uint32_t)strtoul(q, (char **)&q, 16);
            at[n++] = sec;
            if (*q == ',') q++;
        }
        logf("[draw] skip-caller: %d stages", n);
    }
    if (!n) return false;
    double t = (GetTickCount64() - t0) / 1000.0;
    int st = -1;
    for (int i = 0; i < n; i++) if (t >= at[i]) st = i;
    if (st < 0) return false;
    const uint32_t *sp = (const uint32_t *)_AddressOfReturnAddress();
    const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
    for (const uint32_t *p = sp; p < top && p < sp + 0x800; p++)
        if (*p == addr[st]) return true;
    return false;
}

// BODY BLOOD (blood.cpp; owner 20261212 "add splatters on enemies textures too", "option A"): the hits on bodies are painted
// by the characters' own pixel shaders (d3d/nv2a_psh.cpp blood_code), any LIGHTING level but LOW's shader model 2 light
// pass (no free constants). A blood draw: skinned (vertex registers 1 or 4: blend weights / indices), a pixel shader, texture
// stage 3 unused (the splatter sheet goes on sampler 3), and blood.cpp has hits in view. The pixel shader reads the view
// position in TEXCOORD4 (the ps_3_0 light pass: it projects the decals itself) or the decals' coordinates (TEXCOORD5-7) from
// vs_host_shader_blood (plain pixel shaders, any LIGHTING level).
static bool blood_skinned(const VertexShader *vs)
{
    for (uint32_t i = 0; i < vs->num_elements; i++)
        if (vs->elements[i].reg == 1 || vs->elements[i].reg == 4) return true;
    return false;
}
void draw_indexed_up(uint32_t xprim, uint32_t nidx, const uint16_t *idx, const void *verts, uint32_t stride);
static bool g_log_blood() { static const bool on = getenv("BLACK_BLOOD_LOG") != nullptr; return on; }
static int g_blood_mask = -1;                  // this draw's soldier blood mask (blood.cpp blood_mask), -1 none
static IDirect3DTexture9 *g_mask_tex[96];      // the masks: 512 x 256, the mesh's texture space twice (x >= 0 | x < 0 side)
// BODY BLOOD's draw side (blood.cpp "BLOOD ON BODIES"). A soldier's skinned draw takes its model -> screen transform in
// c10-c13 (its bones, relative to it, from c60 on) = the body's +0x70 matrix x the camera. All from the draw's own rows,
// no captured camera (LIGHTING off catches that from the level's draws - a frame late or not yet: "its seems to flicker"):
// 1 / P00 and 1 / P11 = |c13| / |c10|, |c13| / |c11| (the rows of a rigid model); the camera's position in model space =
// where c10, c11 and c13 are all 0.
static const float (*blood_c())[4] { return g_st.vs_constants; }
static bool blood_draw_proj(float *ix, float *iy)
{
    const float(*C)[4] = blood_c();
    auto len = [](const float *v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    const float l0 = len(C[10]), l1 = len(C[11]), l3 = len(C[13]);
    if (!(l0 > 1e-6f && l1 > 1e-6f && l3 > 1e-6f)) return false;
    *ix = l3 / l0, *iy = l3 / l1;
    return true;
}
static bool blood_draw_eye(float e[3])
{
    if (!g_st.vs_constants) return false;
    const float(*C)[4] = blood_c();
    const float *a = C[10], *b = C[11], *c = C[13];
    const float det = a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
    if (!(fabsf(det) > 1e-9f)) return false;
    const float r[3] = {-a[3], -b[3], -c[3]};
    e[0] = (r[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (r[1] * c[2] - b[2] * r[2]) + a[2] * (r[1] * c[1] - b[1] * r[2])) / det;
    e[1] = (a[0] * (r[1] * c[2] - b[2] * r[2]) - r[0] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * r[2] - r[1] * c[0])) / det;
    e[2] = (a[0] * (b[1] * r[2] - r[1] * c[1]) - a[1] * (b[0] * r[2] - r[1] * c[0]) + r[0] * (b[0] * c[1] - b[1] * c[0])) / det;
    return e[0] == e[0] && e[1] == e[1] && e[2] == e[2] && fabsf(e[0]) < 1e5f;
}
// a model space point (or direction) -> this draw's view space (the blood / pick shaders' TEXCOORD4 space)
static void blood_model_to_view(const float m[3], bool point, float ix, float iy, float v[3])
{
    const float(*C)[4] = blood_c();
    auto row = [&](const float *r) { return m[0] * r[0] + m[1] * r[1] + m[2] * r[2] + (point ? r[3] : 0.0f); };
    v[0] = row(C[10]) * ix, v[1] = row(C[11]) * iy, v[2] = row(C[13]);
}
// The PICK: after a hit, the soldier's skinned draws are drawn again (blood_pick_draw, after each) into a 9 x 9 float target
// looking down the shot's line; the next frame reads it back (blood_pick_frame) for blood.cpp.
struct BloodPick { float o[3], r[3], u[3], f[3], ix, iy; int tile; };   // a pick's view this draw: from o along f (r right, u up), its tile
static BloodPick g_pick[8];
static int g_npick;
static bool g_pick_this;                       // this draw goes into the pick too
static IDirect3DSurface9 *g_pk_rt, *g_pk_ds, *g_pk_sys;
static IDirect3DPixelShader9 *g_pk_ps;
static bool g_pk_failed;
static uint32_t g_pk_frame = 0xFFFFFFFFu;      // the frame the pick target holds
static int g_pk_draws[8];                      // its draws, per tile
static uint32_t g_pk_mesh[16];                 // its slots: each mesh's vertex data
static int g_pk_nmesh;
static bool blood_pick_resources(IDirect3DDevice9 *d)
{
    if (g_pk_ps || g_pk_failed) return !g_pk_failed;
    static const char *kPickPS = "float4 main(float4 t : TEXCOORD0) : COLOR0 { return t; }\n";
    std::vector<uint8_t> code;
    std::string errors;
    if (FAILED(d->CreateRenderTarget(72, 9, D3DFMT_A32B32G32R32F, D3DMULTISAMPLE_NONE, 0, FALSE, &g_pk_rt, nullptr)) ||   // 8 tiles of 9 x 9
        FAILED(d->CreateDepthStencilSurface(72, 9, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &g_pk_ds, nullptr)) ||
        FAILED(d->CreateOffscreenPlainSurface(72, 9, D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &g_pk_sys, nullptr)) ||
        !compile_cached(kPickPS, "blood_pick_ps", {"ps_2_0"}, code, errors) || FAILED(d->CreatePixelShader((const DWORD *)code.data(), &g_pk_ps))) {
        g_pk_failed = true;
        logf("[blood] body blood pick unavailable (render target / shader failed): %s", errors.c_str());
        return false;
    }
    return true;
}
// the pick's view for this draw: the shot's line (model space) through the draw's own transform; from 1 m before the hit
static bool blood_pick_view(BloodPick &k, const float pm[3], const float dm[3])
{
    if (!blood_draw_proj(&k.ix, &k.iy)) return false;
    float pv[3], F[3];
    blood_model_to_view(pm, true, k.ix, k.iy, pv);
    blood_model_to_view(dm, false, k.ix, k.iy, F);
    const float fl = sqrtf(F[0] * F[0] + F[1] * F[1] + F[2] * F[2]);
    if (!(fl > 1e-4f) || !(pv[2] > 0.3f)) return false;
    for (int q = 0; q < 3; q++) F[q] /= fl;
    float R[3] = {F[2], 0.0f, -F[0]};   // (0 1 0) x F: right on the target, up stays up
    float rl = sqrtf(R[0] * R[0] + R[2] * R[2]);
    if (!(rl > 1e-3f)) R[0] = 1.0f, R[2] = 0.0f, rl = 1.0f;
    R[0] /= rl, R[2] /= rl;
    const float U[3] = {F[1] * R[2] - F[2] * R[1], F[2] * R[0] - F[0] * R[2], F[0] * R[1] - F[1] * R[0]};
    for (int q = 0; q < 3; q++) k.o[q] = pv[q] - F[q] * 1.0f, k.r[q] = R[q], k.u[q] = U[q], k.f[q] = F[q];
    return true;
}
// at a new frame: last frame's pick read back for blood.cpp
static void blood_pick_frame(IDirect3DDevice9 *d, uint32_t f)
{
    static uint32_t seen = 0xFFFFFFFFu;
    if (f == seen) return;
    const bool had = seen != 0xFFFFFFFFu;
    seen = f;
    if (!had) return;
    const int nt = blood_pick_tiles();
    static float px[9][72][4];
    bool read = false;
    int any = 0;
    for (int t = 0; t < 8; t++) any += g_pk_draws[t];
    if (any && g_pk_rt) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(d->GetRenderTargetData(g_pk_rt, g_pk_sys)) && SUCCEEDED(g_pk_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            for (int y = 0; y < 9; y++) memcpy(px[y], (const uint8_t *)lr.pBits + y * lr.Pitch, sizeof px[y]);
            g_pk_sys->UnlockRect();
            read = true;
        }
    }
    for (int t = 0; t < nt && t < 8; t++) {
        float tile[9][9][4];
        for (int y = 0; y < 9; y++) memcpy(tile[y], px[y][t * 9], sizeof tile[y]);
        blood_pick_result(t, read && g_pk_draws[t] > 0, tile, g_pk_mesh, g_pk_nmesh);
    }
    memset(g_pk_draws, 0, sizeof g_pk_draws), g_pk_nmesh = 0;
}
// this draw again into the pick target (the soldier's: blood_pick_begin matched it): the device's state kept and put back
static void blood_pick_draw(VertexShader *vs, uint32_t prim, uint32_t nidx, const uint16_t *idx, const void *verts, uint32_t stride)
{
    IDirect3DDevice9 *d = host3d::dev();
    IDirect3DVertexShader9 *pvs = vs_host_shader_pick(vs);
    if (!pvs || !g_pk_rt) return;
    const uint32_t mesh = (uint32_t)(uintptr_t)stream_data(0);
    int slot = 0;
    while (slot < g_pk_nmesh && g_pk_mesh[slot] != mesh) slot++;
    if (slot == g_pk_nmesh) {
        if (g_pk_nmesh >= 16) return;
        g_pk_mesh[g_pk_nmesh++] = mesh;
    }
    IDirect3DSurface9 *rt0 = nullptr, *rt1 = nullptr, *ds = nullptr;
    IDirect3DVertexShader9 *ovs = nullptr;
    IDirect3DPixelShader9 *ops = nullptr;
    D3DVIEWPORT9 vp;
    d->GetRenderTarget(0, &rt0);
    if (FAILED(d->GetRenderTarget(1, &rt1))) rt1 = nullptr;
    d->GetDepthStencilSurface(&ds);
    d->GetViewport(&vp);
    d->GetVertexShader(&ovs);
    d->GetPixelShader(&ops);
    static const D3DRENDERSTATETYPE kRS[] = {D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_CULLMODE, D3DRS_ALPHABLENDENABLE,
                                             D3DRS_ALPHATESTENABLE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE,
                                             D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_FILLMODE};
    static const DWORD kSet[] = {D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, D3DCULL_NONE, FALSE, FALSE, 0xF, FALSE, FALSE, FALSE, FALSE, 0, D3DFILL_SOLID};
    DWORD keep[sizeof kRS / sizeof kRS[0]];
    for (size_t k = 0; k < sizeof kRS / sizeof kRS[0]; k++) d->GetRenderState(kRS[k], &keep[k]);
    float c201[4], cpk[4][4];
    d->GetVertexShaderConstantF(201, c201, 1);
    d->GetVertexShaderConstantF(228, &cpk[0][0], 4);

    d->SetRenderTarget(0, g_pk_rt);
    if (rt1) d->SetRenderTarget(1, nullptr);
    d->SetDepthStencilSurface(g_pk_ds);
    const D3DVIEWPORT9 all = {0, 0, 72, 9, 0.0f, 1.0f};
    d->SetViewport(&all);
    const uint32_t f = g_frame_count.load();
    if (g_pk_frame != f) g_pk_frame = f, d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    for (size_t k = 0; k < sizeof kRS / sizeof kRS[0]; k++) d->SetRenderState(kRS[k], kSet[k]);
    d->SetVertexShader(pvs);
    d->SetPixelShader(g_pk_ps);
    for (int i = 0; i < g_npick; i++) {   // each pick in its own 9 x 9 tile
        const BloodPick &k = g_pick[i];
        const D3DVIEWPORT9 tv = {(DWORD)(k.tile * 9), 0, 9, 9, 0.0f, 1.0f};
        d->SetViewport(&tv);
        const float pr[4] = {k.ix, k.iy, 0, 0};   // the pick shader's view position: this draw's own 1 / P00, 1 / P11
        d->SetVertexShaderConstantF(201, pr, 1);
        const float pc[4][4] = {{k.o[0], k.o[1], k.o[2], (float)(slot + 1)}, {k.r[0], k.r[1], k.r[2], 0}, {k.u[0], k.u[1], k.u[2], 0}, {k.f[0], k.f[1], k.f[2], 0}};
        d->SetVertexShaderConstantF(228, &pc[0][0], 4);
        draw_indexed_up(prim, nidx, idx, verts, stride);
        g_pk_draws[k.tile]++;
    }

    d->SetVertexShaderConstantF(228, &cpk[0][0], 4);
    d->SetVertexShaderConstantF(201, c201, 1);
    d->SetVertexShader(ovs);
    d->SetPixelShader(ops);
    for (size_t k = 0; k < sizeof kRS / sizeof kRS[0]; k++) d->SetRenderState(kRS[k], keep[k]);
    d->SetRenderTarget(0, rt0);
    if (rt1) d->SetRenderTarget(1, rt1);
    d->SetDepthStencilSurface(ds);
    d->SetViewport(&vp);
    if (rt0) rt0->Release();
    if (rt1) rt1->Release();
    if (ds) ds->Release();
    if (ovs) ovs->Release();
    if (ops) ops->Release();
}

// THE BAKE (blood.cpp "THE MASKS"): a picked hit painted once into its soldier's mask - the mesh drawn in its texture space
// (TEXCOORD0 = register 9 -> the mask texel; the left half for rest pose x >= 0, the right half for x < 0: the textures are
// mirrored), each texel taking the decal at its rest pose point (register 0): the tile's alpha within 0.1 m of the hit's
// surface, faded where the surface turns from it; MAX blending keeps every hit.
static bool g_bake_this;                        // this draw bakes hits after it is drawn
static int g_bake_n, g_bake_slot;
static bool g_bake_fresh;
static BloodPoint g_bake_pts[16];
static float g_bake_U[16];
static IDirect3DVertexShader9 *g_bk_vs;
static IDirect3DPixelShader9 *g_bk_ps;
static bool g_bk_failed;
static bool blood_bake_resources(IDirect3DDevice9 *d, int slot)
{
    if (!g_bk_vs && !g_bk_failed) {
        static const char *kVS =
            "float4 bakeSide : register(c0); float4 texScale0 : register(c194);\n"   // (c194: this draw's 1/size for a linear texture - the NV2A's texel coordinates)
            "struct VI { float4 v0 : TEXCOORD0; float4 v9 : TEXCOORD9; };\n"
            "struct VO { float4 pos : POSITION; float4 rp : TEXCOORD0; };\n"
            "VO main(VI i) { VO o; float2 uv = i.v9.xy * texScale0.xy - bakeSide.zw;\n"   // as the pixel shader's TEXCOORD0, less the mesh's whole-unit offset
            "  o.pos = float4((uv.x * 0.5 + bakeSide.x * 0.5) * 2 - 1 - 1.0 / 512, 1 - uv.y * 2 + 1.0 / 256, 0, 1);\n"
            "  o.rp = float4(i.v0.xyz, 0); return o; }\n";
        static const char *kPS =
            "float4 bP : register(c0); float4 bT : register(c1); float4 bB : register(c2); float4 bN : register(c3); float4 bU : register(c4);\n"
            "sampler2D sheet : register(s0);\n"
            "float4 main(float4 rp : TEXCOORD0) : COLOR0 {\n"
            "  clip(bU.y > 0.5 ? -rp.x - 1e-5 : rp.x);\n"
            "  float3 e = rp.xyz - bP.xyz; float2 q = float2(dot(e, bT.xyz), dot(e, bB.xyz)) + 0.5; float d = dot(e, bN.xyz);\n"
            "  float3 fn = normalize(cross(ddx(rp.xyz), ddy(rp.xyz))); float c = dot(fn, bN.xyz);\n"
            "  float inside = (q.x >= 0 && q.x <= 1 && q.y >= 0 && q.y <= 1) ? 1 : 0;\n"
            "  float a = tex2D(sheet, float2(bU.x + saturate(q.x) * 0.25, 1 - saturate(q.y) * 0.125)).a;\n"
            "  a *= inside * saturate((d + 0.1) * 15) * saturate((0.1 - d) * 15) * saturate((c * c - 0.2) * 2.5);\n"
            "  a = max(a, bU.z);\n"   // (BLACK_BLOOD_MASKDUMP=2: every texel the mesh covers)
            "  return float4(a, a, a, a); }\n";
        std::vector<uint8_t> vc, pc;
        std::string errors;
        if (!compile_cached(kVS, "blood_bake_vs", {"vs_3_0"}, vc, errors) || FAILED(d->CreateVertexShader((const DWORD *)vc.data(), &g_bk_vs)) ||
            !compile_cached(kPS, "blood_bake_ps", {"ps_3_0"}, pc, errors) || FAILED(d->CreatePixelShader((const DWORD *)pc.data(), &g_bk_ps))) {
            g_bk_failed = true;
            logf("[blood] body blood bake unavailable (shader failed): %s", errors.c_str());
        }
    }
    if (g_bk_failed || slot < 0 || slot >= 96) return false;
    if (!g_mask_tex[slot] && FAILED(d->CreateTexture(512, 256, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_mask_tex[slot], nullptr))) {
        g_mask_tex[slot] = nullptr;
        static int nl;
        if (nl++ < 3) logf("[blood] body blood mask %d: no render target", slot);
        return false;
    }
    return true;
}
static void blood_bake_draw(uint32_t prim, uint32_t nidx, const uint16_t *idx, const void *verts, uint32_t stride)
{
    IDirect3DDevice9 *d = host3d::dev();
    IDirect3DSurface9 *mask = nullptr;
    if (!g_mask_tex[g_bake_slot] || FAILED(g_mask_tex[g_bake_slot]->GetSurfaceLevel(0, &mask))) return;
    IDirect3DSurface9 *rt0 = nullptr, *rt1 = nullptr, *ds = nullptr;
    IDirect3DVertexShader9 *ovs = nullptr;
    IDirect3DPixelShader9 *ops = nullptr;
    IDirect3DBaseTexture9 *otex = nullptr;
    D3DVIEWPORT9 vp;
    d->GetRenderTarget(0, &rt0);
    if (FAILED(d->GetRenderTarget(1, &rt1))) rt1 = nullptr;
    d->GetDepthStencilSurface(&ds);
    d->GetViewport(&vp);
    d->GetVertexShader(&ovs);
    d->GetPixelShader(&ops);
    d->GetTexture(0, &otex);
    IDirect3DBaseTexture9 *otex3 = nullptr;   // (the mask may be bound there for this draw's shading: not while it is drawn into)
    d->GetTexture(3, &otex3);
    d->SetTexture(3, nullptr);
    static const D3DRENDERSTATETYPE kRS[] = {D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_CULLMODE, D3DRS_ALPHABLENDENABLE, D3DRS_BLENDOP, D3DRS_SRCBLEND,
                                             D3DRS_DESTBLEND, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_COLORWRITEENABLE,
                                             D3DRS_STENCILENABLE, D3DRS_FOGENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE,
                                             D3DRS_FILLMODE};
    static const DWORD kSet[] = {D3DZB_FALSE, FALSE, D3DCULL_NONE, TRUE, D3DBLENDOP_MAX, D3DBLEND_ONE, D3DBLEND_ONE, FALSE, FALSE, 0xF,
                                 FALSE, FALSE, FALSE, FALSE, 0, D3DFILL_SOLID};
    static const D3DSAMPLERSTATETYPE kSS[] = {D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                              D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE};
    static const DWORD kSSet[] = {D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_LINEAR, 0, FALSE};
    const size_t nrs = sizeof kRS / sizeof kRS[0], nss = sizeof kSS / sizeof kSS[0];
    DWORD keep[sizeof kRS / sizeof kRS[0]], skeep[sizeof kSS / sizeof kSS[0]];
    for (size_t k = 0; k < nrs; k++) d->GetRenderState(kRS[k], &keep[k]);
    for (size_t k = 0; k < nss; k++) d->GetSamplerState(0, kSS[k], &skeep[k]);
    float vc0[4], pc0[5][4];
    d->GetVertexShaderConstantF(0, vc0, 1);
    d->GetPixelShaderConstantF(0, &pc0[0][0], 5);

    d->SetRenderTarget(0, mask);
    if (rt1) d->SetRenderTarget(1, nullptr);
    d->SetDepthStencilSurface(nullptr);
    const D3DVIEWPORT9 mv = {0, 0, 512, 256, 0.0f, 1.0f};
    d->SetViewport(&mv);
    static const bool probe = getenv("BLACK_BLOOD_MASKDUMP") && getenv("BLACK_BLOOD_MASKDUMP")[0] == '2';
    if (g_bake_fresh) {
        const HRESULT hr = d->Clear(0, nullptr, D3DCLEAR_TARGET, probe ? 0x40404040 : 0, 1.0f, 0);   // (MASKDUMP=2: grey, to see the dump works)
        static int nl;
        if (probe && nl++ < 4) logf("[blood] mask %d clear: %08lx", g_bake_slot, (unsigned long)hr);
    }
    for (size_t k = 0; k < nrs; k++) d->SetRenderState(kRS[k], kSet[k]);
    IDirect3DBaseTexture9 *sheet = nullptr;
    if (Resource *r = (Resource *)blood_sheet_resource()) sheet = host_texture(r, nullptr);
    d->SetTexture(0, sheet);
    for (size_t k = 0; k < nss; k++) d->SetSamplerState(0, kSS[k], kSSet[k]);
    d->SetVertexShader(g_bk_vs);
    d->SetPixelShader(g_bk_ps);
    static const float cover = getenv("BLACK_BLOOD_MASKDUMP") && getenv("BLACK_BLOOD_MASKDUMP")[0] == '2' ? 1.0f : 0.0f;
    // the mesh's texture coordinates wrap (the soldiers' run from -1 to 0 in v): the whole units below its smallest ones come
    // off, so it lands in the mask's 0-1 (the shaders read the fraction - the same place)
    float uv_off[2] = {0, 0};
    {
        const VertexShader *vs = g_st.vertex_shader ? vs_from_handle(g_st.vertex_shader) : nullptr;
        int e9 = -1;
        for (uint32_t e = 0; vs && e < vs->num_elements; e++) if (vs->elements[e].reg == 9 && e9 < 0) e9 = (int)e;
        float ts[4] = {1, 1, 1, 1}, lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
        d->GetVertexShaderConstantF(194, ts, 1);
        for (uint32_t i = 0; e9 >= 0 && i < nidx; i++) {
            const float *v = (const float *)verts + (size_t)idx[i] * (stride / 4) + e9 * 4;
            for (int q = 0; q < 2; q++) lo[q] = fminf(lo[q], v[q] * ts[q]), hi[q] = fmaxf(hi[q], v[q] * ts[q]);
        }
        if (lo[0] <= hi[0]) uv_off[0] = floorf(lo[0]), uv_off[1] = floorf(lo[1]);
        static int nl;
        if (nl++ < 6) logf("[blood] bake: mesh texture coordinates %.3f..%.3f, %.3f..%.3f -> less %.0f, %.0f%s", lo[0], hi[0], lo[1], hi[1], uv_off[0],
                           uv_off[1], (hi[0] - uv_off[0] > 1.001f || hi[1] - uv_off[1] > 1.001f) ? " (MORE than one unit: wraps over itself)" : "");
    }
    for (int i = 0; i < g_bake_n; i++)
        for (int side = 0; side < 2; side++) {
            const float sc[4] = {(float)side, 0, uv_off[0], uv_off[1]};
            const BloodPoint &b = g_bake_pts[i];
            const float pc[5][4] = {{b.p[0], b.p[1], b.p[2], 0}, {b.t[0], b.t[1], b.t[2], 0}, {b.b[0], b.b[1], b.b[2], 0},
                                    {b.n[0], b.n[1], b.n[2], 0}, {g_bake_U[i], (float)side, cover, 0}};
            d->SetVertexShaderConstantF(0, sc, 1);
            d->SetPixelShaderConstantF(0, &pc[0][0], 5);
            draw_indexed_up(prim, nidx, idx, verts, stride);
        }

    d->SetVertexShaderConstantF(0, vc0, 1);
    d->SetPixelShaderConstantF(0, &pc0[0][0], 5);
    d->SetVertexShader(ovs);
    d->SetPixelShader(ops);
    d->SetTexture(0, otex);
    d->SetTexture(3, otex3);
    for (size_t k = 0; k < nss; k++) d->SetSamplerState(0, kSS[k], skeep[k]);
    for (size_t k = 0; k < nrs; k++) d->SetRenderState(kRS[k], keep[k]);
    d->SetRenderTarget(0, rt0);
    if (rt1) d->SetRenderTarget(1, rt1);
    d->SetDepthStencilSurface(ds);
    d->SetViewport(&vp);
    for (IUnknown *u : {(IUnknown *)mask, (IUnknown *)rt0, (IUnknown *)rt1, (IUnknown *)ds, (IUnknown *)ovs, (IUnknown *)ops, (IUnknown *)otex, (IUnknown *)otex3})
        if (u) u->Release();
    static int nl;
    if (nl++ < 20) logf("[blood] baked %d hit(s) into soldier mask %d%s", g_bake_n, g_bake_slot, g_bake_fresh ? " (new)" : "");
    if (getenv("BLACK_BLOOD_MASKDUMP")) {   // tests: the mask after each of the first 12 bakes, as blood_mask_NN.bmp (alpha as grey)
        static int nd;
        IDirect3DSurface9 *sys = nullptr, *m = nullptr;
        D3DLOCKED_RECT lr;
        if (nd < 12 && SUCCEEDED(g_mask_tex[g_bake_slot]->GetSurfaceLevel(0, &m)) &&
            SUCCEEDED(d->CreateOffscreenPlainSurface(512, 256, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
            SUCCEEDED(d->GetRenderTargetData(m, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            char fn[64];
            snprintf(fn, sizeof fn, "blood_mask_%02d.bmp", nd++);
            if (FILE *f = fopen(fn, "wb")) {
                const uint32_t w = 512, h = 256, row = w * 3, size = 54 + row * h;
                uint8_t hd[54] = {'B', 'M'};
                memcpy(hd + 2, &size, 4);
                const uint32_t off = 54, ihs = 40, planes_bpp = 1 | (24 << 16);
                memcpy(hd + 10, &off, 4), memcpy(hd + 14, &ihs, 4), memcpy(hd + 18, &w, 4), memcpy(hd + 22, &h, 4), memcpy(hd + 26, &planes_bpp, 4);
                fwrite(hd, 1, 54, f);
                std::vector<uint8_t> line(row);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const uint8_t *src = (const uint8_t *)lr.pBits + y * lr.Pitch;
                    for (uint32_t x = 0; x < w; x++) line[x * 3] = line[x * 3 + 1] = line[x * 3 + 2] = src[x * 4 + 3];
                    fwrite(line.data(), 1, row, f);
                }
                fclose(f);
            }
            sys->UnlockRect();
        }
        if (sys) sys->Release();
        if (m) m->Release();
    }
}
static void blood_bind(IDirect3DDevice9 *d, int mode)
{
    const float uc[4] = {0.62f, 0.035f, 0.03f, 1.25f};   // the blood colour and its gain with the surface's brightness
    if (mode != 3) {   // (3: LIGHTING LOW's light pass gets it from its vertex shader)
        d->SetPixelShaderConstantF(mode == 2 ? kBloodC3 : kBloodC2, uc, 1);
        ppl_ps_const_lost(mode == 2 ? kBloodC3 : kBloodC2); // (the water's light count lies there too)
    }
    IDirect3DBaseTexture9 *t = g_blood_mask >= 0 ? g_mask_tex[g_blood_mask] : nullptr;
    if (t != g_tex_sent[3]) d->SetTexture(3, t), g_tex_sent[3] = t;
    d->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(3, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(3, D3DSAMP_MAXMIPLEVEL, 0);
    for (int k = 0; k <= 8; k++) g_ts_valid[3][k] = false;   // the game's own stage 3 values are sent again at its next use
}

bool begin_draw(DrawCtx &ctx)
{
    IDirect3DDevice9 *d = host3d::dev();
    if (!d) return false;
    if (!g_cfg.skip_caller.empty() && skip_by_caller()) return false;
    {   // BLACK_SKIP_TEX=<hex>,<hex>,... (tests): draws whose texture 0 is one of these resources are not drawn
        static uint32_t skip[8];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            if (const char *e = getenv("BLACK_SKIP_TEX"))
                for (const char *q = e; *q && nskip < 8;) {
                    char *end = nullptr;
                    skip[nskip++] = (uint32_t)strtoul(q, &end, 16);
                    if (!end || *end != ',') break;
                    q = end + 1;
                }
        }
        for (int i = 0; i < nskip; i++)
            if ((uint32_t)(uintptr_t)g_st.textures[0] == skip[i]) return false;
    }
    if (ppl_level()) // lighting: once a frame, this frame's camera, lights and shadow cube before this draw's state
        ppl_frame_prepare(vs_is_fvf(g_st.vertex_shader) ? nullptr : vs_from_handle(g_st.vertex_shader));
    g_draw_serial++;
    apply_render_states(d);
    bool ps = g_st.pixel_shader != 0;
    apply_texture_stages(d, !ps); // may copy a render target (outside the scene) first
    host3d::begin_scene();
    uint32_t h = g_st.vertex_shader;
    bool ppl = false;
    if (ppl_level()) { // per-pixel light pass (d3d/ppl.h); off: nothing here runs
        VertexShader *pvs = vs_is_fvf(h) ? nullptr : vs_from_handle(h);
        ppl = ppl_begin_draw(pvs, ps) && vs_host_shader(pvs);
        if (!ppl) ppl_cancel();
        g_ppl_sm3_want = ppl && ppl_sm3_on() && vs_host_shader_sm3(pvs); // the ps_3_0 light pass needs its vs_3_0 partner
        ppl_probe(pvs);
        ppl_sun_sample(pvs);
    } else if ((g_cfg.coop_role && coop_partner_tag_alpha() > 0.0f) || g_cfg.blood) {   // (always with blood on: begun at a hit, the first half second had no camera, or one left far behind)
        ppl_capture_camera(vs_is_fvf(h) ? nullptr : vs_from_handle(h));   // LIGHTING off: the PARTNER tag / body blood need the camera
    }
    g_blood_want = g_blood_skin = false;
    g_pick_this = false;
    g_bake_this = false;
    g_blood_mask = -1;
    // body blood: every skinned draw is matched to its soldier, picked and baked into (owner's -213 run: 17 of 20 real hits
    // never met their soldier while that waited on the shader's own conditions); only the blood shading itself needs them
    if (!vs_is_fvf(h)) {
        VertexShader *bvs = vs_from_handle(h);
        float em[3];
        if (bvs && blood_skinned(bvs) && blood_draw_eye(em)) {
            g_blood_skin = g_cfg.blood;
            const uint32_t f = g_frame_count.load();
            blood_pick_frame(d, f);
            const uint32_t mesh0 = (uint32_t)(uintptr_t)stream_data(0);
            const uint32_t body = blood_match(f, em, mesh0);
            if (body && blood_wants_bones(body)) blood_body_bones(f, body, &g_st.vs_constants[60], 30);   // his ragdoll's smears (blood.cpp)
            int tiles[8];
            float pm[8][3], dm[8][3];
            const int np = blood_pick_begin(f, body, tiles, pm, dm);
            g_npick = 0;
            for (int i = 0; i < np; i++)
                if (blood_pick_view(g_pick[g_npick], pm[i], dm[i])) g_pick[g_npick].tile = tiles[i], g_npick++;
            g_pick_this = g_npick > 0 && vs_host_shader_pick(bvs) && blood_pick_resources(d);
            const uint32_t mesh = (uint32_t)(uintptr_t)stream_data(0);
            // its mask: per vertex data AND texture (the pieces of one vertex buffer each have their texture's own layout)
            const uint32_t mkey = mesh ^ ((uint32_t)(uintptr_t)g_st.textures[0] * 2654435761u);
            if (body && (g_bake_n = blood_bake_take(body, mesh, g_bake_pts, g_bake_U, 16)) > 0) {   // new hits: into the mask after this draw
                g_bake_slot = blood_mask(f, body, mkey, true, &g_bake_fresh);
                g_bake_this = blood_bake_resources(d, g_bake_slot);
            }
            const int slot = blood_mask(f, body, mkey, false, nullptr);
            if (slot >= 0 && g_mask_tex[slot] && ps && ((render_state()[XRS_PSTEXTUREMODES] >> 15) & 0x1F) == 0 &&
                (ppl ? g_ppl_sm3_want || (ppl_level() == 1 && vs_host_shader_low_blood(bvs)) : vs_host_shader_blood(bvs) != nullptr))   // the light pass reads it itself; else the blood vertex shader
                g_blood_want = true, g_blood_mask = slot;
            static int nl;   // the log: what a soldier's draws are like
            if (body && nl < 12 && g_log_blood()) {
                nl++;
                logf("[blood] soldier %08x draw: mesh %08x, ps %d, texture modes %u, light pass %d sm3 %d -> blood %d", body, mesh, ps ? 1 : 0,
                     (render_state()[XRS_PSTEXTUREMODES] >> 15) & 0x1F, ppl ? 1 : 0, g_ppl_sm3_want ? 1 : 0, g_blood_want ? 1 : 0);
            }
        }
    }
    IDirect3DPixelShader9 *hps = ps ? ps_host_shader() : nullptr;
    set_ps(d, hps);
    if (hps) upload_ps_constants(d);
    else if (ps) apply_pixel_shader_fallback(d);
    if (hps && ppl) ppl_upload(d);
    const int blood = g_blood_want && hps ? g_blood_ps_mode : 0;
    if (blood) blood_bind(d, blood);
    {   // status every 300 frames while there is body blood: draws that wanted it / got it (plain, lit)
        static uint32_t want, got1, got2, lastf;
        want += g_blood_want, got1 += blood == 1, got2 += blood >= 2;
        const uint32_t f = g_frame_count.load();
        if (f / 300 != lastf / 300) {
            static int lines;
            if (want && lines++ < 10) logf("[blood] frame %u: %u skinned draws had body blood, %u plain, %u light pass", f, want, got1, got2);
            want = got1 = got2 = 0;
            lastf = f;
        }
    }
    if (vs_is_fvf(h)) {
        if (h) {
            set_vs(d, nullptr);
            set_fvf(d, h);
            apply_fvf_texture_scale(d);
            ctx.path = Path::Fvf;
            ctx.fvf = h;
        }
    } else if (VertexShader *vs = vs_from_handle(h)) {
        // a ps_3_0 light pass takes the vs_3_0 build of the same program (D3D9 does not mix shader models 2 and 3)
        IDirect3DVertexShader9 *hv = (ppl && hps && g_ppl_ps_sm3) ? vs_host_shader_sm3(vs) : vs_host_shader(vs);
        if (blood == 1) hv = vs_host_shader_blood(vs);   // the plain program + the decals' coordinates (TEXCOORD5-7), any LIGHTING
        if (blood == 3) hv = vs_host_shader_low_blood(vs);   // LIGHTING LOW's light pass
        if (hv) {
            set_vs(d, hv);
            upload_vs_constants(d);
            if (ppl_level()) ppl_upload_vs(d);
            else if (blood) {   // c201 = 1 / P00, 1 / P11 for its view position (the lighting's ppl_upload_vs sends it when on)
                float pr[4] = {0, 0, 0, 0};
                if (blood_draw_proj(&pr[0], &pr[1])) d->SetVertexShaderConstantF(201, pr, 1);
            }
            ctx.path = Path::Prog;
            ctx.vs = vs;
        }
    }
    if (ctx.path == Path::None) {
        g_st.draws_skipped++;
        return false;
    }
    // Vertex shaders compute the fog factor themselves (oFog -> table function): D3D9 vertex fog.
    DWORD fog_table = ctx.path == Path::Prog ? D3DFOG_NONE : render_state()[XRS_FOGTABLEMODE];
    if (fog_table != g_fog_table_sent) {
        d->SetRenderState(D3DRS_FOGTABLEMODE, fog_table);
        g_fog_table_sent = fog_table;
    }
    g_st.draws++;
    return true;
}

#include "d3d/dynbuf.inc" // ring buffers for changing geometry (dyn_draw)

void draw_up(uint32_t xprim, uint32_t verts, const void *data, uint32_t stride)
{
    Prim p = conv_prim(xprim, verts);
    if (!p.count) return;
    perf::add_draw(verts, verts * stride);
    IDirect3DDevice9 *d = host3d::dev();
    if (dyn_draw(d, p.type, p.count, data, verts, stride, p.quads ? quad_indices(verts / 4) : nullptr, p.count * 3)) return;
    if (p.quads)
        d->DrawIndexedPrimitiveUP(p.type, 0, verts, p.count, quad_indices(verts / 4), D3DFMT_INDEX16, data, stride);
    else
        d->DrawPrimitiveUP(p.type, p.count, data, stride);
}

void draw_indexed_up(uint32_t xprim, uint32_t nidx, const uint16_t *idx, const void *verts, uint32_t stride)
{
    if (!nidx) return;
    uint32_t mn = 0xFFFF, mx = 0;
    for (uint32_t i = 0; i < nidx; i++) {
        if (idx[i] < mn) mn = idx[i];
        if (idx[i] > mx) mx = idx[i];
    }
    Prim p = conv_prim(xprim, nidx);
    if (!p.count) return;
    perf::add_draw(mx - mn + 1, (mx - mn + 1) * stride);
    // Indices are rebased to the first vertex used and the data pointer moved to it, so MinVertexIndex is 0.
    // Microsoft's D3D9 reads only from MinVertexIndex on, but DXVK copies from vertex 0, and verts may point
    // before valid memory (DrawIndexedVertices passes the converted block minus mn vertices).
    const uint16_t base = (uint16_t)mn;
    if (p.quads) {
        g_tmp_indices.resize(p.count * 3);
        for (uint32_t q = 0; q < nidx / 4; q++) {
            const uint16_t *s = idx + q * 4;
            uint16_t *o = &g_tmp_indices[q * 6];
            o[0] = s[0] - base; o[1] = s[1] - base; o[2] = s[2] - base;
            o[3] = s[0] - base; o[4] = s[2] - base; o[5] = s[3] - base;
        }
        idx = g_tmp_indices.data();
    } else if (base) {
        g_tmp_indices.resize(nidx);
        for (uint32_t i = 0; i < nidx; i++) g_tmp_indices[i] = idx[i] - base;
        idx = g_tmp_indices.data();
    }
    if (dyn_draw(host3d::dev(), p.type, p.count, (const uint8_t *)verts + (size_t)mn * stride, mx - mn + 1, stride, idx,
                 p.quads ? p.count * 3 : nidx))
        return;
    host3d::dev()->DrawIndexedPrimitiveUP(p.type, 0, mx - mn + 1, p.count, idx, D3DFMT_INDEX16,
                                          (const uint8_t *)verts + (size_t)mn * stride, stride);
}

const uint8_t *stream_data(uint32_t stream)
{
    VertexBuffer *vb = g_st.streams[stream].vb;
    return vb ? (const uint8_t *)phys_to_virt(vb->Data) : nullptr;
}

#include "d3d/vcache.inc" // geometry cache (vc_draw)

} // namespace

void release_dynamic_buffers()
{
    IDirect3DDevice9 *d = host3d::dev();
    if (d) {
        d->SetStreamSource(0, nullptr, 0, 0);
        d->SetIndices(nullptr);
    }
    if (g_dyn_vb) g_dyn_vb->Release();
    if (g_dyn_ib) g_dyn_ib->Release();
    g_dyn_vb = nullptr;
    g_dyn_ib = nullptr;
    g_dyn_failed = false;
}

// Pre-transformed (XYZRHW) vertices carry Xbox screen pixels, but host render targets are scale_x/y() times
// larger: copy vertices [first, first+count) with x/y scaled. Returns a pointer usable with the original
// indices (the copy offset by -first vertices); other paths get `data` back unchanged.
std::vector<uint8_t> g_rhw;
const uint8_t *scale_rhw(const DrawCtx &ctx, const void *data, uint32_t first, uint32_t count, uint32_t stride)
{
    auto *src = (const uint8_t *)data;
    float sx = target_scale_x(), sy = target_scale_y();
    if (ctx.path != Path::Fvf || (ctx.fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW || (sx == 1 && sy == 1) || !src) return src;
    perf::Scope perf_scope(perf::kConvert);
    g_rhw.assign(src + (size_t)first * stride, src + (size_t)(first + count) * stride);
    for (uint32_t v = 0; v < count; v++) {
        float *p = (float *)&g_rhw[(size_t)v * stride];
        p[0] *= sx;
        p[1] *= sy;
    }
    return g_rhw.data() - (size_t)first * stride;
}

// ---- HLE draw functions ----

void __stdcall D3DDevice_DrawVerticesUP(uint32_t PrimitiveType, uint32_t VertexCount, const void *pVertexStreamZeroData,
                                        uint32_t VertexStreamZeroStride)
{
    DTRACE("%u, %u, %p, %u", PrimitiveType, VertexCount, pVertexStreamZeroData, VertexStreamZeroStride);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) {
        uint32_t stride = convert_vertices(ctx.vs, 0, VertexCount, (const uint8_t *)pVertexStreamZeroData, VertexStreamZeroStride);
        debug_draw("DrawVerticesUP", ctx, PrimitiveType, VertexCount, g_conv.data(), stride / 4);
        if (ppl_level()) ppl_glow_capture(ctx.vs, g_conv.data(), stride, VertexCount); // lighting: the game's glows
        set_decl(host3d::dev(), decl_for(ctx.vs));
        draw_up(PrimitiveType, VertexCount, g_conv.data(), stride);
        return;
    }
    debug_draw("DrawVerticesUP", ctx, PrimitiveType, VertexCount, (const float *)pVertexStreamZeroData, VertexStreamZeroStride / 4);
    draw_up(PrimitiveType, VertexCount, scale_rhw(ctx, pVertexStreamZeroData, 0, VertexCount, VertexStreamZeroStride),
            VertexStreamZeroStride);
}

void __stdcall D3DDevice_DrawVertices(uint32_t PrimitiveType, uint32_t StartVertex, uint32_t VertexCount)
{
    DTRACE("%u, %u, %u", PrimitiveType, StartVertex, VertexCount);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) {
        uint32_t stride = convert_vertices(ctx.vs, StartVertex, VertexCount, nullptr, 0);
        debug_draw("DrawVertices", ctx, PrimitiveType, VertexCount, g_conv.data(), stride / 4);
        if (ppl_level()) // lighting: static level geometry into the shadow cache
            ppl_capture(ctx.vs, PrimitiveType, nullptr, VertexCount, 0, g_conv.data(), stride,
                        ((uint64_t)(uintptr_t)stream_data(0) << 32) ^ ((uint64_t)StartVertex << 16) ^ VertexCount ^ 0x5A5A000000000000ull);
        if (ppl_level()) ppl_glow_capture(ctx.vs, g_conv.data(), stride, VertexCount);
        set_decl(host3d::dev(), decl_for(ctx.vs));
        draw_up(PrimitiveType, VertexCount, g_conv.data(), stride);
        return;
    }
    debug_draw("DrawVertices", ctx, PrimitiveType, VertexCount, nullptr, 0);
    const uint8_t *base = stream_data(0);
    uint32_t stride = g_st.streams[0].stride;
    if (!base || !stride) return;
    draw_up(PrimitiveType, VertexCount, scale_rhw(ctx, base, StartVertex, VertexCount, stride) + (size_t)StartVertex * stride, stride);
}

// --debug-frame: for indexed draws whose declaration has a packed normal (NORMPACKED3), write indices,
// positions and the raw normal dwords to a CSV, to check the normal decoding against the geometry.
void dump_packed_normal_geometry(const VertexShader *vs, uint32_t prim, uint32_t count, const uint16_t *idx, uint32_t mn, uint32_t mx)
{
    const VertexElement *pos = nullptr, *nrm = nullptr;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        if (vs->elements[i].reg == 0) pos = &vs->elements[i];
        if (vs->elements[i].xtype == 0x16) nrm = &vs->elements[i];
    }
    if (!pos || !nrm || pos->xtype != 0x32 || g_cfg.screenshot_dir.empty()) return;
    char name[64];
    snprintf(name, sizeof name, "\\f%u_d%u_geom.csv", g_frame_count.load() + 1, g_draw_serial);
    FILE *f = _wfopen((g_cfg.screenshot_dir + widen(name)).c_str(), L"w");
    if (!f) return;
    fprintf(f, "prim,%u\n", prim);
    for (uint32_t i = 0; i < count && i < 3000; i++) fprintf(f, "i,%u\n", idx[i]);
    auto data = [&](const VertexElement *e) {
        const uint8_t *b = stream_data(e->stream);
        uint32_t st = g_st.streams[e->stream].stride ? g_st.streams[e->stream].stride : vs->stream_stride[e->stream];
        return std::make_pair(b, st);
    };
    auto [pb, ps] = data(pos);
    auto [nb, ns] = data(nrm);
    if (pb && nb)
        for (uint32_t v = mn; v <= mx && v < mn + 4000; v++) {
            float p[3];
            uint32_t n;
            memcpy(p, pb + (size_t)v * ps + pos->offset, 12);
            memcpy(&n, nb + (size_t)v * ns + nrm->offset, 4);
            fprintf(f, "v,%u,%g,%g,%g,0x%08x\n", v, p[0], p[1], p[2], n);
        }
    fclose(f);
}

// BLACK_BLOOD_UVCHECK=1 (tests; owner 20261213 "Check mirroring first", before blood in the enemies' texture space): for
// each skinned mesh (first 40, once each), whether its left and right halves share texture coordinates. Rest pose
// positions (register 0): for each axis, the vertices away from the middle (> 3 cm) whose mirror image across that axis
// has a vertex within 1.5 cm; of those pairs, how many sit on the same texture coordinate (within 0.002) = mirrored mapping
static void blood_uv_check(const VertexShader *vs, uint32_t count, uint32_t stride)
{
    static const bool on = getenv("BLACK_BLOOD_UVCHECK") != nullptr;
    if (!on || !blood_skinned(vs) || count < 30 || count > 6000) return;
    static uint64_t seen[40];
    static int ns;
    const uint64_t key = ((uint64_t)(uintptr_t)stream_data(0) << 16) ^ count ^ ((uint64_t)(uintptr_t)g_st.textures[0] << 40);
    for (int i = 0; i < ns; i++) if (seen[i] == key) return;
    if (ns >= 40) return;
    seen[ns++] = key;
    int ep = -1, et = -1;
    char regs[160] = "";
    for (uint32_t e = 0; e < vs->num_elements; e++) {
        char b[16];
        snprintf(b, sizeof b, " %u:%02x", vs->elements[e].reg, vs->elements[e].xtype);
        strncat(regs, b, sizeof regs - strlen(regs) - 1);
        if (vs->elements[e].reg == 0) ep = (int)e;
        if (vs->elements[e].reg == 9 && et < 0) et = (int)e;
    }
    if (ep < 0 || et < 0) { logf("[uvcheck] mesh %u vertices, texture %p: no position / texcoord 0 (regs%s)", count, (void *)g_st.textures[0], regs); return; }
    const uint32_t sf = stride / 4;
    const float *v = g_conv.data();
    float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
    for (uint32_t i = 0; i < count; i++)
        for (int a = 0; a < 3; a++) lo[a] = fminf(lo[a], v[i * sf + ep * 4 + a]), hi[a] = fmaxf(hi[a], v[i * sf + ep * 4 + a]);
    char out[400];
    int o = snprintf(out, sizeof out, "[uvcheck] mesh %u vertices, texture %p, size %.2f x %.2f x %.2f (centre %.2f %.2f %.2f):", count,
                     (void *)g_st.textures[0], hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], (hi[0] + lo[0]) / 2, (hi[1] + lo[1]) / 2, (hi[2] + lo[2]) / 2);
    for (int a = 0; a < 3; a++) {   // mirror across the plane through 0 on axis a
        int side = 0, pairs = 0, same = 0;
        for (uint32_t i = 0; i < count; i++) {
            const float *p = &v[i * sf + ep * 4];
            if (fabsf(p[a]) < 0.03f) continue;
            side++;
            float m[3] = {p[0], p[1], p[2]};
            m[a] = -m[a];
            int best = -1;
            float bd = 0.015f * 0.015f;
            for (uint32_t j = 0; j < count; j++) {
                const float *q = &v[j * sf + ep * 4];
                const float d = (q[0] - m[0]) * (q[0] - m[0]) + (q[1] - m[1]) * (q[1] - m[1]) + (q[2] - m[2]) * (q[2] - m[2]);
                if (d < bd) bd = d, best = (int)j;
            }
            if (best < 0) continue;
            pairs++;
            const float *t1 = &v[i * sf + et * 4], *t2 = &v[best * sf + et * 4];
            if (fabsf(t1[0] - t2[0]) < 0.002f && fabsf(t1[1] - t2[1]) < 0.002f) same++;
        }
        o += snprintf(out + o, sizeof out - o, " axis %c: %d off the middle, %d with a mirror twin, %d of those on the same texel;", "xyz"[a], side, pairs, same);
    }
    logf("%s (regs%s)", out, regs);
}

void __stdcall D3DDevice_DrawIndexedVertices(uint32_t PrimitiveType, uint32_t VertexCount, const uint16_t *pIndexData)
{
    DTRACE("%u, %u, %p", PrimitiveType, VertexCount, pIndexData);
    pb_flush();
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    // the water (ppl_water.cpp): on ULTRA its first draw of a frame copies the frame and its depth - before this draw's state
    if (ppl_level() && pIndexData && !vs_is_fvf(g_st.vertex_shader))
        ppl_water_pre(vs_from_handle(g_st.vertex_shader), ((uint64_t)(uintptr_t)pIndexData << 32) ^ ((uint64_t)(uintptr_t)stream_data(0) << 8) ^ VertexCount);
    ppl_bake_pass();
    if (!begin_draw(ctx) || !pIndexData || !VertexCount) return;
    if (ctx.path == Path::Prog) {
        uint32_t mn, mx;
        index_range(pIndexData, VertexCount, &mn, &mx);
        const uint64_t shadow_key = ((uint64_t)(uintptr_t)pIndexData << 32) ^ ((uint64_t)(uintptr_t)stream_data(0) << 8) ^ VertexCount;
        // a known water draw: the vs_3_0 build of its own program + the water's pixel shader (owner: "a water material")
        bool water = false;
        if (ppl_level()) {
            IDirect3DPixelShader9 *wps = ppl_water_shader(ctx.vs, shadow_key);
            IDirect3DVertexShader9 *wvs = wps ? vs_host_shader_sm3(ctx.vs) : nullptr;
            if (wvs) {
                set_vs(host3d::dev(), wvs);
                set_ps(host3d::dev(), wps);
                upload_vs_constants(host3d::dev());
                ppl_upload_vs(host3d::dev());
                upload_ps_constants(host3d::dev());
                ppl_water_upload(host3d::dev());
                water = true;
            }
        }
        // The geometry cache: LIGHTING only needs the vertices of a piece its shadows have not seen; MED and up also run
        // their glow / bulb / light-cone checks on every draw's vertices - from the cache entry's CPU copy, no conversion
        // (a draw with body blood's pick takes the converted path below: the pick redraws those vertices)
        if (!g_pick_this && !g_bake_this && !debug_frame_active() && ppl_capture_done(ctx.vs, VertexCount, shadow_key)) {
            const bool med = ppl_med();
            const float *cached = nullptr;
            if (vc_draw(ctx.vs, PrimitiveType, VertexCount, pIndexData, mn, mx, med ? &cached : nullptr)) {
                if (cached) {
                    ppl_draw_tris(PrimitiveType, pIndexData, VertexCount, mn);
                    ppl_glow_capture(ctx.vs, cached, 16 * ctx.vs->num_elements, mx - mn + 1);
                    // props (ppl_shadow.cpp prop_capture): their places are kept and settled ones captured from the copy too
                    // (ppl_capture_done is true for every draw not in world space - without this no prop ever cast)
                    ppl_prop_capture(ctx.vs, PrimitiveType, pIndexData, VertexCount, mn, cached, 16 * ctx.vs->num_elements, shadow_key);
                    if (!water) ppl_water_learn(ctx.vs, cached, 16 * ctx.vs->num_elements, mx - mn + 1, shadow_key, PrimitiveType, pIndexData, VertexCount, mn);
                }
                return;
            }
        }
        if (getenv("BLACK_LOD_PROBE") && blood_skinned(ctx.vs)) {   // tests: skinned vertices and draws per 300 frames (LOD on / off)
            static uint64_t verts, draws;
            static uint32_t lastf;
            static int lines;
            verts += mx - mn + 1, draws++;
            const uint32_t f = g_frame_count.load();
            if (f / 300 != lastf / 300) {
                if (lines++ < 30) logf("[lod] frame %u: %llu skinned draws, %llu vertices (%.0f a draw)", f, draws, verts, draws ? (double)verts / draws : 0.0);
                verts = draws = 0, lastf = f;
            }
        }
        uint32_t stride = convert_vertices(ctx.vs, mn, mx - mn + 1, nullptr, 0);
        debug_draw("DrawIndexedVertices", ctx, PrimitiveType, mx - mn + 1, g_conv.data(), stride / 4); // (the converted vertices: the index count read past them)
        blood_uv_check(ctx.vs, mx - mn + 1, stride);
        if (ppl_level()) // lighting: static level geometry into the shadow cache
            ppl_capture(ctx.vs, PrimitiveType, pIndexData, VertexCount, mn, g_conv.data(), stride, shadow_key);
        if (ppl_level()) ppl_draw_tris(PrimitiveType, pIndexData, VertexCount, mn), ppl_glow_capture(ctx.vs, g_conv.data(), stride, mx - mn + 1);
        if (ppl_level() && !water) ppl_water_learn(ctx.vs, g_conv.data(), stride, mx - mn + 1, shadow_key, PrimitiveType, pIndexData, VertexCount, mn);
        if (debug_frame_active() && !g_cfg.debug_frame_end) // single debug frames only (ranges stay fast)
            dump_packed_normal_geometry(ctx.vs, PrimitiveType, VertexCount, pIndexData, mn, mx);
        set_decl(host3d::dev(), decl_for(ctx.vs));
        // indices refer to vertex 0: point the data "mn vertices before" the converted block
        draw_indexed_up(PrimitiveType, VertexCount, pIndexData, (const uint8_t *)g_conv.data() - (size_t)mn * stride, stride);
        if (g_pick_this) blood_pick_draw(ctx.vs, PrimitiveType, VertexCount, pIndexData, (const uint8_t *)g_conv.data() - (size_t)mn * stride, stride);
        if (g_bake_this) blood_bake_draw(PrimitiveType, VertexCount, pIndexData, (const uint8_t *)g_conv.data() - (size_t)mn * stride, stride), g_bake_this = false;
        return;
    }
    const uint8_t *base = stream_data(0);
    uint32_t stride = g_st.streams[0].stride;
    if (!base || !stride) return;
    if (ctx.path == Path::Fvf && (ctx.fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) {
        uint32_t mn = 0xFFFF, mx = 0;
        for (uint32_t i = 0; i < VertexCount; i++) {
            mn = pIndexData[i] < mn ? pIndexData[i] : mn;
            mx = pIndexData[i] > mx ? pIndexData[i] : mx;
        }
        base = scale_rhw(ctx, base, mn, mx - mn + 1, stride);
    }
    draw_indexed_up(PrimitiveType, VertexCount, pIndexData, base, stride);
}

// ---- push-buffer draws (immediate mode / inline arrays) ----

void draw_immediate(uint32_t prim, const float *verts, uint32_t count, uint32_t attr_mask)
{
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) { // the 16 attribute slots are exactly the shader's v0-v15
        debug_draw("immediate", ctx, prim, count, verts, 64);
        if (ppl_level()) ppl_glow_immediate(ctx.vs, verts, count); // lighting: the game's glows
        uint32_t mask = (attr_mask | vs_input_mask(ctx.vs) | 1u) & 0xFFFF, n = 0;
        uint8_t slot[16];
        for (uint32_t i = 0; i < 16; i++)
            if (mask & (1u << i)) slot[n++] = (uint8_t)i;
        if (n == 16) { // every slot: no smaller layout (not seen so far)
            KNOTE_ONCE("immediate-mode draw with all 16 attributes (256-byte vertices)");
            set_decl(host3d::dev(), decl_imm16());
            draw_up(prim, count, verts, 256);
            return;
        }
        KNOTE_ONCE("immediate-mode draws send %u of 16 attributes (mask 0x%x, %u-byte vertices)", n, mask, n * 16);
        if (g_imm_pack.size() < (size_t)count * n * 4) g_imm_pack.resize((size_t)count * n * 4);
        float *o = g_imm_pack.data();
        for (uint32_t v = 0; v < count; v++)
            for (uint32_t k = 0; k < n; k++, o += 4) memcpy(o, verts + v * 64 + slot[k] * 4, 16);
        set_decl(host3d::dev(), decl_imm(mask));
        draw_up(prim, count, g_imm_pack.data(), n * 16);
        return;
    }
    uint32_t fvf = ctx.fvf;
    // Rebuild the vertices in the current FVF layout from the 16 attribute slots
    // (0 position, 2 normal, 3 diffuse, 4 specular, 9.. texture coordinates).
    uint32_t stride = fvf_stride(fvf);
    std::vector<uint8_t> buf(stride * count);
    for (uint32_t v = 0; v < count; v++) {
        const float(*a)[4] = (const float(*)[4])(verts + v * 64);
        uint8_t *o = &buf[v * stride];
        auto putf = [&](float f) { memcpy(o, &f, 4); o += 4; };
        auto putc = [&](const float *c) {
            auto b = [](float x) { int i = (int)(x * 255.0f + 0.5f); return (uint32_t)(i < 0 ? 0 : i > 255 ? 255 : i); };
            uint32_t col = b(c[3]) << 24 | b(c[0]) << 16 | b(c[1]) << 8 | b(c[2]);
            memcpy(o, &col, 4);
            o += 4;
        };
        switch (fvf & D3DFVF_POSITION_MASK) {
        case D3DFVF_XYZRHW: // Xbox screen pixels -> render scale
            putf(a[0][0] * target_scale_x()); putf(a[0][1] * target_scale_y()); putf(a[0][2]); putf(a[0][3]);
            break;
        default: putf(a[0][0]); putf(a[0][1]); putf(a[0][2]); break;
        }
        if (fvf & D3DFVF_NORMAL) { putf(a[2][0]); putf(a[2][1]); putf(a[2][2]); }
        if (fvf & D3DFVF_DIFFUSE) putc(a[3]);
        if (fvf & D3DFVF_SPECULAR) putc(a[4]);
        uint32_t tc = (fvf >> 8) & 0xF;
        for (uint32_t i = 0; i < tc; i++) {
            static const uint32_t n[4] = {2, 3, 4, 1};
            uint32_t k = n[(fvf >> (16 + 2 * i)) & 3];
            for (uint32_t c = 0; c < k; c++) putf(a[9 + i][c]);
        }
    }
    draw_up(prim, count, buf.data(), stride);
}

void draw_inline_array(uint32_t prim, const uint32_t *data, uint32_t dwords)
{
    perf::Scope perf_scope(perf::kDraw);
    DrawCtx ctx;
    if (!begin_draw(ctx)) return;
    if (ctx.path == Path::Prog) { // inline data uses the stream-0 layout of the declaration
        uint32_t in_stride = ctx.vs->stream_stride[0];
        if (!in_stride) return;
        uint32_t count = dwords * 4 / in_stride;
        uint32_t stride = convert_vertices(ctx.vs, 0, count, (const uint8_t *)data, in_stride);
        // lighting: the game's glows - inline arrays too (the owner's level fires were drawn this way and never seen)
        if (ppl_level()) ppl_glow_capture(ctx.vs, g_conv.data(), stride, count);
        set_decl(host3d::dev(), decl_for(ctx.vs));
        draw_up(prim, count, g_conv.data(), stride);
        return;
    }
    uint32_t stride = fvf_stride(ctx.fvf);
    if (!stride) return;
    draw_up(prim, dwords * 4 / stride, scale_rhw(ctx, data, 0, dwords * 4 / stride, stride), stride);
}

// ---- screenshots ----

void screenshot_now(const char *tag)
{
    if (g_cfg.screenshot_dir.empty() || !host3d::dev()) return;
    CreateDirectoryW(g_cfg.screenshot_dir.c_str(), nullptr);
    std::wstring path = g_cfg.screenshot_dir + L"\\" + widen(tag) + L".png";
    bool ok = save_screenshot(path.c_str());
    logf("screenshot %s: %s", narrow(path).c_str(), ok ? "saved" : "FAILED");
}

bool save_screenshot(const wchar_t *path)
{
    IDirect3DDevice9 *d = host3d::dev();
    if (!d) return false;
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    RECT frame, pic; // the picture as shown in the window, without black bars
    host3d::frame_layout(&frame, &pic);
    bool ok = save_surface_png(bb, path, false, &pic);
    bb->Release();
    return ok;
}

// A render target surface (32-bit) as PNG: colour (opaque), or with alpha_as_gray its alpha channel;
// only the `crop` rectangle when given.
bool save_surface_png(IDirect3DSurface9 *src, const wchar_t *path, bool alpha_as_gray, const RECT *crop)
{
    IDirect3DDevice9 *d = host3d::dev();
    IDirect3DSurface9 *sys = nullptr;
    D3DSURFACE_DESC desc;
    src->GetDesc(&desc);
    D3DFORMAT format = desc.Format;
    UINT full_w = desc.Width, full_h = desc.Height;
    if (crop) {
        desc.Width = crop->right - crop->left;
        desc.Height = crop->bottom - crop->top;
    }
    bool ok = false;
    if (SUCCEEDED(d->CreateOffscreenPlainSurface(full_w, full_h, format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(d->GetRenderTargetData(src, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, crop, D3DLOCK_READONLY))) {
            std::vector<uint8_t> px(desc.Width * desc.Height * 4);
            for (UINT y = 0; y < desc.Height; y++) {
                memcpy(&px[y * desc.Width * 4], (uint8_t *)lr.pBits + y * lr.Pitch, desc.Width * 4);
                for (UINT x = 0; x < desc.Width; x++) {
                    uint8_t *p = &px[(y * desc.Width + x) * 4];
                    if (alpha_as_gray) p[0] = p[1] = p[2] = p[3];
                    p[3] = 0xFF;
                }
            }
            sys->UnlockRect();
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IWICImagingFactory *f = nullptr;
            IWICStream *st = nullptr;
            IWICBitmapEncoder *enc = nullptr;
            IWICBitmapFrameEncode *fr = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
                SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
                SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
                SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(desc.Width, desc.Height))) {
                WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
                fr->SetPixelFormat(&pf);
                ok = SUCCEEDED(fr->WritePixels(desc.Height, desc.Width * 4, (UINT)px.size(), px.data())) &&
                     SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
            }
            if (fr) fr->Release();
            if (enc) enc->Release();
            if (st) st->Release();
            if (f) f->Release();
        }
    }
    if (sys) sys->Release();
    return ok;
}

// ---- table ----

#define H(addr, fn, params, ret) {addr, #fn, (void *)&fn, params, ret}

static const Hle kTable[] = {
    H(0x00269c90, D3DDevice_DrawVerticesUP, "s s s s", false),
    H(0x00269e40, D3DDevice_DrawVertices, "s s s", false),
    H(0x00269f10, D3DDevice_DrawIndexedVertices, "s s s", false),
};

const Hle *hle_draw_table(size_t *count)
{
    *count = sizeof kTable / sizeof kTable[0];
    return kTable;
}

} // namespace xd3d
