// NV2A register combiners -> HLSL. Each general combiner stage computes, separately for RGB and alpha,
// AB (product or dot), CD (product or dot) and AB+CD (or a mux on r0.a), with per-input mappings and an
// output scale/bias, writing to r0/r1/v0/v1/t0-t3. The final combiner computes A*B + (1-A)*C + D (RGB)
// and G (alpha). Encodings follow the public NV_register_combiners / Xbox D3DPIXELSHADERDEF definitions.
#include "d3d/nv2a_psh.h"

#include "d3d/ppl.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace xd3d {
namespace {

bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

bool has_token(const std::string &s, const char *tok)
{
    const size_t n = strlen(tok);
    for (size_t p = s.find(tok); p != std::string::npos; p = s.find(tok, p + 1))
        if ((p == 0 || !ident_char(s[p - 1])) && (p + n >= s.size() || !ident_char(s[p + n]))) return true;
    return false;
}

// a combiner block's C0 / C1 locals, only those its code reads (a declared constant is a reserved one: compact_ps2_constants)
std::string combiner_consts(const std::string &body, unsigned c0, unsigned c1)
{
    const bool u0 = has_token(body, "C0"), u1 = has_token(body, "C1");
    if (!u0 && !u1) return "";
    char b[64];
    if (u0 && u1) snprintf(b, sizeof b, "    float4 C0 = pc[%u], C1 = pc[%u];\n", c0, c1);
    else snprintf(b, sizeof b, "    float4 %s = pc[%u];\n", u0 ? "C0" : "C1", u0 ? c0 : c1);
    return b;
}

// owner (Linux, Steam Proton): "with the lighting ... at LOW or higher gets corrupted rendering". Wine's HLSL compiler
// (vkd3d-shader, what d3dcompiler_47 is under Wine) reserves every register a register(cN) declaration names, read or
// not, and puts the shader's literal numbers after the highest one. The shader model 2 lit shaders declared all of
// c0-c31 (pc[18], fogColor, bumpMat[4], the lighting's c23-c31), so its literals went to c32-c48: past ps_2_x's 32
// constants. Windows' D3D9 refuses such a shader; DXVK refused the c48 ones and drew the rest with wrong numbers
// (reproduced on Windows with vkd3d 1.18 + DXVK 3.2: bleached pink ground, black trunks). Microsoft's compiler puts its
// literals in the declared-but-unread registers. Shader model 2 shaders now declare only the pc / bumpMat / fogColor
// registers they read, one register each - the most any of them reads plus Wine's literals is 30 of the 32.
void compact_ps2_constants(std::string &s)
{
    const std::string orig = s;
    std::string decls;
    struct Arr { const char *name; unsigned base, count; };
    for (const Arr &a : {Arr{"pc", 0, 18}, Arr{"bumpMat", 19, 4}}) {
        char whole[64];
        snprintf(whole, sizeof whole, "float4 %s[%u] : register(c%u);\n", a.name, a.count, a.base);
        const size_t at = s.find(whole);
        if (at == std::string::npos) continue;
        s.erase(at, strlen(whole));
        bool used[32] = {};
        const std::string open = std::string(a.name) + "[";
        for (size_t p = s.find(open); p != std::string::npos; p = s.find(open, p)) {
            if (p > 0 && ident_char(s[p - 1])) { p += open.size(); continue; }
            const size_t q = p + open.size(), close = s.find(']', q);
            if (close == std::string::npos || close == q || !isdigit((unsigned char)s[q])) { s = orig; return; } // not a literal index
            const unsigned idx = (unsigned)atoi(s.c_str() + q);
            if (idx >= a.count) { s = orig; return; }
            used[idx] = true;
            const std::string one = std::string(a.name) + "_" + std::to_string(idx);
            s.replace(p, close + 1 - p, one);
            p += one.size();
        }
        for (unsigned i = 0; i < a.count; i++) {
            if (!used[i]) continue;
            char d[64];
            snprintf(d, sizeof d, "float4 %s_%u : register(c%u);\n", a.name, i, a.base + i);
            decls += d;
        }
    }
    const char *fogr = "  float4 FOGR = float4(fogColor.rgb, 1);\n";
    const size_t f = s.find(fogr);
    if (f != std::string::npos) {
        s.erase(f, strlen(fogr));
        if (has_token(s, "FOGR")) s.insert(f, fogr);
    }
    const char *fogdecl = "float4 fogColor : register(c18);\n";
    const size_t fd = s.find(fogdecl);
    if (fd != std::string::npos) {
        s.erase(fd, strlen(fogdecl));
        if (has_token(s, "fogColor")) decls += fogdecl;
    }
    s.insert(0, decls);
}

const char *reg_name(uint32_t reg)
{
    switch (reg) {
    case 0: return "float4(0,0,0,0)";
    case 1: return "C0";
    case 2: return "C1";
    case 3: return "FOGR";
    case 4: return "v0";
    case 5: return "v1";
    case 8: return "t0";
    case 9: return "t1";
    case 10: return "t2";
    case 11: return "t3";
    case 12: return "r0";
    case 13: return "r1";
    case 14: return "V1R0";
    case 15: return "EF";
    default: return "float4(0,0,0,0)";
    }
}

// One 8-bit combiner input as an HLSL expression. rgb: RGB portion (else alpha portion).
// V1R0 sum and EF product exist only in the final combiner; general combiners read them as zero.
std::string input(uint32_t b, bool rgb)
{
    uint32_t reg = b & 0xF;
    if (reg >= 14) reg = 0;
    bool alpha_chan = (b & 0x10) != 0;
    uint32_t map = (b >> 5) & 7;
    std::string r = reg_name(reg);
    std::string x;
    if (rgb) x = alpha_chan ? "(" + r + ").aaa" : "(" + r + ").rgb";
    else x = alpha_chan ? "(" + r + ").a" : "(" + r + ").b";
    switch (map) {
    case 0: return "max(" + x + ", 0)";
    case 1: return "(1 - saturate(" + x + "))";
    case 2: return "(2 * max(" + x + ", 0) - 1)";
    case 3: return "(1 - 2 * max(" + x + ", 0))";
    case 4: return "(max(" + x + ", 0) - 0.5)";
    case 5: return "(0.5 - max(" + x + ", 0))";
    case 6: return x;
    default: return "(-" + x + ")";
    }
}

std::string out_map(const std::string &x, uint32_t flags)
{
    switch (flags & 0x38) {
    case 0x08: return "(" + x + " - 0.5)";
    case 0x10: return "(" + x + " * 2)";
    case 0x18: return "((" + x + " - 0.5) * 2)";
    case 0x20: return "(" + x + " * 4)";
    case 0x30: return "(" + x + " * 0.5)";
    default: return x;
    }
}

bool writable(uint32_t reg) { return reg == 4 || reg == 5 || (reg >= 8 && reg <= 13); }

std::string final_input(uint32_t b, bool rgb)
{
    uint32_t reg = b & 0xF;
    bool alpha_chan = (b & 0x10) != 0;
    bool invert = ((b >> 5) & 7) == 1;
    std::string r = reg_name(reg);
    std::string x;
    if (rgb) x = alpha_chan ? "(" + r + ").aaa" : "(" + r + ").rgb";
    else x = alpha_chan ? "(" + r + ").a" : "(" + r + ").b";
    return invert ? "(1 - saturate(" + x + "))" : "saturate(" + x + ")";
}

} // namespace

