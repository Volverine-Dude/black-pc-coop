// Per-pixel lighting prototype - shadows for the strongest world light (NOTES-lighting.md 4b, option B).
//
// The port draws everything from CPU-converted vertices each frame (user-pointer draws), so replaying the frame
// from a light is too slow. Level geometry is static, though: opaque draws whose camera position matches the
// frame's world space (ppl.cpp) give world positions, kept once in a GPU vertex buffer (positions only,
// triangle lists) keyed by the game's vertex / index data. A distance cube map (R32F, 512^2) for the strongest
// world light is rendered from that cache each frame IN VIEW-SPACE AXES, so the lit pixel shader looks it up with
// the light -> pixel vector it already has (no new constants; ps_2_a has none left). Only static level
// geometry casts: enemies and props do not. (v10: the cube is in WORLD axes and kept while its light and the cache
// do not change - an explosion's cube is rendered once; the vertex shader passes the world light -> pixel vector.) Entries unseen for 30 s expire (destroyed walls); a pause in level
// drawing (a loading screen) empties the cache.
#include "d3d/ppl.h"

#include "common.h"
#include "d3d/compiler.h"
#include "d3d/draw.h"
#include "d3d/host.h"
#include "d3d/shader_cache.h"
#include "d3d/state.h"
#include "d3d/xd3d.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

extern "C" volatile uint8_t g_fov_viewmodel; // fov.cpp: set while the first-person gun list draws

