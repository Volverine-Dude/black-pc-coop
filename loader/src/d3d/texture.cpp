// Xbox textures -> host textures. Swizzled (Morton order) and linear layouts are decoded on the CPU into
// A8R8G8B8, DXT data is uploaded as is. Host copies are cached per resource header and re-uploaded when
// the header changes, the game locks the texture, or a sampled hash of the texel data changes (checked at the
// first use in a frame, every 16th frame for textures that have not changed for a while).
#include "d3d/device.h"
#include "d3d/ppl.h"
#include "d3d/dispatch.h"
#include "d3d/host.h"
#include "d3d/state.h"
#include "perf.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <utility>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace xd3d {
namespace {

struct Entry {
    IDirect3DBaseTexture9 *tex = nullptr;
    uint32_t data = 0, format = 0, size = 0;
    const void *palette = nullptr;
    uint32_t hash = 0;
    bool dirty = false;
    uint32_t checked_frame = ~0u; // the frame the contents were last checked (hashing on every bind cost ~8 ms a frame)
    uint32_t stable = 0;          // consecutive checks without a change
    bool recolorable = false;     // a recolour rule's texture (ALT MUZZLE FLASH): uploaded again when the option changes
};

// A texture whose contents did not change for this many checks is checked every 16th frame only (busy
// scenes bind hundreds of textures a frame; hashing each once a frame still cost ~3 ms). Textures that
// change (video frames, render-to-memory) stay at one check a frame; a Lock marks a texture dirty at once.
constexpr uint32_t kStableChecks = 30;

std::unordered_map<const Resource *, Entry> g_cache;
// texture_set_override: a resource's host texture is this image instead of the game's data (blood.cpp)
struct Override { uint32_t w = 0, h = 0, levels = 1; std::vector<uint32_t> argb; };
std::unordered_map<const Resource *, Override> g_over;
CRITICAL_SECTION g_cs;
struct Init {
    Init() { InitializeCriticalSection(&g_cs); }
} g_init;

uint32_t fmt_of(const PixelContainer *pc) { return (pc->Format >> FMT_FORMAT_SHIFT) & 0xFF; }

uint32_t sample_hash(const uint8_t *p, uint32_t bytes)
{
    // Perf (owner: "optimizations are needed"): this was ~2 ms a frame (15 % of a mission 1 fight frame) - one FNV
    // chain, each step waiting for the last multiply. Four chains side by side (words 0, 1, 2, 3 of each group) run
    // about four times faster; big textures read 256 runs of 16 words (a 64-byte line each) spread evenly - as many
    // words as the old 1-in-(n/4096) stride. A swizzled texture's small square regions are contiguous in memory.
    constexpr uint32_t P = 16777619u;
    uint32_t h0 = 2166136261u, h1 = h0 ^ 1, h2 = h0 ^ 2, h3 = h0 ^ 3;
    const uint32_t n = bytes / 4;
    const uint32_t *d = (const uint32_t *)p;
    auto run = [&](uint32_t at, uint32_t len) { // len: a multiple of 4
        for (uint32_t j = 0; j < len; j += 4) {
            h0 = (h0 ^ d[at + j]) * P, h1 = (h1 ^ d[at + j + 1]) * P;
            h2 = (h2 ^ d[at + j + 2]) * P, h3 = (h3 ^ d[at + j + 3]) * P;
        }
    };
    if (n <= 8192) {
        run(0, n & ~3u);
        for (uint32_t i = n & ~3u; i < n; i++) h0 = (h0 ^ d[i]) * P;
    } else {
        constexpr uint32_t kRuns = 256, kRun = 16;
        const uint64_t span = (uint64_t)(n - kRun);
        for (uint32_t r = 0; r < kRuns; r++) run((uint32_t)(span * r / (kRuns - 1)) & ~(kRun - 1), kRun);
    }
    return (((h0 ^ h1) * P ^ h2) * P ^ h3) * P;
}

// Morton-order offset tables for one mip level.
struct Swizzle {
    uint32_t mx = 0, my = 0;
    Swizzle(uint32_t w, uint32_t h)
    {
        uint32_t bit = 1;
        for (uint32_t i = 1; i < w || i < h; i <<= 1) {
            if (i < w) { mx |= bit; bit <<= 1; }
            if (i < h) { my |= bit; bit <<= 1; }
        }
    }
    static uint32_t deposit(uint32_t v, uint32_t mask)
    {
        uint32_t r = 0;
        for (uint32_t b = 1; mask; b <<= 1) {
            uint32_t low = mask & (~mask + 1);
            if (v & b) r |= low;
            mask &= mask - 1;
        }
        return r;
    }
};

uint32_t expand5(uint32_t v) { return (v << 3) | (v >> 2); }
uint32_t expand6(uint32_t v) { return (v << 2) | (v >> 4); }
uint32_t expand4(uint32_t v) { return v * 17; }

// Decode one texel of an uncompressed Xbox format into A8R8G8B8.
uint32_t decode(uint32_t fmt, const uint8_t *p, const uint32_t *pal)
{
    uint32_t v16 = p[0] | (p[1] << 8);
    switch (fmt) {
    case XFMT_A8R8G8B8: case XFMT_LIN_A8R8G8B8: return *(const uint32_t *)p;
    case XFMT_X8R8G8B8: case XFMT_LIN_X8R8G8B8: return *(const uint32_t *)p | 0xFF000000;
    case XFMT_R5G6B5: case XFMT_LIN_R5G6B5:
        return 0xFF000000 | expand5(v16 >> 11) << 16 | expand6((v16 >> 5) & 63) << 8 | expand5(v16 & 31);
    case XFMT_A1R5G5B5: case XFMT_LIN_A1R5G5B5:
        return ((v16 & 0x8000) ? 0xFF000000 : 0) | expand5((v16 >> 10) & 31) << 16 | expand5((v16 >> 5) & 31) << 8 | expand5(v16 & 31);
    case XFMT_X1R5G5B5: case XFMT_LIN_X1R5G5B5:
        return 0xFF000000 | expand5((v16 >> 10) & 31) << 16 | expand5((v16 >> 5) & 31) << 8 | expand5(v16 & 31);
    case XFMT_A4R4G4B4: case XFMT_LIN_A4R4G4B4:
        return expand4(v16 >> 12) << 24 | expand4((v16 >> 8) & 15) << 16 | expand4((v16 >> 4) & 15) << 8 | expand4(v16 & 15);
    case XFMT_R6G5B5: case XFMT_LIN_R6G5B5:
        return 0xFF000000 | expand6(v16 >> 10) << 16 | expand5((v16 >> 5) & 31) << 8 | expand5(v16 & 31);
    case XFMT_L8: case XFMT_LIN_L8: return 0xFF000000 | p[0] * 0x010101u;
    case XFMT_AL8: case XFMT_LIN_AL8: return p[0] * 0x01010101u;
    case XFMT_A8: case XFMT_LIN_A8: return (uint32_t)p[0] << 24 | 0xFFFFFF;
    case XFMT_A8L8: case XFMT_LIN_A8L8: return (uint32_t)p[1] << 24 | p[0] * 0x010101u;
    case XFMT_L16: case XFMT_LIN_L16: return 0xFF000000 | p[1] * 0x010101u;
    case XFMT_P8: return pal ? pal[p[0]] : 0xFF000000 | p[0] * 0x010101u;
    case XFMT_R8B8: case XFMT_LIN_R8B8: return 0xFF000000 | (uint32_t)p[1] << 16 | p[0];
    case XFMT_G8B8: case XFMT_LIN_G8B8: return 0xFF000000 | (uint32_t)p[1] << 8 | p[0];
    case XFMT_V8U8: return 0xFF000000 | ((p[0] ^ 0x80u) << 16) | ((p[1] ^ 0x80u) << 8);
    case XFMT_A8B8G8R8: case XFMT_LIN_A8B8G8R8: { uint32_t v = *(const uint32_t *)p; return (v & 0xFF00FF00) | (v & 0xFF) << 16 | (v >> 16 & 0xFF); }
    case XFMT_B8G8R8A8: case XFMT_LIN_B8G8R8A8: { uint32_t v = *(const uint32_t *)p; return (v << 24) | (v >> 8); }
    case XFMT_R8G8B8A8: case XFMT_LIN_R8G8B8A8: { uint32_t v = *(const uint32_t *)p; return (v << 24) | (v >> 24 & 0xFF) << 16 | (v >> 16 & 0xFF) << 8 | (v >> 8 & 0xFF); }
    case XFMT_D24S8: case XFMT_LIN_D24S8: case XFMT_F24S8: case XFMT_LIN_F24S8: { uint32_t d = *(const uint32_t *)p >> 24; return 0xFF000000 | d * 0x010101u; }
    case XFMT_D16: case XFMT_LIN_D16: case XFMT_F16: case XFMT_LIN_F16: return 0xFF000000 | p[1] * 0x010101u;
    default: return 0xFFFF00FF; // magenta: format not handled
    }
}

uint32_t yuv_to_rgb(int y, int u, int v)
{
    int c = y - 16, d = u - 128, e = v - 128;
    auto clamp = [](int x) { return x < 0 ? 0 : x > 255 ? 255 : x; };
    int r = clamp((298 * c + 409 * e + 128) >> 8), g = clamp((298 * c - 100 * d - 208 * e + 128) >> 8),
        b = clamp((298 * c + 516 * d + 128) >> 8);
    return 0xFF000000 | r << 16 | g << 8 | b;
}

// Write level `level` of `pc` (from Xbox memory) into a locked host rect.
void upload_level(const PixelContainer *pc, uint32_t face, uint32_t level, uint8_t *dst, uint32_t dst_pitch, const uint32_t *pal)
{
    uint32_t fmt = fmt_of(pc);
    const FormatInfo &fi = format_info(fmt);
    uint32_t pitch, w, h;
    uint32_t off = texture_level_offset(pc, face, level, &pitch, &w, &h);
    const uint8_t *src = (const uint8_t *)phys_to_virt(pc->Data) + off;
    if (fi.compressed) {
        uint32_t rows = (h + 3) / 4;
        for (uint32_t y = 0; y < rows; y++) memcpy(dst + y * dst_pitch, src + y * pitch, pitch < dst_pitch ? pitch : dst_pitch);
        return;
    }
    uint32_t bpp = fi.bpp / 8;
    if (fmt == XFMT_YUY2 || fmt == XFMT_UYVY) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *s = src + y * pitch;
            uint32_t *d = (uint32_t *)(dst + y * dst_pitch);
            for (uint32_t x = 0; x + 1 < w; x += 2, s += 4) {
                int y0, y1, u, v;
                if (fmt == XFMT_YUY2) { y0 = s[0]; u = s[1]; y1 = s[2]; v = s[3]; }
                else { u = s[0]; y0 = s[1]; v = s[2]; y1 = s[3]; }
                d[x] = yuv_to_rgb(y0, u, v);
                d[x + 1] = yuv_to_rgb(y1, u, v);
            }
        }
        return;
    }
    if (fi.linear) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *s = src + y * pitch;
            uint32_t *d = (uint32_t *)(dst + y * dst_pitch);
            for (uint32_t x = 0; x < w; x++) d[x] = decode(fmt, s + x * bpp, pal);
        }
        return;
    }
    Swizzle sw(w, h);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t oy = Swizzle::deposit(y, sw.my);
        uint32_t *d = (uint32_t *)(dst + y * dst_pitch);
        uint32_t ox = 0;
        for (uint32_t x = 0; x < w; x++) {
            d[x] = decode(fmt, src + (ox | oy) * bpp, pal);
            ox = (ox - sw.mx) & sw.mx; // next x in Morton order
        }
    }
}

