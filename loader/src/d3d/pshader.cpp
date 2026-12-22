#include "d3d/pshader.h"

#include "d3d/host.h"
#include "perf.h"
#include "d3d/nv2a_psh.h"
#include "d3d/state.h"
#include "d3d/shader_cache.h"

#include "d3d/compiler.h"
#include "d3d/ppl.h"

#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace xd3d {
namespace {

std::unordered_map<std::string, IDirect3DPixelShader9 *> g_cache; // key: program dwords (no constants) + cube mask

uint32_t cube_mask()
{
    uint32_t m = 0;
    for (int s = 0; s < 4; s++) {
        Resource *r = g_st.textures[s];
        if (r && resource_type(r) == RTYPE_TEXTURE && (((PixelContainer *)r)->Format & FMT_CUBEMAP)) m |= 1u << s;
    }
    return m;
}

uint32_t pack_color(const float *v)
{
    auto c = [](float f) {
        f = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
        return (uint32_t)(f * 255.0f + 0.5f);
    };
    return (c(v[3]) << 24) | (c(v[0]) << 16) | (c(v[1]) << 8) | c(v[2]);
}

void unpack_color(uint32_t c, float *o)
{
    o[0] = ((c >> 16) & 255) / 255.0f;
    o[1] = ((c >> 8) & 255) / 255.0f;
    o[2] = (c & 255) / 255.0f;
    o[3] = (c >> 24) / 255.0f;
}

void log_def(const PixelShaderDef &d)
{
    logf("[psh] combiners 0x%x texmodes 0x%x dotmap 0x%x inputtex 0x%x compare 0x%x final 0x%08x 0x%08x", d.PSCombinerCount,
         d.PSTextureModes, d.PSDotMapping, d.PSInputTexture, d.PSCompareMode, d.PSFinalCombinerInputsABCD, d.PSFinalCombinerInputsEFG);
    for (uint32_t i = 0; i < (d.PSCombinerCount & 0xFF) && i < 8; i++)
        logf("[psh]   stage %u: rgb in 0x%08x out 0x%08x | alpha in 0x%08x out 0x%08x", i, d.PSRGBInputs[i], d.PSRGBOutputs[i],
             d.PSAlphaInputs[i], d.PSAlphaOutputs[i]);
}

} // namespace

bool g_blood_want;      // this draw wants body blood (draw.cpp: a skinned draw, blood.cpp has hits in view)
int g_blood_ps_mode;     // what the bound pixel shader has: 0 none, 1 constants at c23 (shader model 2), 2 at c200 (ps_3_0 light pass)