namespace xd3d {
namespace {

constexpr uint32_t kMaxTris = 500000;  // 18 MB of float3 positions (was 400000: props take up to kPropTris of it)
constexpr uint32_t kPropTris = 100000; // the props' share (prop_capture): never what fills the cache for the level
constexpr uint32_t kCube = 512;
const uint32_t kExpireFrames = getenv("BLACK_PPL_EXPIRE") ? (uint32_t)std::max(60, atoi(getenv("BLACK_PPL_EXPIRE"))) : 1800; // 30 s at 60 fps (the switch: tests, frames)

struct Entry {
    uint32_t first_tri, tris;
    uint32_t last_seen;
    float lo[3], hi[3];
    bool prop, dead; // a prop's piece (prop_capture); taken out (it moved, or went while in view): no longer drawn
    uint64_t key;    // its key in g_entries (compact)
};

std::unordered_map<uint64_t, Entry> g_entries;
std::vector<const Entry *> g_order; // by first_tri (append order)
IDirect3DVertexBuffer9 *g_vb;
uint32_t g_used_tris;
std::vector<float> g_cpu_pos; // the cache's triangles on the CPU too (9 floats each): the sealed test reads them (v14q)
uint32_t g_last_capture_frame;
bool g_vb_failed;

IDirect3DCubeTexture9 *g_cube;
IDirect3DSurface9 *g_cube_depth;
IDirect3DVertexShader9 *g_svs;
IDirect3DPixelShader9 *g_sps;
bool g_targets_failed, g_shaders_failed;
bool g_cube_valid; // rendered this frame
uint32_t g_cube_frame;
float g_cube_wpos[3], g_cube_reach; // the light the cube holds
uint32_t g_cube_seq, g_cube_tris;    // the cache changes it was made from (g_change_seq), the cache's size then

// v15g (owner: "it seems to be eating a lot of GPU when played in ULTRA on linux"): the cubes were redrawn whenever the
// cache grew anywhere, also for pieces far out of their reach (m5's corridor: ~5 % of the lamp cubes' draws, ~10 % of
// the sharp cube's - most draws are for new lights: gunfire, sparks, the lamps along the way). Now each cube keeps the
// change number it was drawn at, and is redrawn only when a piece added (or back from expiry: render_into skips those)
// since then lies within its reach.
struct Change {
    uint32_t seq;
    float lo[3], hi[3]; // the piece's box (not the piece: compact frees pieces)
};
std::vector<Change> g_changed;          // in order of seq
uint32_t g_change_seq, g_changed_base;  // a cube drawn before g_changed_base misses changes no longer listed
// cube draws once a minute in the log - [0] the big cube, [1] the pool, [2] the sharp cubes: for a new light, for new
// pieces within reach (the big cube: also its 300-frame refresh); kept through a growth of the cache elsewhere (a draw
// before v15g)
uint32_t g_draw_new[3], g_draw_stale[3], g_kept[3];

// owner: "props like barrels, crates and such should cast hard shadows too": a rigid prop (its own model matrix, not
// skinned) that has kept one place for 20 frames goes into the cache as world-space triangles; each place of a mesh is
// its own piece (the same barrel mesh is drawn at many places). A prop moving never settles. A piece whose prop has
// not been drawn for 6 frames while its place is in view within 15 m (blown up, moved away) is taken out: the cubes in
// its reach are drawn again without it. Out of view it stays (the cache's 30 s, like level geometry).
// BLACK_PPL_PROPSHADOWS=0 off
struct PropInst {
    float m[3][4];  // model -> world
    uint32_t first, last; // the frames it was first (in this place, unbroken) and last drawn here
    Entry *e;       // its piece once captured
    bool tiny;      // under 0.5 m: casts nothing worth a piece (never captured)
};
std::unordered_map<uint64_t, std::vector<PropInst>> g_props; // by the mesh's draw key
uint32_t g_prop_run, g_prop_streak, g_prop_seq, g_prop_caps_frame, g_prop_caps;
uint32_t g_prop_stat[3]; // pieces captured, taken out, places seen
uint32_t g_prop_tris;    // props' triangles in the cache now (kPropTris)

void reset_cache(const char *why)
{
    if (!g_entries.empty()) logf("[ppl] shadow cache cleared (%s): %zu pieces, %u triangles", why, g_entries.size(), g_used_tris);
    g_entries.clear();
    g_order.clear();
    g_props.clear(); // (their pieces are gone)
    g_prop_tris = 0;
    g_used_tris = 0;
    g_changed.clear();
    g_changed_base = ++g_change_seq; // every cube is stale
}

void note_change(const Entry *e)
{
    if (g_changed.size() >= 16384) {
        g_changed_base = g_changed[8191].seq + 1;
        g_changed.erase(g_changed.begin(), g_changed.begin() + 8192);
    }
    g_changed.push_back({++g_change_seq, {e->lo[0], e->lo[1], e->lo[2]}, {e->hi[0], e->hi[1], e->hi[2]}});
}

bool box_in_reach(const float lo[3], const float hi[3], const float wpos[3], float reach)
{
    const float dx = std::fmax(std::fmax(lo[0] - wpos[0], 0.0f), wpos[0] - hi[0]);
    const float dy = std::fmax(std::fmax(lo[1] - wpos[1], 0.0f), wpos[1] - hi[1]);
    const float dz = std::fmax(std::fmax(lo[2] - wpos[2], 0.0f), wpos[2] - hi[2]);
    return dx * dx + dy * dy + dz * dz <= reach * reach;
}

// A cube drawn at change `seq` for a light at `wpos` / `reach` misses a piece the cache has now. If not, `seq` moves up
// to now: the next frame looks at the newer changes only.
// `tris`: the cache's size when last drawn or checked, `kind`: the log's counter.
bool cube_stale(uint32_t &seq, uint32_t &tris, int kind, const float wpos[3], float reach)
{
    if (seq < g_changed_base) return true;
    for (size_t k = g_changed.size(); k-- > 0 && g_changed[k].seq > seq;)
        if (box_in_reach(g_changed[k].lo, g_changed[k].hi, wpos, reach)) return true;
    seq = g_change_seq;
    if (tris != g_used_tris) g_kept[kind]++, tris = g_used_tris;
    return false;
}

void log_renders()
{
    static uint32_t next;
    const uint32_t f = g_frame_count.load();
    if (f < next) return;
    if (next)
        logf("[ppl] cube draws in the last minute (new light + new pieces in reach; kept through growth elsewhere): big %u + %u; %u, "
             "lamps %u + %u; %u, sharp %u + %u; %u",
             g_draw_new[0], g_draw_stale[0], g_kept[0], g_draw_new[1], g_draw_stale[1], g_kept[1], g_draw_new[2], g_draw_stale[2], g_kept[2]);
    memset(g_draw_new, 0, sizeof g_draw_new), memset(g_draw_stale, 0, sizeof g_draw_stale), memset(g_kept, 0, sizeof g_kept);
    next = f + 3600;
}

bool ensure_vb()
{
    if (g_vb) return true;
    if (g_vb_failed) return false;
    if (FAILED(host3d::dev()->CreateVertexBuffer(kMaxTris * 36, D3DUSAGE_WRITEONLY, D3DFVF_XYZ, D3DPOOL_MANAGED, &g_vb, nullptr))) {
        g_vb_failed = true;
        logf("[ppl] shadow cache: CreateVertexBuffer failed - no shadows");
        return false;
    }
    return true;
}

// Triangles of an Xbox primitive as vertex numbers (relative to the converted block).
void triangulate(uint32_t xprim, uint32_t n, std::vector<uint32_t> &out)
{
    out.clear();
    switch (xprim) {
    case XPT_TRIANGLELIST:
        for (uint32_t i = 0; i + 2 < n; i += 3) out.insert(out.end(), {i, i + 1, i + 2});
        break;
    case XPT_TRIANGLESTRIP: case XPT_QUADSTRIP:
        for (uint32_t i = 0; i + 2 < n; i++) out.insert(out.end(), {i, i + 1, i + 2});
        break;
    case XPT_TRIANGLEFAN: case XPT_POLYGON:
        for (uint32_t i = 1; i + 1 < n; i++) out.insert(out.end(), {0u, i, i + 1});
        break;
    case XPT_QUADLIST:
        for (uint32_t q = 0; q + 3 < n; q += 4) out.insert(out.end(), {q, q + 1, q + 2, q, q + 2, q + 3});
        break;
    default: break;
    }
}

const char *kShadowVS =
    "float4 lightPos : register(c0);\n"  // world; w = reach (far)
    "float4 faceR : register(c1); float4 faceU : register(c2); float4 faceL : register(c3);\n"
    "struct O { float4 pos : POSITION; float4 rel : TEXCOORD0; };\n"
    "O main(float3 p : POSITION) {\n"
    "  float3 r = p - lightPos.xyz;\n"
    "  float x = dot(r, faceR.xyz), y = dot(r, faceU.xyz), z = dot(r, faceL.xyz);\n"
    "  float n = 0.05, f = lightPos.w;\n"
    "  O o; o.pos = float4(x, y, (z - n) * f / (f - n), z);\n"
    "  o.rel = float4(r, f);\n"
    "  return o;\n"
    "}\n";
const char *kShadowPS =
    "float4 main(float4 rel : TEXCOORD0) : COLOR0 { return (length(rel.xyz) / rel.w).xxxx; }\n";

bool ensure_targets()
{
    if (g_cube && g_cube_depth && g_svs && g_sps) return true;
    if (g_targets_failed || g_shaders_failed) return false;
    IDirect3DDevice9 *d = host3d::dev();
    if (!g_cube && FAILED(d->CreateCubeTexture(kCube, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_cube, nullptr))) {
        g_targets_failed = true;
        logf("[ppl] shadows: no R32F cube render target on this GPU - no shadows");
        return false;
    }
    if (!g_cube_depth && FAILED(d->CreateDepthStencilSurface(kCube, kCube, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, TRUE, &g_cube_depth, nullptr))) {
        g_targets_failed = true;
        logf("[ppl] shadows: CreateDepthStencilSurface failed - no shadows");
        return false;
    }
    if (!g_svs || !g_sps) {
        std::vector<uint8_t> code;
        std::string errors;
        if (!compile_cached(kShadowVS, "ppl_shadow_vs", {"vs_2_0"}, code, errors) ||
            FAILED(d->CreateVertexShader((const DWORD *)code.data(), &g_svs))) {
            g_shaders_failed = true;
            logf("[ppl] shadows: vertex shader failed: %s", errors.c_str());
            return false;
        }
        if (!compile_cached(kShadowPS, "ppl_shadow_ps", {"ps_2_0"}, code, errors) ||
            FAILED(d->CreatePixelShader((const DWORD *)code.data(), &g_sps))) {
            g_shaders_failed = true;
            logf("[ppl] shadows: pixel shader failed: %s", errors.c_str());
            return false;
        }
    }
    logf("[ppl] shadows: %ux%u R32F cube ready", kCube, kCube);
    return true;
}

} // namespace

// This draw's vertices are not needed for the shadows: it casts none, or its piece is in the cache already (its last use
// is noted, as ppl_capture does). *pos: the position's element. For the geometry cache (vcache.inc), which then draws
// without converting any vertices.
bool ppl_capture_done(const VertexShader *vs, uint32_t count, uint64_t key, int *pos)
{
    static const bool off = getenv("BLACK_PPL_SHADOWS") && getenv("BLACK_PPL_SHADOWS")[0] == '0';
    if (off || !ppl_level() || !vs || count < 3) return true;
    const uint32_t *rs = render_state();
    if (rs[XRS_ALPHABLENDENABLE] || !rs[XRS_ZWRITEENABLE]) return true; // casters: opaque surfaces only
    int pe = -1;
    for (uint32_t i = 0; i < vs->num_elements; i++)
        if (vs->elements[i].reg == 0) pe = vs->elements[i].xtype == 0x32 || vs->elements[i].xtype == 0x42 ? (int)i : -2;
    if (pe < 0 || !ppl_draw_in_world_space()) return true;
    if (pos) *pos = pe;
    uint32_t f = g_frame_count.load();
    if (g_last_capture_frame && f - g_last_capture_frame > 90) reset_cache("level drawing paused (a load)");
    g_last_capture_frame = f;
    auto it = g_entries.find(key);
    if (it != g_entries.end()) {
        if (f - it->second.last_seen > kExpireFrames) note_change(&it->second); // back: the cubes drawn meanwhile lack it
        it->second.last_seen = f;
        return true;
    }
    return false;
}

// The cache is append-only: a piece expired (level geometry unseen 30 s), taken out or of a prop left 50 m behind kept its
// triangles until the cache filled and was emptied - and the props' share (kPropTris) filled in a minute of the m5
// corridor, after which no prop cast. Before that, the pieces still in use are moved together (the CPU copy, then the
// buffer in one write); the cubes stay as drawn (a prop dropped for its distance counts as a change in its reach). At
// most every 10 s. True: room was made.
static bool compact(uint32_t f)
{
    static uint32_t last;
    if (last && f - last < 600) return false;
    last = f;
    float eye[3];
    const bool have_eye = ppl_camera_eye(eye);
    float *dst = nullptr;
    if (!g_vb || FAILED(g_vb->Lock(0, 0, (void **)&dst, 0)) || !dst) return false;
    const uint32_t before = g_used_tris, pbefore = g_prop_tris;
    static std::vector<const Entry *> order;
    static std::vector<uint64_t> gone;
    order.clear(), gone.clear();
    uint32_t at = 0, ptris = 0;
    for (const Entry *ce : g_order) { // (in buffer order: a piece only moves down)
        Entry *e = const_cast<Entry *>(ce);
        bool keep = !e->dead && f - e->last_seen <= kExpireFrames;
        if (keep && e->prop && have_eye) {
            const float dx = std::fmax(std::fmax(e->lo[0] - eye[0], 0.0f), eye[0] - e->hi[0]);
            const float dy = std::fmax(std::fmax(e->lo[1] - eye[1], 0.0f), eye[1] - e->hi[1]);
            const float dz = std::fmax(std::fmax(e->lo[2] - eye[2], 0.0f), eye[2] - e->hi[2]);
            if (dx * dx + dy * dy + dz * dz > 2500.0f) keep = false, note_change(e);
        }
        if (!keep) {
            e->dead = true;
            gone.push_back(e->key);
            continue;
        }
        if (e->first_tri != at) memmove(&g_cpu_pos[(size_t)at * 9], &g_cpu_pos[(size_t)e->first_tri * 9], (size_t)e->tris * 36);
        e->first_tri = at;
        at += e->tris;
        if (e->prop) ptris += e->tris;
        order.push_back(e);
    }
    memcpy(dst, g_cpu_pos.data(), (size_t)at * 36);
    g_vb->Unlock();
    for (auto &kv : g_props) // their places forget the freed pieces (a prop back within 40 m settles and is taken again)
        for (PropInst &q : kv.second)
            if (q.e && q.e->dead) q.e = nullptr, q.first = f;
    for (uint64_t k : gone) g_entries.erase(k);
    g_order.assign(order.begin(), order.end());
    g_used_tris = at, g_prop_tris = ptris;
    logf("[ppl] shadow cache compacted: %u -> %u triangles (props %u -> %u), %zu pieces freed, %zu kept", before, at, pbefore, ptris, gone.size(), order.size());
    return at < before;
}

// A piece into the cache: the draw's triangles, through `m` (model -> world) for a prop
static Entry *add_piece(uint64_t key, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv, uint32_t stride_bytes,
                        int pe, const float (*m)[4])
{
    const uint32_t f = g_frame_count.load();
    static std::vector<uint32_t> tri;
    triangulate(xprim, count, tri);
    if (tri.empty()) return nullptr;
    uint32_t ntri = (uint32_t)tri.size() / 3;
    if (ntri > 60000) return nullptr;
    if (!ensure_vb()) return nullptr;
    auto full = [&] { return g_used_tris + ntri > kMaxTris || (m && g_prop_tris + ntri > kPropTris); };
    if (full() && compact(f) && !full()) {}
    else if (full()) {
        if (m) return nullptr; // (a prop never empties the cache: prop_capture holds a place of g_props)
        reset_cache("cache full");
    }
    if (m) g_prop_tris += ntri;
    float *dst = nullptr;
    if (FAILED(g_vb->Lock(g_used_tris * 36, ntri * 36, (void **)&dst, 0)) || !dst) return nullptr;
    Entry e = {g_used_tris, ntri, f, {1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, m != nullptr, false, key};
    uint32_t sf = stride_bytes / 4;
    if (g_cpu_pos.size() < (size_t)(g_used_tris + ntri) * 9) g_cpu_pos.resize((size_t)(g_used_tris + ntri) * 9);
    float *cpu = g_cpu_pos.data() + (size_t)g_used_tris * 9;
    for (uint32_t k = 0; k < tri.size(); k++) {
        uint32_t v = idx ? idx[tri[k]] - first : tri[k];
        const float *p = conv + (size_t)v * sf + pe * 4;
        float w[3] = {p[0], p[1], p[2]};
        if (m)
            for (int c = 0; c < 3; c++) w[c] = m[c][0] * p[0] + m[c][1] * p[1] + m[c][2] * p[2] + m[c][3];
        for (int c = 0; c < 3; c++) {
            dst[k * 3 + c] = w[c];
            cpu[k * 3 + c] = w[c];
            if (w[c] < e.lo[c]) e.lo[c] = w[c];
            if (w[c] > e.hi[c]) e.hi[c] = w[c];
        }
    }
    g_vb->Unlock();
    g_used_tris += ntri;
    auto ins = g_entries.emplace(key, e);
    g_order.push_back(&ins.first->second); // unordered_map nodes keep their addresses on rehash
    note_change(&ins.first->second);
    return &ins.first->second;
}

// Once a frame (the frame's first prop draw): pieces whose prop went while in view are taken out; places not seen for a
// while are forgotten
static void props_frame(uint32_t f)
{
    g_prop_streak = g_prop_run + 1 == f ? g_prop_streak + 1 : 0; // frames in a row with props drawn (no pause, no load)
    g_prop_run = f;
    float rows[3][4], inv[2];
    const bool view = g_prop_streak >= 8 && ppl_world_rows(rows, inv);
    for (auto it = g_props.begin(); it != g_props.end();) {
        auto &v = it->second;
        for (size_t i = 0; i < v.size();) {
            PropInst &p = v[i];
            bool drop = false;
            if (!p.e) drop = f - p.last > 120;
            else if (f - p.last > kExpireFrames) drop = true; // its piece expires in the cache
            else if (view && f - p.last > 6) {
                const Entry &e = *p.e;
                const float c[3] = {(e.lo[0] + e.hi[0]) * 0.5f, (e.lo[1] + e.hi[1]) * 0.5f, (e.lo[2] + e.hi[2]) * 0.5f};
                const float r = 0.5f * sqrtf((e.hi[0] - e.lo[0]) * (e.hi[0] - e.lo[0]) + (e.hi[1] - e.lo[1]) * (e.hi[1] - e.lo[1]) +
                                             (e.hi[2] - e.lo[2]) * (e.hi[2] - e.lo[2]));
                float vw[3];
                if (ppl_world_to_view(c, vw) && vw[2] - r > 0.5f && vw[2] < 15.0f && fabsf(vw[0]) + r < vw[2] * inv[0] && fabsf(vw[1]) + r < vw[2] * inv[1]) {
                    p.e->dead = true;
                    note_change(p.e);
                    g_prop_stat[1]++;
                    drop = true;
                }
            }
            if (drop) v[i] = v.back(), v.pop_back();
            else i++;
        }
        if (v.empty()) it = g_props.erase(it);
        else ++it;
    }
    static uint32_t next;
    if (f >= next) {
        if (next) logf("[ppl] prop shadows in the last minute: %u pieces captured, %u taken out, %u new places; now %zu meshes, %u of %u triangles", g_prop_stat[0],
                       g_prop_stat[1], g_prop_stat[2], g_props.size(), g_prop_tris, kPropTris);
        memset(g_prop_stat, 0, sizeof g_prop_stat);
        next = f + 3600;
    }
}

// A draw not in world space: a rigid prop's place is tracked (and its piece captured once it has settled). False: not a
// prop - the level path decides.
static bool prop_capture(const VertexShader *vs, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv,
                         uint32_t stride_bytes, uint64_t key)
{
    static const bool off = getenv("BLACK_PPL_PROPSHADOWS") && getenv("BLACK_PPL_PROPSHADOWS")[0] == '0';
    if (off || !ppl_med() || !vs || count < 3) return false;
    if (g_fov_viewmodel) return true; // the first-person gun and arms (they follow the camera)
    const uint32_t *rs = render_state();
    if (rs[XRS_ALPHABLENDENABLE] || !rs[XRS_ZWRITEENABLE]) return false;
    int pe = -1;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        if (vs->elements[i].reg == 1 || vs->elements[i].reg == 4) return false; // skinned (blend weights / indices): characters
        if (vs->elements[i].reg == 0) pe = vs->elements[i].xtype == 0x32 || vs->elements[i].xtype == 0x42 ? (int)i : -2;
    }
    if (pe < 0 || ppl_draw_in_world_space()) return false;
    float m[3][4];
    if (!ppl_draw_model_to_world(m)) return true;
    const float s = sqrtf(m[0][0] * m[0][0] + m[1][0] * m[1][0] + m[2][0] * m[2][0]);
    if (!(s > 0.25f && s < 4.0f)) return true; // the sky (thousands of times bigger), squashed effects
    float eye[3];
    if (!ppl_camera_eye(eye)) return true;
    const float ex = m[0][3] - eye[0], ey = m[1][3] - eye[1], ez = m[2][3] - eye[2];
    if (ex * ex + ey * ey + ez * ez < 2.25f) return true; // at the camera: the first-person gun and arms
    // within 40 m of the camera: the game draws props across the whole level (the m5 corridor: ~1200 pieces a minute
    // from everywhere filled the cache's 400k triangles twice in 3 minutes)
    if (ex * ex + ey * ey + ez * ez > 1600.0f) return true;
    const uint32_t f = g_frame_count.load();
    if (g_prop_run != f) props_frame(f);
    auto &v = g_props[key];
    PropInst *p = nullptr;
    for (PropInst &q : v) {
        bool same = true;
        for (int i = 0; i < 3 && same; i++)
            for (int j = 0; j < 4 && same; j++) same = fabsf(q.m[i][j] - m[i][j]) < (j == 3 ? 0.03f : 0.01f);
        if (same) { p = &q; break; }
    }
    if (!p) {
        if (v.size() < 64) v.push_back({{}, f, f, nullptr, false}), memcpy(v.back().m, m, sizeof m), g_prop_stat[2]++;
        return true;
    }
    if (f - p->last > 3) p->first = f; // away meanwhile: settles again
    p->last = f;
    if (p->e) {
        if (f - p->e->last_seen > kExpireFrames) note_change(p->e); // back: the cubes drawn meanwhile lack it
        p->e->last_seen = f;
        return true;
    }
    if (p->tiny || f - p->first < 20) return true;
    { // its size (world): small things (bolts, cans, shells) are left out
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        const uint32_t sf = stride_bytes / 4;
        for (uint32_t k = 0; k < count; k++) {
            const float *q = conv + (size_t)(idx ? idx[k] - first : k) * sf + pe * 4;
            for (int c = 0; c < 3; c++) {
                const float w = m[c][0] * q[0] + m[c][1] * q[1] + m[c][2] * q[2] + m[c][3];
                lo[c] = std::fmin(lo[c], w), hi[c] = std::fmax(hi[c], w);
            }
        }
        if (std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]) < 0.5f) {
            p->tiny = true;
            return true;
        }
    }
    if (g_prop_caps_frame != f) g_prop_caps_frame = f, g_prop_caps = 0;
    if (g_prop_caps >= 8) return true; // (a room full of props: spread over a few frames)
    g_prop_caps++;
    p->e = add_piece(key ^ 0x9E3779B97F4A7C15ull * ++g_prop_seq, xprim, idx, count, first, conv, stride_bytes, pe, m);
    if (p->e) {
        g_prop_stat[0]++;
        static uint32_t logged;
        if (logged++ < 30)
            logf("[ppl] prop shadow: piece at %.1f %.1f %.1f, %u triangles, %.1f x %.1f x %.1f m", m[0][3], m[1][3], m[2][3], p->e->tris, p->e->hi[0] - p->e->lo[0],
                 p->e->hi[1] - p->e->lo[1], p->e->hi[2] - p->e->lo[2]);
    }
    return true;
}