D3DFORMAT host_format(uint32_t fmt)
{
    switch (fmt) {
    case XFMT_DXT1: return D3DFMT_DXT1;
    case XFMT_DXT3: return D3DFMT_DXT3;
    case XFMT_DXT5: return D3DFMT_DXT5;
    default: return D3DFMT_A8R8G8B8;
    }
}

uint32_t total_bytes(const PixelContainer *pc)
{
    uint32_t w, h, d, levels;
    pixel_container_dims(pc, &w, &h, &d, &levels);
    uint32_t pitch, lw, lh;
    bool cube = (pc->Format & FMT_CUBEMAP) != 0;
    uint32_t last = texture_level_offset(pc, cube ? 5 : 0, levels - 1, &pitch, &lw, &lh);
    const FormatInfo &fi = format_info(fmt_of(pc));
    return last + pitch * (fi.compressed ? (lh + 3) / 4 : lh);
}

// ---- Recoloured textures ----
// Owner: "the mp5 muzzle flash ... it too orange, maybe change the hue to look more like the ak-47" (and "it alright if it
// affect others weapons too"). Mission 4, the MP5 firing, lighting off: the burst at the muzzle is a 6-vertex billboard drawn
// additively (fixed function, texture x vertex colour 0.47 0.43 0.32) with one of two 256x256 DXT5 textures averaging
// orange (1 : 0.63 : 0.41); skipping them (BLACK_SKIP_TEX, draw.cpp) took the regular bursts away. The particle flash under
// it (64x64 DXT1, 0.42 0.28 0.16, drawn after 99 % of shots) is orange too. Textures drawn with the AK-47's shots average
// about 1 : 0.70-0.77 : 0.52-0.58. A texture is known by its contents (a full FNV-1a hash of its data, its size and format:
// the same in every session and level; only computed for textures of a rule's size and format); its colours are moved toward
// a target colour by the rule's amount as it is uploaded: the texel's own luminance x the rule's tint (tint 1 1 1: grey, a
// desaturation; v14l-v14m). 60 % toward grey: the bursts' added light went from 1 : 0.79 : 0.59 to 1 : 0.92 : 0.79
// (yellow-white). Compressed textures: each block's two end colours (a DXT1 block whose end colours change order is swapped
// back, its indices remapped, so its mode stays). BLACK_TEX_KEYLOG=1 logs each new texture's key (tests: every texture is
// hashed then); BLACK_TEX_RECOLOR="key:amount,..." adds or overrides rules; BLACK_TEX_TINT="r,g,b" sets every rule's tint.
struct RecolorRule {
    uint32_t key, w, h, fmt;
    float amount;  // 0 none .. 1 all the way
    float tint[3]; // the target: luminance x tint (white becomes the tint)
};
// v14m (owner, after 60 %: "the uzi which share the same muzzle textures still have some orange textures and the
// modification made are too white"): the billboard has a third picture (the big orange fireball, ~1 shot in 3, also the
// "big burst" taken for an impact in v14l), and 35 % instead of 60 %.
// v14n (owner: "is possible to make the muzzle flash more warm with no white"): toward grey, the hot core stays white (the
// additive bursts pile up past 255 in every channel). Now all the way to amber: white becomes the tint, whose low blue
// keeps the piled-up core golden. Mission 2 (the bursts' share of white pixels / colour added): 35 % grey 6.4 % /
// 1 : 0.86 : 0.73; tint 1 0.78 0.30 0.8 % / 1 : 0.91 : 0.56 (lemon yellow); tint 1 0.62 0.20 0.1 % / 1 : 0.81 : 0.43 (gold).
// v14o (owner: "keep that colors but make it a little bit brighter"): the gold x 1.3 (red clips at 1 in the brightest
// texels). Mission 2 on HIGH, 2 s of fire, the brightest third of the frames: luma 95.6 (x1) / 101.8 (x1.25) / 104.8
// (x1.4, the core turning pale: white 1.1 %); same colour ratio.
// v14p (owner: "lets put the new muzzle flash colors as an option in the CO-OP menu as ALT MUZZLE FLASH with an on and off
// toggle, it wont be tied to the HIGH LIGHTING setting"): the rules apply only while ALT MUZZLE FLASH is on (g_cfg.alt_flash,
// black.ini alt_muzzle_flash; BLACK_ALT_FLASH=0/1 overrides, tests); a texture that matched a rule is marked in the cache
// and re-uploaded when the option changes (host_texture), so the switch shows at the next shot.
const RecolorRule kRecolor[] = {
    {0x71a7b364u, 256, 256, XFMT_DXT5, 1.0f, {1.3f, 0.806f, 0.26f}}, // the muzzle flash billboard
    {0xb306f865u, 256, 256, XFMT_DXT5, 1.0f, {1.3f, 0.806f, 0.26f}}, // the muzzle flash billboard, its second picture
    {0x0b018125u, 256, 256, XFMT_DXT5, 1.0f, {1.3f, 0.806f, 0.26f}}, // its third picture (the big fireball)
    {0xc498af18u, 64, 64, XFMT_DXT1, 1.0f, {1.3f, 0.806f, 0.26f}},   // the muzzle flash particles
};