IDirect3DPixelShader9 *ps_host_shader()
{
    const uint32_t *rs = render_state();
    PixelShaderDef def = {};
    memcpy(&def, rs, 57 * 4);
    def.PSTextureModes = rs[XRS_PSTEXTUREMODES];
    uint32_t cube = cube_mask();
    // key: everything except the constant values (10-25, 43, 44)
    uint32_t key[48];
    uint32_t n = 0;
    for (uint32_t i = 0; i < 57; i++)
        if (!(i >= 10 && i <= 25) && i != 43 && i != 44) key[n++] = rs[i];
    key[n++] = def.PSTextureModes;
    key[n++] = cube | (ppl_this_draw() ? 0x100u : 0u) | (ppl_this_draw() && g_ppl_sm3_want ? 0x200u : 0u) | // the light pass (d3d/ppl.h), ps_3_0 or not
               (ppl_this_draw() && ppl_level() == 1 ? (g_ppl_low_n <= 2 ? 0x800u : 0x1000u) : 0u) | // LIGHTING LOW's own forms
               (ppl_this_draw() && g_ppl_sm3_want && ppl_ultra_shader() ? 0x400u : 0u) | // ... and its LIGHTING ULTRA variant (soft + screen-space shadows)
               (g_blood_want ? 0x4000u : 0u); // body blood (blood.cpp)
    static std::unordered_set<IDirect3DPixelShader9 *> sm3_shaders; // the ps_3_0 light passes (need the vs_3_0 partner)
    static std::unordered_map<IDirect3DPixelShader9 *, int> blood_modes; // the shaders built with body blood, and where its constants are
    static uint32_t last_key[48], last_n;
    static IDirect3DPixelShader9 *last_ps;
    auto blood_of = [&](IDirect3DPixelShader9 *p) { auto b = p ? blood_modes.find(p) : blood_modes.end(); return b == blood_modes.end() ? 0 : b->second; };
    if (n == last_n && !memcmp(key, last_key, n * 4)) { g_ppl_ps_sm3 = last_ps && sm3_shaders.count(last_ps); g_blood_ps_mode = blood_of(last_ps); return last_ps; } // most draws keep the previous shader
    std::string k((const char *)key, n * 4);
    auto it = g_cache.find(k);
    if (it != g_cache.end()) {
        memcpy(last_key, key, n * 4);
        last_n = n;
        g_ppl_ps_sm3 = it->second && sm3_shaders.count(it->second);
        g_blood_ps_mode = blood_of(it->second);
        return last_ps = it->second;
    }

    std::string hlsl = psh_to_hlsl(def, cube);
    std::vector<uint8_t> code;
    std::string errors;
    bool ok = false;
    bool sm3 = false;
    int blood = 0; // what the compiled shader got
    if (ppl_this_draw() && g_ppl_sm3_want) { // ps_3_0: 12 world lights, fog in the shader (its vs_3_0 partner compiled)
        std::string lit = psh_to_hlsl(def, cube, true, true);
        const std::string lit_blood = g_blood_want ? psh_to_hlsl(def, cube, true, true, 2) : std::string();
        // BLACK_PPL_SM3_FLAT=0: no unrolled form (the shader model 2 fallback); =2: the unrolled form only (a test of
        // Wine's path with Microsoft's compiler)
        static const char *const flat_env = getenv("BLACK_PPL_SM3_FLAT");
        static const bool flat = !(flat_env && flat_env[0] == '0'), flat_only = flat_env && flat_env[0] == '2';
        // body blood in the light pass; without it if that does not compile. Once Wine's compiler is known (g_ppl_flat: a
        // light pass came only in the unrolled form) its looped form is not tried: it never builds there (below)
        if (g_blood_want && !g_ppl_flat && !flat_only) {
            ok = sm3 = compile_cached(lit_blood, "nv2a_psh", {"ps_3_0"}, code, errors);
            if (ok) blood = 2;
            else { static int nb3; if (nb3++ < 3) logf("[blood] ps_3_0 light pass with body blood did not compile (without it): %s", errors.c_str()); }
        }
        { // (tests: BLACK_PPL_DUMPLIT=<file> - the first light pass, as compiled, to a file)
            static bool dl;
            if (!dl && getenv("BLACK_PPL_DUMPLIT")) { dl = true; if (FILE *fp = fopen(getenv("BLACK_PPL_DUMPLIT"), "wb")) fwrite(lit.data(), 1, lit.size(), fp), fclose(fp); }
        }
        if (!ok && !flat_only) ok = sm3 = compile_cached(lit, "nv2a_psh", {"ps_3_0"}, code, errors);
        // owner: "make the ULTRA shaders compile under Wine too". Wine's HLSL compiler (vkd3d-shader 1.18, Proton) has no
        // texCUBElod and builds no ps_3_0 loop it cannot unroll ("HLSL_IR_LOOP not yet implemented"), so HIGH / ULTRA fell
        // back to shader model 2. The same shader with every loop unrolled (its branches are flattened anyway) compiles,
        // and under DXVK it is the fast one (m5 corridor, ULTRA, RTX 3060: Microsoft's + Windows D3D9 9.2 ms, Microsoft's
        // + DXVK 41.4 ms, unrolled + DXVK 8.8 ms). Its size made DXVK stall for seconds building pipelines (the owner's
        // Linux host): ppl_sm3_flat trims it. Only when the plain compile fails (Microsoft's compiler never takes this);
        // BLACK_PPL_SM3_FLAT (above)
        if (!ok && flat) {
            std::string err2;
            // ... and body blood in that form too: owner (two-PC play, Linux host on Proton, LIGHTING ULTRA): "the enemies
            // didnt produce blood splatters on their model on the host side when the host was shooting at them". The hits
            // were baked into the soldier masks, but the only blood light pass was the looped one, which Wine's compiler
            // refused ("E9015: Register r32 exceeds limits"), so every soldier was drawn with the plain unrolled pass
            if (g_blood_want) {
                ok = sm3 = compile_cached(ppl_sm3_flat(lit_blood), "nv2a_psh", {"ps_3_0"}, code, err2);
                if (ok) blood = 2, g_ppl_flat = true;
                static int nbf;
                if (nbf++ < 3) logf("[blood] ps_3_0 light pass with body blood, unrolled form: %s", ok ? "compiled" : err2.c_str());
            }
            if (!ok) ok = sm3 = compile_cached(ppl_sm3_flat(lit), "nv2a_psh", {"ps_3_0"}, code, err2);
            if (ok) g_ppl_flat = true;
            static int nff;
            if (nff++ < 3) logf("[ppl] ps_3_0 light pass, unrolled form (%d world lights past the slots): %s", ppl_flat_extra(),
                                ok ? "compiled" : err2.c_str());
        }
        static int nf3;
        if (!ok && nf3++ < 3) logf("[ppl] ps_3_0 light pass compile failed, shader model 2 instead: %s", errors.c_str());
        if (!ok && nf3 <= 1 && getenv("BLACK_PPL_DUMPFAIL")) { // (tests: the light pass that did not compile, to a file)
            if (FILE *fp = fopen(getenv("BLACK_PPL_DUMPFAIL"), "wb")) fwrite(lit.data(), 1, lit.size(), fp), fclose(fp);
        }
    }
    if (!ok && ppl_this_draw()) { // ddx/ddy: ps_2_a; on failure the plain translation below
        std::string lit = psh_to_hlsl(def, cube, true);
        ok = compile_cached(lit, "nv2a_psh", {"ps_2_a"}, code, errors);
        static int nf;
        if (!ok && nf++ < 3) logf("[ppl] light pass compile failed, plain shader instead: %s", errors.c_str());
    }
    if (!ok && g_blood_want && !ppl_this_draw()) { // body blood in the plain shader (not lit: c23-c28 are free)
        std::string err2;
        ok = compile_cached(psh_to_hlsl(def, cube, false, false, 1), "nv2a_psh", {"ps_2_0", "ps_2_a", "ps_2_b"}, code, err2);
        if (ok) blood = 1;
        else { static int nb2; if (nb2++ < 3) logf("[blood] pixel shader with body blood did not compile (without it): %s", err2.c_str()); }
    }
    if (!ok) ok = compile_cached(hlsl, "nv2a_psh", {"ps_2_0", "ps_2_a", "ps_2_b"}, code, errors);   // disk cache, see shader_cache.h
    IDirect3DPixelShader9 *ps = nullptr;
    static int logged;
    if (!ok) {
        logf("[psh] compile failed: %s", errors.c_str());
        log_def(def);
        static int dumped;
        if (dumped++ < 3) logf("[psh] HLSL:\n%s", hlsl.c_str());
    } else if (FAILED(host3d::dev()->CreatePixelShader((const DWORD *)code.data(), &ps))) {
        logf("[psh] CreatePixelShader failed");
        ps = nullptr;
    } else if (logged++ < 40) {
        logf("[psh] pixel shader #%zu translated (cube mask 0x%x)", g_cache.size() + 1, cube);
        log_def(def);
    }
    g_cache[k] = ps; // failures are cached too (drawn with the fallback)
    if (ps && sm3) sm3_shaders.insert(ps);
    if (ps && blood) blood_modes[ps] = blood;
    g_ppl_ps_sm3 = ps && sm3;
    g_blood_ps_mode = ps ? blood : 0;
    memcpy(last_key, key, n * 4);
    last_n = n;
    return last_ps = ps;
}