void ppl_prop_capture(const VertexShader *vs, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv,
                      uint32_t stride_bytes, uint64_t key)
{
    if (conv) prop_capture(vs, xprim, idx, count, first, conv, stride_bytes, key);
}

void ppl_capture(const VertexShader *vs, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv,
                 uint32_t stride_bytes, uint64_t key)
{
    int pe = -1;
    if (!conv || prop_capture(vs, xprim, idx, count, first, conv, stride_bytes, key) || ppl_capture_done(vs, count, key, &pe) || pe < 0) return;
    add_piece(key, xprim, idx, count, first, conv, stride_bytes, pe, nullptr);
}

// Renders the level cache's pieces within `reach` of `wpos` into a distance cube (shared by the strongest light's cube and
// the lamps' cubes, v13z). Puts the render target, depth, viewport and scissor back; the port's state caches are reset.
static uint32_t render_into(IDirect3DCubeTexture9 *cube, IDirect3DSurface9 *depth, uint32_t size, const float wpos[3], float reach, size_t &nruns)
{
    IDirect3DDevice9 *d = host3d::dev();
    host3d::begin_scene();
    IDirect3DSurface9 *old_rt = nullptr, *old_z = nullptr;
    D3DVIEWPORT9 old_vp;
    DWORD old_scissor = 0;
    d->GetRenderTarget(0, &old_rt);
    d->GetDepthStencilSurface(&old_z);
    d->GetViewport(&old_vp);
    d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_scissor);
    for (DWORD st : {4u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u}) d->SetTexture(st, nullptr); // not sampled while drawn into
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetVertexShader(g_svs);
    d->SetPixelShader(g_sps);
    d->SetFVF(D3DFVF_XYZ);
    d->SetStreamSource(0, g_vb, 0, 12);
    float k[4][4] = {};
    k[0][0] = wpos[0], k[0][1] = wpos[1], k[0][2] = wpos[2], k[0][3] = reach;
    // D3D cube faces (left-handed): +X, -X, +Y, -Y, +Z, -Z as (right, up, look)
    static const float face[6][3][3] = {
        {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}},  {{0, 0, 1}, {0, 1, 0}, {-1, 0, 0}}, {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}},
        {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}},  {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},  {{-1, 0, 0}, {0, 1, 0}, {0, 0, -1}},
    };
    // the pieces within reach of the light (world-space boxes), merged into runs of the buffer
    uint32_t f = g_frame_count.load(), runs = 0, tris = 0;
    static std::vector<std::pair<uint32_t, uint32_t>> run;
    run.clear();
    for (const Entry *e : g_order) {
        if (e->dead || f - e->last_seen > kExpireFrames) continue;
        float dx = std::fmax(std::fmax(e->lo[0] - wpos[0], 0.0f), wpos[0] - e->hi[0]);
        float dy = std::fmax(std::fmax(e->lo[1] - wpos[1], 0.0f), wpos[1] - e->hi[1]);
        float dz = std::fmax(std::fmax(e->lo[2] - wpos[2], 0.0f), wpos[2] - e->hi[2]);
        if (dx * dx + dy * dy + dz * dz > reach * reach) continue;
        if (e->prop && dx * dx + dy * dy + dz * dz < 0.09f) continue; // the light's own fixture (a lamp drawn as a prop): it would shade everything
        if (!run.empty() && run.back().first + run.back().second == e->first_tri) run.back().second += e->tris;
        else run.push_back({e->first_tri, e->tris});
        tris += e->tris;
    }
    D3DVIEWPORT9 vp = {0, 0, size, size, 0.0f, 1.0f};
    for (int fc = 0; fc < 6; fc++) {
        IDirect3DSurface9 *s = nullptr;
        if (FAILED(cube->GetCubeMapSurface((D3DCUBEMAP_FACES)fc, 0, &s))) continue;
        d->SetRenderTarget(0, s);
        d->SetDepthStencilSurface(depth);
        d->SetViewport(&vp);
        d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFFFFFFFF, 1.0f, 0);
        for (int r = 0; r < 3; r++) memcpy(k[1 + r], face[fc][r], 12);
        d->SetVertexShaderConstantF(0, &k[0][0], 4);
        for (auto &rn : run) d->DrawPrimitive(D3DPT_TRIANGLELIST, rn.first * 3, rn.second);
        runs += (uint32_t)run.size();
        s->Release();
    }
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetRenderTarget(0, old_rt);
    d->SetDepthStencilSurface(old_z);
    d->SetViewport(&old_vp);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_scissor);
    if (old_rt) old_rt->Release();
    if (old_z) old_z->Release();
    forget_sent_state(); // every render / sampler / texture state and shader is sent again by the next draw
    nruns = run.size();
    return tris;
}