uint32_t content_key(const uint8_t *p, uint32_t bytes, uint32_t w, uint32_t h, uint32_t fmt)
{
    uint32_t k = 2166136261u;
    for (uint32_t i = 0; i < bytes; i++) k = (k ^ p[i]) * 16777619u;
    return k ^ (w * 0x9E3779B1u) ^ (h * 0x85EBCA77u) ^ (fmt * 0xC2B2AE3Du);
}
// under SEH, as the change hash (#24: a texture's range can have an unmapped hole)
bool safe_content_key(const uint8_t *p, uint32_t bytes, uint32_t w, uint32_t h, uint32_t fmt, uint32_t *out)
{
    __try { *out = content_key(p, bytes, w, h, fmt); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// This texture's rule (nullptr: none, or amount 0)
const RecolorRule *recolor_rule(uint32_t key)
{
    static std::vector<RecolorRule> rules = [] {
        std::vector<RecolorRule> v;
        for (const RecolorRule &r : kRecolor)
            if (r.key) v.push_back(r);
        if (const char *e = getenv("BLACK_TEX_RECOLOR")) {
            for (const char *q = e; *q;) {
                char *end = nullptr;
                uint32_t k = (uint32_t)strtoul(q, &end, 16);
                if (!end || *end != ':') break;
                float a = (float)atof(end + 1);
                bool found = false;
                for (RecolorRule &r : v)
                    if (r.key == k) r.amount = a, found = true;
                if (!found) v.push_back({k, 0, 0, 0, a, {1, 1, 1}}); // (any size: BLACK_TEX_RECOLOR hashes every small texture)
                q = strchr(end, ',');
                if (!q) break;
                q++;
            }
        }
        if (const char *e = getenv("BLACK_TEX_TINT")) { // "r,g,b": every rule's tint (tests, tuning)
            float t[3] = {1, 1, 1};
            const char *q = e;
            for (int i = 0; i < 3 && *q; i++) {
                char *end = nullptr;
                t[i] = strtof(q, &end);
                if (!end || end == q) break;
                q = *end == ',' ? end + 1 : end;
            }
            for (RecolorRule &r : v) r.tint[0] = t[0], r.tint[1] = t[1], r.tint[2] = t[2];
        }
        return v;
    }();
    for (const RecolorRule &r : rules)
        if (r.key == key) return r.amount > 0 ? &r : nullptr;
    return nullptr;
}

// c += amount (luminance x tint - c)
inline void recolor_rgb(float &r, float &g, float &b, const RecolorRule &k)
{
    const float l = 0.299f * r + 0.587f * g + 0.114f * b, a = k.amount;
    r += a * (l * k.tint[0] - r), g += a * (l * k.tint[1] - g), b += a * (l * k.tint[2] - b);
}

void recolor565(uint16_t &c, const RecolorRule &k)
{
    float r = (float)(c >> 11) / 31.0f, g = (float)(c >> 5 & 63) / 63.0f, b = (float)(c & 31) / 31.0f;
    recolor_rgb(r, g, b, k);
    auto q = [](float v, float m) { return (uint16_t)std::min(m, std::max(0.0f, v * m + 0.5f)); };
    c = (uint16_t)(q(r, 31.0f) << 11 | q(g, 63.0f) << 5 | q(b, 31.0f));
}

// A level just written to a locked rect (host format: DXT1/3/5 blocks or A8R8G8B8), recoloured by rule `k`.
void recolor_level(uint8_t *dst, uint32_t pitch, uint32_t w, uint32_t h, uint32_t fmt, const RecolorRule &k)
{
    const FormatInfo &fi = format_info(fmt);
    if (fi.compressed) {
        const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bsz = fmt == XFMT_DXT1 ? 8 : 16, coff = fmt == XFMT_DXT1 ? 0 : 8;
        for (uint32_t y = 0; y < bh; y++)
            for (uint32_t x = 0; x < bw; x++) {
                uint8_t *b = dst + y * pitch + x * bsz + coff;
                uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
                const bool four = c0 > c1;
                recolor565(c0, k), recolor565(c1, k);
                uint32_t idx = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
                if (fmt == XFMT_DXT1 && four != (c0 > c1) && c0 != c1) { // the order flipped: swap the ends back
                    std::swap(c0, c1);
                    uint32_t out = 0;
                    for (int i = 0; i < 16; i++) {
                        uint32_t v = idx >> (i * 2) & 3;
                        v = four ? v ^ 1 : (v < 2 ? v ^ 1 : v); // 4-colour: 0<->1, 2<->3; 3-colour: 0<->1 only
                        out |= v << (i * 2);
                    }
                    idx = out;
                } else if (fmt == XFMT_DXT1 && four && c0 == c1) {
                    if (c0 > 0) c1 = (uint16_t)(c0 - 1); else c0 = 1; // keep the 4-colour mode (equal ends: 3-colour)
                }
                b[0] = (uint8_t)c0, b[1] = (uint8_t)(c0 >> 8), b[2] = (uint8_t)c1, b[3] = (uint8_t)(c1 >> 8);
                b[4] = (uint8_t)idx, b[5] = (uint8_t)(idx >> 8), b[6] = (uint8_t)(idx >> 16), b[7] = (uint8_t)(idx >> 24);
            }
        return;
    }
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *d = (uint32_t *)(dst + y * pitch);
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t v = d[x];
            float r = (float)(v >> 16 & 255), g = (float)(v >> 8 & 255), b = (float)(v & 255);
            recolor_rgb(r, g, b, k);
            auto q = [](float c) { return (uint32_t)std::min(255.0f, std::max(0.0f, c + 0.5f)); };
            d[x] = (v & 0xFF000000u) | q(r) << 16 | q(g) << 8 | q(b);
        }
    }
}