bool g_psc_ok;
int g_ps19;

void upload_ps_constants(IDirect3DDevice9 *d)
{
    const uint32_t *rs = render_state();
    // Nothing to do when the values these constants are made of are the ones last sent (and still in the device).
    uint32_t raw[35];
    memcpy(raw, rs + XRS_PSCONSTANT0_0, 8 * 4);
    memcpy(raw + 8, rs + XRS_PSCONSTANT1_0, 8 * 4);
    raw[16] = rs[43];
    raw[17] = rs[44];
    raw[18] = rs[XRS_FOGCOLOR];
    for (int s = 0; s < 4; s++) memcpy(raw + 19 + 4 * s, texture_state(s) + 22, 4 * 4); // BUMPENVMAT
    static uint32_t sent[35]; // 0-18: c0-c18, 19-34: c19-c22
    const bool send_a = !g_psc_ok || memcmp(sent, raw, 19 * 4) != 0;
    // a lit draw (shader model 2, no bump stage) puts lights in c19-c22 instead: ppl_upload
    const bool lights19 = ppl_this_draw() && !g_ppl_ps_sm3 && !ppl_ps_bump(rs[XRS_PSTEXTUREMODES]);
    const bool send_b = !lights19 && (g_ps19 != 1 || memcmp(sent + 19, raw + 19, 16 * 4) != 0);
    if (!send_a && !send_b) return;
    float c[23][4];
    for (int i = 0; i < 8; i++) {
        unpack_color(rs[XRS_PSCONSTANT0_0 + i], c[i]);
        unpack_color(rs[XRS_PSCONSTANT1_0 + i], c[8 + i]);
    }
    unpack_color(rs[43], c[16]); // PSFinalCombinerConstant0
    unpack_color(rs[44], c[17]); // PSFinalCombinerConstant1
    unpack_color(rs[XRS_FOGCOLOR], c[18]);
    for (int s = 0; s < 4; s++) {
        const uint32_t *ts = texture_state(s);
        memcpy(&c[19 + s][0], &ts[22], 4); // BUMPENVMAT00
        memcpy(&c[19 + s][1], &ts[23], 4); // BUMPENVMAT01
        memcpy(&c[19 + s][2], &ts[25], 4); // BUMPENVMAT10
        memcpy(&c[19 + s][3], &ts[24], 4); // BUMPENVMAT11
    }
    if (send_a) {
        d->SetPixelShaderConstantF(0, &c[0][0], 19);
        memcpy(sent, raw, 19 * 4);
        g_psc_ok = true;
    }
    if (send_b) {
        d->SetPixelShaderConstantF(19, &c[19][0], 4);
        memcpy(sent + 19, raw + 19, 16 * 4);
        g_ps19 = 1;
    }
}

void ps_set_constant(const PixelShaderDef *def, uint32_t reg, const float *v)
{
    uint32_t color = pack_color(v);
    uint32_t *rs = render_state();
    for (int i = 0; i < 8; i++) {
        if (((def->PSC0Mapping >> (4 * i)) & 0xF) == reg) rs[XRS_PSCONSTANT0_0 + i] = color;
        if (((def->PSC1Mapping >> (4 * i)) & 0xF) == reg) rs[XRS_PSCONSTANT1_0 + i] = color;
    }
    if ((def->PSFinalCombinerConstants & 0xF) == reg) rs[43] = color;
    if (((def->PSFinalCombinerConstants >> 4) & 0xF) == reg) rs[44] = color;
}

} // namespace xd3d