// The shadow cube for a light at `wpos` (world) / `vpos` (view space) with reach `reach`. Called before a draw
// applies its state (draw.cpp begin_draw): the render target, depth, viewport and scissor are put back here, and
// the port's state caches are reset so the draw re-sends everything.
bool ppl_shadow_render(const float wpos[3], const float vpos[3], float reach)
{
    (void)vpos;
    if (g_order.empty() || !ensure_targets()) return false;
    log_renders();
    const float dx = wpos[0] - g_cube_wpos[0], dy = wpos[1] - g_cube_wpos[1], dz = wpos[2] - g_cube_wpos[2];
    const bool same = g_cube_valid && dx * dx + dy * dy + dz * dz < 0.0025f && reach == g_cube_reach;
    if (same && !cube_stale(g_cube_seq, g_cube_tris, 0, wpos, reach) && g_frame_count.load() - g_cube_frame < 300)
        return true; // the same light, nothing new within its reach: the cube still holds
    g_cube_valid = false;
    size_t nruns = 0;
    const uint32_t tris = render_into(g_cube, g_cube_depth, kCube, wpos, reach, nruns);
    const uint32_t f = g_frame_count.load();
    (same ? g_draw_stale : g_draw_new)[0]++;
    g_cube_valid = true;
    g_cube_frame = f;
    memcpy(g_cube_wpos, wpos, 12);
    g_cube_reach = reach;
    g_cube_seq = g_change_seq;
    g_cube_tris = g_used_tris;
    static uint32_t logged;
    if (logged++ < 30 || f % 600 == 0)
        logf("[ppl] shadows: frame %u, light at %.1f %.1f %.1f reach %.0f m: %u triangles in %zu runs (cache %zu pieces, %u triangles)",
             f, wpos[0], wpos[1], wpos[2], reach, tris, nruns, g_entries.size(), g_used_tris);
    return true;
}

// ---- The lamps' cubes (v13z) ----
// owner: "enable the wall check for every light effect but it should only be used to detect which surface the light
// can reflect on not for deciding if it on or off": the 3 nearest lamp glints get a distance cube each (256^2). A lamp
// does not move: its cube is rendered once and kept, again only when new pieces within its reach have come into the
// level cache since (v15g: was any growth of the cache) - at most three cubes a frame. The lit shader (shader model 3)
// tests each pixel against it: a surface behind a wall gets none of that glint; the glint itself stays on.
namespace {
constexpr uint32_t kLampCube = 256;
constexpr int kLampCubes = 32; // a pool: a light that leaves the nearest 10 and comes back keeps its cube (1.5 MB each; gunfire and sparks too)
IDirect3DCubeTexture9 *g_lc[kLampCubes];
IDirect3DSurface9 *g_lc_depth;
float g_lc_pos[kLampCubes][3], g_lc_reach[kLampCubes];
uint32_t g_lc_seq[kLampCubes], g_lc_tris[kLampCubes], g_lc_frame, g_lc_drawn;
bool g_lc_valid[kLampCubes], g_lc_failed, g_lc_sealed[kLampCubes];
IDirect3DSurface9 *g_lc_sys; // read-back of one face (R32F, system memory)
}

// The sealed test on the CPU (v14q): 128 rays from the light (a spherical Fibonacci set) against the cached level
// triangles near it; the share that hits a surface within 0.8 m. The cube read-back it replaces (GetRenderTargetData)
// waited for the whole GPU queue: a late frame for each new lamp, and longer on LIGHTING ULTRA's heavier frames (the m5
// corridor: 44 % of the late frames' waiting). The managed vertex buffer's own copy is read: no GPU wait.
static uint32_t sealed_cpu_pct(const float wpos[3])
{
    constexpr float kR = 0.8f;
    static std::vector<float> near_tris; // 9 floats a triangle
    near_tris.clear();
    const uint32_t f = g_frame_count.load();
    const float *vb = g_cpu_pos.data();
    if (g_cpu_pos.size() < (size_t)g_used_tris * 9) return 0;
    for (const Entry *e : g_order) {
        if (e->prop || f - e->last_seen > kExpireFrames) continue; // (level geometry: a lamp on a crate is not sealed in)
        float dx = std::fmax(std::fmax(e->lo[0] - wpos[0], 0.0f), wpos[0] - e->hi[0]);
        float dy = std::fmax(std::fmax(e->lo[1] - wpos[1], 0.0f), wpos[1] - e->hi[1]);
        float dz = std::fmax(std::fmax(e->lo[2] - wpos[2], 0.0f), wpos[2] - e->hi[2]);
        if (dx * dx + dy * dy + dz * dz > kR * kR) continue;
        for (uint32_t t = 0; t < e->tris; t++) {
            const float *p = vb + (size_t)(e->first_tri + t) * 9;
            float lo[3], hi[3];
            for (int c = 0; c < 3; c++) lo[c] = std::fmin(std::fmin(p[c], p[3 + c]), p[6 + c]), hi[c] = std::fmax(std::fmax(p[c], p[3 + c]), p[6 + c]);
            float ex = std::fmax(std::fmax(lo[0] - wpos[0], 0.0f), wpos[0] - hi[0]);
            float ey = std::fmax(std::fmax(lo[1] - wpos[1], 0.0f), wpos[1] - hi[1]);
            float ez = std::fmax(std::fmax(lo[2] - wpos[2], 0.0f), wpos[2] - hi[2]);
            if (ex * ex + ey * ey + ez * ez <= kR * kR) near_tris.insert(near_tris.end(), p, p + 9);
        }
    }
    const size_t nt = near_tris.size() / 9;
    constexpr int kRays = 128;
    int hits = 0;
    for (int r = 0; r < kRays; r++) {
        const float z = 1.0f - (2.0f * r + 1.0f) / kRays, rad = sqrtf(std::fmax(0.0f, 1.0f - z * z)), ph = 2.39996323f * r;
        const float dir[3] = {rad * cosf(ph), z, rad * sinf(ph)};
        for (size_t t = 0; t < nt; t++) { // Moller-Trumbore
            const float *p = &near_tris[t * 9];
            const float e1[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]}, e2[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
            const float pv[3] = {dir[1] * e2[2] - dir[2] * e2[1], dir[2] * e2[0] - dir[0] * e2[2], dir[0] * e2[1] - dir[1] * e2[0]};
            const float det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
            if (fabsf(det) < 1e-9f) continue;
            const float inv = 1.0f / det, tv[3] = {wpos[0] - p[0], wpos[1] - p[1], wpos[2] - p[2]};
            const float u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
            if (u < 0.0f || u > 1.0f) continue;
            const float qv[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
            const float v = (dir[0] * qv[0] + dir[1] * qv[1] + dir[2] * qv[2]) * inv;
            if (v < 0.0f || u + v > 1.0f) continue;
            const float d = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * inv;
            if (d > 0.05f && d < kR) { hits++; break; } // (the cubes' near plane is 0.05 m: closer surfaces never counted there)
        }
    }
    return (uint32_t)(hits * 100 / kRays);
}

bool ppl_lamp_cube(int i, const float wpos[3], float reach, bool probe)
{
    if (i < 0 || i >= kLampCubes || g_order.empty() || g_lc_failed || !ensure_targets()) return false;
    IDirect3DDevice9 *d = host3d::dev();
    if (!g_lc[i] && FAILED(d->CreateCubeTexture(kLampCube, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_lc[i], nullptr))) {
        g_lc_failed = true;
        logf("[ppl] lamp shadows: no cube render target - none");
        return false;
    }
    if (!g_lc_depth && FAILED(d->CreateDepthStencilSurface(kLampCube, kLampCube, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, TRUE, &g_lc_depth, nullptr))) {
        g_lc_failed = true;
        logf("[ppl] lamp shadows: no depth surface - none");
        return false;
    }
    const float dx = wpos[0] - g_lc_pos[i][0], dy = wpos[1] - g_lc_pos[i][1], dz = wpos[2] - g_lc_pos[i][2];
    const bool same = g_lc_valid[i] && dx * dx + dy * dy + dz * dz < 0.0025f && reach == g_lc_reach[i];
    if (same && !cube_stale(g_lc_seq[i], g_lc_tris[i], 1, wpos, reach)) return true; // the same lamp, nothing new within its reach: kept
    const uint32_t f = g_frame_count.load();
    // up to 3 cubes a frame (was 1): a new muzzle flash or spark gets its wall test at once (a stale one meanwhile:
    // still this light's)
    if (g_lc_frame != f) g_lc_frame = f, g_lc_drawn = 0;
    if (g_lc_drawn >= 3) return same;
    g_lc_drawn++;
    size_t nruns = 0;
    const uint32_t tris = render_into(g_lc[i], g_lc_depth, kLampCube, wpos, reach, nruns);
    (same ? g_draw_stale : g_draw_new)[1]++;
    g_lc_valid[i] = true;
    memcpy(g_lc_pos[i], wpos, 12);
    g_lc_reach[i] = reach;
    g_lc_seq[i] = g_change_seq;
    g_lc_tris[i] = g_used_tris;
    static const bool dbg = getenv("BLACK_PPL_LAMPWALLS") && getenv("BLACK_PPL_LAMPWALLS")[0] == '2';
    static uint32_t logged;
    if (logged++ < (dbg ? 400u : 20u))
        logf("[ppl] lamp shadow (cube %d): light at %.1f %.1f %.1f reach %.0f m: %u triangles in %zu runs", i, wpos[0], wpos[1], wpos[2], reach, tris, nruns);
    // owner: "Drop sealed lights": a light with a surface within 0.8 m in 60 % of all directions sits inside an
    // object (pickups near the floor taken as bulbs: 6-60 cm around) - it can reach almost no surface. (Nearest
    // surface on every face was too loose: a lamp with a pipe or bracket beside it.) Read back once per cube.
    g_lc_sealed[i] = false;
    uint32_t near_n = 0, all_n = 0;
    if (probe && !dbg) { // v14q: on the CPU (the read-back below stays for BLACK_PPL_LAMPWALLS=2's per-face report)
        const uint32_t pct = sealed_cpu_pct(wpos);
        g_lc_sealed[i] = pct >= 80;
        static uint32_t sl;
        if (g_lc_sealed[i] && sl++ < 20) logf("[ppl] light at %.1f %.1f %.1f is sealed (a surface within 0.8 m in %u%% of directions): dropped", wpos[0], wpos[1], wpos[2], pct);
    }
    if (dbg) { // (gunfire, sparks: no read-back - it waits for the GPU, and they live a fraction of a second)
        IDirect3DSurface9 *sys = g_lc_sys;
        if (sys || SUCCEEDED(d->CreateOffscreenPlainSurface(kLampCube, kLampCube, D3DFMT_R32F, D3DPOOL_SYSTEMMEM, &g_lc_sys, nullptr))) {
            sys = g_lc_sys;
            char line[256];
            int at = snprintf(line, sizeof line, "[ppl] lamp shadow (cube %d) faces +x -x +y -y +z -z:", i);
            for (int fc = 0; fc < 6; fc++) {
                IDirect3DSurface9 *s = nullptr;
                float mn = 1e9f, med = 1e9f;
                if (SUCCEEDED(g_lc[i]->GetCubeMapSurface((D3DCUBEMAP_FACES)fc, 0, &s)) && SUCCEEDED(d->GetRenderTargetData(s, sys))) {
                    D3DLOCKED_RECT lr;
                    if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                        static std::vector<float> v;
                        v.clear();
                        for (uint32_t y = 0; y < kLampCube; y += 4)
                            for (uint32_t x = 0; x < kLampCube; x += 4) v.push_back(((const float *)((const char *)lr.pBits + y * lr.Pitch))[x]);
                        sys->UnlockRect();
                        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                        med = v[v.size() / 2];
                        for (float x : v) mn = x < mn ? x : mn, near_n += x * reach < 0.8f;
                        all_n += (uint32_t)v.size();
                    }
                }
                if (s) s->Release();
                if (!dbg) continue;
                if (mn < 1.0f) at += snprintf(line + at, sizeof line - at, " %.2f/%.2f", mn * reach, med < 1.0f ? med * reach : -1.0f);
                else at += snprintf(line + at, sizeof line - at, " -");
            }
            g_lc_sealed[i] = all_n == 6u * (kLampCube / 4) * (kLampCube / 4) && near_n * 10 >= all_n * 8; // (60 % took lamps in tight corners at a level's end: 60-62 %)
            if (dbg) logf("%s | %u%% within 0.8 m (rays on the CPU: %u%%)%s", line, all_n ? near_n * 100 / all_n : 0, sealed_cpu_pct(wpos), g_lc_sealed[i] ? " - sealed" : "");
            static uint32_t sl;
            if (g_lc_sealed[i] && sl++ < 20) logf("[ppl] light at %.1f %.1f %.1f is sealed (a surface within 0.8 m in %u%% of directions): dropped", wpos[0], wpos[1], wpos[2], near_n * 100 / all_n);
        }
    }
    return true;
}