// BODY BLOOD (blood.cpp, owner 20261212 "add splatters on enemies textures too"): the soldier's blood MASK on sampler 3 (one
// per soldier and mesh, d3d/draw.cpp blood_bake_draw), read at the pixel's texture coordinate (TEXCOORD0) in the half for
// its side of the body (the rest pose x: < 0 = the right half; the soldiers' textures are mirrored left / right); the pixel
// takes blood red at its own brightness (bloodC: colour, w its gain - the light and the fog stay the surface's).
// The rest pose x: TEXCOORD4.w from the plain blood vertex shader (mode 1), TEXCOORD7.y in the ps_3_0 light pass (mode 2).
// LIGHTING LOW's light pass (mode 3, shader model 2): no constant is free (c23-c31 are its lights), so its vertex shader
// (vs_host_shader_low_blood) brings the rest pose x in TEXCOORD4.w and the colour in TEXCOORD6: LOW reads neither otherwise.
static std::string blood_decls(int mode)
{
    if (mode == 3) return "sampler2D bloodS : register(s3);\n#define bloodC I.tc6\n";
    char b[200];
    snprintf(b, sizeof b, "float4 bloodC : register(c%d);\nsampler2D bloodS : register(s3);\n", mode == 2 ? kBloodC3 : kBloodC2);
    return b;
}
static std::string blood_code(int mode)
{
    // (few literals: under Wine they take the registers after the last declared one, and shader model 2 stops at c31)
    return std::string("  { // body blood (blood.cpp): the soldier's mask\n") +
           (mode == 2 ? "    float rx = I.tc7.y;\n" : "    float rx = I.tc4.w;\n") +
           "    float2 mu = frac(I.tc0.xy);\n"   // (the texture coordinates wrap: the mask holds the mesh's fraction, draw.cpp blood_bake_draw)
           "    float bm = tex2D(bloodS, float2(mu.x * 0.5 + (rx < 0 ? 0.5 : 0), mu.y)).a;\n"
           "    float bl = (res.r + res.g + res.b) * 0.333;\n"
           "    res.rgb = lerp(res.rgb, bloodC.rgb * (bl * bloodC.w + 0.03), bm);\n"
           "  }\n";
}

