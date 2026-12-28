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

#include <algorithm>
#include <atomic>
#include <vector>

namespace xd3d {
namespace {

std::unordered_map<std::string, IDirect3DPixelShader9 *> g_cache; // key: program dwords (no constants) + cube mask
std::unordered_set<IDirect3DPixelShader9 *> sm3_shaders; // the ps_3_0 light passes (need the vs_3_0 partner)
std::unordered_map<IDirect3DPixelShader9 *, int> blood_modes; // the shaders built with body blood, and where its constants are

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

// One light pass, built on another thread (shader_job): body blood's, else the plain one, else Wine's unrolled forms
std::atomic<bool> g_flat_seen; // (as g_ppl_flat, for those threads)
std::function<void(ShaderBuild &)> lit_job(const PixelShaderDef &def, uint32_t cube, bool want_blood)
{
    const std::string lit = psh_to_hlsl(def, cube, true, true), lit_blood = want_blood ? psh_to_hlsl(def, cube, true, true, 2) : std::string();
    { // (tests: BLACK_PPL_DUMPLIT=<file> - the first light pass, as compiled, to a file)
        static bool dl;
        if (!dl && getenv("BLACK_PPL_DUMPLIT")) { dl = true; if (FILE *fp = fopen(getenv("BLACK_PPL_DUMPLIT"), "wb")) fwrite(lit.data(), 1, lit.size(), fp), fclose(fp); }
    }
    return [lit, lit_blood](ShaderBuild &r) {
        const bool want = !lit_blood.empty();
        auto build = [&](const std::string &s) { r.errors.clear(); return r.ok = r.sm3 = compile_cached(s, "nv2a_psh", {"ps_3_0"}, r.code, r.errors); };
        // BLACK_PPL_SM3_FLAT=0: no unrolled form (the shader model 2 fallback); =2: the unrolled form only (a test of
        // Wine's path with Microsoft's compiler)
        static const char *const flat_env = getenv("BLACK_PPL_SM3_FLAT");
        static const bool flat = !(flat_env && flat_env[0] == '0'), flat_only = flat_env && flat_env[0] == '2';
        // body blood in the light pass; without it if that does not compile. Once Wine's compiler is known (a light pass came
        // only in the unrolled form) its looped form is not tried: it never builds there (below)
        if (want && !g_flat_seen && !flat_only) {
            if (build(lit_blood)) { r.blood = 2; return; }
            r.notes += "[blood] ps_3_0 light pass with body blood did not compile (without it): " + r.errors + "\n";
        }
        if (!flat_only && build(lit)) return;
        // owner: "make the ULTRA shaders compile under Wine too". Wine's HLSL compiler (vkd3d-shader 1.18, Proton) has no
        // texCUBElod and builds no ps_3_0 loop it cannot unroll ("HLSL_IR_LOOP not yet implemented"), so HIGH / ULTRA fell
        // back to shader model 2. The same shader with every loop unrolled (its branches are flattened anyway) compiles,
        // and under DXVK it is the fast one (m5 corridor, ULTRA, RTX 3060: Microsoft's + Windows D3D9 9.2 ms, Microsoft's
        // + DXVK 41.4 ms, unrolled + DXVK 8.8 ms). Its size made DXVK stall for seconds building pipelines (the owner's
        // Linux host): ppl_sm3_flat trims it. Only when the plain compile fails (Microsoft's compiler never takes this);
        // BLACK_PPL_SM3_FLAT (above)
        if (flat) {
            const std::string first = r.errors;
            // ... and body blood in that form too: owner (two-PC play, Linux host on Proton, LIGHTING ULTRA): "the enemies
            // didnt produce blood splatters on their model on the host side when the host was shooting at them". The hits
            // were baked into the soldier masks, but the only blood light pass was the looped one, which Wine's compiler
            // refused ("E9015: Register r32 exceeds limits"), so every soldier was drawn with the plain unrolled pass
            if (want) {
                if (build(ppl_sm3_flat(lit_blood))) r.blood = 2;
                r.notes += "[blood] ps_3_0 light pass with body blood, unrolled form: " + (r.ok ? std::string("compiled") : r.errors) + "\n";
            }
            if (!r.ok) build(ppl_sm3_flat(lit));
            if (r.ok) r.flat = true, g_flat_seen = true;
            r.notes += "[ppl] ps_3_0 light pass, unrolled form (" + std::to_string(ppl_flat_extra()) + " world lights past the slots): " + (r.ok ? std::string("compiled") : r.errors) + "\n";
            if (!r.ok) r.errors = first;
        }
        if (r.ok) return;
        r.notes += "[ppl] ps_3_0 light pass compile failed, shader model 2 instead: " + r.errors + "\n";
        static std::atomic<int> df{0};
        if (getenv("BLACK_PPL_DUMPFAIL") && df++ == 0) // (tests: the light pass that did not compile, to a file)
            if (FILE *fp = fopen(getenv("BLACK_PPL_DUMPFAIL"), "wb")) fwrite(lit.data(), 1, lit.size(), fp), fclose(fp);
    };
}

// A finished light pass: what it says goes to the log (the first few), Wine's form is known from here on
void lit_done(const ShaderBuild &r)
{
    static int lines, slow;
    for (size_t a = 0, e; (e = r.notes.find('\n', a)) != std::string::npos; a = e + 1)
        if (lines++ < 6) logf("%s", r.notes.substr(a, e - a).c_str());
    if (r.flat) g_ppl_flat = true;
    if (r.seconds > 0.2f && slow++ < 60) logf("[shader jobs] a light pass%s built beside the game in %.1f s (%d open)", r.blood ? " with body blood" : "", r.seconds, shader_jobs_open());
}

// A level coming up (nothing lit was drawn for half a second, or its first 3 frames): the loading screen hides the wait
uint32_t g_lit_first, g_lit_last;
void lit_seen()
{
    const uint32_t f = g_frame_count.load();
    if (f == g_lit_last) return;
    if (f - g_lit_last > 30) g_lit_first = f;
    g_lit_last = f;
}

// The materials met so far, kept in shadercache\known.bin: each is its ps_host_shader key without what the LIGHTING level
// adds. A new package changes every light pass; from the menu on they are all built again before a level needs them.
constexpr uint32_t kKeyN = 41;
struct Known { uint32_t k[kKeyN]; };
std::vector<Known> g_known_ps;
const uint32_t kBuiltIn[][kKeyN] = {
#include "d3d/known_materials.inc"
};
std::string known_path()
{
    char exe[MAX_PATH];
    const DWORD l = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string s = l && l < MAX_PATH ? std::string(exe, l) : std::string();
    const size_t q = s.find_last_of("\\/");
    return q == std::string::npos || g_cfg.no_shader_cache ? std::string() : s.substr(0, q) + "\\shadercache\\known.bin";
}
Known known_of(const uint32_t *key) { Known q; memcpy(q.k, key, sizeof q.k); q.k[kKeyN - 1] &= 0x400Fu; return q; } // (the cube maps, body blood)
bool is_known(const Known &q) { for (const Known &o : g_known_ps) if (!memcmp(&o, &q, sizeof q)) return true; return false; }
void known_load()
{
    static bool done;
    if (done) return;
    done = true;
    static const bool none = getenv("BLACK_SHADER_KNOWN") && getenv("BLACK_SHADER_KNOWN")[0] == '0'; // (tests: as if every material were new)
    if (none) return;
    for (const auto &b : kBuiltIn) g_known_ps.push_back(known_of(b));
    // ... and each with body blood (the first bullet to hit a soldier: 1.7 s of standstill in the owner's session), after the plain ones
    const size_t plain = g_known_ps.size();
    for (size_t i = 0; i < plain; i++) { Known q = g_known_ps[i]; q.k[kKeyN - 1] |= 0x4000u; if (!is_known(q)) g_known_ps.push_back(q); }
    const size_t built = g_known_ps.size();
    if (FILE *f = fopen(known_path().c_str(), "rb")) {
        Known q;
        while (g_known_ps.size() < 512 && fread(&q, sizeof q, 1, f) == 1) if (!is_known(q = known_of(q.k))) g_known_ps.push_back(q);
        fclose(f);
    }
    logf("[shader jobs] %zu known materials (%zu of them from this PC)", g_known_ps.size(), g_known_ps.size() - built);
}
void remember(const uint32_t *key, uint32_t n)
{
    if (n != kKeyN) return;
    known_load();
    const Known q = known_of(key);
    if (is_known(q) || g_known_ps.size() >= 512) return;
    g_known_ps.push_back(q);
    if (FILE *f = fopen(known_path().c_str(), "ab")) fwrite(&q, sizeof q, 1, f), fclose(f);
}
void pending_note(const uint32_t *key, uint32_t n)
{
    static int c;
    static std::unordered_set<std::string> said;
    if (c < 40 && said.insert(std::string((const char *)key, n * 4)).second) c++, logf("[shader jobs] a new material%s: its light pass is being built, drawn without it meanwhile", key[n - 1] & 0x4000u ? " (body blood)" : "");
}
bool level_coming_up() { return ps_level_coming_up(); }

} // namespace

bool ps_level_coming_up()
{
    static const bool never = getenv("BLACK_SHADER_NOWAIT") != nullptr; // (tests: the stand-ins shown at a level's start too)
    if (never) return false;
    const uint32_t f = g_frame_count.load();
    return f - g_lit_last > 30 || f - g_lit_first < 3;
}

bool g_blood_skin;      // this draw is a soldier's (skinned) and blood is on: LIGHTING LOW builds its blood form ahead
bool g_blood_want;      // this draw wants body blood (draw.cpp: a skinned draw, blood.cpp has hits in view)
int g_blood_ps_mode;     // what the bound pixel shader has: 0 none, 1 constants at c23 (shader model 2), 2 at c200 (ps_3_0 light pass)

IDirect3DPixelShader9 *ps_host_shader()
{
    const uint32_t *rs = render_state();
    if (ppl_this_draw()) lit_seen();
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
    if (ppl_this_draw() && g_ppl_sm3_want) { // ps_3_0: every world light, fog in the shader (its vs_3_0 partner compiled)
        ShaderBuild r;
        if (!shader_job(k, lit_job(def, cube, g_blood_want), r, level_coming_up() ? JobWait::Wait : JobWait::None)) {
            // still being built: this draw without the light pass meanwhile - or, a soldier just hit, without the blood on him
            pending_note(key, n);
            if (g_blood_want) {
                key[n - 1] &= ~0x4000u;
                auto nb = g_cache.find(std::string((const char *)key, n * 4));
                if (nb != g_cache.end() && nb->second) {
                    g_ppl_ps_sm3 = sm3_shaders.count(nb->second) != 0, g_blood_ps_mode = 0;
                    last_n = 0;
                    return nb->second;
                }
            }
            static std::unordered_map<std::string, IDirect3DPixelShader9 *> plain;
            auto p = plain.find(k);
            if (p == plain.end()) {
                IDirect3DPixelShader9 *s = nullptr;
                if (!compile_cached(hlsl, "nv2a_psh", {"ps_2_0", "ps_2_a", "ps_2_b"}, code, errors) ||
                    FAILED(host3d::dev()->CreatePixelShader((const DWORD *)code.data(), &s))) s = nullptr;
                p = plain.emplace(k, s).first;
            }
            g_ppl_ps_sm3 = false, g_blood_ps_mode = 0;
            last_n = 0; // (asked again at the next draw)
            return p->second;
        }
        ok = sm3 = r.ok, blood = r.blood, code = std::move(r.code), errors = r.errors;
        lit_done(r);
        remember(key, n);
    }
    if (!ok && ppl_this_draw()) { // ddx/ddy: ps_2_a; on failure the plain translation below
        std::string lit = psh_to_hlsl(def, cube, true);
        // LIGHTING LOW: with body blood (owner: "the blood splatters decal on the enemies flickers": every muzzle flash turns this
        // pass on for a moment, and it had no blood). Built along with the plain form, while the level starts, not at the first hit
        if (ppl_level() == 1 && (g_blood_want || g_blood_skin)) {
            const std::string litb = psh_to_hlsl(def, cube, true, false, 1);
            std::string err2;
            if (litb.find("bloodS") != std::string::npos) {
                const bool okb = compile_cached(litb, "nv2a_psh", {"ps_2_a"}, code, err2);
                if (okb && g_blood_want) ok = true, blood = 3;
                static int nb3;
                if (!okb && nb3++ < 3) logf("[blood] LIGHTING LOW pixel shader with body blood did not compile (without it): %s", err2.c_str());
            }
        }
        if (!ok) ok = compile_cached(lit, "nv2a_psh", {"ps_2_a"}, code, errors);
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

// Once a frame (ppl_before_present), from the menu on: the known materials' light passes for the LIGHTING level in use, one text
// a frame, each built beside the game when it is not in the store yet; the finished ones become shaders here
void ps_prepare_known()
{
    if (!shader_jobs_on() || !ppl_sm3_on() || !host3d::dev()) return;
    known_load();
    static size_t at;
    static int lvl = -1;
    static std::vector<std::string> open;
    static uint32_t t0;
    if (lvl != ppl_level()) {
        lvl = ppl_level(), at = 0, t0 = GetTickCount();
        ppl_mask_prepare(), ppl_water_prepare();
    }
    if (at < g_known_ps.size() && open.size() < 64) {
        const Known q = g_known_ps[at++];
        uint32_t key[kKeyN], n = 0, *d = nullptr;
        memcpy(key, q.k, sizeof key);
        PixelShaderDef def = {};
        d = (uint32_t *)&def;
        for (uint32_t i = 0; i < 57; i++) if (!(i >= 10 && i <= 25) && i != 43 && i != 44) d[i] = key[n++];
        def.PSTextureModes = key[n];
        const uint32_t cube = q.k[kKeyN - 1] & 0xF;
        const bool blood = (q.k[kKeyN - 1] & 0x4000u) != 0;
        key[kKeyN - 1] = cube | 0x300u | (ppl_ultra_shader() ? 0x400u : 0u) | (blood ? 0x4000u : 0u); // (as ps_host_shader)
        const std::string k((const char *)key, sizeof key);
        if (!g_cache.count(k) && !shader_job_known(k)) {
            ShaderBuild r;
            if (!shader_job(k, lit_job(def, cube, blood), r, JobWait::Early)) open.push_back(k);
            else open.push_back(k); // (handed over already: built again from the store - cannot happen with jobs on)
        }
    }
    static uint32_t made;
    for (size_t i = 0; i < open.size(); i++) {
        if (g_cache.count(open[i]) || !shader_job_known(open[i])) { open[i] = open.back(), open.pop_back(); break; } // a draw took it
        ShaderBuild r;
        if (!shader_job(open[i], nullptr, r, JobWait::Early)) continue;
        if (r.ok) {
            IDirect3DPixelShader9 *ps = nullptr;
            if (SUCCEEDED(host3d::dev()->CreatePixelShader((const DWORD *)r.code.data(), &ps)) && ps) {
                g_cache[open[i]] = ps, sm3_shaders.insert(ps), made++;
                if (r.blood) blood_modes[ps] = r.blood;
            }
            lit_done(r);
        }
        open[i] = open.back(), open.pop_back();
        if (open.empty() && at >= g_known_ps.size()) logf("[shader jobs] %u known light passes ready, %.1f s after the start", made, (GetTickCount() - t0) * 0.001f);
        break; // (one a frame)
    }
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