bool ppl_lamp_cube_sealed(int i) { return i >= 0 && i < kLampCubes && g_lc_valid[i] && g_lc_sealed[i]; }

// ---- The lamps' shadow atlas (stage 2) ----
// owner: "build stage 2" (after the clustered lights: every light drawn, but only the 10 tested lamps had a wall test
// and a level shadow - the rest none, and a lamp leaving the tested set lost them at once). Every lamp gets its map:
// the level geometry around it as the distance in metres (60000: nothing within its reach that way), turned into an octahedral tile (every direction
// in one square: |x| + |y| + |z| = 1 folded onto the plane) of one R32F 4096 x 4096 texture - 256 tiles of 256 x 256.
// A lamp's map is drawn once (a cube, then converted into its tile) and kept: again only when its reach's geometry
// changed (cube_stale - the destructible walls and props: new pieces at once, pieces no longer drawn after the cache's
// expiry), at most kAtPerFrame a frame; the tile least recently asked for goes first when all are taken.
namespace {
// owner on -266: "also noticed blocky shadows" (a level shadow's edge in stairs on a wall): the tiles were 256 (~0.8 degree a
// texel: 7 cm at 5 m, read with one tap) - now 512 in an R16F 8192 x 8192 (128 MB; metres to ~1 cm at 20 m), drawn through
// a 512 cube, and the mask pass filters 2 x 2 texels
constexpr uint32_t kAtTex = 8192, kAtTile = 512, kAtCube = 512, kAtRow = kAtTex / kAtTile, kAtTiles = kAtRow * kAtRow;
constexpr int kAtPerFrame = 2, kAtBrief = 3; // maps drawn a frame: the lamps', the gunfire's
IDirect3DTexture9 *g_at;
IDirect3DCubeTexture9 *g_at_cube; // the cube each tile is drawn through
IDirect3DSurface9 *g_at_depth;     // its depth (kAtCube)
IDirect3DPixelShader9 *g_at_ps;
bool g_at_failed;
struct AtTile { float pos[3], reach; uint32_t seq, tris, used, ready; bool valid, brief; float want[3]; } g_att[kAtTiles]; // brief: gunfire, sparks, explosions; want: the light's own place
uint32_t g_at_frame, g_at_drawn, g_at_brief, g_at_stat[4]; // draws: new, again (stale); evictions
const char *kOctPS =
    "samplerCUBE C : register(s0);\n"
    "float4 K : register(c0);\n" // x: the reach (the tile in metres; nothing in that direction within it: 1e6)
    "float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
    "  float2 e = uv * 2 - 1;\n"
    "  float3 n = float3(e, 1 - abs(e.x) - abs(e.y));\n"
    "  if (n.z < 0) n.xy = (1 - abs(n.yx)) * (n.xy >= 0 ? 1 : -1);\n"
    "  float z = texCUBE(C, n).r;\n"
    "  return (z >= 0.999 ? 60000 : z * K.x).xxxx;\n"
    "}\n";
}

IDirect3DTexture9 *ppl_atlas_tex() { return g_at; }

// A flash or spark sits on, or a little inside, the surface it hit, and a muzzle pokes into the wall one stands against: its map
// from there would have it all in the dark. The place its map is drawn from: 15 cm before the first level surface on the way
// from the eye over the last `reach_back` metres to it (nothing there: its own place). A metre for the player's own muzzle (the
// eye is on its side of any wall); 15 cm for every other light - a metre went through the floor under a soldier on a ledge
// above, and his flash lit the face below it (owner: "the muzzle flash still lit the face below the brush its standing on").
static const float other_back = getenv("BLACK_PPL_FLASHBACK") ? (float)atof(getenv("BLACK_PPL_FLASHBACK")) : 0.15f; // (tests: 1 = as first built)
static void brief_place(const float eye[3], const float w[3], float reach_back, float out[3])
{
    memcpy(out, w, 12);
    float d[3] = {w[0] - eye[0], w[1] - eye[1], w[2] - eye[2]};
    const float n = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (n < 0.05f) return;
    for (float &x : d) x /= n;
    const float back = std::fmin(n, reach_back), len = back + 0.1f;
    const float a[3] = {w[0] - d[0] * back, w[1] - d[1] * back, w[2] - d[2] * back};
    float lo[3], hi[3], best = 1e9f;
    for (int q = 0; q < 3; q++) lo[q] = std::fmin(a[q], a[q] + d[q] * len), hi[q] = std::fmax(a[q], a[q] + d[q] * len);
    const uint32_t f = g_frame_count.load();
    for (const Entry *e : g_order) {
        if (e->dead || e->prop || f - e->last_seen > kExpireFrames) continue;
        if (e->lo[0] > hi[0] || e->hi[0] < lo[0] || e->lo[1] > hi[1] || e->hi[1] < lo[1] || e->lo[2] > hi[2] || e->hi[2] < lo[2]) continue;
        const float *p = &g_cpu_pos[(size_t)e->first_tri * 9];
        for (uint32_t t = 0; t < e->tris; t++, p += 9) {
            bool off = false;
            for (int q = 0; q < 3 && !off; q++)
                off = std::fmin(std::fmin(p[q], p[3 + q]), p[6 + q]) > hi[q] || std::fmax(std::fmax(p[q], p[3 + q]), p[6 + q]) < lo[q];
            if (off) continue;
            const float e1[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]}, e2[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
            const float h[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
            const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
            if (fabsf(det) < 1e-9f) continue;
            const float s[3] = {a[0] - p[0], a[1] - p[1], a[2] - p[2]};
            const float u = (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]) / det;
            if (u < 0.0f || u > 1.0f) continue;
            const float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
            const float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / det;
            if (v < 0.0f || u + v > 1.0f) continue;
            const float r = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
            if (r > 0.0f && r < best) best = r;
        }
    }
    if (best > len) return;
    const float at = std::fmax(best - 0.15f, -0.1f); // (a little further back than where the search began, if need be)
    for (int q = 0; q < 3; q++) out[q] = a[q] + d[q] * at;
}