std::string psh_to_hlsl(const PixelShaderDef &d, uint32_t tex_cube, bool ppl, bool sm3, int blood)
{
    std::string s;
    char b[512];
    const bool extra = ppl && !sm3 && !ppl_ps_bump(d.PSTextureModes); // lighting: 2 more lights in the bump matrices' place
    const int pmode = !ppl ? 0 : sm3 ? (ppl_ultra_shader() ? 3 : 2) : extra ? 1 : 0; // ppl_ps_decls / _epilogue: 0 base, 1 +2 lights, 2 ps_3_0 (+9, fog), 3 ps_3_0 ULTRA
    const std::string epilogue = !ppl ? std::string() : !sm3 && ppl_level() == 1 ? ppl_low_epilogue(g_ppl_low_n, extra) : std::string(ppl_ps_epilogue(pmode));
    if (blood) blood = !ppl ? 1 : sm3 ? 2 : ppl_level() == 1 && epilogue.find("I.tc6") == std::string::npos && epilogue.find("I.tc4.w") == std::string::npos ? 3 : 0;
    s += "float4 pc[18] : register(c0);\n"  // c0-7 stage C0, c8-15 stage C1, c16/17 final C0/C1
         "float4 fogColor : register(c18);\n";
    if (!extra) s += "float4 bumpMat[4] : register(c19);\n";
    s += ""
         "sampler2D s2d0 : register(s0); sampler2D s2d1 : register(s1); sampler2D s2d2 : register(s2); sampler2D s2d3 : register(s3);\n"
         "samplerCUBE scu0 : register(s0); samplerCUBE scu1 : register(s1); samplerCUBE scu2 : register(s2); samplerCUBE scu3 : register(s3);\n"
         "struct PSIn { float4 v0 : COLOR0; float4 v1 : COLOR1; float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
         "              float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3;";
    if (ppl) s += std::string(" float4 tc4 : TEXCOORD4; float4 tc5 : TEXCOORD5; float4 tc6 : TEXCOORD6; float4 tc7 : TEXCOORD7;") + (pmode == 3 ? " float2 vpos : VPOS;" : "") + " };\n" + ppl_ps_decls(pmode);
    else s += blood ? " float4 tc4 : TEXCOORD4; };\n" : " };\n";
    if (blood) s += blood_decls(blood);
    s += "float4 main(PSIn I) : COLOR0 {\n"
         "  float4 v0 = I.v0, v1 = I.v1;\n"
         "  float4 tc[4] = { I.tc0, I.tc1, I.tc2, I.tc3 };\n"
         "  float4 t0 = 0, t1 = 0, t2 = 0, t3 = 0;\n"
         "  float d0 = 0, d1 = 0, d2 = 0, d3 = 0;\n" // dot-product results of DOTPRODUCT stages
         "  float4 FOGR = float4(fogColor.rgb, 1);\n";
    // ---- texture stages ----
    for (int i = 0; i < 4; i++) {
        uint32_t mode = (d.PSTextureModes >> (5 * i)) & 0x1F;
        uint32_t in_stage = 0; // input texture for dependent modes
        if (i == 2) in_stage = (d.PSInputTexture >> 16) & 1;
        if (i == 3) in_stage = (d.PSInputTexture >> 20) & 3;
        if (i == 1) in_stage = 0;
        if (i > 0 && in_stage >= (uint32_t)i) in_stage = i - 1;
        uint32_t dotmap = i ? (d.PSDotMapping >> (4 * (i - 1))) & 7 : 0;
        std::string tin = "t" + std::to_string(in_stage);
        std::string nin = dotmap == 0 ? tin + ".rgb" : "(" + tin + ".rgb * 2 - 1)";
        bool cube = (tex_cube >> i) & 1;
        switch (mode) {
        case 0: break; // NONE
        case 1: case 2: // PROJECT2D / PROJECT3D
            snprintf(b, sizeof b, "  t%d = %s;\n", i,
                     cube ? ("texCUBE(scu" + std::to_string(i) + ", tc[" + std::to_string(i) + "].xyz)").c_str()
                          : ("tex2Dproj(s2d" + std::to_string(i) + ", float4(tc[" + std::to_string(i) + "].xy, 0, tc[" +
                             std::to_string(i) + "].w == 0 ? 1 : tc[" + std::to_string(i) + "].w))").c_str());
            s += b;
            break;
        case 3: // CUBEMAP
            snprintf(b, sizeof b, "  t%d = texCUBE(scu%d, tc[%d].xyz);\n", i, i, i);
            s += b;
            break;
        case 4: // PASSTHRU: the texture coordinate is the color
            snprintf(b, sizeof b, "  t%d = saturate(tc[%d]);\n", i, i);
            s += b;
            break;
        case 5: { // CLIPPLANE: kill the pixel when a coordinate fails the compare
            uint32_t cmp = (d.PSCompareMode >> (4 * i)) & 0xF;
            for (int c = 0; c < 4; c++) {
                const char comp = "xyzw"[c];
                snprintf(b, sizeof b, "  clip(%stc[%d].%c);\n", (cmp >> c) & 1 ? "" : "-", i, comp);
                s += b;
            }
            break;
        }
        case 6: case 7: // BUMPENVMAP (_LUM): offset the coordinates by the bump map
            snprintf(b, sizeof b,
                     "  { float2 du = %s.rg * 2 - 1; float2 o = float2(dot(du, bumpMat[%d].xz), dot(du, bumpMat[%d].yw));\n"
                     "    t%d = tex2D(s2d%d, tc[%d].xy + o); }\n",
                     tin.c_str(), i, i, i, i, i);
            s += b;
            break;
        case 15: // DPNDNT_AR
            snprintf(b, sizeof b, "  t%d = tex2D(s2d%d, %s.ar);\n", i, i, tin.c_str());
            s += b;
            break;
        case 16: // DPNDNT_GB
            snprintf(b, sizeof b, "  t%d = tex2D(s2d%d, %s.gb);\n", i, i, tin.c_str());
            s += b;
            break;
        case 17: // DOTPRODUCT: keep the dot for the next stage
            snprintf(b, sizeof b, "  d%d = dot(tc[%d].xyz, %s); t%d = d%d.xxxx;\n", i, i, nin.c_str(), i, i);
            s += b;
            break;
        case 9: // DOT_ST: (previous dot, this dot)
            snprintf(b, sizeof b, "  d%d = dot(tc[%d].xyz, %s); t%d = tex2D(s2d%d, float2(d%d, d%d));\n", i, i, nin.c_str(), i, i,
                     i > 0 ? i - 1 : 0, i);
            s += b;
            break;
        case 10: // DOT_ZW: depth replace (not emulated): pass the dot
            snprintf(b, sizeof b, "  d%d = dot(tc[%d].xyz, %s); t%d = d%d.xxxx;\n", i, i, nin.c_str(), i, i);
            s += b;
            break;
        case 13: case 14: case 11: case 12: case 18: { // DOT_STR_3D / CUBE / reflections: 3 dots form a vector
            snprintf(b, sizeof b, "  d%d = dot(tc[%d].xyz, %s);\n", i, i, nin.c_str());
            s += b;
            std::string n = "float3(d" + std::to_string(i > 1 ? i - 2 : 0) + ", d" + std::to_string(i > 0 ? i - 1 : 0) + ", d" +
                            std::to_string(i) + ")";
            if (mode == 12 || mode == 18) { // specular reflection: eye vector from the w components
                std::string e = "float3(tc[" + std::to_string(i > 1 ? i - 2 : 0) + "].w, tc[" + std::to_string(i > 0 ? i - 1 : 0) +
                                "].w, tc[" + std::to_string(i) + "].w)";
                n = "reflect(-" + e + ", normalize(" + n + "))";
            }
            snprintf(b, sizeof b, "  t%d = texCUBE(scu%d, %s);\n", i, i, n.c_str());
            s += b;
            break;
        }
        default: // BRDF and others: not emulated
            snprintf(b, sizeof b, "  t%d = 0; // texture mode %u not emulated\n", i, mode);
            s += b;
            break;
        }
    }
    if (pmode >= 2 && ((d.PSTextureModes >> 5) & 0x1F) == 1) s += ppl_ps_bake();
    if (pmode == 3 && ((d.PSTextureModes >> 5) & 0x1F) == 1) s += ppl_ps_bake_test(); // (tests: the level's baked light, t1, off or measured)
    // r0.a starts as t0.a on the NV2A
    s += "  float4 r0 = float4(0, 0, 0, t0.a), r1 = 0;\n";
    // ---- general combiners ----
    uint32_t stages = d.PSCombinerCount & 0xFF;
    if (stages > 8) stages = 8;
    bool unique_c0 = (d.PSCombinerCount & 0x1000) != 0, unique_c1 = (d.PSCombinerCount & 0x10000) != 0;
    // AB/CD mux: MSB tests r0.a >= 0.5, LSB tests the low bit of the 8-bit r0.a
    const char *mux = (d.PSCombinerCount & 0x100) ? "(r0.a >= 0.5)" : "(fmod(floor(saturate(r0.a) * 255 + 0.5), 2) >= 1)";
    for (uint32_t i = 0; i < stages; i++) {
        snprintf(b, sizeof b, "  { // stage %u\n", i);
        s += b;
        const size_t body_at = s.size();
        uint32_t ri = d.PSRGBInputs[i], ro = d.PSRGBOutputs[i], ai = d.PSAlphaInputs[i], ao = d.PSAlphaOutputs[i];
        uint32_t rflags = ro >> 12, aflags = ao >> 12;
        // RGB portion
        s += "    float3 A = " + input(ri >> 24, true) + ", B = " + input((ri >> 16) & 0xFF, true) + ", C = " +
             input((ri >> 8) & 0xFF, true) + ", D = " + input(ri & 0xFF, true) + ";\n";
        s += std::string("    float3 ab = ") + ((rflags & 2) ? "dot(A, B).xxx" : "A * B") + ";\n";
        s += std::string("    float3 cd = ") + ((rflags & 1) ? "dot(C, D).xxx" : "C * D") + ";\n";
        s += std::string("    float3 sm = ") + ((rflags & 4) ? std::string("(") + mux + " ? cd : ab)" : std::string("ab + cd")) + ";\n";
        s += "    ab = clamp(" + out_map("ab", rflags) + ", -1, 1); cd = clamp(" + out_map("cd", rflags) +
             ", -1, 1); sm = clamp(" + out_map("sm", rflags) + ", -1, 1);\n";
        // alpha portion
        s += "    float Aa = " + input(ai >> 24, false) + ", Ba = " + input((ai >> 16) & 0xFF, false) + ", Ca = " +
             input((ai >> 8) & 0xFF, false) + ", Da = " + input(ai & 0xFF, false) + ";\n";
        s += "    float aba = Aa * Ba, cda = Ca * Da;\n";
        s += std::string("    float sma = ") + ((aflags & 4) ? std::string("(") + mux + " ? cda : aba)" : std::string("aba + cda")) + ";\n";
        s += "    aba = clamp(" + out_map("aba", aflags) + ", -1, 1); cda = clamp(" + out_map("cda", aflags) +
             ", -1, 1); sma = clamp(" + out_map("sma", aflags) + ", -1, 1);\n";
        // writes (after all reads)
        uint32_t r_cd = ro & 0xF, r_ab = (ro >> 4) & 0xF, r_sum = (ro >> 8) & 0xF;
        uint32_t a_cd = ao & 0xF, a_ab = (ao >> 4) & 0xF, a_sum = (ao >> 8) & 0xF;
        if (writable(r_ab)) s += std::string("    ") + reg_name(r_ab) + ".rgb = ab;\n";
        if (writable(r_cd)) s += std::string("    ") + reg_name(r_cd) + ".rgb = cd;\n";
        if (writable(r_sum)) s += std::string("    ") + reg_name(r_sum) + ".rgb = sm;\n";
        if (writable(a_ab)) s += std::string("    ") + reg_name(a_ab) + ".a = aba;\n";
        if (writable(a_cd)) s += std::string("    ") + reg_name(a_cd) + ".a = cda;\n";
        if (writable(a_sum)) s += std::string("    ") + reg_name(a_sum) + ".a = sma;\n";
        if ((rflags & 0x80) && writable(r_ab)) s += std::string("    ") + reg_name(r_ab) + ".a = ab.b;\n"; // AB blue to alpha
        if ((rflags & 0x40) && writable(r_cd)) s += std::string("    ") + reg_name(r_cd) + ".a = cd.b;\n"; // CD blue to alpha
        s.insert(body_at, combiner_consts(s.substr(body_at), unique_c0 ? i : 0, 8 + (unique_c1 ? i : 0)));
        s += "  }\n";
    }
    // ---- final combiner ----
    if (d.PSFinalCombinerInputsABCD || d.PSFinalCombinerInputsEFG) {
        uint32_t abcd = d.PSFinalCombinerInputsABCD, efg = d.PSFinalCombinerInputsEFG;
        uint32_t flags = efg & 0xFF;
        s += "  { // final combiner\n";
        const size_t body_at = s.size();
        snprintf(b, sizeof b, "    float4 V1R0 = float4(%s + %s, 0);\n", (flags & 0x40) ? "(1 - v1.rgb)" : "v1.rgb",
                 (flags & 0x20) ? "(1 - r0.rgb)" : "r0.rgb");
        s += b;
        if (flags & 0x80) s += "    V1R0 = saturate(V1R0);\n";
        s += "    float4 EF = float4(" + final_input(efg >> 24, true) + " * " + final_input((efg >> 16) & 0xFF, true) + ", 0);\n";
        s += "    float3 A = " + final_input(abcd >> 24, true) + ", B = " + final_input((abcd >> 16) & 0xFF, true) + ", C = " +
             final_input((abcd >> 8) & 0xFF, true) + ", D = " + final_input(abcd & 0xFF, true) + ";\n";
        s += "    float G = " + final_input((efg >> 8) & 0xFF, false) + ";\n";
        if (ppl || blood) s += std::string("    float4 res = saturate(float4(A * B + (1 - A) * C + D, G));\n") + epilogue + (blood ? blood_code(blood) : std::string()) + "    return res;\n  }\n";
        else s += "    return saturate(float4(A * B + (1 - A) * C + D, G));\n  }\n";
        s.insert(body_at, combiner_consts(s.substr(body_at), 16, 17));
    } else {
        if (ppl || blood) s += std::string("  float4 res = saturate(r0);\n") + epilogue + (blood ? blood_code(blood) : std::string()) + "  return res;\n";
        else s += "  return saturate(r0);\n";
    }
    s += "}\n";
    if (!sm3) compact_ps2_constants(s);
    return s;
}

} // namespace xd3d