// The CO-OP page's ALT MUZZLE FLASH (the rules apply only while it is on); BLACK_ALT_FLASH=0/1 overrides it (tests)
bool alt_flash_on()
{
    static const int env = [] {
        const char *e = getenv("BLACK_ALT_FLASH");
        return e && *e ? atoi(e) : -1;
    }();
    return env >= 0 ? env != 0 : g_cfg.alt_flash;
}

// The recolour rule this texture matches (nullptr: none) whether or not the option is on, and BLACK_TEX_KEYLOG's line
const RecolorRule *recolor_for(Resource *r)
{
    static const bool keylog = getenv("BLACK_TEX_KEYLOG") != nullptr;
    static const bool every = keylog || getenv("BLACK_TEX_RECOLOR"); // tests: hash every small texture
    auto *pc = (PixelContainer *)r;
    if (pc->Format & FMT_CUBEMAP) return nullptr;
    uint32_t w, h, d, l;
    pixel_container_dims(pc, &w, &h, &d, &l);
    if (!every) { // only a texture of a rule's size and format is hashed (loading stays as fast)
        bool cand = false;
        for (const RecolorRule &k : kRecolor) cand |= k.w == w && k.h == h && k.fmt == fmt_of(pc);
        if (!cand) return nullptr;
    }
    const uint32_t bytes = total_bytes(pc);
    if (bytes > 256 * 1024) return nullptr; // (sprites and effects are small)
    uint32_t key = 0;
    if (!safe_content_key((const uint8_t *)phys_to_virt(pc->Data), bytes, w, h, fmt_of(pc), &key)) return nullptr;
    const RecolorRule *k = recolor_rule(key);
    if (keylog) logf("[tex] key %08x: texture %p %ux%u %s, %u bytes%s", key, (void *)r, w, h, format_info(fmt_of(pc)).name, bytes, k ? " - RECOLOURED" : "");
    else if (k && alt_flash_on())
        logf("[tex] texture %p (key %08x, %ux%u %s) recoloured: %.0f %% toward luminance x %.2f %.2f %.2f", (void *)r, key, w, h,
             format_info(fmt_of(pc)).name, k->amount * 100.0f, k->tint[0], k->tint[1], k->tint[2]);
    else if (k)
        logf("[tex] texture %p (key %08x, %ux%u %s): ALT MUZZLE FLASH off - its own colours", (void *)r, key, w, h, format_info(fmt_of(pc)).name);
    return k;
}