int ppl_atlas_tile(const float wpos[3], float reach, float *fade, float *tile_reach, const float *eye, float *place, bool own)
{
    const bool brief = eye != nullptr;
    *fade = 0.0f, *tile_reach = reach;
    if (place) memcpy(place, wpos, 12);
    if (g_at_failed || g_order.empty() || !ensure_targets()) return -2;
    IDirect3DDevice9 *d = host3d::dev();
    const uint32_t f = g_frame_count.load();
    if (g_at_frame != f) g_at_frame = f, g_at_drawn = g_at_brief = 0;
    if (!g_at) {
        std::vector<uint8_t> code;
        std::string errors;
        if (FAILED(d->CreateTexture(kAtTex, kAtTex, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R16F, D3DPOOL_DEFAULT, &g_at, nullptr)) ||
            FAILED(d->CreateCubeTexture(kAtCube, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_at_cube, nullptr)) ||
            FAILED(d->CreateDepthStencilSurface(kAtCube, kAtCube, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, TRUE, &g_at_depth, nullptr)) ||
            !compile_cached(kOctPS, "ppl_oct_ps", {"ps_2_0"}, code, errors) || FAILED(d->CreatePixelShader((const DWORD *)code.data(), &g_at_ps))) {
            g_at_failed = true;
            logf("[ppl] shadow atlas: not made (%s) - the tested lamps only", errors.c_str());
            if (g_at) g_at->Release(), g_at = nullptr;
            if (g_at_cube) g_at_cube->Release(), g_at_cube = nullptr;
            if (g_at_depth) g_at_depth->Release(), g_at_depth = nullptr;
            return -2;
        }
        memset(g_att, 0, sizeof g_att);
        logf("[ppl] shadow atlas: %ux%u R16F, %u tiles of %u", kAtTex, kAtTex, kAtTiles, kAtTile);
    }
    int t = -1, lru = 0;
    for (int i = 0; i < (int)kAtTiles; i++) {
        const AtTile &a = g_att[i];
        if (a.valid && a.brief == brief) { // (by position: a glow's reach wavers - only one grown past 1.25x is drawn again, bigger)
            const float dx = wpos[0] - a.want[0], dy = wpos[1] - a.want[1], dz = wpos[2] - a.want[2];
            if (dx * dx + dy * dy + dz * dz < (brief ? 0.0625f : 0.0025f)) { t = i; break; } // (gunfire: within 25 cm - a burst's rounds share one)
        }
        if (!a.valid ? g_att[lru].valid : a.used < g_att[lru].used && g_att[lru].valid) lru = i;
    }
    bool draw = t < 0, grown = false;
    if (t >= 0) {
        g_att[t].used = f;
        grown = reach > g_att[t].reach * 1.25f; // (drawn again over the new reach; the old map serves meanwhile)
        draw = grown || cube_stale(g_att[t].seq, g_att[t].tris, 1, g_att[t].pos, g_att[t].reach); // (destruction / new pieces within its reach)
    }
    static const int per_frame = getenv("BLACK_PPL_ATLAS_PER_FRAME") ? std::max(1, atoi(getenv("BLACK_PPL_ATLAS_PER_FRAME"))) : kAtPerFrame; // (tests)
    // (gunfire, sparks and explosions have their own share: a fight does not hold the lamps' maps up, nor they its)
    if (draw && (brief ? g_at_brief < kAtBrief : g_at_drawn < per_frame)) {
        (brief ? g_at_brief : g_at_drawn)++;
        const bool again = t >= 0;
        if (t >= 0 && !grown) reach = g_att[t].reach;
        if (t >= 0) g_att[t].reach = reach;
        if (t < 0) {
            t = lru;
            if (g_att[t].valid) g_at_stat[2]++;
            g_att[t] = {};
            memcpy(g_att[t].want, wpos, 12), memcpy(g_att[t].pos, wpos, 12), g_att[t].reach = reach, g_att[t].ready = brief ? f - 24 : f;
            g_att[t].brief = brief;
            if (brief) brief_place(eye, wpos, own ? 1.0f : other_back, g_att[t].pos);
        }
        size_t nruns = 0;
        render_into(g_at_cube, g_at_depth, kAtCube, g_att[t].pos, reach, nruns); // (puts the targets back, resets the state caches)
        // its tile: the cube folded into the octahedral square
        IDirect3DSurface9 *s = nullptr, *old_rt = nullptr, *old_z = nullptr;
        D3DVIEWPORT9 old_vp;
        if (SUCCEEDED(g_at->GetSurfaceLevel(0, &s))) {
            d->GetRenderTarget(0, &old_rt);
            d->GetDepthStencilSurface(&old_z);
            d->GetViewport(&old_vp);
            d->SetRenderTarget(0, s);
            d->SetDepthStencilSurface(nullptr);
            const uint32_t tx = (t % kAtRow) * kAtTile, ty = (t / kAtRow) * kAtTile;
            D3DVIEWPORT9 vp = {tx, ty, kAtTile, kAtTile, 0.0f, 1.0f};
            d->SetViewport(&vp);
            d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
            d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
            d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
            d->SetVertexShader(nullptr);
            d->SetPixelShader(g_at_ps);
            d->SetTexture(0, g_at_cube);
            d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            const float kc[4] = {reach, 0, 0, 0};
            d->SetPixelShaderConstantF(0, kc, 1);
            d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
            const float x0 = tx - 0.5f, y0 = ty - 0.5f, x1 = tx + kAtTile - 0.5f, y1 = ty + kAtTile - 0.5f;
            const float quad[4][6] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
            d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
            d->SetTexture(0, nullptr);
            d->SetRenderTarget(0, old_rt);
            d->SetDepthStencilSurface(old_z);
            d->SetViewport(&old_vp);
            if (old_rt) old_rt->Release();
            if (old_z) old_z->Release();
            s->Release();
            forget_sent_state();
        }
        g_att[t].valid = true, g_att[t].used = f, g_att[t].seq = g_change_seq, g_att[t].tris = g_used_tris;
        g_at_stat[brief ? 3 : again ? 1 : 0]++;
        static uint32_t logged;
        if (logged++ < 10 || f % 3600 == 0)
            logf("[ppl] shadow atlas: tile %d for the lamp at %.1f %.1f %.1f (reach %.0f m)%s; drawn %u new, %u again, %u evicted, %u for gunfire", t, wpos[0], wpos[1], wpos[2], reach,
                 again ? " again (its geometry changed)" : "", g_at_stat[0], g_at_stat[1], g_at_stat[2], g_at_stat[3]);
    }
    if (t < 0 || !g_att[t].valid) return -1;
    *tile_reach = g_att[t].reach;
    if (place) memcpy(place, g_att[t].pos, 12);
    *fade = std::fmin((f - g_att[t].ready) / 24.0f, 1.0f); // (a new map fades in: the lamp's glint does not snap off behind walls)
    return t;
}

// v15f (owner: "environment shadows like F.E.A.R", "hard shadows"): the lamp's own sharp cube for its hard shadow
// (kLampLight reads sampler 6), BLACK_PPL_ENVRES a face (1024: R32F 24 MB, a texel 1 cm at 5 m; the pool's 256 drew 4 cm
// stairs on a pipe's shadow). The same contents as the lamp's pool cube (distance / reach), sharper. Kept while the lamp
// and the level cache stay the same; at most one render a frame (meanwhile the pool cube serves).
// v15g: two of them - two lamps of a like strength can take turns as "the lamp" (m5's corridor: -23.9 / -22.3 m), each
// turn redrawing the one cube; now each keeps its own. They share one depth surface (drawn one at a time).
namespace {
constexpr int kHc = 2;
IDirect3DCubeTexture9 *g_hc[kHc];
IDirect3DSurface9 *g_hc_depth;
float g_hc_pos[kHc][3], g_hc_reach[kHc];
uint32_t g_hc_seq[kHc], g_hc_tris[kHc], g_hc_used[kHc], g_hc_frame;
bool g_hc_valid[kHc], g_hc_failed;
int g_hc_n = kHc; // 1 if the second one could not be made
int g_hc_cur; // the one the lamp uses this frame (ppl_lamp_hard_cube_bind)
} // namespace

uint32_t ppl_lamp_hard_res()
{
    static const uint32_t r = [] {
        const char *e = getenv("BLACK_PPL_ENVRES");
        const int v = e && *e ? atoi(e) : 1024;
        return (uint32_t)std::min(std::max(v, 0), 2048);
    }();
    return r;
}

bool ppl_lamp_hard_cube(const float wpos[3], float reach)
{
    const uint32_t res = ppl_lamp_hard_res();
    if (res < 64 || g_order.empty() || g_hc_failed || !ensure_targets()) return false;
    IDirect3DDevice9 *d = host3d::dev();
    const uint32_t f = g_frame_count.load();
    // the cube that holds this lamp, else the one used longest ago
    int h = -1;
    for (int k = 0; k < g_hc_n && h < 0; k++) {
        const float dx = wpos[0] - g_hc_pos[k][0], dy = wpos[1] - g_hc_pos[k][1], dz = wpos[2] - g_hc_pos[k][2];
        if (g_hc_valid[k] && dx * dx + dy * dy + dz * dz < 0.0025f && reach == g_hc_reach[k]) h = k;
    }
    const bool same = h >= 0;
    if (!same) {
        h = 0;
        for (int k = 1; k < g_hc_n; k++)
            if (!g_hc_valid[k] || g_hc_used[k] < g_hc_used[h]) h = k;
    }
    if (!g_hc[h] && FAILED(d->CreateCubeTexture(res, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_hc[h], nullptr))) {
        logf("[ppl] the lamp's sharp cube %d (%u): no render target - %s", h, res, h ? "one sharp cube" : "its pool cube serves");
        if (h == 0) g_hc_failed = true;
        else g_hc_n = 1; // (the first one serves alone)
        return false;
    }
    if (!g_hc_depth && FAILED(d->CreateDepthStencilSurface(res, res, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, TRUE, &g_hc_depth, nullptr))) {
        g_hc_failed = true;
        logf("[ppl] the lamp's sharp cube (%u): no depth surface - its pool cube serves", res);
        return false;
    }
    g_hc_used[h] = f;
    g_hc_cur = h;
    if (same && !cube_stale(g_hc_seq[h], g_hc_tris[h], 2, wpos, reach)) return true; // nothing new within its reach: kept
    if (g_hc_frame == f) return same;
    g_hc_frame = f;
    size_t nruns = 0;
    const uint32_t tris = render_into(g_hc[h], g_hc_depth, res, wpos, reach, nruns);
    (same ? g_draw_stale : g_draw_new)[2]++;
    g_hc_valid[h] = true;
    memcpy(g_hc_pos[h], wpos, 12);
    g_hc_reach[h] = reach;
    g_hc_seq[h] = g_change_seq;
    g_hc_tris[h] = g_used_tris;
    static uint32_t logged;
    if (logged++ < 40) logf("[ppl] the lamp's sharp cube %d (%u): light at %.1f %.1f %.1f reach %.0f m: %u triangles in %zu runs", h, res, wpos[0], wpos[1], wpos[2], reach, tris, nruns);
    return true;
}

// The lighting's samplers 4-15 (the shadow cube, the lamp map, the lamps' cubes): what each was last sent, so a draw
// that binds the same texture sends nothing. Perf (owner: "optimizations are needed"): the 10 lamp cubes alone were
// 40 D3D calls a draw (~0.6 ms a frame at ~700 draws). Only the lighting uses these stages (the game's are 0-3; the
// present / overlay passes restore them with a state block); the cube renders and a device reset clear the port's
// sent-state cache (forget_sent_state), and this one with it.
namespace {
IDirect3DBaseTexture9 *g_stage_tex[16];
int g_stage_mode[16]; // 0 not known, 1 point (the cubes), 2 linear + clamp (the lamp map), 3 point + clamp (the scene depth), 4 linear + mips + wrap (the water's wave normals)
bool g_stage_known[16];
}

void ppl_forget_consts(); // ppl.cpp

void ppl_forget_sent()
{
    for (int s = 0; s < 16; s++) g_stage_tex[s] = nullptr, g_stage_mode[s] = 0, g_stage_known[s] = false;
    ppl_forget_consts();
}

void ppl_stage_bind(IDirect3DDevice9 *d, int stage, IDirect3DBaseTexture9 *t, int mode)
{
    static const bool nocache = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 1); // tests: send every time
    if (nocache) g_stage_known[stage] = false, g_stage_mode[stage] = 0;
    static const bool check = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 8); // tests: who rebinds?
    if (check && g_stage_known[stage]) {
        IDirect3DBaseTexture9 *cur = nullptr;
        d->GetTexture(stage, &cur);
        static int n;
        if (cur != g_stage_tex[stage] && n++ < 40)
            logf("[ppl] stage %d: bound %p, the cache says %p (frame %u)", stage, (void *)cur, (void *)g_stage_tex[stage], g_frame_count.load());
        if (cur) cur->Release();
        DWORD mn = 0, mg = 0, mp = 0;
        d->GetSamplerState(stage, D3DSAMP_MINFILTER, &mn), d->GetSamplerState(stage, D3DSAMP_MAGFILTER, &mg), d->GetSamplerState(stage, D3DSAMP_MIPFILTER, &mp);
        const DWORD want = g_stage_mode[stage] == 2 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        static int ns;
        if (g_stage_mode[stage] && (mn != want || mg != want || mp != D3DTEXF_NONE) && ns++ < 40)
            logf("[ppl] stage %d: filters %lu/%lu/%lu, the cache says mode %d (frame %u)", stage, mn, mg, mp, g_stage_mode[stage], g_frame_count.load());
        static uint32_t checks;
        if (++checks % 200000 == 0) logf("[ppl] stage check: %u binds checked", checks);
    }
    if (!g_stage_known[stage] || g_stage_tex[stage] != t) {
        d->SetTexture(stage, t);
        g_stage_tex[stage] = t, g_stage_known[stage] = true;
    }
    if (!t || g_stage_mode[stage] == mode) return;
    const DWORD f = mode == 2 || mode == 4 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
    d->SetSamplerState(stage, D3DSAMP_MINFILTER, f);
    d->SetSamplerState(stage, D3DSAMP_MAGFILTER, f);
    d->SetSamplerState(stage, D3DSAMP_MIPFILTER, mode == 4 ? D3DTEXF_LINEAR : D3DTEXF_NONE);
    if (mode >= 2) { // (4: linear, mip-mapped, repeating - the water's wave normals, ppl_water.cpp)
        const DWORD a = mode == 4 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;
        d->SetSamplerState(stage, D3DSAMP_ADDRESSU, a);
        d->SetSamplerState(stage, D3DSAMP_ADDRESSV, a);
    }
    g_stage_mode[stage] = mode;
}

void ppl_lamp_cube_bind(IDirect3DDevice9 *d, int stage, int i)
{
    const bool on = i >= 0 && i < kLampCubes && g_lc[i];
    ppl_stage_bind(d, 6 + stage, on ? g_lc[i] : nullptr, 1);
}

IDirect3DBaseTexture9 *ppl_lamp_cube_tex(int i) { return i >= 0 && i < kLampCubes ? g_lc[i] : nullptr; }

void ppl_lamp_hard_cube_bind(IDirect3DDevice9 *d) { ppl_stage_bind(d, 6, g_hc[g_hc_cur], 1); }
IDirect3DBaseTexture9 *ppl_lamp_hard_cube_tex() { return g_hc[g_hc_cur]; }

bool ppl_shadow_has(const float wpos[3])
{
    float dx = wpos[0] - g_cube_wpos[0], dy = wpos[1] - g_cube_wpos[1], dz = wpos[2] - g_cube_wpos[2];
    return g_cube_valid && dx * dx + dy * dy + dz * dz <= 0.0025f;
}

bool ppl_shadow_bind(IDirect3DDevice9 *d, const float wpos[3])
{
    float dx = wpos[0] - g_cube_wpos[0], dy = wpos[1] - g_cube_wpos[1], dz = wpos[2] - g_cube_wpos[2];
    if (!g_cube_valid || dx * dx + dy * dy + dz * dz > 0.0025f) return false; // only for the light it holds
    ppl_stage_bind(d, 4, g_cube, 1);
    return true;
}

// ---- The scene depth for ULTRA's screen-space shadows ----
// owner: "lets try to add soft shadows and put it in a ULTRA setting" ("Also character shadows"). Characters and props
// are skinned on the GPU, so they cannot go into the cubes cheaply; the lit pixel shader traces each light's ray through
// the scene's depth instead. The depth buffer being drawn cannot be read in the same frame, so it is copied just before
// the game clears it (the next frame's start, or a clear in the middle of a frame) - as view depth in metres, at half
// size (R32F) - with the world -> clip rows of the frame it holds; the shader reprojects into it. Characters' shadows
// are a frame behind (16 ms).
namespace {
IDirect3DSurface9 *g_scene_ds;        // the depth surface this frame's world draws use (only compared)
IDirect3DTexture9 *g_sd_tex;          // R32F: view depth (m) of the last capture
uint32_t g_sd_w, g_sd_h, g_sd_frame;
float g_sd_rows[3][4];
bool g_sd_valid, g_sd_failed;
IDirect3DPixelShader9 *g_sd_ps;
const char *kDepthPS =
    "sampler2D z : register(s0);\n"
    "float4 k : register(c0);\n" // depth = A + B / w: x = A, y = B
    "float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
    "  float den = tex2D(z, uv).r - k.x;\n"
    "  den = abs(den) < 1e-9 ? -1e-9 : den;\n"
    "  return clamp(k.y / den, 0, 100000).xxxx;\n"
    "}\n";
}

void ppl_depth_scene(IDirect3DSurface9 *ds) { g_scene_ds = ds; }

void ppl_depth_capture(IDirect3DSurface9 *ds, IDirect3DTexture9 *intz)
{
    static const bool nocap = getenv("BLACK_PPL_SSCAP") && getenv("BLACK_PPL_SSCAP")[0] == '0'; // tests: no copy
    if (!ds || ds != g_scene_ds || !intz || g_sd_failed || !(ppl_ultra() || ppl_sun_pass_now()) || nocap) return;
    static uint32_t cap_frame, cap_n;
    if (g_frame_count.load() != cap_frame) { if (cap_n > 2 && cap_frame % 600 == 0) logf("[ppl] screen-space shadows: %u depth copies in frame %u", cap_n, cap_frame); cap_frame = g_frame_count.load(), cap_n = 0; }
    cap_n++;
    float rows[3][4], ab[2];
    if (!ppl_depth_params(rows, ab) || ab[1] == 0.0f) return;
    IDirect3DDevice9 *d = host3d::dev();
    D3DSURFACE_DESC zd;
    if (FAILED(intz->GetLevelDesc(0, &zd))) return;
    const uint32_t w = std::max(1u, zd.Width / 2), h = std::max(1u, zd.Height / 2);
    if (g_sd_tex && (g_sd_w != w || g_sd_h != h)) g_sd_tex->Release(), g_sd_tex = nullptr, g_sd_valid = false;
    if (!g_sd_tex && FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_sd_tex, nullptr))) {
        g_sd_failed = true;
        logf("[ppl] screen-space shadows: no R32F target (%ux%u) - none", w, h);
        return;
    }
    g_sd_w = w, g_sd_h = h;
    if (!g_sd_ps) {
        std::vector<uint8_t> code;
        std::string errors;
        if (!compile_cached(kDepthPS, "ppl_depth_ps", {"ps_2_0"}, code, errors) || FAILED(d->CreatePixelShader((const DWORD *)code.data(), &g_sd_ps))) {
            g_sd_failed = true;
            logf("[ppl] screen-space shadows: depth shader failed: %s", errors.c_str());
            return;
        }
    }
    IDirect3DSurface9 *target = nullptr;
    if (FAILED(g_sd_tex->GetSurfaceLevel(0, &target))) return;
    IDirect3DSurface9 *old_rt = nullptr, *old_z = nullptr;
    D3DVIEWPORT9 old_vp;
    DWORD old_scissor = 0;
    d->GetRenderTarget(0, &old_rt);
    d->GetDepthStencilSurface(&old_z);
    d->GetViewport(&old_vp);
    d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_scissor);
    for (DWORD st = 1; st < 16; st++) d->SetTexture(st, nullptr); // (the depth is not bound twice)
    d->SetRenderTarget(0, target);
    d->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = {0, 0, w, h, 0.0f, 1.0f};
    d->SetViewport(&vp);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(g_sd_ps);
    d->SetTexture(0, intz);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    const float k[4] = {ab[0], ab[1], 0, 0};
    d->SetPixelShaderConstantF(0, k, 1);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    const float x0 = -0.5f, y0 = -0.5f, x1 = (float)w - 0.5f, y1 = (float)h - 0.5f;
    const float quad[4][6] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
    d->SetTexture(0, nullptr);
    d->SetRenderTarget(0, old_rt);
    d->SetDepthStencilSurface(old_z);
    d->SetViewport(&old_vp);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_scissor);
    if (old_rt) old_rt->Release();
    if (old_z) old_z->Release();
    target->Release();
    forget_sent_state(); // every render / sampler / texture state and shader is sent again by the next draw
    memcpy(g_sd_rows, rows, sizeof g_sd_rows);
    g_sd_valid = true;
    g_sd_frame = g_frame_count.load();
    static uint32_t logged;
    if (logged++ < 3) logf("[ppl] screen-space shadows: scene depth %ux%u -> %ux%u R32F (depth = %.5f + %.5f / w)", zd.Width, zd.Height, w, h, ab[0], ab[1]);
}

IDirect3DTexture9 *ppl_depth_tex(float rows[3][4])
{
    if (!g_sd_valid || !g_sd_tex || g_frame_count.load() - g_sd_frame > 3) return nullptr;
    memcpy(rows, g_sd_rows, sizeof g_sd_rows);
    return g_sd_tex;
}