// An override image into texture t: level 0 as given, each further level the alpha-weighted 2x2 average of the one above
// (no dark fringes around the shapes).
void fill_override(IDirect3DTexture9 *t, const Override &o)
{
    std::vector<uint32_t> cur = o.argb, next;
    uint32_t w = o.w, h = o.h;
    for (uint32_t l = 0; l < t->GetLevelCount(); l++) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(t->LockRect(l, &lr, nullptr, 0))) {
            for (uint32_t y = 0; y < h; y++) memcpy((uint8_t *)lr.pBits + y * lr.Pitch, &cur[y * w], w * 4);
            t->UnlockRect(l);
        }
        if (w < 2 || h < 2) break;
        const uint32_t nw = w / 2, nh = h / 2;
        next.assign(nw * nh, 0);
        for (uint32_t y = 0; y < nh; y++)
            for (uint32_t x = 0; x < nw; x++) {
                uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
                for (uint32_t k = 0; k < 4; k++) {
                    const uint32_t p = cur[(2 * y + (k >> 1)) * w + 2 * x + (k & 1)], a = p >> 24;
                    sa += a, sr += ((p >> 16) & 0xFF) * a, sg += ((p >> 8) & 0xFF) * a, sb += (p & 0xFF) * a;
                }
                next[y * nw + x] = sa ? ((sa / 4) << 24 | (sr / sa) << 16 | (sg / sa) << 8 | (sb / sa)) : 0;
            }
        cur.swap(next);
        w = nw, h = nh;
    }
}

// Refill an existing host texture (same size/format) from Xbox memory. *recolorable: a recolour rule's texture.
void refill(IDirect3DBaseTexture9 *base, Resource *r, Palette *pal, bool *recolorable)
{
    {
        auto o = g_over.find(r);
        if (o != g_over.end() && base->GetType() == D3DRTYPE_TEXTURE) { fill_override((IDirect3DTexture9 *)base, o->second); return; }
    }
    auto *pc = (PixelContainer *)r;
    const uint32_t *palette = pal ? (const uint32_t *)phys_to_virt(pal->Data) : nullptr;
    if (base->GetType() == D3DRTYPE_CUBETEXTURE) {
        auto *t = (IDirect3DCubeTexture9 *)base;
        for (uint32_t f = 0; f < 6; f++)
            for (uint32_t l = 0; l < t->GetLevelCount(); l++) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(t->LockRect((D3DCUBEMAP_FACES)f, l, &lr, nullptr, 0))) {
                    upload_level(pc, f, l, (uint8_t *)lr.pBits, lr.Pitch, palette);
                    t->UnlockRect((D3DCUBEMAP_FACES)f, l);
                }
            }
        return;
    }
    auto *t = (IDirect3DTexture9 *)base;
    const RecolorRule *rc = recolor_for(r);
    *recolorable = rc != nullptr;
    if (!alt_flash_on()) rc = nullptr;
    for (uint32_t l = 0; l < t->GetLevelCount(); l++) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(t->LockRect(l, &lr, nullptr, 0))) {
            upload_level(pc, 0, l, (uint8_t *)lr.pBits, lr.Pitch, palette);
            D3DSURFACE_DESC sd;
            if (rc && SUCCEEDED(t->GetLevelDesc(l, &sd))) recolor_level((uint8_t *)lr.pBits, lr.Pitch, sd.Width, sd.Height, fmt_of(pc), *rc);
            t->UnlockRect(l);
        }
    }
}