// ---- The sun's map ----
// owner (mission 6): "the sun light must have a geometry pass so it wont lit brushes that it shouldnt like indoor brushes": the
// cached level triangles and settled props drawn once from the sun, flat on (it stands 1.6 km off), 200 x 100 m around the
// camera, casters up to 160 m toward it (the hills it sets behind are not among them); again only when the camera has gone
// 20 m, the sun's direction has turned, or pieces came or went there (at most 3 times a second). ppl_mask.cpp tests each
// pixel against it. Pieces count for 2 minutes unseen (a room's wall behind the player still keeps the sun out).
namespace {
constexpr float kSunW = 100.0f, kSunH = 50.0f, kSunD = 160.0f; // half its width, height and depth (m)
// The other missions: the level alone (kSunWorld) and the props alone (kSunProps), see ppl.cpp mask_frame.
// History: owner (a car's shadow with only its outer band drawn): "shadows doesnt fully render on some objects". The world light's shadow
// in the other missions is a ray through the screen's depth, which knows a surface's front only and takes it to be 45 cm thick:
// under a 4 m car the middle stayed lit. (What casts there: the settled props' map; the level's own shadows are in its baked light.)
constexpr float kWorldHalf = 80.0f, kPropHalf = 40.0f; // the other missions' sun: the level 160 x 160 m, the props 80 x 80
constexpr uint32_t kSunKeep = 7200;
IDirect3DSurface9 *g_su_z; // (one depth surface for both maps)
IDirect3DVertexShader9 *g_su_vs;
IDirect3DPixelShader9 *g_su_ps;
bool g_su_failed;
// two maps from the sun: [0] the level, [1] the settled props alone
struct SunMapOf {
    IDirect3DTexture9 *tex;
    int px;
    bool ok;
    int kind;
    float rows[3][4], c[3], dir[3];
    uint32_t seq, drawn, frame, n;
} g_sm[2] = {{nullptr, kSunMapPx}, {nullptr, kSunMapPx}};
const char *kSunVS =
    "float4 R[3] : register(c0); float4 H : register(c3);\n" // H.x: 1 / the map's size (half a pixel)
    "struct O { float4 pos : POSITION; float z : TEXCOORD0; };\n"
    "O main(float3 p : POSITION) {\n"
    "  float4 q = float4(p, 1); float3 s = float3(dot(R[0], q), dot(R[1], q), dot(R[2], q));\n"
    "  O o; o.pos = float4(s.x * 2 - 1 - H.x, 1 - s.y * 2 + H.x, s.z, 1); o.z = s.z; return o;\n"
    "}\n";
const char *kSunPS = "float4 main(float z : TEXCOORD0) : COLOR0 { return z; }\n";

bool sun_ready(IDirect3DDevice9 *d, SunMapOf &m)
{
    if (g_su_failed) return false;
    std::vector<uint8_t> code;
    std::string errors;
    bool ok = true;
    if (!g_su_vs) ok = compile_cached(kSunVS, "ppl_sun_vs", {"vs_2_0"}, code, errors) && SUCCEEDED(d->CreateVertexShader((const DWORD *)code.data(), &g_su_vs));
    if (ok && !g_su_ps) ok = compile_cached(kSunPS, "ppl_sun_ps", {"ps_2_0"}, code, errors) && SUCCEEDED(d->CreatePixelShader((const DWORD *)code.data(), &g_su_ps));
    if (ok && !m.tex) ok = SUCCEEDED(d->CreateTexture(m.px, m.px, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &m.tex, nullptr));
    if (ok && !g_su_z) ok = SUCCEEDED(d->CreateDepthStencilSurface(kSunMapPx, kSunMapPx, D3DFMT_D24X8, D3DMULTISAMPLE_NONE, 0, TRUE, &g_su_z, nullptr));
    if (!ok) g_su_failed = true, logf("[ppl] sun map: not made (%s) - the sun shines through walls", errors.c_str());
    return ok;
}

// the piece's box against the map's
bool sun_box(const SunMapOf &m, const float lo[3], const float hi[3])
{
    for (int r = 0; r < 3; r++) {
        float a = m.rows[r][3], b = a;
        for (int q = 0; q < 3; q++) {
            const float x = m.rows[r][q] * lo[q], y = m.rows[r][q] * hi[q];
            a += std::fmin(x, y), b += std::fmax(x, y);
        }
        if (b < 0.0f || a > 1.0f) return false;
    }
    return true;
}
} // namespace

IDirect3DTexture9 *ppl_sun_map_now(float rows[3][4])
{
    const SunMapOf &m = g_sm[0];
    if (!m.ok || !m.tex || g_frame_count.load() - m.frame > 2) return nullptr;
    memcpy(rows, m.rows, sizeof m.rows);
    return m.tex;
}

IDirect3DTexture9 *ppl_sun_map(const float eye[3], const float dir[3], float rows[3][4], int kind)
{
    static const bool off = getenv("BLACK_PPL_SUNMAP") && getenv("BLACK_PPL_SUNMAP")[0] == '0';
    IDirect3DDevice9 *d = host3d::dev();
    SunMapOf &m = g_sm[kind == kSunProps];
    if (off || g_order.empty() || !g_vb || !sun_ready(d, m)) return nullptr;
    const uint32_t f = g_frame_count.load();
    const float mx = eye[0] - m.c[0], my = eye[1] - m.c[1], mz = eye[2] - m.c[2];
    const float turned = dir[0] * m.dir[0] + dir[1] * m.dir[1] + dir[2] * m.dir[2];
    const bool moved = !m.ok || m.kind != kind || mx * mx + my * my + mz * mz > (kind == kSunProps ? 100.0f : 400.0f) || turned < 0.99995f;
    const float hw = kind == kSunLow ? kSunW : kind == kSunProps ? kPropHalf : kWorldHalf, hh = kind == kSunLow ? kSunH : hw;
    m.kind = kind;
    bool draw = moved;
    if (!draw && m.seq != g_change_seq && f - m.drawn >= 20) {
        draw = m.seq < g_changed_base;
        for (size_t k = g_changed.size(); !draw && k-- > 0 && g_changed[k].seq > m.seq;) draw = sun_box(m, g_changed[k].lo, g_changed[k].hi);
        m.seq = g_change_seq;
    }
    if (draw) {
        if (moved) {
            memcpy(m.c, eye, 12), memcpy(m.dir, dir, 12);
            const float hz = std::fmax(sqrtf(dir[0] * dir[0] + dir[2] * dir[2]), 1e-4f);
            const float r[3] = {hz > 1e-3f ? dir[2] / hz : 1.0f, 0, hz > 1e-3f ? -dir[0] / hz : 0.0f};
            const float u[3] = {dir[1] * r[2] - dir[2] * r[1], dir[2] * r[0] - dir[0] * r[2], dir[0] * r[1] - dir[1] * r[0]}; // dir x r: up
            for (int q = 0; q < 3; q++) m.rows[0][q] = r[q] / (2 * hw), m.rows[1][q] = -u[q] / (2 * hh), m.rows[2][q] = -dir[q] / (2 * kSunD);
            for (auto &w : m.rows) w[3] = 0.5f - (w[0] * eye[0] + w[1] * eye[1] + w[2] * eye[2]);
            // (whole texels: the map's grid stays put in the world, so an edge does not shift when the map follows the player)
            for (int q = 0; q < 2; q++) m.rows[q][3] = floorf(m.rows[q][3] * m.px + 0.5f) / m.px;
        }
        static std::vector<std::pair<uint32_t, uint32_t>> run;
        run.clear();
        uint32_t tris = 0;
        for (const Entry *e : g_order) {
            // A tree, a lamp post, a watchtower is placed like a crate, but the painted light has its shadow (seen with that light
            // off, mission 1): anything taller than 4 m counts as level - it keeps the sun out, it casts no second shadow
            static const float tall = getenv("BLACK_PPL_TALL") ? (float)atof(getenv("BLACK_PPL_TALL")) : 4.0f;
            const bool level = !e->prop || e->hi[1] - e->lo[1] > tall;
            if (e->dead || (kind == kSunWorld && !level) || (kind == kSunProps && level) || f - e->last_seen > kSunKeep || !sun_box(m, e->lo, e->hi)) continue;
            if (!run.empty() && run.back().first + run.back().second == e->first_tri) run.back().second += e->tris;
            else run.push_back({e->first_tri, e->tris});
            tris += e->tris;
        }
        IDirect3DSurface9 *s = nullptr, *old_rt = nullptr, *old_z = nullptr;
        if (FAILED(m.tex->GetSurfaceLevel(0, &s))) return nullptr;
        host3d::begin_scene();
        D3DVIEWPORT9 old_vp;
        DWORD old_scissor = 0;
        d->GetRenderTarget(0, &old_rt), d->GetDepthStencilSurface(&old_z), d->GetViewport(&old_vp), d->GetRenderState(D3DRS_SCISSORTESTENABLE, &old_scissor);
        for (DWORD st = 0; st < 16; st++) d->SetTexture(st, nullptr);
        d->SetRenderTarget(0, s), d->SetDepthStencilSurface(g_su_z);
        const D3DVIEWPORT9 vp = {0, 0, (DWORD)m.px, (DWORD)m.px, 0.0f, 1.0f};
        d->SetViewport(&vp);
        for (D3DRENDERSTATETYPE rs : {D3DRS_SCISSORTESTENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE, D3DRS_FOGENABLE, D3DRS_SRGBWRITEENABLE})
            d->SetRenderState(rs, FALSE);
        d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE), d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE), d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE), d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFFFFFFFF, 1.0f, 0);
        d->SetVertexShader(g_su_vs), d->SetPixelShader(g_su_ps);
        d->SetFVF(D3DFVF_XYZ), d->SetStreamSource(0, g_vb, 0, 12);
        d->SetVertexShaderConstantF(0, &m.rows[0][0], 3);
        const float hx[4] = {1.0f / m.px};
        d->SetVertexShaderConstantF(3, hx, 1);
        for (auto &rn : run) d->DrawPrimitive(D3DPT_TRIANGLELIST, rn.first * 3, rn.second);
        d->SetStreamSource(0, nullptr, 0, 0);
        d->SetRenderTarget(0, old_rt), d->SetDepthStencilSurface(old_z), d->SetViewport(&old_vp), d->SetRenderState(D3DRS_SCISSORTESTENABLE, old_scissor);
        if (old_rt) old_rt->Release();
        if (old_z) old_z->Release();
        s->Release();
        forget_sent_state();
        m.ok = true, m.seq = g_change_seq, m.drawn = f;
        if (m.n++ < 8 || m.n % 200 == 0) logf("[ppl] %s map: drawn (%u so far), %u triangles in %zu runs, around %.0f %.0f %.0f", kind == kSunProps ? "props' shadow" : "sun", m.n, tris, run.size(), m.c[0], m.c[1], m.c[2]);
    }
    m.frame = f;
    memcpy(rows, m.rows, sizeof m.rows);
    return m.tex;
}

void ppl_lampmap_release(); // ppl.cpp

void ppl_release_targets()
{
    ppl_lampmap_release();
    ppl_water_release();
    ppl_bake_release();
    ppl_mask_release();
    ppl_cluster_release();
    if (g_cube) g_cube->Release();
    if (g_cube_depth) g_cube_depth->Release();
    g_cube = nullptr;
    g_cube_depth = nullptr;
    g_cube_valid = false;
    for (int i = 0; i < kLampCubes; i++) {
        if (g_lc[i]) g_lc[i]->Release();
        g_lc[i] = nullptr, g_lc_valid[i] = false;
    }
    if (g_lc_depth) g_lc_depth->Release();
    g_lc_depth = nullptr;
    if (g_su_z) g_su_z->Release();
    g_su_z = nullptr;
    for (SunMapOf &m : g_sm) {
        if (m.tex) m.tex->Release();
        m.tex = nullptr, m.ok = false;
    }
    if (g_at) g_at->Release();
    if (g_at_cube) g_at_cube->Release();
    if (g_at_depth) g_at_depth->Release();
    g_at = nullptr, g_at_cube = nullptr, g_at_depth = nullptr;
    for (AtTile &a : g_att) a.valid = false;
    for (int k = 0; k < kHc; k++) {
        if (g_hc[k]) g_hc[k]->Release();
        g_hc[k] = nullptr, g_hc_valid[k] = false;
    }
    if (g_hc_depth) g_hc_depth->Release();
    g_hc_depth = nullptr;
    if (g_lc_sys) g_lc_sys->Release();
    g_lc_sys = nullptr;
    if (g_sd_tex) g_sd_tex->Release();
    g_sd_tex = nullptr, g_sd_valid = false;
    ppl_forget_sent(); // the next draw binds again
}

} // namespace xd3d