IDirect3DBaseTexture9 *create_and_upload(Resource *r, Palette *pal, bool *recolorable)
{
    *recolorable = false;
    auto *pc = (PixelContainer *)r;
    uint32_t fmt = fmt_of(pc);
    uint32_t w, h, d, levels;
    pixel_container_dims(pc, &w, &h, &d, &levels);
    if (levels == 0) levels = 1;
    bool cube = (pc->Format & FMT_CUBEMAP) != 0;
    uint32_t dim = (pc->Format >> FMT_DIMENSION_SHIFT) & 0xF;
    if (dim == 3) {
        KNOTE_ONCE("volume textures are not uploaded yet (%ux%ux%u fmt %s)", w, h, d, format_info(fmt).name);
        return nullptr;
    }
    const uint32_t *palette = pal ? (const uint32_t *)phys_to_virt(pal->Data) : nullptr;
    D3DFORMAT hf = host_format(fmt);
    IDirect3DDevice9 *dev = host3d::dev();
    if (cube) {
        IDirect3DCubeTexture9 *t = nullptr;
        if (FAILED(dev->CreateCubeTexture(w, levels, 0, hf, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
        for (uint32_t f = 0; f < 6; f++)
            for (uint32_t l = 0; l < levels; l++) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(t->LockRect((D3DCUBEMAP_FACES)f, l, &lr, nullptr, 0))) {
                    upload_level(pc, f, l, (uint8_t *)lr.pBits, lr.Pitch, palette);
                    t->UnlockRect((D3DCUBEMAP_FACES)f, l);
                }
            }
        return t;
    }
    IDirect3DTexture9 *t = nullptr;
    {
        auto o = g_over.find(r);
        if (o != g_over.end()) {
            if (FAILED(dev->CreateTexture(o->second.w, o->second.h, o->second.levels, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr))) {
                logf("[tex] override %ux%u x%u failed - the game's own %ux%u", o->second.w, o->second.h, o->second.levels, w, h);
                t = nullptr;
            } else {
                fill_override(t, o->second);
                return t;
            }
        }
    }
    if (FAILED(dev->CreateTexture(w, h, levels, 0, hf, D3DPOOL_MANAGED, &t, nullptr))) {
        logf("[tex] CreateTexture %ux%u x%u %s failed", w, h, levels, format_info(fmt).name);
        return nullptr;
    }
    const RecolorRule *rc = recolor_for(r);
    *recolorable = rc != nullptr;
    if (!alt_flash_on()) rc = nullptr;
    for (uint32_t l = 0; l < levels; l++) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(t->LockRect(l, &lr, nullptr, 0))) {
            upload_level(pc, 0, l, (uint8_t *)lr.pBits, lr.Pitch, palette);
            D3DSURFACE_DESC sd;
            if (rc && SUCCEEDED(t->GetLevelDesc(l, &sd))) recolor_level((uint8_t *)lr.pBits, lr.Pitch, sd.Width, sd.Height, fmt, *rc);
            t->UnlockRect(l);
        }
    }
    return t;
}

} // namespace

// A texture's content key (as the recolour rules use) and size: the same image keeps its key from session to session,
// its address does not (lighting diagnostics: BLACK_PPL_SPOT). Small textures only (<= 256 KB); cached by address.
bool texture_content_key(Resource *r, uint32_t out[3])
{
    if (!r || resource_type(r) != RTYPE_TEXTURE) return false;
    auto *pc = (PixelContainer *)r;
    if (pc->Format & FMT_CUBEMAP) return false;
    static std::unordered_map<const void *, std::array<uint32_t, 4>> cache;
    auto it = cache.find(r);
    if (it == cache.end()) {
        std::array<uint32_t, 4> e = {0, 0, 0, 0};
        uint32_t d, l;
        pixel_container_dims(pc, &e[1], &e[2], &d, &l);
        const uint32_t bytes = total_bytes(pc);
        if (bytes <= 256 * 1024 && safe_content_key((const uint8_t *)phys_to_virt(pc->Data), bytes, e[1], e[2], fmt_of(pc), &e[0])) e[3] = 1;
        if (cache.size() > 8192) cache.clear();
        it = cache.emplace(r, e).first;
    }
    if (!it->second[3]) return false;
    memcpy(out, it->second.data(), 12);
    return true;
}

void pixel_container_dims(const PixelContainer *pc, uint32_t *w, uint32_t *h, uint32_t *d, uint32_t *levels)
{
    if (pc->Size) {
        *w = (pc->Size & SIZE_WIDTH_MASK) + 1;
        *h = ((pc->Size >> SIZE_HEIGHT_SHIFT) & 0xFFF) + 1;
        *d = 1;
        *levels = 1;
    } else {
        *w = 1u << ((pc->Format >> FMT_USIZE_SHIFT) & 0xF);
        *h = 1u << ((pc->Format >> FMT_VSIZE_SHIFT) & 0xF);
        *d = 1u << ((pc->Format >> FMT_PSIZE_SHIFT) & 0xF);
        *levels = (pc->Format >> FMT_MIPMAP_SHIFT) & 0xF;
        if (!*levels) *levels = 1;
    }
}

uint32_t texture_level_offset(const PixelContainer *pc, uint32_t face, uint32_t level, uint32_t *pitch, uint32_t *w, uint32_t *h)
{
    uint32_t tw, th, td, levels;
    pixel_container_dims(pc, &tw, &th, &td, &levels);
    const FormatInfo &fi = format_info(fmt_of(pc));
    if (pc->Size) { // linear: one level
        *pitch = (((pc->Size >> SIZE_PITCH_SHIFT) & 0xFF) + 1) * 64;
        *w = tw;
        *h = th;
        return 0;
    }
    auto level_bytes = [&](uint32_t l, uint32_t *p, uint32_t *lw, uint32_t *lh) {
        uint32_t x = tw >> l, y = th >> l;
        if (!x) x = 1;
        if (!y) y = 1;
        *lw = x;
        *lh = y;
        if (fi.compressed) {
            uint32_t bw = (x + 3) / 4, bh = (y + 3) / 4;
            *p = bw * fi.bpp * 2;
            return *p * bh;
        }
        *p = x * fi.bpp / 8;
        return *p * y;
    };
    uint32_t off = 0, p, lw, lh;
    if (face) {
        uint32_t face_bytes = 0;
        for (uint32_t l = 0; l < levels; l++) face_bytes += level_bytes(l, &p, &lw, &lh);
        face_bytes = (face_bytes + 127) & ~127u; // cube faces are 128-byte aligned
        off = face * face_bytes;
    }
    for (uint32_t l = 0; l < level; l++) off += level_bytes(l, &p, &lw, &lh);
    level_bytes(level, pitch, w, h);
    return off;
}

// two-PC play 20261116 #22 (co-op joiner, mission 5 part 6): a texture resource held a data address that was not
// readable (a3008202) and sample_hash faulted. #24 (20261116): a SECOND crash at sample_hash (blackrt+0xc4dea,
// read 0x8aacf870) with the #22 guard IN PLACE - the guard only probed first / middle / last bytes, and this
// resource's range had an UNMAPPED HOLE in the middle (the ends read fine).
// #26 (20261116): a VirtualQuery PAGE WALK caught the hole but cost ~15 FPS - it ran BEFORE the texture-cache
// skip, so every texture on every draw walked its whole range (hundreds of queries per fragmented heap range).
// REMOVED. The protection now: the cheap pointer probes here + the hash itself under SEH (hash_texture: a
// fault - hole, freed mid-frame, anything - skips THAT draw, the session lives).
static bool texture_readable(const void *p, uint32_t bytes)
{
    if (!p) return false;
    __try {
        volatile uint8_t a = ((const volatile uint8_t *)p)[0];
        volatile uint8_t b = bytes ? ((const volatile uint8_t *)p)[bytes - 1] : 0;
        volatile uint8_t c = bytes > 2 ? ((const volatile uint8_t *)p)[bytes / 2] : 0;
        (void)a; (void)b; (void)c;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// the hash itself under SEH: a range with a hole (or one that goes unreadable between the check and the walk)
// faults HERE, under our handler - the draw is skipped, the session lives (#24's and #26's net).
static bool hash_texture(const uint8_t *p, uint32_t bytes, uint32_t *out)
{
    if (!p) return false;
    __try { *out = sample_hash(p, bytes); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { *out = 0; return false; }
}
// two-PC play 20261117 (-24, joiner AV blackrt+0xC5B5A in host_texture): a texture's resource sat in a recycled level-part
// slot; the data probe above skipped it once, then the next call faulted reading the PALETTE pointer itself
// (pal = a278fe77, garbage) - the resource / palette HEADERS were read without protection. They are read under SEH now.
static bool tex_headers_readable(const Resource *r, const Palette *pal)
{
    __try {
        volatile uint32_t a = r->Data; (void)a;
        volatile uint32_t f = ((const PixelContainer *)r)->Format; (void)f;
        volatile uint32_t z = ((const PixelContainer *)r)->Size; (void)z;
        if (pal) { volatile uint32_t d = pal->Data; (void)d; }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
IDirect3DBaseTexture9 *host_texture(Resource *r, Palette *pal)
{
    if (!r) return nullptr;
    if (!tex_headers_readable(r, pal)) {
        static std::atomic<int> badr{0};
        if (badr.fetch_add(1) < 20) logf("d3d: texture %p / palette %p header is not readable - skipped this draw", (void *)r, (void *)pal);
        return nullptr;
    }
    if (!r->Data) return nullptr;
    // A stage keeps its palette when a texture of another format is bound: that palette never matched the cache entry's,
    // so those textures were hashed again at every draw (15 % of a frame on an Athlon II).
    if (fmt_of((const PixelContainer *)r) != XFMT_P8) pal = nullptr;
    {   // old CPUs: a texture already checked (this frame, or a stable one not due) needs no probes of its data
        auto *pc = (PixelContainer *)r;
        const uint32_t frame = g_frame_count.load(std::memory_order_relaxed);
        IDirect3DBaseTexture9 *t = nullptr;
        EnterCriticalSection(&g_cs);
        auto it = g_cache.find(r);
        if (it != g_cache.end()) {
            const Entry &e = it->second;
            const bool skip = e.checked_frame == frame || (e.stable >= kStableChecks && ((frame + ((uintptr_t)r >> 6)) & 15) != 0);
            if (skip && e.tex && !e.dirty && e.data == pc->Data && e.format == pc->Format && e.size == pc->Size &&
                e.palette == (pal ? phys_to_virt(pal->Data) : nullptr))
                t = e.tex;
        }
        LeaveCriticalSection(&g_cs);
        if (t) return t;
    }
    {
        auto *pc0 = (PixelContainer *)r;
        uint32_t bytes0 = total_bytes(pc0);
        bool ok = bytes0 < 0x4000000 && texture_readable(phys_to_virt(pc0->Data), bytes0) &&
                  (!pal || fmt_of(pc0) != XFMT_P8 || texture_readable(phys_to_virt(pal->Data), 1024));
        if (!ok) {
            static std::atomic<int> bad{0};
            if (bad.fetch_add(1) < 20) logf("d3d: texture %p data %08x (%u bytes, format %08x) is not readable - skipped this draw", (void *)r, pc0->Data, bytes0, pc0->Format);
            return nullptr;
        }
    }
    perf::Scope perf_scope(perf::kTexture);
    auto *pc = (PixelContainer *)r;
    EnterCriticalSection(&g_cs);
    {   // ALT MUZZLE FLASH switched (the CO-OP page): the textures it recolours are uploaded again at their next use
        // (BLACK_ALT_FLASH_FLIP=<frame>, tests: the option is switched at that frame, not saved - the path a switch after a
        // mission takes, with the flash textures already in the cache)
        static const uint32_t flip_at = [] {
            const char *e = getenv("BLACK_ALT_FLASH_FLIP");
            return e ? (uint32_t)strtoul(e, nullptr, 10) : 0u;
        }();
        static bool flipped = false;
        if (flip_at && !flipped && g_frame_count.load(std::memory_order_relaxed) >= flip_at) {
            flipped = true;
            g_cfg.alt_flash = !g_cfg.alt_flash;
            logf("[tex] BLACK_ALT_FLASH_FLIP: ALT MUZZLE FLASH switched %s (test, not saved)", g_cfg.alt_flash ? "on" : "off");
        }
        static bool was = alt_flash_on();
        const bool on = alt_flash_on();
        if (on != was) {
            was = on;
            int n = 0;
            for (auto &kv : g_cache)
                if (kv.second.recolorable) kv.second.dirty = true, n++;
            logf("[tex] ALT MUZZLE FLASH %s: %d flash texture(s) to upload again", on ? "on" : "off", n);
        }
    }
    Entry &e = g_cache[r];
    uint32_t frame = g_frame_count.load(std::memory_order_relaxed);
    bool skip = e.checked_frame == frame || (e.stable >= kStableChecks && ((frame + ((uintptr_t)r >> 6)) & 15) != 0);
    if (skip && e.tex && !e.dirty && e.data == pc->Data && e.format == pc->Format && e.size == pc->Size &&
        e.palette == (pal ? phys_to_virt(pal->Data) : nullptr)) {
        IDirect3DBaseTexture9 *t = e.tex;
        LeaveCriticalSection(&g_cs);
        return t;
    }
    e.checked_frame = frame;
    uint32_t bytes = total_bytes(pc);
    // #24: the hash runs under SEH (a range that goes unreadable between the check and the walk skips this draw)
    uint32_t hash = 0; bool hashed = hash_texture((const uint8_t *)phys_to_virt(pc->Data), bytes, &hash);
    const void *palptr = pal ? phys_to_virt(pal->Data) : nullptr;
    if (hashed && fmt_of(pc) == XFMT_P8 && pal) {
        uint32_t ph = 0;
        hashed = hash_texture((const uint8_t *)palptr, 1024, &ph);
        if (hashed) hash ^= ph;
    }
    if (!hashed) {
        static std::atomic<int> badh{0};
        if (badh.fetch_add(1) < 20) logf("d3d: texture %p data %08x faulted in the hash - skipped this draw", (void *)r, pc->Data);
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }
    bool same_shape = e.tex && e.data == pc->Data && e.format == pc->Format && e.size == pc->Size;
    bool stale = !same_shape || e.dirty || e.hash != hash || (fmt_of(pc) == XFMT_P8 && e.palette != palptr);
    e.stable = stale ? 0 : std::min<uint32_t>(e.stable + 1, kStableChecks);
    if (stale && same_shape) { // contents changed (video frames, render-to-memory): refill in place
        ppl_bake_lost(e.tex);
        refill(e.tex, r, pal, &e.recolorable);
        perf::add_texture_upload(bytes);
        e.palette = palptr;
        e.hash = hash;
        e.dirty = false;
        stale = false;
    }
    if (stale) {
        if (e.tex) ppl_bake_lost(e.tex), e.tex->Release();
        e.tex = create_and_upload(r, pal, &e.recolorable);
        perf::add_texture_upload(bytes);
        e.data = pc->Data;
        e.format = pc->Format;
        e.size = pc->Size;
        e.palette = palptr;
        e.hash = hash;
        e.dirty = false;
        static std::atomic<int> uploads{0};
        if (++uploads <= 40 || g_trace_d3d) {
            uint32_t w, h, d, l;
            pixel_container_dims(pc, &w, &h, &d, &l);
            logf("[tex] upload %p: %ux%u x%u %s%s, data 0x%08x", r, w, h, l, format_info(fmt_of(pc)).name,
                 (pc->Format & FMT_CUBEMAP) ? " cube" : "", pc->Data);
        }
    }
    IDirect3DBaseTexture9 *t = e.tex;
    LeaveCriticalSection(&g_cs);
    return t;
}

void texture_mark_dirty(const Resource *r)
{
    EnterCriticalSection(&g_cs);
    auto it = g_cache.find(r);
    if (it != g_cache.end()) it->second.dirty = true;
    LeaveCriticalSection(&g_cs);
}

void texture_set_override(const Resource *r, uint32_t w, uint32_t h, uint32_t levels, const uint32_t *argb)
{
    EnterCriticalSection(&g_cs);
    if (argb) {
        Override &o = g_over[r];
        o.w = w, o.h = h, o.levels = levels ? levels : 1;
        o.argb.assign(argb, argb + (size_t)w * h);
    } else {
        g_over.erase(r);
    }
    LeaveCriticalSection(&g_cs);
    texture_forget(r);   // made again at its next use, from the override
}

void texture_forget(const Resource *r)
{
    EnterCriticalSection(&g_cs);
    auto it = g_cache.find(r);
    if (it != g_cache.end()) {
        if (it->second.tex) ppl_bake_lost(it->second.tex), it->second.tex->Release();
        g_cache.erase(it);
    }
    LeaveCriticalSection(&g_cs);
}

} // namespace xd3d
