// Per-pixel lighting prototype - see ppl.h.
#include "d3d/ppl.h"
#include "d3d/pshader.h"

#include "common.h"
#include "d3d/host.h"
#include "d3d/nv2a_vsh.h"
#include "d3d/state.h"
#include "d3d/vshader.h"
#include "d3d/xd3d.h"
#include "xbe.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <array>
#include <unordered_map>
#include <unordered_set>

extern "C" volatile uint8_t g_fov_viewmodel;     // fov.cpp: set while the first-person list draws
// Rounds fired, from the game's per-shot routine FUN_001DBD50 (ppl_thunk_shot below): the player's, with the
// weapon of the last one, and everyone else's shooters in a ring (enemies, and the partner's clone, whose shots
// coop.cpp fires through that routine directly).
volatile uint8_t g_ppl_count_shots;
volatile uint32_t g_ppl_player_shots;
volatile uint32_t g_ppl_shot_weapon;
volatile uint32_t g_ppl_player_shot_frame = 0x80000000u; // the frame of the player's last round
const void *g_glow_vs; // the sprite draw's vertex program (near-sprite log)
volatile uint32_t g_ppl_enemy_shot[16];
volatile uint32_t g_ppl_enemy_shot_w[16]; // the weapon of each (its type byte is logged per new shooter)
volatile uint32_t g_ppl_enemy_shot_pel[16]; // pellets a round (the weapon's stats: ctx+0xC -> [0]); more than 1 = a shotgun
volatile uint8_t g_ppl_enemy_shot_path[16]; // 0 the shot routine (FUN_001dbd50), 1 the bullet routine (FUN_001e2b90)
volatile uint32_t g_ppl_enemy_shot_n;

namespace xd3d {
namespace {

bool g_draw_on, g_draw_gun;

float env_f(const char *name, float def)
{
    const char *v = getenv(name);
    return v && *v ? (float)atof(v) : def;
}

int sun_fit_hold() { static const int h = (int)env_f("BLACK_PPL_SUNFIT", 0.0f); return h; }  // tests: update_sun
float no_bake() { static const float k = env_f("BLACK_PPL_NOBAKE", 0.0f); return k; }        // tests: ppl_ps_bake_test
bool bake_test() { return no_bake() > 0.0f || sun_fit_hold() > 0; }
int bake_swap() { static const int k = (int)env_f("BLACK_PPL_BAKESWAP", 1.0f); return k; } // kBakeSwap: 0 off, 2 on every level

double now_ms()
{
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// Muzzle flash per weapon. The game's fire routine (cheats.cpp ammo thunk) counts each round the player fires
// and keeps that weapon object: byte 0 = weapon type (coop.cpp: 0 / 13 / 14 handguns, 14 = the mission-1 Glock,
// 3 SMG, 4 rifle, 8 the mission-1 rifle), byte +0x108 = suppressor on (the game then plays the silenced shot).
// A profile gives the light's view-space position (where that class's flash sprite shows), colour x brightness,
// reach and pulse length; a suppressor keeps a faint, short, small flash. Each new (type, suppressor) is logged
// once with its fire type and magazine size so the table can grow. Override one type for tuning with
// BLACK_PPL_WEAPON_<type>="gain,r,g,b,reach,x,y,z,decay_ms".
struct FlashProfile {
    const char *name;
    float gain, r, g, b, reach, x, y, z, decay_ms;
};
const FlashProfile kRifle = {"rifle", 1.0f, 1.6f, 1.15f, 0.65f, 7.0f, 0.13f, -0.03f, 1.0f, 18.0f};
const FlashProfile kSmg = {"SMG", 0.8f, 1.6f, 1.2f, 0.7f, 6.0f, 0.12f, -0.05f, 0.8f, 14.0f};
const FlashProfile kHandgun = {"handgun", 0.7f, 1.6f, 1.25f, 0.75f, 5.0f, 0.07f, -0.07f, 0.6f, 14.0f};
const FlashProfile kHeavy = {"heavy", 1.35f, 1.6f, 1.05f, 0.55f, 9.0f, 0.13f, -0.05f, 1.0f, 30.0f}; // shotgun-like

FlashProfile profile_for(int type)
{
    char key[40];
    snprintf(key, sizeof key, "BLACK_PPL_WEAPON_%d", type);
    if (const char *v = getenv(key)) {
        FlashProfile p = kRifle;
        p.name = "override";
        if (sscanf_s(v, "%f,%f,%f,%f,%f,%f,%f,%f,%f", &p.gain, &p.r, &p.g, &p.b, &p.reach, &p.x, &p.y, &p.z, &p.decay_ms) >= 1) return p;
    }
    switch (type) {
    case 0: case 13: case 14: return kHandgun;
    case 3: case 8: return kSmg;
    case 4: return kRifle;
    default: return kRifle;
    }
}

uint32_t g_flash_pulses; // pulses started (the probe logs it)
FlashProfile g_flash = kRifle; // the last round's profile (suppressor applied)

float flash_intensity()
{
    static const float hold = env_f("BLACK_PPL_FLASH_HOLD", 0.0f); // tests: the flash always on at this intensity
    if (hold > 0) return hold;
    static uint32_t seen;
    static double pulse_at = -1e9;
    static float peak;
    uint32_t shots = g_ppl_player_shots;
    // Once a frame and round: every lit draw asked the clock (a system call of ~1 us on Windows 7 PCs that use the HPET),
    // and while a flash faded each draw got another value, so its constants were sent again.
    static uint32_t last_frame = ~0u;
    static float last;
    const uint32_t frame = g_frame_count.load(std::memory_order_relaxed);
    if (frame == last_frame && shots == seen) return last;
    last_frame = frame;
    double now = now_ms();
    if (shots != seen) {
        seen = shots;
        if (now - pulse_at > 25.0) { // one pulse per frame-ish, whatever the round count
            pulse_at = now;
            uint32_t W = g_ppl_shot_weapon;
            int type = -1, silenced = 0, fire_type = -1, clip = -1;
            if (W >= 0x80000000 && W < 0x84000000) {
                type = *(volatile uint8_t *)(uintptr_t)W;
                silenced = *(volatile uint8_t *)(uintptr_t)(W + 0x108) != 0;
                uint32_t cp = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
                if (cp >= 0x80000000 && cp < 0x84000000) {
                    fire_type = *(volatile int *)(uintptr_t)cp;
                    clip = *(volatile int16_t *)(uintptr_t)(cp + 0x18);
                }
            }
            g_flash = profile_for(type);
            if (silenced) { // the suppressor: a faint, short, tight glow
                g_flash.gain *= 0.25f;
                g_flash.reach *= 0.5f;
                g_flash.decay_ms *= 0.6f;
            }
            static uint64_t logged_kinds[8]; // (type, silenced) seen, 512 bits
            uint32_t kind = ((uint32_t)(type & 0xFF) << 1) | (uint32_t)silenced;
            if (!(logged_kinds[kind >> 6] >> (kind & 63) & 1)) {
                logged_kinds[kind >> 6] |= 1ull << (kind & 63);
                logf("[ppl] weapon type %d%s fired (fire type %d, magazine now %d): %s flash, gain %.2f reach %.1f m decay %.0f ms",
                     type, silenced ? " SUPPRESSED" : "", fire_type, clip, g_flash.name, g_flash.gain, g_flash.reach, g_flash.decay_ms);
            }
            // (20 lines, was 300: a log write can block the game thread - the perf recording caught 600-750 ms frames in it)
            if (g_flash_pulses++ < 20) logf("[ppl] flash pulse %u: player rounds %u, weapon type %d%s", g_flash_pulses, shots, type, silenced ? " (suppressed)" : "");
            static uint32_t seed = 0x9E3779B9u;
            seed = seed * 1664525u + 1013904223u;
            peak = 0.75f + 0.25f * (float)(seed >> 8) / 16777216.0f;
        }
    }
    double t = now - pulse_at;
    return last = t > 6.0 * g_flash.decay_ms ? 0.0f : g_flash.gain * peak * (float)exp(-t / g_flash.decay_ms);
}

// The camera in the draw's object space: the point where clip x = y = w = 0 for the model->clip rows c10..c13.
bool eye_from_mvp(const float (*c)[4], float eye[3], float fwd[3])
{
    const float *r0 = c[10], *r1 = c[11], *r3 = c[13];
    float a[3][3] = {{r0[0], r0[1], r0[2]}, {r1[0], r1[1], r1[2]}, {r3[0], r3[1], r3[2]}};
    float b[3] = {-r0[3], -r1[3], -r3[3]};
    float det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (!(fabsf(det) > 1e-12f)) return false;
    for (int i = 0; i < 3; i++) {
        float m[3][3];
        memcpy(m, a, sizeof m);
        for (int r = 0; r < 3; r++) m[r][i] = b[r];
        float d = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                  m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        eye[i] = d / det;
    }
    // forward: the line x = y = 0, oriented so that w grows
    float f[3] = {r0[1] * r1[2] - r0[2] * r1[1], r0[2] * r1[0] - r0[0] * r1[2], r0[0] * r1[1] - r0[1] * r1[0]};
    if (f[0] * r3[0] + f[1] * r3[1] + f[2] * r3[2] < 0) f[0] = -f[0], f[1] = -f[1], f[2] = -f[2];
    float n = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (!(n > 0)) return false;
    for (int i = 0; i < 3; i++) fwd[i] = f[i] / n;
    return true;
}

} // namespace

void install_explosion_hook(); // below

// The CO-OP page's LIGHTING option (g_cfg.ppl, black.ini "ppl"), switchable in play; BLACK_PPL=<n> overrides it.
int ppl_level()
{
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("BLACK_PPL");
        env = e && *e ? (atoi(e) < 0 ? 0 : atoi(e)) : -1;
    }
    int lvl = env >= 0 ? env : g_cfg.ppl;
    // tests: LIGHTING changed in play: BLACK_PPL_SWITCH=<from frame>,<frames each>,<levels, a digit each>; the last one stays
    static uint32_t sw_from, sw_each;
    static char sw[32];
    static const bool sw_on = getenv("BLACK_PPL_SWITCH") && sscanf(getenv("BLACK_PPL_SWITCH"), "%u,%u,%30[0-4]", &sw_from, &sw_each, sw) == 3 && sw_each;
    if (sw_on)
        if (const uint32_t f = g_frame_count.load(); f >= sw_from) lvl = sw[std::min<size_t>((f - sw_from) / sw_each, strlen(sw) - 1)] - '0';
    static int last;
    if (lvl != last) {
        last = lvl;
        g_ppl_count_shots = lvl ? 1 : 0; // the fire routine counts rounds for the flashes (cheats.cpp)
        if (lvl) install_explosion_hook();
        logf("[ppl] per-pixel lighting %s (level %d%s)", lvl ? "on" : "off", lvl, env >= 0 ? ", BLACK_PPL" : "");
    }
    return lvl;
}

bool ppl_world_vs(const VertexShader *vs)
{
    if (!vs) return false;
    bool pos3 = false, uv0 = false, uv1 = false, nrm = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const VertexElement &e = vs->elements[i];
        if (e.reg == 0 && e.xtype == 0x32) pos3 = true;
        if (e.reg == 9) uv0 = true;
        if (e.reg == 10) uv1 = true;
        if (e.reg == 2) nrm = true;
    }
    return pos3 && uv0 && uv1 && !nrm;
}

namespace {

// The projection's x/y scales (clip x = P00 * view x, clip y = P11 * view y, clip w = view z), taken from a level
// draw's model->clip rows: |row0.xyz| / |row3.xyz| holds for any rotation + uniform scale. Shared by every draw of
// the frame (the first-person gun is drawn with the same projection; fov.cpp scales its clip x/y afterwards).
float g_inv_p00 = 0.0f, g_inv_p11 = 0.0f;

// ---- World-space lights: explosions and everyone else's gunfire (v5) ----
// World -> view space: level geometry is drawn in world space, so a lightmapped draw's model->clip rows are the
// view-projection: view x = row0.X / P00, y = row1.X / P11, z = row3.X (capture_projection keeps them per frame).
float g_vp_rows[3][4];
float g_vp_za, g_vp_zb; // depth = A + B / w (ULTRA: the scene depth in metres)
float g_vp_eye[3], g_vp_fwd[3]; // the camera in world space (BLACK_PPL_TEST_BLAST)
bool g_vp_ok;
uint32_t g_vp_pin; // the last frame whose rows were pinned to its own camera (ppl_frame_prepare): positions exact
uint32_t g_vp_frame; // the frame the rows came from (world lights skip a frame without level draws)
bool pin_camera(uint32_t f); // (below)
float g_cons_eye[3]; // the camera most level draws of the last frame agreed on (validates the pin below)
bool g_cons_ok;

void capture_projection()
{
    const float (*c)[4] = g_st.vs_constants;
    auto len = [](const float *v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    float l0 = len(c[10]), l1 = len(c[11]), l3 = len(c[13]);
    if (!(l0 > 1e-6f && l1 > 1e-6f && l3 > 1e-6f)) return;
    g_inv_p00 = l3 / l0;
    g_inv_p11 = l3 / l1;
    // The world -> view rows: not every lightmapped draw is in world space (the sky follows the camera; doors and
    // moving pieces have their own matrix), so the last one of a frame placed world lights 70+ m off. Each draw's
    // camera position in its own space is solved from its rows; the frame's world space is the one most draws
    // agree on (level geometry). Committed when the next frame starts: world lights lag one frame.
    struct Bucket { float eye[3], fwd[3]; uint32_t n; float rows[3][4]; };
    static Bucket b[32]; // (was 8: a room full of props filled them before the level's own draws - mission 0)
    static int nb;
    static uint32_t cur;
    uint32_t f = g_frame_count.load();
    if (f != cur) {
        // owner: "the whole room pulses" (mission 0, first room): there, more lit draws came from props in their own
        // space than from level geometry, and a prop's space won the vote - the "camera" jumped from (-6.6 1.1 54) to
        // (3.5 0.3 3.6), (0.3 3.2 -3.4) ... frame to frame, and the sun relief, glint, sheen and world lights landed on
        // other walls each frame. The camera moves well under 3 m a frame: the winner is the biggest bucket within 3 m
        // of last frame's camera; only after 0.5 s with none near (a teleport, a cut, a new level) the biggest of all.
        static float last_eye[3];
        static bool have_last;
        static uint32_t lost;
        int best = -1, near_best = -1;
        for (int i = 0; i < nb; i++) {
            if (best < 0 || b[i].n > b[best].n) best = i;
            if (have_last) {
                float dx = b[i].eye[0] - last_eye[0], dy = b[i].eye[1] - last_eye[1], dz = b[i].eye[2] - last_eye[2];
                if (dx * dx + dy * dy + dz * dz < 9.0f && (near_best < 0 || b[i].n > b[near_best].n)) near_best = i;
            }
        }
        if (near_best < 0 && have_last && nb) {
            static uint32_t ll;
            if (ll++ < 40) {
                char lb[700];
                int lw = snprintf(lb, sizeof lb, "[ppl] world space lost at frame %u (last eye %.1f %.1f %.1f), %d candidates:", cur, last_eye[0], last_eye[1],
                                  last_eye[2], nb);
                for (int i = 0; i < nb && lw < 640; i++) lw += snprintf(lb + lw, sizeof lb - lw, " (%.1f %.1f %.1f x%u)", b[i].eye[0], b[i].eye[1], b[i].eye[2], b[i].n);
                logf("%s", lb);
            }
        }
        if (near_best >= 0) best = near_best, lost = 0;
        else if (have_last && nb && ++lost < 30) best = -1; // keep last frame's camera meanwhile
        if (best >= 0) memcpy(last_eye, b[best].eye, 12), have_last = true, lost = 0;
        if (best >= 0) {
            memcpy(g_cons_eye, b[best].eye, 12);
            g_cons_ok = true;
            if (g_vp_frame != f) { // not pinned this frame yet (ppl_frame_prepare): last frame's consensus meanwhile
                memcpy(g_vp_rows, b[best].rows, sizeof g_vp_rows);
                memcpy(g_vp_eye, b[best].eye, 12);
                memcpy(g_vp_fwd, b[best].fwd, 12);
                g_vp_ok = true;
                g_vp_frame = cur;
            }
            static uint32_t logged;
            if (nb > 1 && logged++ < 5)
                logf("[ppl] world space: frame %u, %d camera candidates; %u of the level draws agree (eye %.1f %.1f %.1f)", cur, nb, b[best].n,
                     b[best].eye[0], b[best].eye[1], b[best].eye[2]);
        }
        nb = 0;
        cur = f;
    }
    // owner: "a part switch that undraw part of the level ... leaving you in the void": with no level drawn the sky
    // (drawn around the camera, ~4000x scaled: its "camera" at 0 0 0) won the vote and was kept for good (always
    // "near" itself) - every light was placed thousands of metres off. The world's w row is a unit vector (a view
    // matrix, no scale): a scaled space is never the world.
    if (fabsf(l3 - 1.0f) > 0.02f) return;
    float eye[3], fwd[3];
    if (!eye_from_mvp(c, eye, fwd)) return;
    for (int i = 0; i < nb; i++) {
        float dx = b[i].eye[0] - eye[0], dy = b[i].eye[1] - eye[1], dz = b[i].eye[2] - eye[2];
        if (dx * dx + dy * dy + dz * dz < 0.01f) { b[i].n++; return; }
    }
    if (nb < 32) {
        Bucket &k = b[nb++];
        memcpy(k.eye, eye, 12);
        memcpy(k.fwd, fwd, 12);
        k.n = 1;
        memcpy(k.rows[0], c[10], 16);
        memcpy(k.rows[1], c[11], 16);
        memcpy(k.rows[2], c[13], 16);
    }
}


} // namespace
// The co-op PARTNER tag (d3d/device.cpp): with LIGHTING off nothing else keeps the frame's camera, so d3d/draw.cpp
// passes the level's draws here while the tag shows. The rows are the level geometry's own model -> clip rows: exact.
// Owner: "the blood splatters decal on the enemies flickers when lighting is OFF": the rows here were the frame before's (or
// older: kept only while there was blood), and body blood finds a soldier by the camera's place in his space, to 0.3 m: a
// moving player ran out of it on some frames, and the blood was gone for those. Now pinned to this frame's own camera, as
// ppl_frame_prepare does with LIGHTING on.
void ppl_capture_camera(const VertexShader *vs)
{
    static uint32_t frame = ~0u;
    const uint32_t f = g_frame_count.load();
    if (ppl_world_vs(vs)) capture_projection(); // (first: a new frame settles what the last one's draws agreed on)
    if (f != frame && vs && g_cons_ok && pin_camera(f)) frame = f;
}
bool ppl_world_to_picture(const float X[3], float out[2])
{
    // up to 30 frames old: capture_projection keeps the last camera that long while it is unsure of a new one (no level
    // draw near last frame's eye); a stricter age dropped 1 frame in 5 in tag_t10 - a flickering tag
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 30) return false;
    auto dot = [&](const float *r) { return r[0] * X[0] + r[1] * X[1] + r[2] * X[2] + r[3]; };
    float w = dot(g_vp_rows[2]);
    if (!(w > 0.3f)) return false;   // behind the camera (or right at it)
    float x = dot(g_vp_rows[0]) / w, y = dot(g_vp_rows[1]) / w;
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    out[0] = 0.5f + 0.5f * x;
    out[1] = 0.5f - 0.5f * y;
    return true;
}

namespace {
bool world_to_view(const float X[3], float v[3])
{
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 2) return false;
    auto dot = [&](const float *r) { return r[0] * X[0] + r[1] * X[1] + r[2] * X[2] + r[3]; };
    v[0] = dot(g_vp_rows[0]) * g_inv_p00;
    v[1] = dot(g_vp_rows[1]) * g_inv_p11;
    v[2] = dot(g_vp_rows[2]);
    return true;
}

bool safe_read(void *dst, uint32_t src, size_t n)
{
    if (src < 0x10000) return false;
    __try {
        memcpy(dst, (const void *)(uintptr_t)src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct WorldLight {
    float pos[3];
    double at;      // start, ms
    float gain, reach, r, g, b, rise_ms, decay_ms, life_ms, hold_ms; // hold_ms: full strength after the rise (sparks)
    float vis; // wall check: share of the light reaching the camera's side, smoothed (-1 = not tested yet)
    bool spark; // a ricochet flash: no wall check (it sits on the wall it hit; the test budget delayed it)
    int wtype;  // an enemy round's weapon type (-1: not a round) - the per-light report below
    uint16_t shown, waited; bool reported;
};
WorldLight g_wl[32]; // 0-15 explosions, 16-31 gunfire
uint32_t g_wl_blast_n, g_wl_shot_n;

void add_world_light(const WorldLight &l, bool blast)
{
    WorldLight &d = blast ? g_wl[g_wl_blast_n++ % 16] : g_wl[16 + g_wl_shot_n++ % 16];
    d = l;
    d.vis = -1.0f;
}

float world_light_level(const WorldLight &l, double now)
{
    double t = now - l.at;
    if (t < 0 || t > l.life_ms) return 0.0f;
    float up = l.rise_ms > 0 ? (float)(t < l.rise_ms ? t / l.rise_ms : 1.0) : 1.0f;
    float down = t < l.rise_ms + l.hold_ms ? 1.0f : (float)exp(-(t - l.rise_ms - l.hold_ms) / l.decay_ms);
    return l.gain * up * down;
}

// Explosions: FUN_001e0970 (the game's core explosion: grenades, rockets, barrels, destructibles). coop.cpp may
// hook its first 6 bytes (the co-op relay, installed when a co-op mission starts, and it checks those bytes), so
// this hook takes the next instruction, sub esp, 0xA4 (6 bytes at 0x1E0976): the frame is set up there,
// [ebp+0xC] = the centre vec4*, XMM2 = the radius, EAX = the kind.
volatile uint32_t g_ex_queue_n;
bool fire_hazard_note(const float p[3]); // below (the fire sites)
struct ExRec { float c[3], radius; uint32_t kind; };
ExRec g_ex_queue[16];

} // namespace

extern "C" void __cdecl ppl_on_explosion(uint32_t centre, uint32_t kind, float radius)
{
    float c[3];
    if (!safe_read(c, centre, 12)) return;
    ExRec &e = g_ex_queue[g_ex_queue_n % 16];
    memcpy(e.c, c, 12);
    e.radius = radius;
    e.kind = kind;
    g_ex_queue_n++;
}

extern "C" uint32_t g_ppl_ex_resume;
uint32_t g_ppl_ex_resume;

__declspec(naked) void ppl_thunk_explosion()
{
    __asm {
        pushfd
        pushad
        sub esp, 112                    // xmm1..xmm7 (the game keeps the radius in xmm2)
        movups [esp], xmm1
        movups [esp + 16], xmm2
        movups [esp + 32], xmm3
        movups [esp + 48], xmm4
        movups [esp + 64], xmm5
        movups [esp + 80], xmm6
        movups [esp + 96], xmm7
        sub esp, 4
        movss dword ptr [esp], xmm2     // radius
        push eax                        // kind
        push dword ptr [ebp + 0xC]      // centre*
        call ppl_on_explosion
        add esp, 12
        movups xmm1, [esp]
        movups xmm2, [esp + 16]
        movups xmm3, [esp + 32]
        movups xmm4, [esp + 48]
        movups xmm5, [esp + 64]
        movups xmm6, [esp + 80]
        movups xmm7, [esp + 96]
        add esp, 112
        popad
        popfd
        sub esp, 0xA4
        jmp dword ptr [g_ppl_ex_resume]
    }
}

void ppl_install() { ppl_level(); } // startup: installs the hook when the setting is already on

// Shots: FUN_001DBD50(shot ctx) runs once per round fired by anyone (the pellets inside; ctx+4 = the weapon,
// weapon+0xF0 = its owner). The normal fire routine calls it, and coop.cpp calls it directly for the partner's
// clone and for catch-up shots - so the clone's gunfire lights too (owner: "the lighting doesn't work on the
// clone's model"; v1-v10 counted at the magazine decrement in FUN_001EEFD0, which those shots skip). The hook
// takes sub esp, 0x2E4 (6 bytes at 0x1DBD56), after the prologue: [ebp+8] = the ctx.
uint32_t g_ppl_shot_resume;

volatile uint32_t g_ppl_last_shot_frame = 0x80000000u; // the frame of the last round fired by anyone (spark flashes)

extern "C" void __cdecl ppl_on_shot_path(uint32_t ctx, uint32_t path);
extern "C" void __cdecl ppl_on_shot(uint32_t ctx) { ppl_on_shot_path(ctx, 0); }
extern "C" void __cdecl ppl_on_bullet(uint32_t ctx) { ppl_on_shot_path(ctx, 1); }
extern "C" void __cdecl ppl_on_shot_path(uint32_t ctx, uint32_t path)
{
    if (!g_ppl_count_shots) return;
    uint32_t W = 0, owner = 0;
    if (!safe_read(&W, ctx + 4, 4) || W < 0x80000000 || W >= 0x84000000) return;
    if (!safe_read(&owner, W + 0xF0, 4) || owner < 0x80000000 || owner >= 0x84000000) return;
    g_ppl_last_shot_frame = g_frame_count.load();
    uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
    if (owner == world + 0x30) {
        g_ppl_shot_weapon = W;
        g_ppl_player_shot_frame = g_frame_count.load();
        g_ppl_player_shots++;
    } else {
        g_ppl_enemy_shot[g_ppl_enemy_shot_n & 15] = owner;
        g_ppl_enemy_shot_w[g_ppl_enemy_shot_n & 15] = W;
        g_ppl_enemy_shot_path[g_ppl_enemy_shot_n & 15] = (uint8_t)path;
        uint32_t stats = 0, pel = 1;
        if (safe_read(&stats, ctx + 0xC, 4) && stats >= 0x80000000 && stats < 0x84000000 && safe_read(&pel, stats, 4) && (pel < 1 || pel > 64)) pel = 1;
        g_ppl_enemy_shot_pel[g_ppl_enemy_shot_n & 15] = pel;
        g_ppl_enemy_shot_n++;
    }
}

__declspec(naked) void ppl_thunk_shot()
{
    __asm {
        pushfd
        pushad
        sub esp, 128
        movups [esp], xmm0
        movups [esp + 16], xmm1
        movups [esp + 32], xmm2
        movups [esp + 48], xmm3
        movups [esp + 64], xmm4
        movups [esp + 80], xmm5
        movups [esp + 96], xmm6
        movups [esp + 112], xmm7
        push dword ptr [ebp + 8]        // the shot ctx
        call ppl_on_shot
        add esp, 4
        movups xmm0, [esp]
        movups xmm1, [esp + 16]
        movups xmm2, [esp + 32]
        movups xmm3, [esp + 48]
        movups xmm4, [esp + 64]
        movups xmm5, [esp + 80]
        movups xmm6, [esp + 96]
        movups xmm7, [esp + 112]
        add esp, 128
        popad
        popfd
        sub esp, 0x2E4
        jmp dword ptr [g_ppl_shot_resume]
    }
}

// owner: "shotgunners doesnt produce ppl light while firing their shotgun": the weapon state machine (FUN_001eefd0)
// fires by the weapon's fire type - 0 through FUN_001dbd50 (hooked above), 1 / 2 through FUN_001e2b90, the bullet
// routine (3 sites: 0x1efba7, and 0x1efeaa / 0x1efec1 for the secondary), 3 projectiles. (The shotgunners turned out to
// fire through FUN_001dbd50 too - their flash was just too short, see collect_world_lights; this hook covers any weapon
// of fire type 1 / 2, none seen in missions 4 / 5 so far.) It gets the ammo context in EBX (ctx+4 = the weapon, as for the shot routine); its first 6 bytes
// (push ebp; mov ebp, esp; and esp, -16) are replaced by a jump here and run in the thunk.
uint32_t g_ppl_bullet_resume;

__declspec(naked) void ppl_thunk_bullet()
{
    __asm {
        pushfd
        pushad
        sub esp, 128
        movups [esp], xmm0
        movups [esp + 16], xmm1
        movups [esp + 32], xmm2
        movups [esp + 48], xmm3
        movups [esp + 64], xmm4
        movups [esp + 80], xmm5
        movups [esp + 96], xmm6
        movups [esp + 112], xmm7
        push ebx                        // the ammo context
        call ppl_on_bullet
        add esp, 4
        movups xmm0, [esp]
        movups xmm1, [esp + 16]
        movups xmm2, [esp + 32]
        movups xmm3, [esp + 48]
        movups xmm4, [esp + 64]
        movups xmm5, [esp + 80]
        movups xmm6, [esp + 96]
        movups xmm7, [esp + 112]
        add esp, 128
        popad
        popfd
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_ppl_bullet_resume]
    }
}

static void install_bullet_hook()
{
    uint32_t site = xbe_va(0x001E2B90);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) {
        logf("[ppl] bullet hook: code at 0x%08x does not match - bullet-weapon flashes not lit", site);
        return;
    }
    g_ppl_bullet_resume = site + 6;
    DWORD old;
    VirtualProtect(code, 6, PAGE_EXECUTE_READWRITE, &old);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)ppl_thunk_bullet - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    VirtualProtect(code, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 6);
    logf("[ppl] bullet hook installed at 0x%08x", site);
}

void install_shot_hook()
{
    install_bullet_hook();
    uint32_t site = xbe_va(0x001DBD56);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x81, 0xEC, 0xE4, 0x02, 0x00, 0x00};
    if (memcmp(code, kExpect, 6) != 0) {
        logf("[ppl] shot hook: code at 0x%08x does not match - no muzzle flashes", site);
        return;
    }
    g_ppl_shot_resume = site + 6;
    DWORD old;
    VirtualProtect(code, 6, PAGE_EXECUTE_READWRITE, &old);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)ppl_thunk_shot - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    VirtualProtect(code, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 6);
    logf("[ppl] shot hook installed at 0x%08x", site);
}

void install_explosion_hook()
{
    static bool done;
    if (done) return;
    done = true;
    uint32_t site = xbe_va(0x001E0976);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x81, 0xEC, 0xA4, 0x00, 0x00, 0x00};
    if (memcmp(code, kExpect, 6) != 0) {
        logf("[ppl] explosion hook: code at 0x%08x does not match - explosions not lit", site);
        return;
    }
    g_ppl_ex_resume = site + 6;
    DWORD old;
    VirtualProtect(code, 6, PAGE_EXECUTE_READWRITE, &old);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)ppl_thunk_explosion - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    VirtualProtect(code, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 6);
    logf("[ppl] explosion hook installed at 0x%08x", site);
    install_shot_hook();
}

namespace {

float line_fraction(const float a[3], const float b[3], uint32_t world, uint32_t ignore); // the wall check, below

// New explosions and enemy rounds since the last frame -> world lights.
void collect_world_lights(double now)
{
    // tests: BLACK_PPL_TEST_BLAST=1 sets off an explosion light 4 m ahead of the camera every 3 s, placed in WORLD
    // space, so it goes through the same world -> view path as the game's explosions
    static const bool test_blast = getenv("BLACK_PPL_TEST_BLAST") != nullptr;
    static double last_test;
    if (test_blast && g_vp_ok && now - last_test > 3000.0) {
        last_test = now;
        ExRec &e = g_ex_queue[g_ex_queue_n % 16];
        // alternately 4 m ahead (in view) and 1.5 m BEHIND the first wall straight ahead (the wall check: the
        // room should stay dark); with no wall within 30 m, 4 m ahead again
        static int alt;
        float dir[3] = {g_vp_fwd[0], g_vp_fwd[1], g_vp_fwd[2]}, dist = 4.0f;
        if (alt++ & 1) { // the first solid wall within 15 m: ahead, behind, right, left (windows let rays through)
            uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
            float rx = g_vp_fwd[2], rz = -g_vp_fwd[0], rl = sqrtf(rx * rx + rz * rz);
            if (rl > 1e-4f) rx /= rl, rz /= rl;
            const float dirs[4][3] = {{g_vp_fwd[0], 0, g_vp_fwd[2]}, {-g_vp_fwd[0], 0, -g_vp_fwd[2]}, {rx, 0, rz}, {-rx, 0, -rz}};
            const char *names[4] = {"ahead", "behind", "right", "left"};
            int pick = -1;
            for (int d = 0; d < 4 && pick < 0 && world >= 0x80000000 && world < 0x84000000; d++) {
                float far_pt[3] = {g_vp_eye[0] + dirs[d][0] * 15.0f, g_vp_eye[1], g_vp_eye[2] + dirs[d][2] * 15.0f};
                float fr = line_fraction(g_vp_eye, far_pt, world, world + 0x30);
                if (fr >= 2.0f / 15.0f && fr < 1.0f) { // a real wall, not a prop or edge right at the camera
                    pick = d;
                    memcpy(dir, dirs[d], 12);
                    dist = 15.0f * fr + 1.5f;
                }
            }
            logf("[ppl] test blast: %s%s at %.1f m", pick < 0 ? "no wall within 15 m, in view" : "behind the wall ", pick < 0 ? "" : names[pick], dist);
        }
        for (int i = 0; i < 3; i++) e.c[i] = g_vp_eye[i] + dir[i] * dist;
        e.c[1] -= 0.5f; // the light adds 0.5 m (explosions sit on the ground)
        e.radius = 3.0f;
        e.kind = 1;
        g_ex_queue_n++;
    }
    // tests: BLACK_PPL_TEST_FLASH="x,y,z": a soldier's flash at that place in the world, 5 a second (walls and floors against it)
    static const char *test_flash = getenv("BLACK_PPL_TEST_FLASH");
    static double last_flash;
    if (test_flash && g_vp_ok && now - last_flash > 200.0) {
        last_flash = now;
        WorldLight l = {};
        if (sscanf(test_flash, "%f,%f,%f", &l.pos[0], &l.pos[1], &l.pos[2]) == 3) {
            l.at = now, l.gain = 1.5f, l.reach = 7.0f, l.r = 1.7f, l.g = 1.2f, l.b = 0.6f;
            l.hold_ms = 150, l.decay_ms = 70, l.life_ms = 380, l.wtype = 0xFF;
            add_world_light(l, false);
        }
    }
    // tests: BLACK_PPL_TEST_LAMP="frame,right,up,ahead[,reach]": at that frame a steady warm light (no fade) at that offset
    // from the camera (metres; ahead along the level ground), fixed in the world from then on - the ULTRA shadows' test
    static const char *test_lamp = getenv("BLACK_PPL_TEST_LAMP");
    static bool test_lamp_done;
    if (test_lamp && !test_lamp_done && g_vp_ok) {
        float fr = 0, o[3] = {0, 0, 0}, rch = 10.0f;
        sscanf(test_lamp, "%f,%f,%f,%f,%f", &fr, &o[0], &o[1], &o[2], &rch);
        if (g_frame_count.load() >= (uint32_t)fr) {
            test_lamp_done = true;
            float fx = g_vp_fwd[0], fz = g_vp_fwd[2], fl = sqrtf(fx * fx + fz * fz);
            if (fl > 1e-4f) fx /= fl, fz /= fl;
            WorldLight l = {};
            l.pos[0] = g_vp_eye[0] + fz * o[0] + fx * o[2];
            l.pos[1] = g_vp_eye[1] + o[1];
            l.pos[2] = g_vp_eye[2] - fx * o[0] + fz * o[2];
            l.at = now, l.reach = rch, l.gain = 0.6f, l.r = 2.0f, l.g = 1.55f, l.b = 1.05f;
            l.rise_ms = 1, l.hold_ms = 1e9f, l.decay_ms = 1, l.life_ms = 2e9f;
            add_world_light(l, true);
            logf("[ppl] test lamp at %.2f %.2f %.2f (reach %.0f m), frame %u", l.pos[0], l.pos[1], l.pos[2], rch, g_frame_count.load());
        }
    }
    static uint32_t ex_seen, shot_seen;
    static uint32_t logged_ex, logged_shots;
    uint32_t ex_n = g_ex_queue_n;
    if (ex_n - ex_seen > 16) ex_seen = ex_n - 16;
    for (; ex_seen != ex_n; ex_seen++) {
        const ExRec &e = g_ex_queue[ex_seen % 16];
        // owner: "the enemy still activate the fire light while doing some scripted animation like vaulting over railing,
        // jumping down a platform": kind 13 (1.5 m, no damage) comes with scripted moves - no light, and so no
        // "FIRE(blast)" glow next to it either
        if (e.kind == 13) {
            static uint32_t k13;
            if (k13++ < 10) logf("[ppl] explosion kind 13 at %.1f %.1f %.1f: no light (a scripted move's effect)", e.c[0], e.c[1], e.c[2]);
            continue;
        }
        WorldLight l = {};
        memcpy(l.pos, e.c, 12);
        l.pos[1] += 0.5f; // a little above the ground it often sits on
        l.at = now;
        float r = e.radius > 0 && e.radius < 100 ? e.radius : 4.0f;
        l.reach = r * 3.0f < 8.0f ? 8.0f : r * 3.0f > 30.0f ? 30.0f : r * 3.0f;
        l.gain = e.kind == 13 ? 0.35f : 0.6f;   // kind 13: a local effect only (no damage). 1.6 blew a room out at 4 m
        l.r = 2.4f, l.g = 1.4f, l.b = 0.55f;
        l.rise_ms = 40, l.decay_ms = 450, l.life_ms = 2200;
        // kind 13 at a known fire hazard: its glint carries it, no flash each time
        // (v12z took repeated kind-13 blasts for fire hazards - owner: "the glint appeared where scripted explosions
        // occured instead of environment flame emitters": off)
        add_world_light(l, true);
        if (logged_ex++ < 100)
            logf("[ppl] explosion kind %u at %.1f %.1f %.1f radius %.2f -> light %.0f m", e.kind, e.c[0], e.c[1], e.c[2], e.radius, l.reach);
    }
    uint32_t sh_n = g_ppl_enemy_shot_n;
    if (sh_n - shot_seen > 16) shot_seen = sh_n - 16;
    for (; shot_seen != sh_n; shot_seen++) {
        uint32_t body = g_ppl_enemy_shot[shot_seen % 16];
        float m[3][4]; // pose rows at body+0x70: r0, r1, r2 = forward (+0x90), position (+0xA0)
        float pos[3], fwd[3];
        if (body < 0x80000000 || body >= 0x84000000 || !safe_read(fwd, body + 0x90, 12) || !safe_read(pos, body + 0xA0, 12)) continue;
        (void)m;
        WorldLight l = {};
        // owner playtest 3: a shooter who sees you passes the wall check, and a 9 m flash then lit your side of the
        // walls around him; a short reach keeps it on his own surroundings (real shadows would be the full fix)
        l.pos[0] = pos[0] + fwd[0] * 0.4f;
        l.pos[1] = pos[1] + 1.3f + fwd[1] * 0.4f; // chest / gun height
        l.pos[2] = pos[2] + fwd[2] * 0.4f;
        l.at = now;
        static uint32_t seed = 0x2545F491u;
        seed = seed * 1664525u + 1013904223u;
        l.gain = 1.2f + 0.3f * (float)(seed >> 8) / 16777216.0f;
        l.reach = 4.5f;
        l.r = 1.6f, l.g = 1.15f, l.b = 0.65f;
        l.rise_ms = 0, l.decay_ms = 35, l.life_ms = 200;
        // owner: "shotgunners doesnt produce ppl light while firing their shotgun": they did (mission 4, BLACK_PPL_ROUNDLOG=1:
        // 58 of 63 rounds shown 11 frames), but one round a second with the rifles' 35 ms fade is a blip, where an SMG's 10
        // a second read as a lasting flicker. A pellet weapon (the round's stats: more than 1 pellet) gets a blast like the
        // player's own shotgun: full for 2 frames, a slower fade, 7 m, 1.5x
        static const float sg_gain = env_f("BLACK_PPL_SHOTGUN_GAIN", 1.5f);
        if (g_ppl_enemy_shot_pel[shot_seen % 16] > 1) {
            l.gain *= sg_gain, l.reach = 7.0f;
            l.r = 1.7f, l.g = 1.2f, l.b = 0.6f;
            l.hold_ms = 33, l.decay_ms = 70, l.life_ms = 380;
        }
        {
            uint8_t wt = 0xFF;
            const uint32_t w = g_ppl_enemy_shot_w[shot_seen % 16];
            if (w >= 0x80000000 && w < 0x84000000) safe_read(&wt, w, 1);
            l.wtype = wt;
        }
        add_world_light(l, false);
        static uint32_t shooters[64], shooter_w[64], nshooters;   // each shooter + weapon named once (bodies are reused)
        const uint32_t sw = g_ppl_enemy_shot_w[shot_seen % 16];
        bool known = false;
        for (uint32_t s = 0; s < nshooters; s++) known |= shooters[s] == body && shooter_w[s] == sw;
        if (!known && nshooters < 64) {
            shooter_w[nshooters] = sw;
            shooters[nshooters++] = body;
        {
            uint8_t wt = 0xFF;
            const uint32_t w = g_ppl_enemy_shot_w[shot_seen % 16];
            if (w >= 0x80000000 && w < 0x84000000) safe_read(&wt, w, 1);
            logf("[ppl] new shooter %08x at %.1f %.1f %.1f (rounds by others so far %u): weapon %08x type %u, %u pellets, %s routine", body, pos[0], pos[1], pos[2], sh_n, w, wt,
                 (unsigned)g_ppl_enemy_shot_pel[shot_seen % 16], g_ppl_enemy_shot_path[shot_seen % 16] ? "bullet" : "shot");
        }
        }
        if (logged_shots++ < 60)
            logf("[ppl] enemy round: shooter %08x at %.1f %.1f %.1f", body, pos[0], pos[1], pos[2]);
    }
}

// This frame's world lights in view space, the 3 that matter most here (brightness x reach^2 / distance^2).
struct ViewLight { float pos[3], reach, col[3], wpos[3]; bool steady, spec_only, spark; float wvis = 1.0f; }; // steady: a lamp or a lasting glow; wvis: its wall gate (seen from around the eye, 0-1)
// A reflect-only light's glint seen from far (lights 4-44, ppl_upload). Its glint is its reflection, where the surface
// mirrors the light toward the eye: from 30 m away that point lies ~20 m from a ceiling lamp, past its 4-10 m reach,
// so a lamp showed nothing until the player stood within its reach (owner: "each PPL Lamps lighting only render very
// very close, we should be able to seem them far"). As the eye moves from 1x to 2x its reach away (far_t 0 -> 1) the
// glint's reach grows to BLACK_PPL_GLINT_FAR_REACH (3) x, its lobe sharpens from GLINT_EXP to BLACK_PPL_GLINT_FAR_EXP
// (48: the lamp's reflection, not a lit area - the whole broad glint over 3x washed the docks' walls out white) and its
// brightness goes x BLACK_PPL_GLINT_FAR_GAIN (1.3; was 2: "too intense"). Near it: as before. The shader reads the sharpness from the colour's
// .w (no new work in its light loops: a longer glint line there made the docks 37 % speed); lights 1-3 (pplC .w is
// the shadow switch) and the lamp's light on characters, its shadows and the water keep the light's own reach.
// owner: "i think we need to reduce the lamps light cone by half, they cover too much terrain, probably cause some weird
// shadow results": the steady reflect-only lamps' reach (cone lamps, bulbs, lamp halos - not fires) x BLACK_PPL_LAMP_REACH
// (0.667; first 0.5, then "make the lamps 1/3 bigger"): their glints, their light on characters and the bumps, their level shadows and rays all follow it
static float lamp_reach_k() { static const float k = std::fmax(env_f("BLACK_PPL_LAMP_REACH", 0.667f), 0.05f); return k; }
static float glint_far(int i)
{
    static const float v[4] = {env_f("BLACK_PPL_GLINT_EXP", 16.0f), std::fmax(env_f("BLACK_PPL_GLINT_FAR_REACH", 3.0f), 1.0f),
                               env_f("BLACK_PPL_GLINT_FAR_EXP", 48.0f), env_f("BLACK_PPL_GLINT_FAR_GAIN", 1.3f)};
    return v[i];
}
static float far_t(const ViewLight &v)
{
    const float d = sqrtf(v.pos[0] * v.pos[0] + v.pos[1] * v.pos[1] + v.pos[2] * v.pos[2]);
    const float t = (d - v.reach) / std::fmax(v.reach, 0.5f);
    // owner: "glint and light also seems to leaks through the level geometry without a pass": only the 10 nearest
    // lights are wall-tested per surface, so a far lamp's long glint went through walls into the next room. The long
    // glint only for a light seen from around the eye (its wall gate); one behind a wall keeps its own reach.
    return (t <= 0.0f ? 0.0f : t >= 1.0f ? 1.0f : t) * v.wvis;
}
// spec_only: owner "more like some light can reflect on some surface" - lamps and lamp halos light nothing around
// them but show as reflections on glossy surfaces (sent with a negative reach; the shader drops the diffuse term)
int g_vl_n;

int g_ls_kind[2]; // the wall-tested lights last frame: steady, transient (lamp_cubes_pick)
int g_world_slots = 3; // the world slots this frame (frame_world_lights: with the clustered pass only transient lights, 0-3)
ViewLight g_vl[kVl]; // owner: "can we increase the limits of the glint and make it much futher draw distance": 32 (was 12)

// owner: "Drop sealed lights": lights whose wall-test cube shows them inside an object (lamp_cubes_pick) - no glint
float g_sealed[64][3];
int g_sealed_n;
bool is_sealed(const float w[3])
{
    for (int i = 0; i < g_sealed_n && i < 64; i++) {
        const float dx = w[0] - g_sealed[i][0], dy = w[1] - g_sealed[i][1], dz = w[2] - g_sealed[i][2];
        if (dx * dx + dy * dy + dz * dz < 0.25f) return true;
    }
    return false;
} // owner: "can we just increase the slot limits" - 5 (3 on bump-mapped surfaces); "Go for SM3": 12

// ---- Wall check (v7): a world light behind a wall should not light the player's side ----
// The game's own line test FUN_001DAFF0 (thiscall: ECX = end vec4*, EAX = start vec4*; stack: world (*0x2D45D4),
// mask, entity to ignore, flag, out* (+0x20 = hit fraction, 2.0 = untouched); mask 0x21 = the game's own LOS /
// bullet tests; coop.cpp uses it for enemy sight). Each live world light casts 5 rays toward the camera and
// points around it (1.2 m left / right, 1 m up, 2 m ahead at chest height); the light is scaled by the share that
// gets through, smoothed. One light is re-tested per frame (round robin), so ~5 rays a frame. BLACK_PPL_WALLS=0 = off.
}  // namespace

uint32_t g_ppl_rc_fn, g_ppl_rc_end, g_ppl_rc_start, g_ppl_rc_world, g_ppl_rc_ign, g_ppl_rc_out, g_ppl_rc_esp;

__declspec(naked) void ppl_thunk_raycast()
{
    __asm {
        pushad
        mov dword ptr [g_ppl_rc_esp], esp
        push dword ptr [g_ppl_rc_out]
        push 1                              // flag (as coop.cpp)
        push dword ptr [g_ppl_rc_ign]
        push 0x21                           // mask: the game's LOS / bullet tests
        push dword ptr [g_ppl_rc_world]
        mov ecx, dword ptr [g_ppl_rc_end]
        mov eax, dword ptr [g_ppl_rc_start]
        call dword ptr [g_ppl_rc_fn]
        mov esp, dword ptr [g_ppl_rc_esp]
        popad
        ret
    }
}

namespace {

// true = something blocks the segment a -> b
// the fraction of a -> b before the first hit (2.0 = nothing hit)
float line_fraction(const float a[3], const float b[3], uint32_t world, uint32_t ignore)
{
    __declspec(align(16)) static float s[4], e[4], res[16];
    s[0] = a[0], s[1] = a[1], s[2] = a[2], s[3] = 1.0f;
    e[0] = b[0], e[1] = b[1], e[2] = b[2], e[3] = 1.0f;
    memset(res, 0, sizeof res);
    res[8] = 2.0f;
    ((int32_t *)res)[12] = -1;
    g_ppl_rc_fn = xbe_va(0x001DAFF0);
    g_ppl_rc_world = world;
    g_ppl_rc_ign = ignore;
    g_ppl_rc_start = (uint32_t)(uintptr_t)s;
    g_ppl_rc_end = (uint32_t)(uintptr_t)e;
    g_ppl_rc_out = (uint32_t)(uintptr_t)res;
    __try {
        ppl_thunk_raycast();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 2.0f;
    }
    return res[8];
}

// true = something blocks the segment a - b. The game's collision is one-sided (a wall stops a ray from its room
// side only: a test blast 1.5 m behind a wall found from the camera came back 80 % visible), so both directions are
// tested; a hit within the last 3 % of the way (the target's own surroundings) does not count.
bool line_blocked(const float a[3], const float b[3], uint32_t world, uint32_t ignore)
{
    float f = line_fraction(a, b, world, ignore);
    if (f >= 0.0f && f < 0.97f) return true;
    f = line_fraction(b, a, world, ignore);
    return f >= 0.03f && f < 1.0f;
}

// Share of rays from the light (moved 0.4 m toward the camera, out of the floor or wall it sits on) to the camera
// and the points around it that get through. 1 = in plain view.
float light_visibility(const float pos[3])
{
    uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
    if (world < 0x80000000 || world >= 0x84000000) return 1.0f;
    uint32_t player = world + 0x30;
    const float *eye = g_vp_eye, *fwd = g_vp_fwd;
    // right = forward x up (y up), flattened
    float rx = fwd[2], rz = -fwd[0], rl = sqrtf(rx * rx + rz * rz);
    if (rl > 1e-4f) rx /= rl, rz /= rl;
    float targets[5][3] = {
        {eye[0], eye[1], eye[2]},
        {eye[0] + rx * 1.2f, eye[1], eye[2] + rz * 1.2f},
        {eye[0] - rx * 1.2f, eye[1], eye[2] - rz * 1.2f},
        {eye[0], eye[1] + 1.0f, eye[2]},
        {eye[0] + fwd[0] * 2.0f, eye[1] - 0.5f, eye[2] + fwd[2] * 2.0f},
    };
    int through = 0;
    for (auto &t : targets) {
        float d[3] = {t[0] - pos[0], t[1] - pos[1], t[2] - pos[2]};
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len < 0.5f) { through++; continue; }
        float k = 0.4f / len, a[3] = {pos[0] + d[0] * k, pos[1] + d[1] * k, pos[2] + d[2] * k};
        if (!line_blocked(a, t, world, player)) through++;
    }
    return through / 5.0f;
}

// Visibility per position, cached ~12 frames (the camera moves): gunfire from one shooter and an explosion's
// whole life reuse one test. At most 3 tests (15 rays) a frame; a light not tested yet stays dark for that frame.
struct VisEntry { float pos[3]; float vis; uint32_t frame; };
VisEntry g_vis[128]; // (was 24: the lamps' checks pushed the other lights' results out)
uint32_t g_vis_rw, g_vis_tests, g_vis_blocked;

float vis_for(const float pos[3], uint32_t f, int &budget)
{
    for (auto &v : g_vis) {
        float dx = v.pos[0] - pos[0], dy = v.pos[1] - pos[1], dz = v.pos[2] - pos[2];
        if (v.frame && f - v.frame <= 12 && dx * dx + dy * dy + dz * dz < 1.0f) return v.vis;
    }
    if (budget <= 0) return -1.0f;
    budget--;
    VisEntry &v = g_vis[g_vis_rw++ % 128];
    memcpy(v.pos, pos, 12);
    v.vis = light_visibility(pos);
    v.frame = f;
    g_vis_tests++;
    if (v.vis < 0.5f) g_vis_blocked++;
    if (g_vis_tests <= 150)
        logf("[ppl] wall check at %.1f %.1f %.1f (camera %.1f %.1f %.1f): %.0f %% of the rays get through", pos[0], pos[1], pos[2], g_vp_eye[0],
             g_vp_eye[1], g_vp_eye[2], v.vis * 100.0f);
    return v.vis;
}

// The sprite's own vertex program run on the CPU for its position (glow sprites are small local quads that their
// program places with per-sprite constants, so the vertices alone say nothing): the NV2A MAC / ILU ops as in
// nv2a_vsh.cpp's translation, r12 = oPos. Returns the WORLD position: the program's screen position -> clip (the
// host viewport, as the translated shaders do) -> view (1/P00, 1/P11, w) -> world (the frame's rows, transposed).
// Owner: "frame drops ... the games speed slow down as well". The perf recording (mission 4, MED): ppl_glow_capture
// -> vs_world_pos was ~18 % of the frame, most of it vsh_decode run again for every instruction of every sprite
// vertex. Each program is now decoded once (kept per program, its words checked once a frame in case a freed
// shader's memory is reused by another).
struct DecodedVsh {
    const uint32_t *prog = nullptr;
    uint32_t insts = 0, checked = ~0u;
    std::vector<uint32_t> words;
    std::vector<VshInst> ins;
};
static const DecodedVsh *vsh_decoded(const VertexShader *vs)
{
    static DecodedVsh cache[32];
    static int next;
    const uint32_t f = g_frame_count.load();
    const uint32_t n = vs->program_insts < 136 ? vs->program_insts : 136;
    for (DecodedVsh &d : cache) {
        if (d.prog != vs->program || d.insts != n) continue;
        if (d.checked != f) {
            if (memcmp(d.words.data(), vs->program, (size_t)n * 16) != 0) break; // reused memory: decode again below
            d.checked = f;
        }
        return &d;
    }
    DecodedVsh *d = nullptr;
    for (DecodedVsh &x : cache)
        if (x.prog == vs->program && x.insts == n) d = &x;
    if (!d) d = &cache[next], next = (next + 1) % 32;
    d->prog = vs->program, d->insts = n, d->checked = f;
    d->words.assign(vs->program, vs->program + (size_t)n * 4);
    d->ins.resize(n);
    for (uint32_t i = 0; i < n; i++) vsh_decode(vs->program + i * 4, d->ins[i]);
    return d;
}

bool vs_world_pos(const VertexShader *vs, const float (*vin)[4], float world[3])
{
    if (!vs || !vs->program || !g_vp_ok) return false;
    const DecodedVsh *dec = vsh_decoded(vs);
    const float (*c)[4] = g_st.vs_constants;
    float r[13][4] = {};
    r[12][3] = 1.0f;
    int a0 = 0;
    auto fetch = [&](const VshInst &in, const VshSrc &s, float o[4]) {
        static const float zero[4] = {0, 0, 0, 0};
        const float *b = zero;
        if (s.mux == MUX_R) b = r[s.reg <= 12 ? s.reg : 0];
        else if (s.mux == MUX_V) b = vin[in.v & 15];
        else if (s.mux == MUX_C) {
            int k = (int)in.cnst + (in.a0x ? a0 : 0);
            b = c[k < 0 ? 0 : k > 191 ? 191 : k];
        }
        for (int i = 0; i < 4; i++) o[i] = s.neg ? -b[s.swz[i]] : b[s.swz[i]];
    };
    for (uint32_t i = 0; i < dec->insts; i++) {
        const VshInst &in = dec->ins[i];
        if (in.mac == MAC_NOP && in.ilu == ILU_NOP) {
            if (in.final) break;
            continue;
        }
        float A[4], B[4], C[4], M[4] = {}, L[4] = {};
        fetch(in, in.a, A), fetch(in, in.b, B), fetch(in, in.c, C);
        switch (in.mac) {
        case MAC_MOV: case MAC_ARL: memcpy(M, A, 16); break;
        case MAC_MUL: for (int k = 0; k < 4; k++) M[k] = A[k] * B[k]; break;
        case MAC_ADD: for (int k = 0; k < 4; k++) M[k] = A[k] + C[k]; break;
        case MAC_MAD: for (int k = 0; k < 4; k++) M[k] = A[k] * B[k] + C[k]; break;
        case MAC_DP3: M[0] = M[1] = M[2] = M[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2]; break;
        case MAC_DPH: M[0] = M[1] = M[2] = M[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + B[3]; break;
        case MAC_DP4: M[0] = M[1] = M[2] = M[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + A[3] * B[3]; break;
        case MAC_DST: M[0] = 1, M[1] = A[1] * B[1], M[2] = A[2], M[3] = B[3]; break;
        case MAC_MIN: for (int k = 0; k < 4; k++) M[k] = A[k] < B[k] ? A[k] : B[k]; break;
        case MAC_MAX: for (int k = 0; k < 4; k++) M[k] = A[k] > B[k] ? A[k] : B[k]; break;
        case MAC_SLT: for (int k = 0; k < 4; k++) M[k] = A[k] < B[k] ? 1.0f : 0.0f; break;
        case MAC_SGE: for (int k = 0; k < 4; k++) M[k] = A[k] >= B[k] ? 1.0f : 0.0f; break;
        default: break;
        }
        float x = C[0];
        switch (in.ilu) {
        case ILU_MOV: memcpy(L, C, 16); break;
        case ILU_RCP: L[0] = L[1] = L[2] = L[3] = x != 0 ? 1.0f / x : 3.0e38f; break;
        case ILU_RCC: {
            float v = fabsf(x) > 1e-30f ? 1.0f / fabsf(x) : 1.884467e19f;
            v = v < 5.42101e-20f ? 5.42101e-20f : v > 1.884467e19f ? 1.884467e19f : v;
            L[0] = L[1] = L[2] = L[3] = x < 0 ? -v : v;
            break;
        }
        case ILU_RSQ: L[0] = L[1] = L[2] = L[3] = fabsf(x) > 0 ? 1.0f / sqrtf(fabsf(x)) : 3.0e38f; break;
        case ILU_EXP: L[0] = exp2f(floorf(x)), L[1] = x - floorf(x), L[2] = exp2f(x), L[3] = 1; break;
        case ILU_LOG: {
            float ax = fabsf(x) > 0 ? fabsf(x) : 1e-30f, e = floorf(log2f(ax));
            L[0] = e, L[1] = ax / exp2f(e), L[2] = log2f(ax), L[3] = 1;
            break;
        }
        case ILU_LIT: L[0] = 1, L[1] = x > 0 ? x : 0, L[2] = (x > 0 && C[1] > 0) ? powf(C[1], C[3]) : 0, L[3] = 1; break;
        default: break;
        }
        auto put = [&](float *dst, uint8_t mask, const float *v) {
            for (int k = 0; k < 4; k++)
                if (mask & (8 >> k)) dst[k] = v[k];
        };
        if (in.mac == MAC_ARL) a0 = (int)floorf(M[0] + 0.001f);
        else if (in.mac != MAC_NOP && in.out_mac_mask) put(r[in.out_r <= 12 ? in.out_r : 0], in.out_mac_mask, M);
        if (in.ilu != ILU_NOP && in.out_ilu_mask) put(r[in.mac != MAC_NOP ? 1 : (in.out_r <= 12 ? in.out_r : 0)], in.out_ilu_mask, L);
        if (in.out_o_mask && in.out_orb && in.out_address == 0) { // oPos
            bool from_ilu = in.out_mux != 0;
            if ((from_ilu && in.ilu != ILU_NOP) || (!from_ilu && in.mac != MAC_NOP && in.mac != MAC_ARL))
                put(r[12], in.out_o_mask, from_ilu ? L : M);
        }
        if (in.final) break;
    }
    // screen -> clip (as the translated vertex shaders: (oPos - vpOffset) / vpScale * w; w 0 -> 1)
    float vs_[4], vo[4];
    host_viewport_transform(vs_, vo);
    float w = r[12][3];
    // w exactly 1 (or 0 / unwritten): a screen-space draw - the game's lens-flare / glare sprites around bright lights.
    // Taken as world sprites they sat at exactly 1 m in front of the eye: the owner's "phantom muzzle flash" (a big
    // orange light on the wall, a spark flash whenever anyone fired anywhere). Not a world position.
    if (w == 1.0f || w == 0.0f || !(fabsf(w) < 3.0e38f)) return false;
    if (!(fabsf(vs_[0]) > 1e-12f && fabsf(vs_[1]) > 1e-12f)) return false;
    float cx = (r[12][0] - vo[0]) / vs_[0] * w, cy = (r[12][1] - vo[1]) / vs_[1] * w;
    float view[3] = {cx * g_inv_p00, cy * g_inv_p11, w};
    // view -> world: world = R^T (view - t), R rows = the frame's rows scaled (as ppl_upload_vs)
    const float s[3] = {g_inv_p00, g_inv_p11, 1.0f};
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = view[k] - g_vp_rows[k][3] * s[k];
    for (int i = 0; i < 3; i++) world[i] = g_vp_rows[0][i] * s[0] * d[0] + g_vp_rows[1][i] * s[1] * d[1] + g_vp_rows[2][i] * s[2] * d[2];
    return std::isfinite(world[0]) && std::isfinite(world[1]) && std::isfinite(world[2]);
}

// The average colour of a sprite's texture (its smallest mip level; DXT blocks by their two end colours), cached per
// host texture: tells fire (bright, warm) from smoke (grey), and gives glows their real colour.
bool texture_average(float out[3])
{
    Resource *r = g_st.textures[0];
    // why a sprite texture has no colour (mission 0: 80D6F400, alpha, drawn every frame - the fire?), once each
    auto why = [&](const char *what, int code) {
        static std::unordered_map<const void *, int> seen;
        if (seen.size() < 64 && seen.emplace((const void *)r, 1).second)
            logf("[ppl] sprite texture %p: no colour - %s (%d)", (const void *)r, what, code);
        return false;
    };
    if (!r) return false;
    if (resource_type(r) != RTYPE_TEXTURE) return why("resource type", (int)resource_type(r));
    IDirect3DBaseTexture9 *bt = host_texture(r, g_st.palettes[0]);
    if (!bt) return why("no host texture", 0);
    if (bt->GetType() != D3DRTYPE_TEXTURE) return why("host type", (int)bt->GetType());
    static std::unordered_map<IDirect3DBaseTexture9 *, std::array<float, 4>> cache;
    auto it = cache.find(bt);
    if (it == cache.end()) {
        std::array<float, 4> avg = {0, 0, 0, 0}; // [3] = 1 when known
        auto *t = (IDirect3DTexture9 *)bt;
        DWORD lv = t->GetLevelCount();
        D3DSURFACE_DESC dsc;
        D3DLOCKED_RECT lr;
        if (lv && SUCCEEDED(t->GetLevelDesc(lv - 1, &dsc)) && SUCCEEDED(t->LockRect(lv - 1, &lr, nullptr, D3DLOCK_READONLY))) {
            double s[3] = {0, 0, 0};
            uint32_t n = 0;
            auto c565 = [&](uint16_t c, double k) {
                s[0] += ((c >> 11) & 31) / 31.0 * k, s[1] += ((c >> 5) & 63) / 63.0 * k, s[2] += (c & 31) / 31.0 * k;
            };
            if (dsc.Format == D3DFMT_DXT1 || dsc.Format == D3DFMT_DXT3 || dsc.Format == D3DFMT_DXT5) {
                uint32_t bw = (dsc.Width + 3) / 4, bh = (dsc.Height + 3) / 4, bs = dsc.Format == D3DFMT_DXT1 ? 8 : 16;
                for (uint32_t y = 0; y < bh && y < 64; y++)
                    for (uint32_t x = 0; x < bw && x < 64; x++) {
                        const uint8_t *b = (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch + (size_t)x * bs + (bs - 8);
                        uint16_t c0, c1;
                        memcpy(&c0, b, 2), memcpy(&c1, b + 2, 2);
                        c565(c0, 0.5), c565(c1, 0.5);
                        n++;
                    }
            } else if (dsc.Format == D3DFMT_A8R8G8B8 || dsc.Format == D3DFMT_X8R8G8B8) {
                for (uint32_t y = 0; y < dsc.Height && y < 64; y++)
                    for (uint32_t x = 0; x < dsc.Width && x < 64; x++) {
                        uint32_t p;
                        memcpy(&p, (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch + x * 4, 4);
                        s[0] += ((p >> 16) & 255) / 255.0, s[1] += ((p >> 8) & 255) / 255.0, s[2] += (p & 255) / 255.0;
                        n++;
                    }
            } else if (dsc.Format == D3DFMT_R5G6B5 || dsc.Format == D3DFMT_A4R4G4B4 || dsc.Format == D3DFMT_A1R5G5B5 ||
                       dsc.Format == D3DFMT_X1R5G5B5 || dsc.Format == D3DFMT_X4R4G4B4) {
                // 16-bit textures (owner: "every fire sprite" - a sprite texture in a format not read here had no
                // colour, and an unknown colour turned a plain-alpha sprite down)
                for (uint32_t y = 0; y < dsc.Height && y < 64; y++)
                    for (uint32_t x = 0; x < dsc.Width && x < 64; x++) {
                        uint16_t p;
                        memcpy(&p, (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch + x * 2, 2);
                        if (dsc.Format == D3DFMT_R5G6B5) c565(p, 1.0);
                        else if (dsc.Format == D3DFMT_A4R4G4B4 || dsc.Format == D3DFMT_X4R4G4B4)
                            s[0] += ((p >> 8) & 15) / 15.0, s[1] += ((p >> 4) & 15) / 15.0, s[2] += (p & 15) / 15.0;
                        else s[0] += ((p >> 10) & 31) / 31.0, s[1] += ((p >> 5) & 31) / 31.0, s[2] += (p & 31) / 31.0;
                        n++;
                    }
            }
            t->UnlockRect(lv - 1);
            if (n) avg = {(float)(s[0] / n), (float)(s[1] / n), (float)(s[2] / n), 1.0f};
            else {
                static int logged;
                if (logged++ < 30) logf("[ppl] sprite texture %p: no colour read (format %u, %ux%u)", (void *)bt, (unsigned)dsc.Format, dsc.Width, dsc.Height);
            }
        } else {
            static int logged;
            if (logged++ < 30) logf("[ppl] sprite texture %p: cannot be read (lock failed)", (void *)bt);
        }
        if (cache.size() > 4096) cache.clear();
        it = cache.emplace(bt, avg).first;
    }
    if (it->second[3] == 0.0f) return false;
    memcpy(out, it->second.data(), 12);
    return true;
}

float g_sprite_tint[3] = {1, 1, 1}; // the current sprite draw's texture colour (ppl_glow_capture / _immediate)
// Owner: "the fires are particles effects that obviously use fire textures". The current particle draw uses a fire
// texture: its average is a deep orange (red bright, green well below it, blue low) - not the whiter / yellower
// spark and muzzle textures. A glow drawn with one is a fire at once (no wait, never a spark burst).
bool g_sprite_fire;
// the orange (fire / spark texture) particles of the last two frames, for telling a fire emitter by what rises above it
float g_fq[2][1024][3];
int g_fq_n[2];
uint32_t g_fq_frame[2];
// the particle textures seen drawn (the game's texture handle) and whether each is a fire texture (orange, as
// g_sprite_fire): a flame emitter's particle systems are told apart by their texture (update_emitters)
struct TexFire { uint32_t tex; bool fire; };
TexFire g_tex_fire[64];
int g_tex_fire_n;
void tex_fire_note(uint32_t tex, bool fire)
{
    for (int i = 0; i < g_tex_fire_n; i++)
        if (g_tex_fire[i].tex == tex) { g_tex_fire[i].fire = fire; return; }
    if (g_tex_fire_n < 64) g_tex_fire[g_tex_fire_n++] = {tex, fire};
}
int tex_fire_known(uint32_t tex) // 1 fire, 0 not fire, -1 never drawn
{
    for (int i = 0; i < g_tex_fire_n; i++)
        if (g_tex_fire[i].tex == tex) return g_tex_fire[i].fire ? 1 : 0;
    return -1;
}
// BLACK_PPL_FLDUMP: every particle quad of the last two frames: middle, texture, colour (vertex x texture), alpha
struct PartQuad { float p[3], c[3], a; uint32_t tex; };
PartQuad g_pq[2][2048];
int g_pq_n[2];
uint32_t g_pq_frame[2];
void part_quad_note(const float *p, const float *c, float a)
{
    const uint32_t f = g_frame_count.load();
    const int b = f & 1;
    if (g_pq_frame[b] != f) g_pq_frame[b] = f, g_pq_n[b] = 0;
    if (g_pq_n[b] >= 2048) return;
    PartQuad &q = g_pq[b][g_pq_n[b]++];
    memcpy(q.p, p, 12), memcpy(q.c, c, 12), q.a = a, q.tex = (uint32_t)(uintptr_t)g_st.textures[0];
}
void fire_quad_note(const float *p)
{
    const uint32_t f = g_frame_count.load();
    const int b = f & 1;
    if (g_fq_frame[b] != f) g_fq_frame[b] = f, g_fq_n[b] = 0;
    if (g_fq_n[b] < 1024) memcpy(g_fq[b][g_fq_n[b]++], p, 12);
}

// ---- The game's own glows as lights (v12): lamp halos, fires, embers ----
// BLACK fakes its light sources with additive sprites (the census: v0 FLOAT3/4 + v3 colour + UVs, no normals,
// blend SRCALPHA or ONE onto ONE, depth write off). Each such draw in world space is caught as it is drawn: its
// vertices' centre, size and colour. Within a frame, sprites closer than 1.5 m merge into one glow (a lamp halo is
// one or two sprites; a fire is a cluster of particles). Glows are tracked across frames by position: a steady
// sprite gives a steady light, a fire's particles change every frame and so the light flickers by itself. They join
// the world lights (wall check, the strongest gets the shadow cube). BLACK_PPL_GLOWS=0 = off.
struct GlowAcc { float sum[3], col[3], w, lo[3], hi[3]; bool by_cam, firetex; }; // by_cam: within 3 m of the camera (flash only)
// owner: "Find the bulb meshes": mission 5's lamp bulbs are flare quads, every lamp's in ONE additive batch (texture
// 81F42A80, 1008 vertices over 20 m); the capture read 256 vertices of a draw, 96 clusters a frame and kept 32 glows -
// which flares got in changed with the view, so they kept restarting and never became steady. Now 4096 / 512 / 256.
constexpr int kGlowAcc = 512, kGlows = 256, kGlowVerts = 4096;
GlowAcc g_gacc[kGlowAcc];
int g_gacc_n;
uint32_t g_gacc_frame;

struct Glow { float pos[3], col[3], level, reach, vis, lastw, flick, gate, basey; uint32_t seen, born, flash_f, shot_f, kept; bool used, sparky, follow, on, fire, firetex;
              uint32_t first, lit, kept_n, effect_f; bool effect; }; // first: made; lit / kept_n: frames it gave a light / was held out of view; effect_f: the last frame an effect was at it (effect: ever) // kept: last frame held while out of view
uint32_t g_spark_stat[2];
uint32_t g_steady_fading, g_steady_cut; // light-frames spent fading out of a slot; lights that lost one at once (no room)
// owner: "the light still come on and off ... it make the shadows flickers because it constantly switch between lights",
// "the light swap is very distracting and immersion breaking" (docks route: the lamp and the shadowed light changed 35
// times in ~70 s, each at once): both now hold on until another is 2.5x / 3x stronger, then fade out over kSwapFrames
// before the new one fades in; lights in and out of slots fade over the same time (was 8 frames)
constexpr float kSwapStep = 1.0f / 24.0f;
int g_lamp_cur = -1;     // the lamp this frame (lamp_pick), -1: none
float g_lamp_fade;       // its share, 0-1
int g_lamp_old = -1;     // the lamp it took over from, fading out meanwhile (lamp_old_pick), -1: none
float g_lamp2_fade;      // its share, 0-1 (g_lamp_fade + g_lamp2_fade = 1 during a change)
float g_sh_fade = 1.0f;  // slot 1's shadow, 0-1
uint32_t g_lamp_changes, g_shadow_changes;
double g_lamp_fade_sum, g_sh_fade_sum; uint32_t g_fade_frames; // (per-second log: their mean share) // the lamp (lamp_pick: characters' lamp light, its hard shadows) / slot 1's shadowed light: picked anew (per-second log)
uint32_t g_steady_swaps; // steady lights newly picked (per-second log) // spark flashes made, frames a spark flash held a light slot
// owner: "lets turn off the ppl on lamps and lamppost ... interior light ... turn them off too": lamps from light
// cones are off (BLACK_PPL_LAMPS=1 brings them back), and a lasting glow lights only when it flickers (a fire: its
// particle sum changes each frame; a lamp halo sprite does not)
bool lamps_on() { static const bool on = getenv("BLACK_PPL_LAMPS") && getenv("BLACK_PPL_LAMPS")[0] == '1'; return on; }
// owner: "the effect still doesnt works on the some glow and light rays": the cones (lamps, the windows' light rays)
// were off because their glints slid / jumped with the camera - the world-space bug fixed in v13l. Now glints only
// (reflections, no added light) by default; BLACK_PPL_LAMPS=0 off, =1 full light as before.
// owner: "change of strategy, make every light go to a glow source ... take the light for every lamp off": the cone
// / ray lamps give nothing now (BLACK_PPL_LAMPS=2: their glints, =1: full light, for tests); the glints come from the
// glow sprites only, in their colour
bool lamp_glints() { static const bool on = getenv("BLACK_PPL_LAMPS") && (getenv("BLACK_PPL_LAMPS")[0] == '2' || getenv("BLACK_PPL_LAMPS")[0] == '1'); return on; }
constexpr float kFireFlicker = 0.004f;
Glow g_glow[kGlows];
uint32_t g_glow_stat[3]; // sprites caught, glows made, glows alive

// ---- Lamps from the game's light cones (v12) ----
// The dock lamps and the windows' sun shafts are drawn as additive, untextured cone meshes with normals and vertex
// colour (v0 v2 v3 v9, blend ONE onto ONE, depth write off); the lamps' own glow is baked into the level. Each cone
// mesh is split into its cones (vertices within 4 m of a cone's centre) and a lamp is placed at each cone's top
// (the light hangs where the beam starts), coloured by the cone's vertex colour. A mesh is analysed once (cached
// by its data); its lamps stay while it is drawn and fade 60 s after it stops (off screen for long, or a new level).
bool near_blast(const float p[3], double ms, float r); // below (the game's explosions of the last ms within r; this is inside the file's anonymous namespace)
struct Lamp { float pos[3], col[3], level, reach, vis, gate, hue[3]; uint32_t seen, born; bool used, on, tex, hued; }; // hue: from its bulb's glow // tex: from a textured ray (its texture's colour)
// owner: "Find the bulb meshes" (v13r): a lamp's bulb is a small opaque mesh with no texture and no normals, lit by
// nothing - it shows its own vertex colour (mission 5's ceiling lamp: 192 vertices at the top of its cone, the orange
// disc). Each one is a glint source at its centre in that colour, once drawn in place for 2 s.
struct Bulb { float pos[3], col[3], level, vis, gate, p0[3], aim[3], out; bool lens; /* made by lens_batch */ uint32_t seen, born, retry; uint64_t model; uint32_t tex; bool used, on, col_read, fixture, aimed; uint8_t tries; }; // fixture: a self-lit tube light (v14v) // retry: next reading not before; p0: its first vertex when found // aim: a floodlight's beam direction (v14w)
// where a bulb's glint goes: owner "have the glint spawn 2m below the bulb origin", then "1m below instead of 2m"; a
// floodlight (a head at a beam's lamp end, v14w): 2 m out along its beam, where its light falls (1 m below a head on
// the floor is under the floor)
// owner: "the light for the flood light are ahead of the floodlight" - it stood 2 m out along the beam; now just clear of the case
constexpr float kLampOut = 0.45f;
static void bulb_light_pos(const Bulb &B, float lp[3])
{
    if (B.aimed) for (int k = 0; k < 3; k++) lp[k] = B.pos[k] + B.aim[k] * (B.out > 0.0f ? B.out : kLampOut); // (out: less before a wall)
    else lp[0] = B.pos[0], lp[1] = B.pos[1] - (B.out > 0.0f ? B.out : 1.0f), lp[2] = B.pos[2]; // (out: a lamp close over the floor)
}
// lamps do not move: a mesh model whose "bulb" moved (a squadmate's weapon / gear and its light cone, mission 5's
// corridor) is never a bulb again, anywhere
std::unordered_set<uint64_t> g_moving_models;
// ... nor any mesh with its texture: the squadmates' heads (texture 8206AD80, 40 / 106 / 183-vertex detail levels,
// drawn with the level's own 17-instruction program, 1.6 m over the floor near the corridor lamp's cone)
std::unordered_set<uint32_t> g_moving_tex;
struct P0 { float p[3], s[3]; uint32_t f, moves; bool pin, has_s; }; // s: where this draw was first read // pin: read with an exact (pinned) camera
std::unordered_map<uint64_t, P0> g_bulb_p0; // each draw's first vertex, last frame seen: a moving object shifts a little frame after frame // col_read: its colour from the screen
// owner: "it change colors because it despawn and respawn with another choice of colors": copies of one lamp model read
// differently (angle, distance, fog: 0.36 0.20 0.11 ... 0.89 0.85 0.70) and a glint was white until its bulb was read.
// Now one colour per MODEL: the average hue of up to 6 readings of its copies, used by every copy; no glint before.
struct ModelCol { float acc[3]; int n; };
std::unordered_map<uint64_t, ModelCol> g_bulb_model;
constexpr int kBulbs = 1024; // (was 256; when full the farthest from the camera makes room)
// owner: "still not glint in the corridor": a lamp head confirmed at a cone top is remembered (its model, its first
// vertex): seen again later it is a lamp whether or not its cone top is still in the list (full after a long fight)
struct LampSpot { float p[3]; uint64_t model; };
LampSpot g_spot[2048];
uint32_t g_spot_n;
static bool near_spot(const float p[3], uint64_t model)
{
    for (uint32_t i = 0; i < g_spot_n && i < 2048; i++) {
        const LampSpot &q = g_spot[i];
        const float dx = q.p[0] - p[0], dy = q.p[1] - p[1], dz = q.p[2] - p[2];
        if (q.model == model && dx * dx + dy * dy + dz * dz < 0.0625f) return true;
    }
    return false;
}
constexpr int kRecheck = -0x7FFFFFFF; // a cached draw to look at again (its bulb was evicted, or no room then)
Bulb g_bulb[kBulbs];
// Lens batches (owner: "these floodlight can be lamps", mission 7): every floodlight's lens of a level part is a white quad in
// ONE untextured, unlit mesh (20 of them, 89 m across: "too big for a bulb"), and its beam (the additive mesh) starts at that
// quad's own corners. The beams' bright and faded ends are kept; a batch is split into its connected pieces, and a piece whose
// corners start a beam is a floodlight, aimed the way it faces. One the game stops drawing (shot) is out at once.
std::vector<std::array<float, 3>> g_beam_bright, g_beam_faded;
std::unordered_set<uint64_t> g_beam_seen;
int g_beam_gen;
struct Lens { float c[3], aim[3], col[3]; uint16_t v; bool aimed, flat; int bulb; };
struct LensBatch { bool batch, lone; int gen; uint32_t looked; std::vector<Lens> lens; };
std::unordered_map<uint64_t, LensBatch> g_lens;
struct DrawTris { uint32_t prim, count, base; const uint16_t *idx; } g_tris; // the draw's triangles (ppl_draw_tris), for the next capture only
template <class F> void each_tri(const DrawTris &t, uint32_t n, F fn) // a, b, c in the order that keeps the facing; degenerate ones left out
{
    if (!t.idx) return;
    auto at = [&](uint32_t i) { return (uint32_t)t.idx[i] - t.base; };
    auto put = [&](uint32_t a, uint32_t b, uint32_t c) { if (a != b && b != c && a != c && a < n && b < n && c < n) fn(a, b, c); };
    if (t.prim == 5) for (uint32_t i = 0; i + 2 < t.count; i += 3) put(at(i), at(i + 1), at(i + 2));
    else if (t.prim == 6) for (uint32_t i = 0; i + 2 < t.count; i++) (i & 1) ? put(at(i + 1), at(i), at(i + 2)) : put(at(i), at(i + 1), at(i + 2));
    else if (t.prim == 7) for (uint32_t i = 1; i + 1 < t.count; i++) put(at(0), at(i), at(i + 1));
    else if (t.prim == 8) for (uint32_t i = 0; i + 3 < t.count; i += 4) put(at(i), at(i + 1), at(i + 2)), put(at(i), at(i + 2), at(i + 3));
}
std::unordered_map<uint64_t, int> g_bulb_of; // a draw (its data + where it stands) -> its bulb, or -1: not one
// owner: "theres is more bulb variants in the game we need to find them, we can also use the same technique for lamps
// inteads of using cones": the cones mark where a lamp's light starts - their tops are kept (no light from them) and a
// small mesh at one is that lamp's bulb / head, whatever its texture or lighting
constexpr int kApex = 4096; // (was 512: mission 5 filled it - the corridor lamps' cones came later and were never kept)
float g_apex[kApex][3];
// v14w: a beam's direction at its lamp end (a floodlight: its light goes out along the beam); 0 0 0 for a plain cone top
float g_apex_dir[kApex][3];
int g_apex_n, g_apex_gen; // gen: +1 for every top kept (the list stays the same size once full)
// the beam direction of the cone top a point is at (near_apex's rule); false: none, or a plain top
static bool apex_dir_at(const float p[3], float dir[3])
{
    for (int i = 0; i < g_apex_n; i++) {
        float dx = g_apex[i][0] - p[0], dy = g_apex[i][1] - p[1], dz = g_apex[i][2] - p[2];
        if (dx * dx + dz * dz < 2.25f && dy > -0.5f && dy < 1.0f && (g_apex_dir[i][0] != 0.0f || g_apex_dir[i][1] != 0.0f || g_apex_dir[i][2] != 0.0f)) {
            memcpy(dir, g_apex_dir[i], 12);
            return true;
        }
    }
    return false;
}
constexpr float kBeamWide = 1.2f; // a beam lamp's bright end is a lens / shade under this (m); wider: a window's sun shaft
static bool near_apex(const float p[3])
{
    for (int i = 0; i < g_apex_n; i++) {
        float dx = g_apex[i][0] - p[0], dy = g_apex[i][1] - p[1], dz = g_apex[i][2] - p[2];
        // the head sits at its cone's top or just under it (dy = top - point: -0.5 .. 1 m); +-2 m took props 1.2 m above a
        // corridor floor under ceiling cones (mission 5)
        if (dx * dx + dz * dz < 2.25f && dy > -0.5f && dy < 1.0f) return true;
    }
    return false;
}
constexpr int kLamps = 512; // (was 256: mission 5 filled it)
Lamp g_lamp[kLamps]; // census: the docks and the forest both filled 32 (later cones were dropped); the textured rays filled 128 (mission 0)
uint32_t g_lamp_stat[3]; // cone meshes analysed, lamps made, of them textured "rays"
std::unordered_map<uint64_t, std::vector<int>> g_cone_lamps;

// ---- The lamp map (v12d) ----
// Owner: "the new lights seems to not render at a distance". Only 3 world lights fit the pixel shader (its
// constants are full), so far lamps lost their slot. Every lamp and lasting glow is also painted on the CPU into a
// ground-plane texture around the camera (256 x 256 texels of 2 m: 512 m), colour plus the lights' mean height;
// each lit pixel reads it at its world position (no constants needed; flat shading, no shadow). A lamp in a slot
// takes its share out of the map as it fades in there, and puts it back when it leaves the slot.
constexpr int kMap = 256;
constexpr float kCell = 2.0f;
uint32_t g_map_px[kMap * kMap];
float g_map_o[3];           // the map's world x, z corner, the camera height it was made for
uint32_t g_map_frame;       // the frame it was made (0: none)
uint32_t g_map_sent = ~0u;  // the frame on the texture
IDirect3DTexture9 *g_map_tex;
bool g_map_failed;
uint32_t g_map_lights;

// a cone top kept (a lamp's light starts there: bulb_capture takes the small mesh at it); dir: its beam's direction, or null
static void keep_apex(const float ap[3], const float *dir, uint32_t n)
{
    // (v13w skipped cones within 3 m of the camera - each cone mesh is analysed once, so a lamp walked under before
    // it was seen from further lost its top for good: the owner's corridor. Moving gear is caught by its bulbs
    // moving; the table makes room for itself.)
    for (int q = 0; q < g_apex_n; q++) {
        float dx = g_apex[q][0] - ap[0], dy = g_apex[q][1] - ap[1], dz = g_apex[q][2] - ap[2];
        if (dx * dx + dy * dy + dz * dz < 1.0f) {
            if (dir) memcpy(g_apex_dir[q], dir, 12); // known: a beam's lamp end keeps its direction
            return;
        }
    }
    if (g_apex_n >= kApex) { // full: the cone top farthest from the camera makes room
        int far_i = 0;
        float far_d = -1.0f;
        for (int q = 0; q < g_apex_n; q++) {
            const float d = (g_apex[q][0] - g_vp_eye[0]) * (g_apex[q][0] - g_vp_eye[0]) + (g_apex[q][2] - g_vp_eye[2]) * (g_apex[q][2] - g_vp_eye[2]);
            if (d > far_d) far_d = d, far_i = q;
        }
        --g_apex_n;
        memcpy(g_apex[far_i], g_apex[g_apex_n], 12), memcpy(g_apex_dir[far_i], g_apex_dir[g_apex_n], 12);
    }
    if (dir) memcpy(g_apex_dir[g_apex_n], dir, 12);
    else memset(g_apex_dir[g_apex_n], 0, 12);
    memcpy(g_apex[g_apex_n++], ap, 12);
    g_apex_gen++;
    static const bool tr = getenv("BLACK_PPL_TRACE") && getenv("BLACK_PPL_TRACE")[0] == '1';
    static uint32_t al;
    if (tr && al++ < 200) {
        if (dir) logf("[trace] cone top #%d at %.1f %.1f %.1f (a beam's lamp end, aimed %.2f %.2f %.2f; mesh of %u vertices)", g_apex_n, ap[0], ap[1], ap[2], dir[0], dir[1], dir[2], n);
        else logf("[trace] cone top #%d at %.1f %.1f %.1f (cone of %u vertices)", g_apex_n, ap[0], ap[1], ap[2], n);
    }
}

void cone_capture(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, int pe, int ce, const float *tint = nullptr)
{
    // only once this frame's world space is known (the cones are drawn in the level's first frames, before it is)
    if (n < 6 || !g_vp_ok || g_frame_count.load() - g_vp_frame > 1) return;
    uint32_t f = g_frame_count.load();
    // the key: the vertex count and a few positions (static level data: the same every frame)
    uint64_t key = n;
    for (uint32_t v = 0; v < n; v += (n / 7 + 1)) {
        uint32_t b[3];
        memcpy(b, conv + (size_t)v * sf + pe * 4, 12);
        key = key * 1000003ull ^ b[0] ^ ((uint64_t)b[1] << 21) ^ ((uint64_t)b[2] << 42);
    }
    {   // owner: "there are cone ray that still doesnt do glint" (mission 5, a ceiling lamp): a lamp MODEL placed many
        // times has the same vertex data each time - only its first copy got a lamp. The key takes where this copy
        // stands in the world too (its first vertex, 0.5 m steps).
        float vin0[16][4] = {}, w0[3];
        for (int r = 0; r < 16; r++) vin0[r][3] = 1.0f;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin0[vs->elements[i].reg & 15], conv + i * 4, 16);
        if (!tint && vs_world_pos(vs, vin0, w0)) // (untextured lamp models only: the textured ray batches are in world space, and their first vertex changes with the view)
            // 4 m steps (0.5 m flipped as the camera moved - far positions come from the view with some error - and
            // the same meshes were analysed ~900 times a second: 172008 in a 4-minute session)
            for (int k = 0; k < 3; k++) key = key * 1000003ull ^ (uint64_t)(int64_t)floorf(w0[k] * 0.25f);
    }
    auto it = g_cone_lamps.find(key);
    if (it != g_cone_lamps.end())
        for (int i : it->second)
            if (!g_lamp[i].used) { g_cone_lamps.erase(it), it = g_cone_lamps.end(); break; } // dropped meanwhile: again
    if (it != g_cone_lamps.end()) {
        for (int i : it->second) {
            if (f - g_lamp[i].seen > 30) g_lamp[i].born = f; // drawn again after a gap: it starts over
            g_lamp[i].seen = f;
        }
        return;
    }
    if (g_vp_pin != f) return; // (places read before this frame's camera is known: metres off after a jump of the view - again next frame)
    // the textured rays come in batches that change with the view: at most 2 new ones analysed a frame
    if (tint) {
        static uint32_t tf, tn;
        if (tf != f) tf = f, tn = 0;
        if (++tn > 2) return;
    }
    if (g_cone_lamps.size() > 4096) g_cone_lamps.clear(); // (was 256: the ray batches filled it and it was analysed again and again)
    struct Cl { float sum[3], col[3], top, low; uint32_t n; float apex[3]; uint32_t an; };
    static Cl cl[32];
    int ncl = 0;
    static float wp[4096][3], cc[4096][3]; // (was 2048: mission 7's beam mesh has 2315)
    uint32_t m = 0;
    float vin[16][4] = {}; // set up once per draw (as in ppl_glow_capture)
    for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
    for (uint32_t v = 0; v < n && m < 4096; v++) {
        const float *src = conv + (size_t)v * sf;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        if (!vs_world_pos(vs, vin, wp[m])) continue;
        if (tint) for (int k = 0; k < 3; k++) cc[m][k] = tint[k]; // a textured ray: its texture's colour
        else if (ce >= 0) for (int k = 0; k < 3; k++) cc[m][k] = src[ce * 4 + k] * src[ce * 4 + 3];
        else cc[m][0] = cc[m][1] = cc[m][2] = 1.0f;
        m++;
    }
    if (!tint && ce >= 0 && m >= 12 && g_beam_seen.insert(key).second) { // the beams' ends (lens_batch)
        if (g_beam_seen.size() > 4096) g_beam_seen.clear();
        if (g_beam_bright.size() > 20000) g_beam_bright.clear();
        if (g_beam_faded.size() > 20000) g_beam_faded.clear();
        bool added = false;
        for (uint32_t v = 0; v < m; v++) {
            const float b = std::fmax(std::fmax(cc[v][0], cc[v][1]), cc[v][2]);
            if (b >= 0.6f) g_beam_bright.push_back({wp[v][0], wp[v][1], wp[v][2]}), added = true;
            else if (b < 0.15f) g_beam_faded.push_back({wp[v][0], wp[v][1], wp[v][2]});
        }
        if (added) g_beam_gen++;
    }
    // v14w (owner: "we can add the lightspot too"): a light cone fades away from its lamp - the lamp is at its brightest
    // vertices, not at its highest point. Mission 4's floodlights (a box on the floor or on crates, a green beam) come as
    // ONE additive mesh for every beam in view (1085 vertices: white at the lens, alpha 0.05 15 m out), drawn into a
    // 160 x 120 buffer and blended in after. Their beams point out and up, so their "tops" were the far, faded ends 4-8 m
    // up in mid-air (13 of them, the 32 clusters full) and no head ever stood at one. In a mesh with such a fade, the
    // bright vertices grouped (2 m) are the lamps, each aimed at its faded vertices. Beams that all point down (the
    // ceiling lamps' cones: their top IS the bright end) keep the rule below.
    if (!tint && ce >= 0 && m >= 12) {
        float bmax = 0.0f;
        for (uint32_t v = 0; v < m; v++) bmax = std::fmax(bmax, std::fmax(std::fmax(cc[v][0], cc[v][1]), cc[v][2]));
        uint32_t nb = 0, nd = 0;
        for (uint32_t v = 0; v < m; v++) {
            const float b = std::fmax(std::fmax(cc[v][0], cc[v][1]), cc[v][2]);
            if (b >= 0.6f * bmax) nb++;
            else if (b < 0.15f * bmax) nd++;
        }
        if (bmax >= 0.5f && nb >= 3 && nd * 5 >= m) {
            struct Hd { float sum[3], fsum[3], lo[3], hi[3]; uint32_t n, fn; };
            Hd hd[32];
            int nh = 0;
            for (uint32_t v = 0; v < m; v++) {
                if (std::fmax(std::fmax(cc[v][0], cc[v][1]), cc[v][2]) < 0.6f * bmax) continue;
                int best = -1;
                for (int i = 0; i < nh && best < 0; i++) {
                    const float dx = hd[i].sum[0] / hd[i].n - wp[v][0], dy = hd[i].sum[1] / hd[i].n - wp[v][1], dz = hd[i].sum[2] / hd[i].n - wp[v][2];
                    if (dx * dx + dy * dy + dz * dz < 4.0f) best = i;
                }
                if (best < 0) {
                    if (nh >= 32) continue;
                    best = nh++;
                    memset(&hd[best], 0, sizeof hd[best]);
                    for (int k = 0; k < 3; k++) hd[best].lo[k] = 1e30f, hd[best].hi[k] = -1e30f;
                }
                for (int k = 0; k < 3; k++) hd[best].sum[k] += wp[v][k], hd[best].lo[k] = std::fmin(hd[best].lo[k], wp[v][k]), hd[best].hi[k] = std::fmax(hd[best].hi[k], wp[v][k]);
                hd[best].n++;
            }
            for (uint32_t v = 0; v < m; v++) { // each faded vertex: the nearest lamp's beam (within 30 m)
                if (std::fmax(std::fmax(cc[v][0], cc[v][1]), cc[v][2]) >= 0.15f * bmax) continue;
                int best = -1;
                float bd = 900.0f;
                for (int i = 0; i < nh; i++) {
                    const float dx = hd[i].sum[0] / hd[i].n - wp[v][0], dy = hd[i].sum[1] / hd[i].n - wp[v][1], dz = hd[i].sum[2] / hd[i].n - wp[v][2];
                    const float d = dx * dx + dy * dy + dz * dz;
                    if (d < bd) bd = d, best = i;
                }
                if (best < 0) continue;
                for (int k = 0; k < 3; k++) hd[best].fsum[k] += wp[v][k];
                hd[best].fn++;
            }
            float hp[32][3], hdir[32][3];
            bool aimed[32] = {}, any_out = false;
            for (int i = 0; i < nh; i++) {
                for (int k = 0; k < 3; k++) hp[i][k] = hd[i].sum[k] / hd[i].n;
                if (hd[i].fn < 3) continue;
                float d[3], len = 0.0f;
                for (int k = 0; k < 3; k++) d[k] = hd[i].fsum[k] / hd[i].fn - hp[i][k], len += d[k] * d[k];
                len = sqrtf(len);
                if (len < 1.0f) continue;
                for (int k = 0; k < 3; k++) hdir[i][k] = d[k] / len;
                aimed[i] = true;
                if (hdir[i][1] > -0.7f) any_out = true;
            }
            if (any_out) {
                static uint32_t bl;
                int kept = 0, openings = 0;
                for (int i = 0; i < nh; i++) {
                    if (!aimed[i] || hd[i].n < 3) continue;
                    if (near_blast(hp[i], 2000.0, 10.0f)) continue; // (a blast's cone: as below)
                    // owner: "the glint from the windows are way too intense on ULTRA": mission 0's sun shafts through the
                    // windows are such beams too (meshes of 219 / 60 vertices, 7 "lamps" along the windows, aimed 0.84 -0.46
                    // 0.28) - the window frames at their bright ends became bulbs: 7 glints of 10 m over the room, a gold wash.
                    // A lamp's beam starts at a lens or a shade; a beam whose bright end is wider than kBeamWide is light
                    // through an opening, not a lamp
                    const float wide = std::fmax(std::fmax(hd[i].hi[0] - hd[i].lo[0], hd[i].hi[1] - hd[i].lo[1]), hd[i].hi[2] - hd[i].lo[2]);
                    if (wide > kBeamWide) {
                        openings++;
                        static uint32_t wl;
                        if (wl < 20) wl++, logf("[ppl] beam at %.1f %.1f %.1f starts %.1f m wide: light through an opening, not a lamp (mesh of %u)", hp[i][0], hp[i][1], hp[i][2], wide, n);
                        continue;
                    }
                    // a beam aimed down keeps the old rule's light (1 m under the head): no direction
                    keep_apex(hp[i], hdir[i][1] > -0.7f ? hdir[i] : nullptr, n);
                    kept++;
                    if (bl < 20) bl++, logf("[ppl] beam lamp at %.1f %.1f %.1f, aimed %.2f %.2f %.2f (%u bright / %u faded vertices, %.2f m wide; mesh of %u)", hp[i][0], hp[i][1], hp[i][2],
                                            hdir[i][0], hdir[i][1], hdir[i][2], hd[i].n, hd[i].fn, wide, n);
                }
                g_lamp_stat[0]++;
                if (kept || openings) g_cone_lamps[key] = {}; // analysed once (no cone lamps from beams: lamps light through their heads' bulbs)
                return;
            }
        }
    }
    for (uint32_t v = 0; v < m; v++) {
        int best = -1;
        for (int i = 0; i < ncl; i++) {
            float dx = cl[i].sum[0] / cl[i].n - wp[v][0], dy = cl[i].sum[1] / cl[i].n - wp[v][1], dz = cl[i].sum[2] / cl[i].n - wp[v][2];
            if (dx * dx + dy * dy + dz * dz < 16.0f) { best = i; break; }
        }
        if (best < 0) {
            if (ncl >= 32) continue;
            best = ncl++;
            memset(&cl[best], 0, sizeof cl[best]);
            cl[best].top = -1e30f;
            cl[best].low = 1e30f;
        }
        Cl &c = cl[best];
        for (int k = 0; k < 3; k++) c.sum[k] += wp[v][k], c.col[k] += cc[v][k];
        c.n++;
        if (wp[v][1] > c.top) c.top = wp[v][1];
        if (wp[v][1] < c.low) c.low = wp[v][1];
    }
    for (uint32_t v = 0; v < m; v++) // each cone's top: the vertices within 0.3 m of its highest point
        for (int i = 0; i < ncl; i++) {
            Cl &c = cl[i];
            float dx = c.sum[0] / c.n - wp[v][0], dz = c.sum[2] / c.n - wp[v][2];
            if (dx * dx + dz * dz < 16.0f && wp[v][1] > c.top - 0.3f) {
                for (int k = 0; k < 3; k++) c.apex[k] += wp[v][k];
                c.an++;
                break;
            }
        }
    {
        static int dl;
        if (dl++ < 30) { // diagnostics: what a cone mesh gave
            char b[400];
            const uint32_t *crs = render_state(); // where the rays' colour comes from: combiner constants, texture factor
            logf("[ppl] cone mesh state: ps %u tfactor %08X psconst0 %08X %08X psconst1 %08X %08X fog %08X blend %u/%u c0 %.2f %.2f %.2f %.2f c1 %.2f %.2f %.2f %.2f",
                 g_st.pixel_shader != 0, crs[XRS_TEXTUREFACTOR], crs[XRS_PSCONSTANT0_0], crs[XRS_PSCONSTANT0_0 + 1], crs[XRS_PSCONSTANT1_0],
                 crs[XRS_PSCONSTANT1_0 + 1], crs[XRS_FOGCOLOR], crs[XRS_SRCBLEND], crs[XRS_DESTBLEND], g_st.ps_constants[0][0], g_st.ps_constants[0][1],
                 g_st.ps_constants[0][2], g_st.ps_constants[0][3], g_st.ps_constants[1][0], g_st.ps_constants[1][1], g_st.ps_constants[1][2],
                 g_st.ps_constants[1][3]);
            int w = snprintf(b, sizeof b, "[ppl] cone mesh: %u vertices, %u placed, %d cones", n, m, ncl);
            for (int i = 0; i < ncl && i < 6 && w < 340; i++)
                w += snprintf(b + w, sizeof b - w, " | n %u top-n %u at %.1f %.1f %.1f col %.2f %.2f %.2f", cl[i].n, cl[i].an, cl[i].sum[0] / cl[i].n,
                              cl[i].top, cl[i].sum[2] / cl[i].n, cl[i].col[0] / cl[i].n, cl[i].col[1] / cl[i].n, cl[i].col[2] / cl[i].n);
            logf("%s", b);
        }
    }
    std::vector<int> made;
    for (int i = 0; i < ncl; i++) {
        Cl &c = cl[i];
        if (c.n < 6 || !c.an) continue;
        // owner: "enemies spawn a orange light on some animation action": enemies fading in are drawn blended with a
        // camo texture, their rigid parts with the rays' layout - a textured "ray" under 1 m tall is not one
        if (tint && c.top - c.low < 1.0f) continue;
        if (!tint && c.n >= 12 && c.top - c.low >= 0.5f) { // an untextured cone (a real one: 12+ vertices, 0.5 m+ tall): its top marks a lamp (bulb_capture)
            float ap[3] = {c.apex[0] / c.an, c.apex[1] / c.an, c.apex[2] / c.an};
            // owner: "the grenade explosion flash is still taken as a lamp": a grenade's blast draws a cone-shaped mesh (172
            // vertices; the level's lamp cones are 574) - up to 5 "cone tops" 0.1-0.25 s after the explosion, 0-7 m above
            // it - and the debris / blast pieces beside them became bulbs (lamps) that stayed (mission 4 trace: bulbs 0-7.6 s
            // after, still lit). A cone that appears within 2 s and 10 m of one of the game's explosions is the blast.
            if (near_blast(ap, 2000.0, 10.0f)) {
                static uint32_t bl;
                if (bl++ < 20) logf("[ppl] cone at %.1f %.1f %.1f (%u vertices) is an explosion's: not a lamp's light cone", ap[0], ap[1], ap[2], n);
                continue;
            }
            keep_apex(ap, nullptr, n);
        }
        if (!lamp_glints()) continue; // the cones' own lights: off (v13r)
        // the light halfway down the cone, where its beam lands (floodlights stand 20 m above the ground: a light at
        // the top would not reach it), its reach from the cone's length
        float apex[3] = {c.apex[0] / c.an, c.apex[1] / c.an, c.apex[2] / c.an};
        float bottom[3] = {c.sum[0] / c.n, c.low, c.sum[2] / c.n};
        float len = sqrtf((apex[0] - bottom[0]) * (apex[0] - bottom[0]) + (apex[1] - bottom[1]) * (apex[1] - bottom[1]) +
                          (apex[2] - bottom[2]) * (apex[2] - bottom[2]));
        float p[3] = {(apex[0] + bottom[0]) * 0.5f, (apex[1] + bottom[1]) * 0.5f, (apex[2] + bottom[2]) * 0.5f};
        float reach = std::fmin(std::fmax(len * 0.9f, 6.0f), 25.0f);
        // owner playtest 6: the dock floodlights lit nothing - their cones are short beams that fade out in mid-air,
        // 15-20 m above the ground. Follow the cone's axis with the line test to the ground: the light goes 2.5 m
        // above where the beam lands, a 12 m pool.
        if (len > 0.5f) {
            uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
            float dir[3] = {(bottom[0] - apex[0]) / len, (bottom[1] - apex[1]) / len, (bottom[2] - apex[2]) / len};
            float far_pt[3] = {apex[0] + dir[0] * 60.0f, apex[1] + dir[1] * 60.0f, apex[2] + dir[2] * 60.0f};
            float fr = (world >= 0x80000000 && world < 0x84000000) ? line_fraction(apex, far_pt, world, world + 0x30) : 2.0f;
            if (fr > 0.0f && fr < 1.0f) {
                float hit = 60.0f * fr, back = hit > 3.5f ? 2.5f : hit * 0.5f;
                for (int k = 0; k < 3; k++) p[k] = apex[k] + dir[k] * (hit - back);
                reach = 12.0f;
            }
        }
        float col[3] = {c.col[0] / c.n, c.col[1] / c.n, c.col[2] / c.n};
        float bright = std::fmax(std::fmax(col[0], col[1]), col[2]);
        if (bright < 0.02f) continue;
        int slot = -1;
        for (int k = 0; k < kLamps && slot < 0; k++) { // the same lamp again (another mesh / LOD): reuse it
            if (!g_lamp[k].used) continue;
            float dx = g_lamp[k].pos[0] - p[0], dy = g_lamp[k].pos[1] - p[1], dz = g_lamp[k].pos[2] - p[2];
            if (dx * dx + dy * dy + dz * dz < 6.25f) slot = k; // within 2.5 m: the same lamp
        }
        for (int k = 0; k < kLamps && slot < 0; k++)
            if (!g_lamp[k].used) slot = k;
        if (slot < 0) break;
        Lamp &L = g_lamp[slot];
        const bool was_used = L.used;
        if (!L.used) g_lamp_stat[1]++;
        static const bool trn = getenv("BLACK_PPL_TRACE") && getenv("BLACK_PPL_TRACE")[0] == '1';
        if (trn && !was_used) {
            static uint32_t nl;
            if (nl++ < 600)
                logf("[trace] new lamp #%d at %.1f %.1f %.1f from %s, %u vertices, %.1f m tall, mesh %u vertices, tex %08X", slot, p[0], p[1], p[2],
                     tint ? "a textured ray" : "a cone", c.n, c.top - c.low, n, (uint32_t)(uintptr_t)g_st.textures[0]);
        }
        if (!L.used) L.vis = -1.0f, L.on = false, L.gate = 0.0f, L.born = f, L.hued = false;
        L.used = true;
        L.tex = tint != nullptr;
        // an existing lamp found again keeps its place (moved by a new analysis, the slot picker took it for a new
        // light and faded it in again: flicker)
        if (!was_used) memcpy(L.pos, p, 12);
        for (int k = 0; k < 3; k++) L.col[k] = col[k] / bright;
        float level = std::fmin(std::fmax(bright * 2.0f, 0.35f), 1.0f);
        if (L.seen == f && level < L.level) { made.push_back(slot); continue; } // keep the stronger of two pieces
        L.level = level;
        L.reach = reach;
        L.seen = f;
        made.push_back(slot);
        static int logged;
        if (logged++ < 40)
            logf("[ppl] lamp at %.1f %.1f %.1f from a %s (%u vertices; colour %.2f %.2f %.2f)", p[0], p[1], p[2], tint ? "textured light ray" : "light cone", c.n,
                 col[0], col[1], col[2]);
    }
    g_lamp_stat[0]++;
    if (tint) g_lamp_stat[2]++;
    {   // owner: "does the light that come from the bullet sparks count as cones?" - what the textured "rays" are once
        // the level runs (the counter climbs 2 a frame in a fight)
        static uint32_t tl;
        if (tint && g_frame_count.load() > 3600 && tl < 40 && m) {
            tl++;
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (uint32_t v = 0; v < m; v++)
                for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], wp[v][k]), hi[k] = std::fmax(hi[k], wp[v][k]);
            const float ex = (lo[0] + hi[0]) * 0.5f - g_vp_eye[0], ez = (lo[2] + hi[2]) * 0.5f - g_vp_eye[2];
            logf("[ppl] ray mesh f %u: tex %08X %u vertices, %d clusters, box %.1f x %.1f x %.1f m at %.1f %.1f %.1f (%.1f m from the eye), colour %.2f %.2f %.2f, player rounds %u",
                 g_frame_count.load(), (uint32_t)(uintptr_t)g_st.textures[0], n, ncl, hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], (lo[0] + hi[0]) * 0.5f,
                 (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f, sqrtf(ex * ex + ez * ez), tint[0], tint[1], tint[2], (unsigned)g_ppl_player_shots);
        }
    }
    if (m) g_cone_lamps[key] = made; // nothing placed (no world position): try again next time
}

} // namespace

bool texture_content_key(Resource *r, uint32_t out[3]); // texture.cpp: its content key, width, height

// pos / col: float4 per vertex at the given strides (in floats); col may be null (white)
namespace { bool near_blast(const float p[3], double ms, float r); } // below

static void glow_add(const float *pos, uint32_t pos_stride, const float *col, uint32_t col_stride, uint32_t n);

void ppl_glow_sprites(const float *pos, uint32_t pos_stride, const float *col, uint32_t col_stride, uint32_t n)
{
    if (!ppl_med()) return; // LIGHTING LOW: no glows / spark flashes (the 0.9.0 lighting)
    // every quad drawn with a fire texture, before any filter (owner: "disable the glint if it doesnt emit anymore
    // flame texture"): dark or large flame sprites count too. Not the first-person gun's.
    if (g_sprite_fire && !g_fov_viewmodel && n >= 4 && n <= 4096) {
        const uint32_t per = (n >= 8 && n % 4 == 0) ? 4 : n;
        for (uint32_t q = 0; q + per <= n; q += per) {
            float mid[3] = {0, 0, 0};
            for (uint32_t v = q; v < q + per; v++)
                for (int k = 0; k < 3; k++) mid[k] += pos[(size_t)v * pos_stride + k] / per;
            fire_quad_note(mid);
        }
    }
    static const bool pq_on = getenv("BLACK_PPL_FLDUMP") && getenv("BLACK_PPL_FLDUMP")[0] == '1';
    if (pq_on) { // BLACK_PPL_FLDUMP: every quad as drawn, before any filter (blend in the alpha slot's sign: < 0 = not blended)
        const uint32_t *rs0 = render_state();
        const bool blended = rs0[XRS_ALPHABLENDENABLE] && !rs0[XRS_ZWRITEENABLE];
        const uint32_t per = (n >= 8 && n % 4 == 0) ? 4 : n;
        for (uint32_t q = 0; q + per <= n; q += per) {
            float mid[3] = {0, 0, 0}, c[3] = {0, 0, 0}, a = 0;
            for (uint32_t v = q; v < q + per; v++) {
                const float *pp = pos + (size_t)v * pos_stride;
                for (int k = 0; k < 3; k++) mid[k] += pp[k] / per;
                if (col) {
                    const float *cc = col + (size_t)v * col_stride;
                    for (int k = 0; k < 3; k++) c[k] += cc[k] / per;
                    a += cc[3] / per;
                } else c[0] = c[1] = c[2] = a = 1.0f;
            }
            for (int k = 0; k < 3; k++) c[k] *= g_sprite_tint[k];
            part_quad_note(mid, c, blended ? a : -a - 0.001f);
        }
        static uint32_t last_s, slines;
        const uint32_t f = g_frame_count.load();
        if (f - last_s >= 60 && slines < 400 && g_sprite_fire && n >= 4) { // one sample a second: where fire quads are drawn
            last_s = f, slines++;
            const float *p0 = pos;
            logf("[fld] fire quads %08X: %u verts, first at %.1f %.1f %.1f, camera %.1f %.1f %.1f, blend %u/%u zw %u",
                 (uint32_t)(uintptr_t)g_st.textures[0], n, p0[0], p0[1], p0[2], g_vp_eye[0], g_vp_eye[1], g_vp_eye[2],
                 rs0[XRS_SRCBLEND], rs0[XRS_DESTBLEND], rs0[XRS_ZWRITEENABLE]);
        }
    }
    static const bool off = getenv("BLACK_PPL_GLOWS") && getenv("BLACK_PPL_GLOWS")[0] == '0';
    if (off || !ppl_level() || n < 1 || n > 4096 || g_fov_viewmodel) return;
    const uint32_t *rs = render_state();
    if (!rs[XRS_ALPHABLENDENABLE] || rs[XRS_ZWRITEENABLE]) return; // blended onto the scene only
    bool additive = rs[XRS_DESTBLEND] == 1 && (rs[XRS_SRCBLEND] == 0x302 || rs[XRS_SRCBLEND] == 1);
    bool alpha = rs[XRS_SRCBLEND] == 0x302 && rs[XRS_DESTBLEND] == 0x303;
    if (!additive && !alpha) return;
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 2) return; // positions come in world space (vs_world_pos)
    uint32_t f = g_frame_count.load();
    if (f != g_gacc_frame) { g_gacc_frame = f; g_gacc_n = 0; }
    // owner: "find the point of origin of every flame emitters". One draw holds up to 64 particles (quads) over 2-3 m,
    // from several emitters, sparks and flames mixed (mission 0 log): taken as one cluster its middle jumped every
    // frame and no fire ever lasted. Each quad now joins the cluster within 1.5 m on its own, so each emitter
    // becomes a cluster of its own, with its lowest particle at the emitter.
    if (n >= 8 && n % 4 == 0) {
        for (uint32_t q = 0; q + 4 <= n; q += 4) glow_add(pos + (size_t)q * pos_stride, pos_stride, col ? col + (size_t)q * col_stride : nullptr, col_stride, 4);
        return;
    }
    glow_add(pos, pos_stride, col, col_stride, n);
}

static void glow_add(const float *pos, uint32_t pos_stride, const float *col, uint32_t col_stride, uint32_t n)
{
    const uint32_t *rs = render_state();
    float c[3] = {0, 0, 0}, lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, a = 0;
    for (uint32_t v = 0; v < n; v++) {
        const float *p = pos + (size_t)v * pos_stride;
        for (int k = 0; k < 3; k++) {
            if (p[k] < lo[k]) lo[k] = p[k];
            if (p[k] > hi[k]) hi[k] = p[k];
        }
        if (col) {
            const float *q = col + (size_t)v * col_stride;
            c[0] += q[0], c[1] += q[1], c[2] += q[2], a += q[3];
        }
    }
    if (col) c[0] /= n, c[1] /= n, c[2] /= n, a /= n;
    else c[0] = c[1] = c[2] = a = 1.0f;
    for (int k = 0; k < 3; k++) c[k] *= g_sprite_tint[k]; // the texture's colour (fire orange, spark white)
    float size = std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]);
    if (!(size > 0.01f && size < 12.0f)) return; // a degenerate or a whole-screen effect
    float w = (c[0] + c[1] + c[2]) / 3.0f * (a > 0 ? a : 1.0f) * std::fmin(size, 3.0f);
    if (w < 0.01f) return;
    float mid[3] = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
    // (fire quads: noted in ppl_glow_sprites, before the filters)
    // effects that follow the player (the forest's fireflies, dust around the camera) are not light sources: a glow
    // within 3 m of the camera would light the scene as if the player carried a lamp. They were dropped; now they are
    // kept as "near" (owner: "every single bullet sparks should produce light" - close impacts were lost): a near
    // glow can flash after a shot but never lights steadily
    float ndx = mid[0] - g_vp_eye[0], ndy = mid[1] - g_vp_eye[1], ndz = mid[2] - g_vp_eye[2];
    const bool by_cam = ndx * ndx + ndy * ndy + ndz * ndz < 9.0f;
    // within 1.6 m of the eye: the player's own gun, not a glow at all. Owner playtest (solo, nobody firing at the
    // player): spark flashes ~1 m in front of the camera at level 0.8-2.6 - muzzle-flash sprites at the player's gun
    // without a shot (an old bug); enemies firing elsewhere made every frame count as "just after a shot"
    {   // BLACK_PPL_BLASTLOG=1: the particle draws within 12 m of an explosion for 10 s after it (every 6th frame) -
        // what a car's fire looks like to us (owner: "find the point of origin of every flame emitters")
        static const bool on = getenv("BLACK_PPL_BLASTLOG") && getenv("BLACK_PPL_BLASTLOG")[0] == '1';
        static uint32_t lines;
        const uint32_t fr = g_frame_count.load();
        if (on && lines < 1500 && fr % 6 == 0 && near_blast(mid, 10000.0, 12.0f)) {
            lines++;
            logf("[ppl] blast-area sprite f %u: mid %.1f %.1f %.1f lo-y %.1f hi-y %.1f size %.2f n %u w %.2f col %.2f %.2f %.2f a %.2f tex %p blend %x/%x",
                 fr, mid[0], mid[1], mid[2], lo[1], hi[1], size, n, w, c[0], c[1], c[2], a, (const void *)g_st.textures[0],
                 rs[XRS_SRCBLEND], rs[XRS_DESTBLEND]);
        }
    }
    if (by_cam) { // BLACK_PPL_NEARLOG=1: every sprite draw within 3 m of the eye (the phantom muzzle flash hunt)
        static const bool on = getenv("BLACK_PPL_NEARLOG") && getenv("BLACK_PPL_NEARLOG")[0] == '1';
        static uint32_t lines;
        if (on && lines < 1500) {
            lines++;
            float v[3] = {0, 0, 0};
            world_to_view(mid, v);
            uint32_t fr = g_frame_count.load();
            logf("[ppl] near sprite f %u: view %+.2f %+.2f %+.2f (%.2f m) size %.2f n %u w %.2f col %.2f %.2f %.2f a %.2f | vs %p tex %p blend %x/%x "
                 "| player shot %d frames ago (rounds %u), any shot %d frames ago",
                 fr, v[0], v[1], v[2], sqrtf(ndx * ndx + ndy * ndy + ndz * ndz), size, n, w, c[0], c[1], c[2], a, (const void *)g_glow_vs,
                 (const void *)g_st.textures[0], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND], (int)(fr - g_ppl_player_shot_frame),
                 (unsigned)g_ppl_player_shots, (int)(fr - g_ppl_last_shot_frame));
        }
    }
    if (ndx * ndx + ndy * ndy + ndz * ndz < 2.56f) return;
    g_glow_stat[0]++;
    const uint32_t f = g_frame_count.load();
    (void)f;
    for (int i = 0; i < g_gacc_n; i++) { // into the cluster within 1.5 m
        GlowAcc &g = g_gacc[i];
        float cx = g.sum[0] / g.w - mid[0], cy = g.sum[1] / g.w - mid[1], cz = g.sum[2] / g.w - mid[2];
        if (cx * cx + cy * cy + cz * cz < 2.25f) {
            for (int k = 0; k < 3; k++) {
                g.sum[k] += mid[k] * w, g.col[k] += c[k] * w;
                g.lo[k] = std::fmin(g.lo[k], lo[k]), g.hi[k] = std::fmax(g.hi[k], hi[k]);
            }
            g.w += w;
            g.by_cam = g.by_cam || by_cam;
            g.firetex = g.firetex || g_sprite_fire;
            return;
        }
    }
    if (g_gacc_n < kGlowAcc) {
        GlowAcc &g = g_gacc[g_gacc_n++];
        for (int k = 0; k < 3; k++) g.sum[k] = mid[k] * w, g.col[k] = c[k] * w, g.lo[k] = lo[k], g.hi[k] = hi[k];
        g.w = w;
        g.by_cam = by_cam;
        g.firetex = g_sprite_fire;
    }
}

// a sprite draw: each vertex through its program (vs_world_pos), at most 256
static bool glow_draw_ok(const VertexShader *vs)
{
    const uint32_t *rs = render_state();
    if (!(ppl_level() && vs && vs->program && !g_fov_viewmodel && rs[XRS_ALPHABLENDENABLE] && !rs[XRS_ZWRITEENABLE])) return false;
    return (rs[XRS_DESTBLEND] == 1 && (rs[XRS_SRCBLEND] == 0x302 || rs[XRS_SRCBLEND] == 1)) ||
           (rs[XRS_SRCBLEND] == 0x302 && rs[XRS_DESTBLEND] == 0x303);
}

// The sprite's texture colour into g_sprite_tint; for plain alpha sprites only fire passes (bright and warm: not
// grey smoke or dust). Owner playtest 6: the burning crane gave no light - its fire is drawn with transparency.
static bool glow_sprite_tint()
{
    float t[3];
    bool known = texture_average(t);
    // orange: green 35-80 % of red, blue under 45 % (mission 0: 81F2B100 0.89 0.63 0.37 = fire; 80D71500 0.83 0.12 0.02
    // = too red, not fire)
    g_sprite_fire = known && t[0] > 0.35f && t[1] > 0.35f * t[0] && t[1] < 0.8f * t[0] && t[2] < 0.45f * t[0];
    if (known) tex_fire_note((uint32_t)(uintptr_t)g_st.textures[0], g_sprite_fire);
    {   // census every 10 s: the particle textures, their colour, blend, and how often drawn just after a shot
        static std::unordered_map<const void *, std::array<float, 7>> cen; // draws, r, g, b, alpha draws, after-shot draws, fire
        static uint32_t last, lines;
        auto &e = cen[(const void *)g_st.textures[0]];
        const uint32_t fr = g_frame_count.load();
        e[0] += 1;
        if (known) e[1] = t[0], e[2] = t[1], e[3] = t[2];
        if (render_state()[XRS_DESTBLEND] == 0x303) e[4] += 1;
        if (fr - g_ppl_last_shot_frame <= 4) e[5] += 1;
        e[6] = g_sprite_fire ? 1.0f : 0.0f;
        if (fr - last >= 600 && lines < 60) {
            last = fr, lines++;
            char b[1200];
            int w = snprintf(b, sizeof b, "[ppl] particle textures (draws, colour, alpha %%, after a shot %%):");
            for (auto &kv : cen)
                if (w < 1100)
                    w += snprintf(b + w, sizeof b - w, " | %p: %.0f, %.2f %.2f %.2f, %.0f%%, %.0f%%%s", kv.first, kv.second[0], kv.second[1],
                                  kv.second[2], kv.second[3], 100 * kv.second[4] / kv.second[0], 100 * kv.second[5] / kv.second[0],
                                  kv.second[6] > 0 ? " FIRE" : "");
            logf("%s", b);
            cen.clear();
        }
    }
    const uint32_t *rs = render_state();
    bool alpha = rs[XRS_DESTBLEND] == 0x303;
    if (alpha && !(known && t[0] > 0.45f && t[0] > t[2] + 0.2f && t[0] >= t[1] * 0.9f)) {
        // diagnostics: plain-alpha sprite textures turned down (smoke, dust - or a fire the test misses), every 10 s
        static std::unordered_map<const void *, std::array<float, 4>> rej;
        static uint32_t last, lines;
        auto &e = rej[(const void *)g_st.textures[0]];
        e[0] += 1;
        if (known) e[1] = t[0], e[2] = t[1], e[3] = t[2];
        uint32_t f = g_frame_count.load();
        if (f - last >= 600 && lines < 40) {
            last = f, lines++;
            char b[700];
            int w = snprintf(b, sizeof b, "[ppl] alpha sprites turned down (texture: draws, colour):");
            for (auto &kv : rej)
                if (w < 640) w += snprintf(b + w, sizeof b - w, " | %p: %.0f, %.2f %.2f %.2f", kv.first, kv.second[0], kv.second[1], kv.second[2], kv.second[3]);
            logf("%s", b);
            rej.clear();
        }
        return false;
    }
    if (known) {
        float m = std::fmax(std::fmax(t[0], t[1]), std::fmax(t[2], 0.05f));
        for (int k = 0; k < 3; k++) g_sprite_tint[k] = t[k] / m;
    } else g_sprite_tint[0] = g_sprite_tint[1] = g_sprite_tint[2] = 1.0f;
    return true;
}

static void spot_log(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, bool immediate);

void ppl_glow_immediate(const VertexShader *vs, const float *verts, uint32_t n)
{
    if (!ppl_med()) return;
    spot_log(vs, verts, 64, n, true);
    if (!glow_draw_ok(vs) || (vs_input_mask(vs) & 4)) return; // normals: a surface, not a glow
    g_glow_vs = vs;
    if (!glow_sprite_tint()) return; // (the texture test first: no vertex program for smoke and dust)
    static float wpos[kGlowVerts][4], col[kGlowVerts][4];
    uint32_t m = 0;
    bool has_col = (vs_input_mask(vs) & 8) != 0;
    for (uint32_t v = 0; v < n && m < (uint32_t)kGlowVerts; v++) {
        const float (*vin)[4] = (const float (*)[4])(verts + (size_t)v * 64);
        if (!vs_world_pos(vs, vin, wpos[m])) continue;
        memcpy(col[m], vin[3], 16);
        m++;
    }
    if (m) ppl_glow_sprites(&wpos[0][0], 4, has_col ? &col[0][0] : nullptr, 4, m);
}

// BLACK_PPL_SPOT=x,y,z: every programmable draw with a vertex within 6 m of that point, whatever its blend / depth
// state (owner: environment fires with no glint - not caught by the glow capture: how are they drawn?)
static void spot_log(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, bool immediate = false)
{
    static float spot[3];
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BLACK_PPL_SPOT");
        on = !v ? 0 : !strcmp(v, "cam") ? 2 : sscanf_s(v, "%f,%f,%f", &spot[0], &spot[1], &spot[2]) == 3 ? 1 : 0; // (was v && (..): a bool, "cam" became 1)
    }
    if (on == 2) memcpy(spot, g_vp_eye, 12); // BLACK_PPL_SPOT=cam: around the player (stand by a fire)
    if (!on) return;
    {   // why draws are not logged, once a second (the ghost run at the fire logged nothing after 72 s)
        static uint32_t calls, novs, novp, lastf;
        calls++;
        if (!vs || !vs->program) novs++;
        if (!g_vp_ok) novp++;
        const uint32_t fr = g_frame_count.load();
        if (fr - lastf >= 60) {
            logf("[ppl] spot: %u draws seen, %u without a program, %u without the view; camera %.1f %.1f %.1f", calls, novs, novp, spot[0], spot[1], spot[2]);
            lastf = fr, calls = novs = novp = 0;
        }
    }
    if (!vs || !vs->program || !conv || !g_vp_ok) return;
    static const float from_s = env_f("BLACK_PPL_SPOT_FROM", 0.0f); // start logging this many seconds in
    if (g_frame_count.load() < (uint32_t)(from_s * 60.0f)) return;
    static uint32_t lines;
    if (lines >= 4000) return;
    const uint32_t f = g_frame_count.load();
    static const bool every = getenv("BLACK_PPL_SPOT_ALL") != nullptr; // every frame: the level's still pieces are converted once only
    if (!every && f % 15) return; // a frame every quarter second
    // the distance from the spot to the box around the draw's vertices (a big mesh's corners can all be far)
    float w[4], lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, at[3] = {0, 0, 0};
    uint32_t got = 0;
    for (uint32_t v = 0; v < n && v < 128; v++) {
        float vin[16][4] = {};
        if (immediate) memcpy(vin, conv + (size_t)v * 64, sizeof vin);
        else {
            for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
            const float *src = conv + (size_t)v * sf;
            for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        }
        if (!vs_world_pos(vs, vin, w)) continue;
        for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], w[k]), hi[k] = std::fmax(hi[k], w[k]);
        got++;
    }
    if (!got) return;
    float best = 0;
    for (int k = 0; k < 3; k++) {
        float c = spot[k] < lo[k] ? lo[k] : spot[k] > hi[k] ? hi[k] : spot[k];
        best += (c - spot[k]) * (c - spot[k]);
        at[k] = (lo[k] + hi[k]) * 0.5f;
    }
    if (best > (on == 2 ? 100.0f : 36.0f)) return; // within 10 m of the camera, 6 m of a point
    if (hi[0] - lo[0] > 1000.0f || hi[1] - lo[1] > 1000.0f) return; // the sky (drawn around the camera: a new line every time)
    const uint32_t *rs = render_state();
    {   // each draw once per 10 s (its texture, program, count, blend and where it stands): the 4000 lines filled with the
        // same room's draws before the owner reached the thing to look at (the floodlight, v14w)
        static std::unordered_map<uint64_t, uint32_t> seen;
        uint64_t k = (uint64_t)(uintptr_t)g_st.textures[0] * 1000003ull ^ (uint64_t)(uintptr_t)vs * 7919ull ^ (uint64_t)n << 40 ^
                     (uint64_t)rs[XRS_ALPHABLENDENABLE] << 63 ^ (uint64_t)rs[XRS_DESTBLEND] << 50;
        for (int q = 0; q < 3; q++) k = k * 1000003ull ^ (uint64_t)(int64_t)floorf(at[q]);
        auto it = seen.find(k);
        if (it != seen.end() && f - it->second < 600) return;
        seen[k] = f;
        if (seen.size() > 20000) seen.clear();
    }
    float t[3] = {0, 0, 0};
    bool known = texture_average(t);
    char decl[120];
    int dw = 0;
    for (uint32_t i = 0; i < vs->num_elements && dw < 100; i++) dw += snprintf(decl + dw, sizeof decl - dw, "v%u:%02x ", vs->elements[i].reg, vs->elements[i].xtype);
    lines++;
    if (rs[XRS_ALPHABLENDENABLE] && !rs[XRS_ZWRITEENABLE] && (vs_input_mask(vs) & 4) && (rs[XRS_PSTEXTUREMODES] & 0x1F)) {
        // a blended particle batch with normals: where its vertices group (2 m), each group's centre and lowest point
        float cg[16][5] = {}; // x, y, z sums, count, low y
        int ng = 0;
        for (uint32_t v = 0; v < n && v < 256; v++) {
            float vin[16][4] = {}, q[4];
            if (immediate) memcpy(vin, conv + (size_t)v * 64, sizeof vin);
            else {
                for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
                const float *src = conv + (size_t)v * sf;
                for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
            }
            if (!vs_world_pos(vs, vin, q)) continue;
            int g = 0;
            for (; g < ng; g++) {
                float dx = cg[g][0] / cg[g][3] - q[0], dz = cg[g][2] / cg[g][3] - q[2];
                if (dx * dx + dz * dz < 4.0f) break;
            }
            if (g == ng) {
                if (ng == 16) continue;
                ng++;
                cg[g][4] = 1e30f;
            }
            cg[g][0] += q[0], cg[g][1] += q[1], cg[g][2] += q[2], cg[g][3] += 1, cg[g][4] = std::fmin(cg[g][4], q[1]);
        }
        char gb[900];
        int gw = snprintf(gb, sizeof gb, "[ppl] spot batch f %u tex %p: %d groups", f, (const void *)g_st.textures[0], ng);
        for (int g = 0; g < ng && gw < 860; g++)
            gw += snprintf(gb + gw, sizeof gb - gw, " | %.1f %.1f %.1f low %.1f x%.0f", cg[g][0] / cg[g][3], cg[g][1] / cg[g][3], cg[g][2] / cg[g][3], cg[g][4], cg[g][3]);
        logf("%s", gb);
    }
    uint32_t tk[3] = {0, 0, 0};
    texture_content_key(g_st.textures[0], tk);
    // BLACK_PPL_SPOT_DUMP=1: a blended or small draw's vertices within 2.5 m of the spot (place, colour, texture place)
    // (> 1: within that many metres, up to 2000 of them)
    static const bool dump = getenv("BLACK_PPL_SPOT_DUMP") != nullptr;
    static const float dump_r = env_f("BLACK_PPL_SPOT_DUMP", 1.0f) > 1.0f ? env_f("BLACK_PPL_SPOT_DUMP", 1.0f) : 2.5f;
    static std::unordered_set<uint64_t> dumped;
    if (dump && dumped.insert((uint64_t)n << 32 ^ (uint32_t)(uintptr_t)g_st.textures[0]).second) {
        uint32_t shown = 0;
        for (uint32_t v = 0; v < n && shown < (dump_r > 2.5f ? 2000u : 90u); v++) {
            float vin[16][4] = {}, q[4];
            if (immediate) memcpy(vin, conv + (size_t)v * 64, sizeof vin);
            else {
                for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
                const float *src = conv + (size_t)v * sf;
                for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
            }
            if (!vs_world_pos(vs, vin, q)) continue;
            const float dx = q[0] - spot[0], dy = q[1] - spot[1], dz = q[2] - spot[2];
            if (dx * dx + dy * dy + dz * dz > dump_r * dump_r) continue;
            shown++;
            logf("[dump] %uv tex %08x blend %u/%x #%u at %.2f %.2f %.2f col %.2f %.2f %.2f %.2f uv %.2f %.2f", n, tk[0], rs[XRS_ALPHABLENDENABLE], rs[XRS_DESTBLEND], v, q[0], q[1], q[2],
                 vin[3][0], vin[3][1], vin[3][2], vin[3][3], vin[9][0], vin[9][1]);
        }
    }
    logf("[ppl] spot draw%s f %u: %u verts, box %.1f m away, centre %.1f %.1f %.1f size %.1f (x %.2f y %.2f z %.2f) | blend %u (%x/%x) zwrite %u ztest %u alphatest %u ref %u | tex %p key %08x %ux%u modes %x avg %s%.2f %.2f %.2f | vs %p %u instr %s",
         immediate ? " (immediate)" : "", f, n, sqrtf(best), at[0], at[1], at[2], std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]), hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], rs[XRS_ALPHABLENDENABLE], rs[XRS_SRCBLEND], rs[XRS_DESTBLEND], rs[XRS_ZWRITEENABLE], rs[XRS_ZENABLE],
         rs[XRS_ALPHATESTENABLE], rs[XRS_ALPHAREF], (const void *)g_st.textures[0], tk[0], tk[1], tk[2], rs[XRS_PSTEXTUREMODES], known ? "" : "?", t[0], t[1], t[2],
         (const void *)vs, vs->program_insts, decl);
}

namespace { void fire_site_from_draw(const float p[3]); } // the fire sites (below)

static void env_fire_capture(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, int pe)
{
    const uint32_t *rs = render_state();
    if (!rs[XRS_ALPHABLENDENABLE] || rs[XRS_ZWRITEENABLE] || pe < 0 || !g_vp_ok) return;
    float t[3];
    if (!texture_average(t)) return;
    if (!(t[0] > 0.3f && t[0] > t[1] && t[1] > t[2] && t[2] < 0.75f * t[0])) return; // warm: fire, not grey smoke
    float lo = 1e30f, sx = 0, sz = 0;
    uint32_t m = 0;
    for (uint32_t v = 0; v < n && v < 64; v++) {
        float vin[16][4] = {};
        for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
        const float *src = conv + (size_t)v * sf;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        float w[3];
        if (!vs_world_pos(vs, vin, w)) continue;
        lo = std::fmin(lo, w[1]), sx += w[0], sz += w[2], m++;
    }
    if (!m) return;
    const float p[3] = {sx / m, lo, sz / m};
    const float dx = p[0] - g_vp_eye[0], dz = p[2] - g_vp_eye[2];
    if (dx * dx + dz * dz < 1.0f) return; // not the camera's own effects
    fire_site_from_draw(p);
}

namespace { static bool near_effect_emitter(const float p[3], uint32_t f); static bool near_burst_emitter(const float p[3], uint32_t f); } // below, by the emitters (in the file's anonymous namespace)

// A mesh of many self-lit pieces (g_lens): true when it is one - its floodlights are kept lit, the bulb rules do not apply.
// textured (owner, mission 7's last parts: "they can get ppl light too" - the caged lamps along a cable, the floodlight boxes on the
// floor): the glass of all lamps of a kind is one textured, unlit mesh through the whole part (4 caged lamps: 152 vertices, 58 m).
// Its pieces within 0.6 m of each other are one lamp when the game starts a narrow beam at them; panes, signs and screens have none.
static bool lens_batch(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n, int ce, uint64_t key, uint64_t model, uint32_t f, bool textured)
{
    static const bool off = getenv("BLACK_PPL_LENS") && getenv("BLACK_PPL_LENS")[0] == '0'; // tests
    if (off || !g_tris.idx || render_state()[XRS_ALPHABLENDENABLE]) return false;
    auto it = g_lens.find(key);
    if (it != g_lens.end() && !it->second.batch) return false;
    if (it == g_lens.end() || (it->second.gen != g_beam_gen && f - it->second.looked >= 60)) { // new, or more beams known since
        if (g_vp_pin != f) return it != g_lens.end() && !(it->second.lone && it->second.lens.empty()); // places are exact only with this frame's own camera (after a jump of the view: lamps metres off)
        if (g_lens.size() > 1024) g_lens.clear();
        LensBatch &L = g_lens[key];
        L.gen = g_beam_gen, L.looked = f;
        std::vector<std::array<float, 3>> w(n);
        float vin[16][4] = {}, lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
        for (uint32_t v = 0; v < n; v++) {
            const float *src = conv + (size_t)v * sf;
            for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
            float q[4];
            if (!vs_world_pos(vs, vin, q)) { g_lens.erase(key); return false; }
            for (int k = 0; k < 3; k++) w[v][k] = q[k], lo[k] = std::fmin(lo[k], q[k]), hi[k] = std::fmax(hi[k], q[k]);
        }
        // owner (mission 7, a floodlight in a corner): "the lamp need one ppl light": the only one of its kind in the part, so its glass
        // is a mesh of its own (4 vertices) - its case became a hanging lamp, lit from 1 m below it: under the floor
        L.lone = std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]) < 3.0f;
        L.batch = !L.lone || (textured && n < 8); // (alone: one bulb, as before - unless it is a floodlight's plain pane; a ceiling lamp's 36 vertices are not)
        if (!L.batch) return false;
        std::vector<uint32_t> up(n);
        for (uint32_t v = 0; v < n; v++) up[v] = v;
        auto root = [&](uint32_t v) { while (up[v] != v) v = up[v] = up[up[v]]; return v; };
        std::vector<std::array<float, 3>> nrm(n, std::array<float, 3>{0, 0, 0});
        each_tri(g_tris, n, [&](uint32_t a, uint32_t b, uint32_t c) { up[root(b)] = root(a), up[root(c)] = root(a); });
        each_tri(g_tris, n, [&](uint32_t a, uint32_t b, uint32_t c) {
            const float e[3] = {w[b][0] - w[a][0], w[b][1] - w[a][1], w[b][2] - w[a][2]}, g[3] = {w[c][0] - w[a][0], w[c][1] - w[a][1], w[c][2] - w[a][2]};
            auto &N = nrm[root(a)];
            N[0] += e[1] * g[2] - e[2] * g[1], N[1] += e[2] * g[0] - e[0] * g[2], N[2] += e[0] * g[1] - e[1] * g[0];
        });
        std::vector<Lens> was;
        was.swap(L.lens);
        uint32_t pieces = 0;
        if (textured) {
            struct Group { float sum[3], col[3], lo[3], hi[3], face[3]; uint32_t m; uint16_t v; };
            std::vector<Group> piece(n), g;
            for (uint32_t v = 0; v < n; v++) {
                const uint32_t r = root(v);
                Group &q = piece[r];
                if (!q.m) for (int k = 0; k < 3; k++) q.lo[k] = 1e30f, q.hi[k] = -1e30f;
                q.m++, q.v = (uint16_t)r;
                for (int k = 0; k < 3; k++) q.sum[k] += w[v][k], q.col[k] += conv[(size_t)v * sf + ce * 4 + k], q.lo[k] = std::fmin(q.lo[k], w[v][k]), q.hi[k] = std::fmax(q.hi[k], w[v][k]);
            }
            for (uint32_t v = 0; v < n; v++) if (piece[v].m) memcpy(piece[v].face, nrm[v].data(), 12);
            std::vector<int> of(n, -1); // a piece's lamp
            auto lamp_of = [&](uint32_t v) { return of[root(v)]; };
            auto wide = [](const float *lo, const float *hi) { return std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]); };
            for (const Group &q : piece) {
                if (q.m < 3) continue;
                pieces++;
                if (wide(q.lo, q.hi) > kBeamWide || std::fmax(std::fmax(q.col[0], q.col[1]), q.col[2]) < 0.5f * q.m) continue;
                Group *to = nullptr;
                for (Group &o : g) {
                    float d2 = 0.0f;
                    for (int k = 0; k < 3; k++) { const float d = o.sum[k] / o.m - q.sum[k] / q.m; d2 += d * d; }
                    if (d2 < 0.36f) { to = &o; break; }
                }
                if (!to) { if (g.size() < 256) of[q.v] = (int)g.size(), g.push_back(q); continue; }
                of[q.v] = (int)(to - g.data());
                to->m += q.m;
                for (int k = 0; k < 3; k++) to->sum[k] += q.sum[k], to->col[k] += q.col[k], to->face[k] += q.face[k], to->lo[k] = std::fmin(to->lo[k], q.lo[k]), to->hi[k] = std::fmax(to->hi[k], q.hi[k]);
            }
            for (const Group &q : g) {
                const float size = wide(q.lo, q.hi);
                if (size < 0.05f || size > kBeamWide) continue;
                Lens l = {};
                for (int k = 0; k < 3; k++) l.c[k] = q.sum[k] / q.m, l.col[k] = q.col[k] / q.m;
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, way[3] = {0, 0, 0};
                uint32_t starts = 0, ends = 0;
                for (const auto &b : g_beam_bright) { // the bright end of its beam: on it, and no wider than a lamp's
                    const float x = b[0] - l.c[0], y = b[1] - l.c[1], u = b[2] - l.c[2], d2 = x * x + y * y + u * u;
                    if (d2 > 2.25f) continue;
                    for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], b[k]), hi[k] = std::fmax(hi[k], b[k]);
                    starts += d2 < 0.36f;
                }
                if (starts < 3 || wide(lo, hi) > kBeamWide) continue; // none, or a wide one: daylight through a pane
                for (const auto &b : g_beam_faded) {
                    const float x = b[0] - l.c[0], y = b[1] - l.c[1], u = b[2] - l.c[2], d2 = x * x + y * y + u * u;
                    if (d2 > 16.0f || d2 < 0.04f) continue;
                    const float k = 1.0f / sqrtf(d2);
                    way[0] += x * k, way[1] += y * k, way[2] += u * k, ends++;
                }
                const float wl = sqrtf(way[0] * way[0] + way[1] * way[1] + way[2] * way[2]);
                // a flat glass (a floodlight's) shines the way it faces; a round one along its beams when they go one way. All
                // round, or down: light under it, as every hanging lamp
                float bd[3];
                const bool known = apex_dir_at(l.c, bd);
                const float fl = sqrtf(q.face[0] * q.face[0] + q.face[1] * q.face[1] + q.face[2] * q.face[2]);
                float thin = 1e30f; // its thickness along its facing
                if (fl > 1e-6f) {
                    float a = 1e30f, z = -1e30f;
                    for (uint32_t v = 0; v < n; v++) {
                        const float d[3] = {w[v][0] - l.c[0], w[v][1] - l.c[1], w[v][2] - l.c[2]};
                        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 0.72f || lamp_of(v) != (int)(&q - g.data())) continue;
                        const float at = (d[0] * q.face[0] + d[1] * q.face[1] + d[2] * q.face[2]) / fl;
                        a = std::fmin(a, at), z = std::fmax(z, at);
                    }
                    thin = z - a;
                }
                if (thin < 0.12f * size && (known || ends >= 3)) {
                    const float *to = known ? bd : way;
                    const float sg = to[0] * q.face[0] + to[1] * q.face[1] + to[2] * q.face[2] < 0.0f ? -1.0f : 1.0f;
                    for (int k = 0; k < 3; k++) l.aim[k] = sg * q.face[k] / fl;
                    l.aimed = l.aim[1] > -0.7f, l.flat = true;
                } else if (ends >= 3 && wl > 0.5f * ends) {
                    for (int k = 0; k < 3; k++) l.aim[k] = way[k] / wl;
                    l.aimed = l.aim[1] > -0.7f;
                } else if (known) memcpy(l.aim, bd, 12), l.aimed = true;
                if (L.lone && !(l.aimed && l.flat)) continue;
                l.v = q.v, l.bulb = -1;
                for (const Lens &o : was) if (o.v == l.v) l.bulb = o.bulb;
                L.lens.push_back(l);
            }
        }
        for (uint32_t r = 0; r < n && !textured && L.lens.size() < 256; r++) {
            if (root(r) != r) continue;
            Lens q = {};
            float a[3] = {1e30f, 1e30f, 1e30f}, z[3] = {-1e30f, -1e30f, -1e30f};
            uint32_t m = 0, on_beam = 0;
            for (uint32_t v = 0; v < n; v++) {
                if (root(v) != r) continue;
                m++;
                for (int k = 0; k < 3; k++) q.c[k] += w[v][k], q.col[k] += conv[(size_t)v * sf + ce * 4 + k], a[k] = std::fmin(a[k], w[v][k]), z[k] = std::fmax(z[k], w[v][k]);
            }
            if (m < 3) continue;
            pieces++;
            for (int k = 0; k < 3; k++) q.c[k] /= m, q.col[k] /= m;
            const float size = std::fmax(std::fmax(z[0] - a[0], z[1] - a[1]), z[2] - a[2]);
            if (size < 0.05f || size > kBeamWide || std::fmax(std::fmax(q.col[0], q.col[1]), q.col[2]) < 0.5f) continue;
            for (uint32_t v = 0; v < n; v++) {
                if (root(v) != r) continue;
                for (const auto &b : g_beam_bright) {
                    const float x = b[0] - w[v][0], y = b[1] - w[v][1], u = b[2] - w[v][2];
                    if (x * x + y * y + u * u < 0.0009f) { on_beam++; break; } // 3 cm
                }
            }
            if (on_beam < 2) continue; // no beam starts here: a lit window, a sign
            float N[3] = {nrm[r][0], nrm[r][1], nrm[r][2]};
            const float nl = sqrtf(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
            if (nl < 1e-6f) continue;
            float side = 0.0f;
            for (int k = 0; k < 3; k++) N[k] /= nl;
            for (const auto &b : g_beam_faded) { // the way its beam goes
                const float x = b[0] - q.c[0], y = b[1] - q.c[1], u = b[2] - q.c[2], d2 = x * x + y * y + u * u;
                if (d2 < 16.0f && d2 > 0.04f) side += (x * N[0] + y * N[1] + u * N[2]) / d2;
            }
            for (int k = 0; k < 3; k++) q.aim[k] = side < 0.0f ? -N[k] : N[k];
            q.v = (uint16_t)r, q.aimed = true, q.bulb = -1;
            for (const Lens &o : was) if (o.v == q.v) q.bulb = o.bulb;
            L.lens.push_back(q);
        }
        static uint32_t ll, le;
        if ((L.lens.empty() ? !L.lone && le++ < 10 : ll++ < 40)) logf("[ppl] lens batch%s: %u vertices, %u pieces, %zu lamps (%zu beam starts known)", textured ? " (textured)" : "", n, pieces, L.lens.size(), g_beam_bright.size());
        it = g_lens.find(key);
    }
    LensBatch &L = it->second;
    if (L.lens.empty()) return !L.lone;
    static std::vector<uint8_t> drawn;
    drawn.assign(n, 0);
    each_tri(g_tris, n, [&](uint32_t a, uint32_t b, uint32_t c) { drawn[a] = drawn[b] = drawn[c] = 1; });
    for (Lens &q : L.lens) {
        Bulb *B = q.bulb >= 0 && g_bulb[q.bulb].used && !memcmp(g_bulb[q.bulb].pos, q.c, 12) ? &g_bulb[q.bulb] : nullptr;
        if (!drawn[q.v]) { // not drawn any more: broken
            if (B) B->used = false;
            q.bulb = -1;
            continue;
        }
        if (!B) {
            q.bulb = -1;
            for (int k = 0; k < kBulbs; k++) {
                Bulb &o = g_bulb[k];
                if (!o.used || o.fixture) continue;
                const float x = o.pos[0] - q.c[0], y = o.pos[1] - q.c[1], z = o.pos[2] - q.c[2], d2 = x * x + y * y + z * z;
                if (o.lens) { if (d2 < 0.25f && q.bulb < 0) q.bulb = k; } // this lens, read again (a new key, more beams): stays lit
                else if (d2 < 4.0f) { // a piece of its housing taken as a lamp head before: one floodlight, one lamp
                    o.used = false;
                    for (auto &kv : g_bulb_of) if (kv.second == k) kv.second = -1;
                }
            }
            if (q.bulb >= 0) { g_bulb[q.bulb].seen = f; memcpy(g_bulb[q.bulb].pos, q.c, 12); continue; }
            for (int k = 0; k < kBulbs && q.bulb < 0; k++) if (!g_bulb[k].used) q.bulb = k;
            if (q.bulb < 0) continue; // full: again next frame
            B = &g_bulb[q.bulb];
            *B = Bulb{};
            B->used = true, B->born = f, B->vis = -1.0f, B->model = model, B->aimed = q.aimed, B->lens = true, B->level = 1.0f;
            memcpy(B->pos, q.c, 12), memcpy(B->p0, q.c, 12), memcpy(B->aim, q.aim, 12), memcpy(B->col, q.col, 12);
            static uint32_t fl;
            if (fl++ < 60) logf("[ppl] %s at %.1f %.1f %.1f, aimed %.2f %.2f %.2f", textured ? "lamp glass" : "floodlight lens", q.c[0], q.c[1], q.c[2], q.aim[0], q.aim[1], q.aim[2]);
        }
        B->seen = f;
    }
    return true;
}

static void bulb_capture(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n)
{
    if (!vs || !vs->program || n < 4 || n > 2048 || g_fov_viewmodel || !g_vp_ok || g_frame_count.load() - g_vp_frame > 1) return;
    int pe = -1, ce = -1;
    bool normals = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const uint32_t r = vs->elements[i].reg;
        if (r == 1 || r == 4) return; // skinned: a character
        if (r == 2) normals = true;
        if (r == 0) pe = (int)i;
        if (r == 3) ce = (int)i;
    }
    if (pe < 0) return;
    // an emissive bulb (untextured, unlit, vertex-coloured: mission 5's), or any small mesh at a cone top (below)
    const bool emissive = !g_st.textures[0] && !normals && ce >= 0;
    // owner: "can we add these type of bulb, there not too bright" (mission 4's ceiling tube lights): a self-lit piece of the
    // level - textured, vertex-coloured, no normals, the game's short unlit program (9 instructions), small - with a bright
    // texture is a light fixture, cone or not (the tubes: 48 vertices, tex 82CBFA80, -302.1 27.4 -5.3)
    static const bool fixtures_off = getenv("BLACK_PPL_FIXTURES") && getenv("BLACK_PPL_FIXTURES")[0] == '0'; // tests: no tube lights
    const bool fixture_draw = !fixtures_off && g_st.textures[0] && !normals && ce >= 0 && vs->program_insts <= 12 && n <= 200;
    const bool glass = g_st.textures[0] && !normals && ce >= 0 && vs->program_insts <= 12; // (lamp glass: lens_batch; one floodlight's: 4 vertices)
    if (n < 6 && !glass) return;
    if (!emissive && !glass && (n > 600 || !g_apex_n)) return; // a lamp's head is small (192 / 378 vertices); no cone top known yet
    // owner: "lets stop treating pickups as bulb": weapons / ammo lying about (and squadmates' gear) are game objects,
    // drawn with the objects' lit vertex program (32 instructions: its own world matrix); every lamp head is level
    // geometry (the 17-instruction lit or the 9-instruction unlit program) - an object near a cone top is not a lamp
    if (!emissive && normals && vs->program_insts > 24) return;
    if (!emissive) { // a lamp's head is solid: blended sprites near a cone top (dust, smoke: 8-vertex quads) are not
        const uint32_t *brs = render_state();
        if (brs[XRS_ALPHABLENDENABLE] && !brs[XRS_ZWRITEENABLE]) return;
    }
    const uint32_t f = g_frame_count.load();
    uint64_t key = n;
    for (uint32_t v = 0; v < n; v += (n / 7 + 1)) {
        uint32_t b[3];
        memcpy(b, conv + (size_t)v * sf + pe * 4, 12);
        key = key * 1000003ull ^ b[0] ^ ((uint64_t)b[1] << 21) ^ ((uint64_t)b[2] << 42);
    }
    float vin[16][4] = {};
    for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
    for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], conv + i * 4, 16);
    float w0[3];
    if (!vs_world_pos(vs, vin, w0)) return;
    const uint64_t model = key; // the mesh's data: the same for every copy of the lamp model
    for (int k = 0; k < 3; k++) key = key * 1000003ull ^ (uint64_t)(int64_t)floorf(w0[k]); // which copy (1 m: lamp copies under 4 m apart shared one)
    if ((glass || (emissive && n >= 8)) && lens_batch(vs, conv, sf, n, ce, key, model, f, glass)) return;
    if (n < 6) return;
    if (!emissive && (n > 600 || !g_apex_n)) return;
    auto it = g_bulb_of.find(key);
    if (it != g_bulb_of.end() && (it->second == kRecheck || (it->second <= -2 && -(it->second + 2) != g_apex_gen))) it = g_bulb_of.end(); // other cone tops known since / evicted: again
    // its bulb was dropped meanwhile (not drawn for 60 s, moving): looked at again (it refreshed the dropped slot - the
    // lamp never came back: the owner's corridor after walking away and back)
    if (it != g_bulb_of.end() && it->second >= 0 && !g_bulb[it->second].used) it->second = kRecheck, it = g_bulb_of.end();
    { // BLACK_PPL_TRACE_TEX=<hex>: what happens to the draws with that texture near the camera (a lamp head that never lights)
        static const uint32_t trtex = getenv("BLACK_PPL_TRACE_TEX") ? (uint32_t)strtoul(getenv("BLACK_PPL_TRACE_TEX"), nullptr, 16) : 0u;
        static uint32_t tlast, tn;
        const float ex = w0[0] - g_vp_eye[0], ey = w0[1] - g_vp_eye[1], ez = w0[2] - g_vp_eye[2], ed = sqrtf(ex * ex + ey * ey + ez * ez);
        if (trtex && (uint32_t)(uintptr_t)g_st.textures[0] == trtex && ed < 20.0f && f - tlast >= 30 && tn < 600) {
            tlast = f, tn++;
            float best = 1e9f;
            for (int i = 0; i < g_apex_n; i++) {
                const float dx = g_apex[i][0] - w0[0], dy = g_apex[i][1] - w0[1], dz = g_apex[i][2] - w0[2];
                best = std::fmin(best, sqrtf(dx * dx + dy * dy + dz * dz));
            }
            const int cv = it == g_bulb_of.end() ? 99999 : it->second;
            logf("[tracetex] at %.1f %.1f %.1f (%.1f m): %u verts, cache %d (gen %d), cone top %.1f m away (%d known, near %d), spot %d, banned model %d tex %d, bulb used %d, an %u",
                 w0[0], w0[1], w0[2], ed, n, cv, g_apex_gen, best, g_apex_n, (int)near_apex(w0), (int)near_spot(w0, model), (int)g_moving_models.count(model),
                 (int)g_moving_tex.count(trtex), cv >= 0 && cv < kBulbs ? (int)g_bulb[cv].used : -1, 0u);
        }
    }
    if (it != g_bulb_of.end()) {
        if (it->second >= 0) {
            Bulb &B = g_bulb[it->second];
            // moving: small shifts (0.5 cm - 30 cm) between frames close together, 10 times - a squadmate's gear walking
            // (two copies of a lamp sharing a cell jump back and forth by a fixed distance instead: not counted)
            P0 &q = g_bulb_p0[key];
            const float mx = w0[0] - q.p[0], my = w0[1] - q.p[1], mz = w0[2] - q.p[2], md = mx * mx + my * my + mz * mz;
            // owner: "the glint stopped picking lights near the end of the level": far ceiling lamps "moved" while the
            // player turned (a position read with the frame's camera wobbles with the camera's motion: distance x turn) -
            // 13 lamp models / textures were banned. A shift counts only beyond twice that wobble.
            // (owner: heads glinting again - with the wobble rule a head walking while the player moved was never caught.)
            // Both readings taken with rows pinned to their own frame's camera: exact - any 2-30 cm shift is real.
            static struct { uint32_t f; float eye[3], fwd[3]; bool pin; } cam[4];
            if (cam[f & 3].f != f) cam[f & 3].f = f, memcpy(cam[f & 3].eye, g_vp_eye, 12), memcpy(cam[f & 3].fwd, g_vp_fwd, 12), cam[f & 3].pin = false;
            if (g_vp_pin == f) cam[f & 3].pin = true;
            bool real = false;
            if (q.f && f - q.f <= 2 && md > 0.0004f && md < 0.09f && cam[q.f & 3].f == q.f && cam[q.f & 3].pin && cam[f & 3].pin && q.pin) real = true;
            else if (q.f && f - q.f <= 2 && md > 0.0004f && md < 0.09f && cam[q.f & 3].f == q.f) {
                const auto &c0 = cam[q.f & 3], &c1 = cam[f & 3];
                const float ex = c1.eye[0] - c0.eye[0], ey = c1.eye[1] - c0.eye[1], ez = c1.eye[2] - c0.eye[2];
                const float fd = std::fmax(0.0f, 1.0f - (c0.fwd[0] * c1.fwd[0] + c0.fwd[1] * c1.fwd[1] + c0.fwd[2] * c1.fwd[2]));
                const float dx = w0[0] - c1.eye[0], dy = w0[1] - c1.eye[1], dz = w0[2] - c1.eye[2];
                const float wob = sqrtf(ex * ex + ey * ey + ez * ez) + sqrtf(dx * dx + dy * dy + dz * dz) * sqrtf(2.0f * fd);
                real = sqrtf(md) > 2.0f * wob + 0.02f;
            }
            // several bulbs far apart "moving" in the same frames (four lamps 30 m apart at once, mission 5): the
            // positions shifted together - the camera's reading, not the lamps; none of them is banned
            static struct { uint32_t f; int bulb; } ev[64];
            static uint32_t evn;
            if (real) {
                q.moves++; // 2 cm - 30 cm, beyond the camera's wobble
                ev[evn++ % 64] = {f, it->second};
            }
            memcpy(q.p, w0, 12), q.f = f, q.pin = g_vp_pin == f;
            if (!q.has_s) memcpy(q.s, w0, 12), q.has_s = true;
            // a swinging lamp stays where it hangs: banned only once it has travelled 0.6 m from where it was first read
            // (a walking head leaves; 180.8 9.4 -112.2 in mission 5's hangar swings and took its model with it)
            {
                const float sx = w0[0] - q.s[0], sy = w0[1] - q.s[1], sz = w0[2] - q.s[2];
                if (q.moves >= 10 && sx * sx + sy * sy + sz * sz < 0.36f) q.moves = 9;
            }
            // a glowing bulb (untextured, vertex-coloured: a lamp whatever it does) that swings is still a lamp - the
            // "moving" ban was for heads and gear; it took every bulb of the model (mission 5's hangar, 180.8 9.4 -116.5)
            if (emissive) q.moves = 0;
            if (q.moves >= 10) {
                int others[3], no = 0;
                for (uint32_t e = 0; e < 64 && e < evn && no < 3; e++) {
                    const auto &x = ev[e];
                    if (f - x.f > 10 || x.bulb == it->second) continue;
                    bool seen = false;
                    for (int k = 0; k < no; k++) seen |= others[k] == x.bulb;
                    if (!seen) others[no++] = x.bulb;
                }
                if (no >= 2) { // 3+ bulbs at once
                    q.moves = 0;
                    static uint32_t gl;
                    if (gl++ < 10) logf("[ppl] bulb at %.1f %.1f %.1f moved with %d others at once: the camera's reading - not banned", B.pos[0], B.pos[1], B.pos[2], no);
                }
            }
            {   // BLACK_PPL_TEST_BULBMOVE=<frame> (tests): the first bulb drawn at that frame or later counts as moving
                static const uint32_t tmove = getenv("BLACK_PPL_TEST_BULBMOVE") ? (uint32_t)atoi(getenv("BLACK_PPL_TEST_BULBMOVE")) : 0u;
                static bool tdone;
                if (tmove && !tdone && f >= tmove) tdone = true, q.moves = 10, logf("[ppl] test: bulb at %.1f %.1f %.1f made to move", B.pos[0], B.pos[1], B.pos[2]);
            }
            // owner: "seems like some bulb didnt get picket up for ppl": one ceiling lamp head that moved (shot, swinging,
            // broken - 347.9 s in the owner's mission 4) banned its model and texture, and with them its 7 still copies. A
            // model with copies that have stayed put for 10 s is a lamp: only the one that moved is dropped.
            if (q.moves >= 10) {
                int still = 0;
                for (int k = 0; k < kBulbs; k++)
                    if (k != it->second && g_bulb[k].used && f - g_bulb[k].born >= 600 && (g_bulb[k].model == B.model || (B.tex && g_bulb[k].tex == B.tex))) still++;
                if (still) {
                    static uint32_t sl;
                    if (sl++ < 20)
                        logf("[ppl] bulb at %.1f %.1f %.1f keeps moving: dropped - %d still copies of its model / texture %08X stay lamps", B.pos[0], B.pos[1], B.pos[2], still, B.tex);
                    B.used = false;
                    it->second = -1;
                    return;
                }
            }
            if (q.moves >= 10) {
                g_moving_models.insert(B.model);
                if (B.tex) { // every bulb with its texture goes too (another detail level of the same head)
                    g_moving_tex.insert(B.tex);
                    for (int k = 0; k < kBulbs; k++)
                        if (g_bulb[k].used && g_bulb[k].tex == B.tex) {
                            g_bulb[k].used = false;
                            for (auto &kv : g_bulb_of)
                                if (kv.second == k) kv.second = -1; // its draws: not a bulb
                        }
                }
                static uint32_t ml;
                if (ml++ < 20) logf("[ppl] bulb at %.1f %.1f %.1f keeps moving: not a lamp - its model and texture %08X are never a bulb again", B.pos[0], B.pos[1], B.pos[2], B.tex);
                B.used = false;
                it->second = -1;
                return;
            }
            // (no restart after a gap: owner "the light system seems to be based on the player camera ... it should be
            // based only on the player distance" - off screen it is not drawn, and looking back restarted its 2 s)
            B.seen = f;
        }
        return;
    }
    {
        static const bool tr = getenv("BLACK_PPL_TRACE") && getenv("BLACK_PPL_TRACE")[0] == '1';
        float ex = w0[0] - g_vp_eye[0], ey = w0[1] - g_vp_eye[1], ez = w0[2] - g_vp_eye[2];
        static uint32_t tl;
        if (tr && g_frame_count.load() > 9000 && ex * ex + ey * ey + ez * ez < 36.0f && tl++ < 300) { // (after 150 s: the corridor test)
            float best = 1e9f;
            for (int i = 0; i < g_apex_n; i++) {
                float dx = g_apex[i][0] - w0[0], dy = g_apex[i][1] - w0[1], dz = g_apex[i][2] - w0[2];
                best = std::fmin(best, sqrtf(dx * dx + dy * dy + dz * dz));
            }
            logf("[trace] bulb candidate at %.1f %.1f %.1f: %u vertices, tex %08X normals %d colour %d, emissive %d, nearest cone top %.1f m (%d known), world space %d, vs %u instr", w0[0], w0[1],
                 w0[2], n, (uint32_t)(uintptr_t)g_st.textures[0], (int)normals, ce >= 0, (int)emissive, best, g_apex_n, (int)ppl_draw_in_world_space(), vs->program_insts);
        }
    }
    if (g_moving_models.count(model) || (g_st.textures[0] && g_moving_tex.count((uint32_t)(uintptr_t)g_st.textures[0]))) { g_bulb_of[key] = -1; return; } // a model / texture seen moving: not a lamp
    float tex_avg[3] = {1, 1, 1};
    // the tubes' texture is a cool white (0.68 0.75 0.74: fluorescent); neutral and warm greys (mission 5's 82B59100 0.79, mission
    // 4's 82D35600 0.58 0.56 0.52 - small pieces high up, not known to be lamps) are not taken
    // owner, mission 0 (-180.8 0.4 35.7): "this can generate PPL light too" - a pair of warm white tubes (0.82 0.82 0.79, 32
    // vertices, 1.9 m): a white that bright in a long thin mesh lying flat is a tube too (its shape is tested below)
    const bool fx_tex = fixture_draw && texture_average(tex_avg);
    const float fx_lum = 0.299f * tex_avg[0] + 0.587f * tex_avg[1] + 0.114f * tex_avg[2];
    const bool cool_tube = fx_tex && fx_lum >= 0.5f && tex_avg[1] >= tex_avg[0] + 0.03f && tex_avg[2] >= tex_avg[0] + 0.03f;
    const bool warm_tube = fx_tex && !cool_tube && fx_lum >= 0.75f && n >= 16;
    const bool fixture = cool_tube || warm_tube;
    if (!emissive && !fixture && !near_apex(w0) && !near_spot(w0, model)) { g_bulb_of[key] = -(g_apex_gen + 2); return; } // not at a lamp (with the cone tops known now)
    // owner: "i still noticed one lamp created maybe by an enemy muzzle flash": the pieces of a shot lamp (EX_G_ELEC, an
    // electrical burst) and of blasts appeared at cone tops mid-fight and became bulbs; one that came to rest stayed lit. A
    // new bulb at a live effect (impacts, bursts, explosions: the game's effect list) or at a recent blast is that effect's
    // debris - never a lamp (this draw, for good)
    if (near_burst_emitter(w0, f) || near_blast(w0, 3000.0, 8.0f)) { // (bursts only: impacts by a lamp are not its debris - a lamp head first seen while shots hit by it was taken)
        g_bulb_of[key] = -1;
        static uint32_t dl;
        if (dl++ < 20) logf("[ppl] bulb candidate at %.1f %.1f %.1f (%u vertices, tex %08X) is at a burst or blast: debris, not a lamp", w0[0], w0[1], w0[2], n, (uint32_t)(uintptr_t)g_st.textures[0]);
        return;
    }
    { // nothing right at the camera: the player's own model / weapon (a lamp is found from further away first)
        const float ex = w0[0] - g_vp_eye[0], ey = w0[1] - g_vp_eye[1], ez = w0[2] - g_vp_eye[2];
        if (ex * ex + ey * ey + ez * ez < 6.25f) return; // (not cached: looked at again from further away)
    }
    static uint32_t af, an;
    if (af != f) af = f, an = 0;
    if (++an > 16) return; // at most 16 new draws looked at a frame (was 4: "some light still take time to spawn")
    if (g_bulb_of.size() > 8192) g_bulb_of.clear();
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, sum[3] = {0, 0, 0}, col[3] = {0, 0, 0}, w[3];
    uint32_t m = 0;
    for (uint32_t v = 0; v < n && v < 512; v++) {
        const float *src = conv + (size_t)v * sf;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        if (!vs_world_pos(vs, vin, w)) continue;
        for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], w[k]), hi[k] = std::fmax(hi[k], w[k]), sum[k] += w[k], col[k] += ce >= 0 ? src[ce * 4 + k] : 1.0f;
        m++;
    }
    int idx = -1;
    if (m >= 6) {
        const float size = std::fmax(std::fmax(hi[0] - lo[0], hi[1] - lo[1]), hi[2] - lo[2]);
        for (int k = 0; k < 3; k++) sum[k] /= m, col[k] /= m;
        const float bright = std::fmax(std::fmax(col[0], col[1]), col[2]);
        // emissive: under 3 m and bright; at a cone top: under 1.5 m (its colour comes from the screen anyway); a fixture under 2 m.
        // An emissive bulb has a body: 12+ vertices and 4 cm+ across its second extent - the tracers (8 vertices, a 0.78 m line
        // 1 cm thick: "a lamp created maybe by an enemy muzzle flash") are not one.
        float ext[3] = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
        std::sort(ext, ext + 3);
        const bool body = n >= 12 && ext[1] >= 0.04f;
        const bool flat_tube = !warm_tube || (hi[1] - lo[1] < 0.2f && bright >= 0.8f && std::hypot(hi[0] - lo[0], hi[2] - lo[2]) >= 1.0f);
        if (size > 0.05f && flat_tube && (emissive ? size < 3.0f && bright >= 0.3f && body : fixture ? size >= 0.8f && size < 2.2f : size < 1.5f)) { // (a tube: long)
            for (int k = 0; k < kBulbs && idx < 0; k++) { // the same bulb (another piece / draw): within 1.5 m
                if (!g_bulb[k].used) continue;
                float dx = g_bulb[k].pos[0] - sum[0], dy = g_bulb[k].pos[1] - sum[1], dz = g_bulb[k].pos[2] - sum[2];
                if (g_bulb[k].lens && !fixture && dx * dx + dy * dy + dz * dz < 4.0f) { g_bulb_of[key] = -1; return; } // a floodlight's housing: its lens is the lamp
                if (dx * dx + dy * dy + dz * dz < 2.25f) idx = k;
            }
            for (int k = 0; k < kBulbs && idx < 0; k++)
                if (!g_bulb[k].used) idx = k;
            // owner: "clear the light pool after each part-switch so it can free space for more light": when full,
            // the bulb farthest from the camera makes room (if farther than this one) - the pool follows the player
            if (idx < 0) {
                float far_d = -1.0f;
                const float nd = (sum[0] - g_vp_eye[0]) * (sum[0] - g_vp_eye[0]) + (sum[1] - g_vp_eye[1]) * (sum[1] - g_vp_eye[1]) +
                                 (sum[2] - g_vp_eye[2]) * (sum[2] - g_vp_eye[2]);
                for (int k = 0; k < kBulbs; k++) {
                    const Bulb &o = g_bulb[k];
                    const float d = (o.pos[0] - g_vp_eye[0]) * (o.pos[0] - g_vp_eye[0]) + (o.pos[1] - g_vp_eye[1]) * (o.pos[1] - g_vp_eye[1]) +
                                    (o.pos[2] - g_vp_eye[2]) * (o.pos[2] - g_vp_eye[2]);
                    if (d > far_d) far_d = d, idx = k;
                }
                if (idx >= 0 && far_d > nd) {
                    g_bulb[idx].used = false;
                    for (auto &kv : g_bulb_of)
                        if (kv.second == idx) kv.second = kRecheck; // its draws: looked at again
                } else idx = -1;
                if (idx < 0) { g_bulb_of[key] = kRecheck; return; } // no room now: again later (it was "not a bulb" for good)
            }
            if (idx >= 0) {
                Bulb &B = g_bulb[idx];
                if (!B.used) {
                    B = Bulb{};
                    B.used = true, B.born = f, B.vis = -1.0f, B.model = model, B.tex = (uint32_t)(uintptr_t)g_st.textures[0];
                    memcpy(B.p0, w0, 12);
                    memcpy(B.pos, sum, 12);
                    if (!emissive && !fixture && apex_dir_at(w0, B.aim)) { // a floodlight's head (at a beam's lamp end)
                        B.aimed = true;
                        static uint32_t fl;
                        if (fl++ < 20) logf("[ppl] floodlight at %.1f %.1f %.1f: %u vertices, %.1f m, tex %08X, aimed %.2f %.2f %.2f", sum[0], sum[1], sum[2], n, size,
                                            (uint32_t)(uintptr_t)g_st.textures[0], B.aim[0], B.aim[1], B.aim[2]);
                    }
                    if (!emissive && !near_spot(w0, model)) { // remembered (2048, the oldest goes)
                        LampSpot &q = g_spot[g_spot_n++ % 2048];
                        memcpy(q.p, w0, 12), q.model = model;
                    }
                    for (int k = 0; k < 3; k++) B.col[k] = bright > 0 ? col[k] / bright : 1.0f;
                    B.level = emissive ? std::fmin(bright, 1.0f) : 1.0f;
                    if (fixture && !near_apex(w0)) { // a tube light: its texture's colour, half a lamp's level ("not too bright")
                        const float tm = std::fmax(std::fmax(tex_avg[0], tex_avg[1]), std::fmax(tex_avg[2], 1e-3f));
                        for (int k = 0; k < 3; k++) B.col[k] = tex_avg[k] / tm;
                        B.level = 0.5f, B.fixture = true, B.col_read = true;
                        static uint32_t fl;
                        if (fl++ < 40) logf("[ppl] light fixture at %.1f %.1f %.1f: %u vertices, %.1f m, tex %08X (texture %.2f %.2f %.2f)", sum[0], sum[1], sum[2], n, size,
                                            (uint32_t)(uintptr_t)g_st.textures[0], tex_avg[0], tex_avg[1], tex_avg[2]);
                    }
                    static uint32_t bl; // (short and few: a log write can stall the game - 555 / 655 ms frames)
                    static const bool all = getenv("BLACK_PPL_BULBLOG") && getenv("BLACK_PPL_BULBLOG")[0] == '1';
                    if (all) {
                        const uint32_t *rs = render_state();
                        logf("[bulblog] %s at %.2f %.2f %.2f: %u verts, size %.2f (%.2f x %.2f x %.2f), tex %08X normals %d colour %.2f %.2f %.2f, blend %u zwrite %u, vs %p, model %016llX, world space %d",
                             emissive ? "emissive" : "cone-top", sum[0], sum[1], sum[2], n, size, hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2],
                             (uint32_t)(uintptr_t)g_st.textures[0], (int)normals, col[0], col[1], col[2], rs[XRS_ALPHABLENDENABLE], rs[XRS_ZWRITEENABLE],
                             (const void *)vs, (unsigned long long)model, (int)ppl_draw_in_world_space());
                        char e[200];
                        int w = snprintf(e, sizeof e, "[bulblog]   vs: %u instructions, %u inputs:", vs->program_insts, vs->num_elements);
                        for (uint32_t q = 0; q < vs->num_elements && w < 180; q++) w += snprintf(e + w, sizeof e - w, " r%u/%02X", vs->elements[q].reg, vs->elements[q].xtype);
                        logf("%s", e);
                    }
                    if (bl++ < 10)
                        logf("[ppl] bulb (%s) at %.1f %.1f %.1f: %u vertices, %.1f m, tex %08X normals %d", emissive ? "emissive" : "at a cone top", sum[0], sum[1],
                             sum[2], n, size, (uint32_t)(uintptr_t)g_st.textures[0], (int)normals);
                }
                g_bulb[idx].seen = f;
                P0 q = {};
                memcpy(q.p, w0, 12), q.f = f, q.pin = g_vp_pin == f;
                g_bulb_p0[key] = q;
            }
        }
    }
    g_bulb_of[key] = idx;
}

// The triangles of the draw whose vertices ppl_glow_capture gets next (lens_batch)
struct M6Sun { float p[3], lo_x; }; // where its light comes from; its big piece's least x tells the two apart
constexpr M6Sun kM6Suns[2] = {{{941.0f, 30.0f, -1238.0f}, 639.4f}, {{848.0f, 30.0f, -1267.0f}, 529.0f}};
float g_m6_sun[3] = {941.0f, 30.0f, -1238.0f};
float g_m6_lo;
extern bool g_skysun_ok;
// Mission 6: is this draw the big piece of one of its suns (additive, untextured, 39 / 46 vertices, 560 m across, over a
// kilometre off)? The world light goes there.
static void sky_sun_draw(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n)
{
    const uint32_t *rs = render_state();
    if (n < 30 || n > 80 || !rs[XRS_ALPHABLENDENABLE] || rs[XRS_ZWRITEENABLE] || rs[XRS_DESTBLEND] != 1 || g_st.textures[0] || !g_vp_ok) return;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t v = 0; v < n; v++) {
        float vin[16][4] = {}, q[4];
        for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
        const float *src = conv + (size_t)v * sf;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        if (!vs_world_pos(vs, vin, q)) return;
        for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], q[k]), hi[k] = std::fmax(hi[k], q[k]);
        if (v == 3) { // near things are done with here
            const float dx = q[0] - g_vp_eye[0], dz = q[2] - g_vp_eye[2];
            if (dx * dx + dz * dz < 490000.0f) return;
        }
    }
    const float w = hypotf(hi[0] - lo[0], hi[2] - lo[2]);
    if (w < 600.0f || w > 800.0f || fabsf(lo[0] - g_m6_lo) < 3.0f) return; // (also: the one the light is at already)
    // (a piece placed by a camera that is still moving reads tens to hundreds of metres off, for up to 15 frames at a jump: no match)
    for (const M6Sun &m : kM6Suns)
        if (fabsf(lo[0] - m.lo_x) < 3.0f) {
            memcpy(g_m6_sun, m.p, 12), g_m6_lo = lo[0];
            logf("[ppl] mission 6: the world light at its %s sun, %.0f %.0f %.0f", &m == kM6Suns ? "first" : "second", m.p[0], m.p[1], m.p[2]);
        }
}

void ppl_draw_tris(uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base) { g_tris = {prim, count, base, idx}; }

// BLACK_PPL_NEARLOG="x,y,z,r" (tests): every mesh drawn with a corner within r m of that point, once each - what a lamp is
// made of when it gives no light
static void near_log(const VertexShader *vs, const float *conv, uint32_t sf, uint32_t n)
{
    static float at[4];
    static const bool on = getenv("BLACK_PPL_NEARLOG") && sscanf(getenv("BLACK_PPL_NEARLOG"), "%f,%f,%f,%f", at, at + 1, at + 2, at + 3) == 4;
    if (!on || !conv || !vs || !vs->program || !n || g_fov_viewmodel || !g_vp_ok) return;
    static std::unordered_map<uint64_t, int> seen;
    uint64_t key = (uint64_t)n << 32 ^ (uint32_t)(uintptr_t)g_st.textures[0];
    int ce = -1;
    bool nrm = false;
    float vin[16][4] = {}, w[3], col[3] = {0, 0, 0}, lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f}, nlo[3] = {1e9f, 1e9f, 1e9f}, nhi[3] = {-1e9f, -1e9f, -1e9f};
    for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const uint32_t r = vs->elements[i].reg;
        if (r == 1 || r == 4) return;
        if (r == 2) nrm = true;
        if (r == 3) ce = (int)i;
    }
    uint32_t in = 0;
    float ncol[3] = {0, 0, 0};
    for (uint32_t v = 0; v < n; v++) {
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], conv + (size_t)v * sf + i * 4, 16);
        if (!vs_world_pos(vs, vin, w)) return;
        const bool nr = hypotf(hypotf(w[0] - at[0], w[1] - at[1]), w[2] - at[2]) < at[3];
        in += nr;
        for (int k = 0; k < 3; k++) {
            const float c = ce >= 0 ? conv[(size_t)v * sf + ce * 4 + k] : 1.0f;
            lo[k] = std::fmin(lo[k], w[k]), hi[k] = std::fmax(hi[k], w[k]), col[k] += c / n;
            if (nr) nlo[k] = std::fmin(nlo[k], w[k]), nhi[k] = std::fmax(nhi[k], w[k]), ncol[k] += c;
        }
    }
    if (!in) return;
    for (int k = 0; k < 3; k++) key = key * 1000003ull ^ (uint64_t)(int64_t)floorf(lo[k]);
    if (seen.size() > 400 || !seen.emplace(key, 1).second) return;
    float ta[3] = {-1, -1, -1};
    if (g_st.textures[0]) texture_average(ta);
    const uint32_t *rs = render_state();
    logf("[nearlog] %u verts (%u near), box %.1f %.1f %.1f .. %.1f %.1f %.1f, near %.2f %.2f %.2f .. %.2f %.2f %.2f, tex %08X avg %.2f %.2f %.2f, tex1 %08X, normals %d, colour %d all %.2f %.2f %.2f near %.2f %.2f %.2f, vs %u instr, blend %u, lit %d",
         n, in, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2], nlo[0], nlo[1], nlo[2], nhi[0], nhi[1], nhi[2], (uint32_t)(uintptr_t)g_st.textures[0], ta[0], ta[1], ta[2],
         (uint32_t)(uintptr_t)g_st.textures[1], (int)nrm, ce >= 0, col[0], col[1], col[2], ncol[0] / in, ncol[1] / in, ncol[2] / in, vs->program_insts, rs[XRS_ALPHABLENDENABLE], (int)ppl_this_draw());
}

void ppl_glow_capture(const VertexShader *vs, const float *conv, uint32_t stride_bytes, uint32_t n)
{
    struct Used { ~Used() { g_tris.idx = nullptr; } } used; // this draw's only
    if (!ppl_med()) return;
    if (g_skysun_ok) sky_sun_draw(vs, conv, stride_bytes / 4, n);
    spot_log(vs, conv, stride_bytes / 4, n);
    near_log(vs, conv, stride_bytes / 4, n);
    if (conv && ppl_high()) bulb_capture(vs, conv, stride_bytes / 4, n); // (bulbs: reflect-only lights - HIGH)
    if (!conv || !glow_draw_ok(vs)) return;
    int pe = -1, ce = -1;
    bool normals = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const VertexElement &e = vs->elements[i];
        if (e.reg == 2) normals = true;
        if (e.reg == 0 && (e.xtype == 0x32 || e.xtype == 0x42)) pe = (int)i;
        if (e.reg == 3) ce = (int)i;
    }
    if (pe < 0) return;
    uint32_t sf = stride_bytes / 4;
    if (normals) { // a surface; untextured additive ones are the light cones of lamps and windows
        // Owner's mission 0 fires with no glint (the burning wreck, the debris fires): BLACK_PPL_SPOT showed them as
        // alpha-blended particle meshes WITH a normal, depth write off and a warm texture (80CA0200, average
        // 0.42 0.33 0.21) - set aside here as "light cones" until now. Such a draw is a level fire: its lowest vertex
        // is the fire's origin, refreshed each frame it is drawn (fire_site_from_draw).
        // (v12za: OFF - owner: "those are enemies spawns". Texture 80CA0200 is not fire: soldiers fading in at their
        // spawn are drawn blended, with a normal, depth write off, and their camo averages warm - every "level fire"
        // was an enemy appearing, the moving one an enemy running in.)
        // owner: "not every ray are working": the windows' rays also come as an alpha-blended, TEXTURED mesh with
        // normals and no colour (mission 0: 240 vertices over the room's windows, texture 80CA0200 averaging warm
        // 0.42 0.33 0.21; a 155 m batch of them across the level). Only position + normal + UV (v0 v2 v9): the
        // enemies fading in at their spawns are drawn blended with the same texture handle but skinned (v1 weights,
        // v4 indices) - never taken. The rays get the texture's colour.
        {
            const uint32_t *rs = render_state();
            bool only_pnu = vs->num_elements == 3;
            for (uint32_t i = 0; i < vs->num_elements && only_pnu; i++) {
                const uint32_t r = vs->elements[i].reg;
                only_pnu = r == 0 || r == 2 || r == 9;
            }
            float t[3];
            // (owner: "does the light that come from the bullet sparks count as cones?": the dust puffs where rounds land
            // (texture 82CF7300, 32-36 vertices growing each frame) were analysed here every frame - 2 a frame in a fight.
            // The textured rays only make the cones' own lights, off unless BLACK_PPL_LAMPS=1/2: then nothing to do.)
            if (lamp_glints() && only_pnu && n >= 24 && rs[XRS_ALPHABLENDENABLE] && !rs[XRS_ZWRITEENABLE] && rs[XRS_SRCBLEND] == 0x302 && rs[XRS_DESTBLEND] == 0x303 &&
                (rs[XRS_PSTEXTUREMODES] & 0x1F) != 0 && texture_average(t) && std::fmax(std::fmax(t[0], t[1]), t[2]) > 0.1f)
                cone_capture(vs, conv, sf, n, pe, -1, t);
        }
        if ((render_state()[XRS_PSTEXTUREMODES] & 0x1F) != 0) return;
        if ((render_state()[XRS_PSTEXTUREMODES] & 0x1F) == 0) cone_capture(vs, conv, sf, n, pe, ce);
        return;
    }
    // Perf (owner: "optimizations are needed"): the texture test first - smoke and dust (plain alpha, not warm) are
    // turned down by their colour alone, so their vertices (up to 4096 a draw) no longer run the program on the CPU
    g_glow_vs = vs;
    if (!glow_sprite_tint()) return;
    static float wpos[kGlowVerts][4], col[kGlowVerts][4];
    uint32_t m = 0;
    // the program's inputs: registers the declaration does not feed stay (0, 0, 0, 1); set up once per draw, each
    // vertex overwrites only its own registers (perf: this was cleared for every vertex)
    float vin[16][4] = {};
    for (int r = 0; r < 16; r++) vin[r][3] = 1.0f;
    for (uint32_t v = 0; v < n && m < (uint32_t)kGlowVerts; v++) {
        const float *src = conv + (size_t)v * sf;
        for (uint32_t i = 0; i < vs->num_elements; i++) memcpy(vin[vs->elements[i].reg & 15], src + i * 4, 16);
        if (!vs_world_pos(vs, vin, wpos[m])) continue;
        if (ce >= 0) memcpy(col[m], src + ce * 4, 16);
        m++;
    }
    if (m) ppl_glow_sprites(&wpos[0][0], 4, ce >= 0 ? &col[0][0] : nullptr, 4, m);
}

static int lamp_pick(), lamp_best(), extra_cap(); // (below, outside this namespace)
namespace {

// Last frame's sprite clusters -> tracked glows (called once a frame, before the lights are picked)
double g_glow_now; // frame_world_lights: this frame's time
bool g_em_ok; // update_emitters: the game's effect list was read this frame (spark flashes come from it then)

bool near_blast(const float p[3], double ms, float r)
{
    for (int i = 0; i < 16; i++) {
        const WorldLight &l = g_wl[i];
        if (l.life_ms <= 0) continue;
        double age = g_glow_now - l.at;
        if (age < 0 || age > ms) continue;
        float dx = l.pos[0] - p[0], dy = l.pos[1] - p[1], dz = l.pos[2] - p[2];
        if (dx * dx + dy * dy + dz * dz < r * r) return true;
    }
    return false;
}

bool near_effect_light(const float p[3])
{
    for (int i = 0; i < 32; i++) {
        const WorldLight &l = g_wl[i];
        if (l.spark || l.life_ms <= 0) continue;
        const bool blast = i < 16;
        double age = g_glow_now - l.at;
        if (age < 0 || age > (blast ? 1500.0 : 1000.0)) continue;
        float dx = l.pos[0] - p[0], dy = l.pos[1] - p[1], dz = l.pos[2] - p[2], r = blast ? 4.0f : 2.0f;
        if (dx * dx + dy * dy + dz * dz < r * r) return true;
    }
    return false;
}

static bool near_effect_emitter(const float p[3], uint32_t f); // below, by the emitters

void update_glows(uint32_t f)
{
    static uint32_t done;
    if (done == f) return;
    done = f;
    if (g_gacc_frame + 1 == f || g_gacc_frame == f) {
        static uint32_t lines;
        if (f % 120 == 0 && lines++ < 60) { // diagnostics: last frame's clusters
            char b[400];
            int w = snprintf(b, sizeof b, "[ppl] glow clusters frame %u: %d (camera %.1f %.1f %.1f)", g_gacc_frame, g_gacc_n, g_vp_eye[0], g_vp_eye[1], g_vp_eye[2]);
            for (int i = 0; i < g_gacc_n && i < 5 && w < 330; i++) {
                const GlowAcc &a = g_gacc[i];
                w += snprintf(b + w, sizeof b - w, " | %.1f %.1f %.1f ext %.1f w %.2f", a.sum[0] / a.w, a.sum[1] / a.w, a.sum[2] / a.w,
                              std::fmax(std::fmax(a.hi[0] - a.lo[0], a.hi[1] - a.lo[1]), a.hi[2] - a.lo[2]), a.w);
            }
            logf("%s", b);
        }
        for (int i = 0; i < g_gacc_n; i++) {
            const GlowAcc &a = g_gacc[i];
            float p[3] = {a.sum[0] / a.w, a.sum[1] / a.w, a.sum[2] / a.w};
            float cm = std::fmax(std::fmax(a.col[0], a.col[1]), std::fmax(a.col[2], 1e-4f));
            float col[3] = {a.col[0] / cm, a.col[1] / cm, a.col[2] / cm}; // hue, brightest channel 1
            float ext = std::fmax(std::fmax(a.hi[0] - a.lo[0], a.hi[1] - a.lo[1]), a.hi[2] - a.lo[2]);
            float level = std::fmin(0.25f + 0.25f * a.w, 1.0f);
            float reach = std::fmin(std::fmax(3.0f + ext * 2.5f, 4.0f), 10.0f);
            int best = -1, free_slot = -1;
            float bd = 2.25f;
            for (int k = 0; k < kGlows; k++) {
                if (!g_glow[k].used) { if (free_slot < 0) free_slot = k; continue; }
                float dx = g_glow[k].pos[0] - p[0], dy = g_glow[k].pos[1] - p[1], dz = g_glow[k].pos[2] - p[2], d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < bd) bd = d2, best = k;
            }
            // owner: "spark lights are still delayed" - under continuous fire the sparks hit the same spot and joined the
            // glow already there, so only its first burst flashed, and after 0.5 s the spark cluster became a steady
            // light that faded in. Now: a burst (a new glow, or more sprites than the last frame) within 4 frames of a
            // shot flashes; a glow born during gunfire is "sparky" and never steady until it glows on for a second
            // with no bursts (a real fire, a burning barrel)
            const bool recent_shot = f - g_ppl_last_shot_frame <= 4;
            bool burst = false;
            if (best < 0) {
                if (free_slot < 0) continue;
                best = free_slot;
                Glow &g = g_glow[best];
                g.used = true, g.born = f, g.kept = 0, g.level = level, g.vis = -1.0f, g.on = false, g.gate = 0.0f, g.basey = a.lo[1];
                g.lastw = 0, g.flash_f = 0, g.shot_f = f, g.sparky = recent_shot, g.flick = 0, g.follow = a.by_cam, g.fire = false, g.firetex = false;
                g.first = f, g.lit = 0, g.kept_n = 0, g.effect = recent_shot, g.effect_f = recent_shot ? f : 0;
                memcpy(g.pos, p, 12);
                g_glow_stat[1]++;
                burst = true;
            } else burst = a.w > g_glow[best].lastw + 0.02f; // any new sprite (owner: a single spark should flash too)
            // born at the camera and still there: it follows the player (fireflies, dust) - never a steady light. A glow
            // the player walks up to is not marked (owner playtest: a wall lamp stayed "sparky" and gave no glint)
            if (!a.by_cam) g_glow[best].follow = false;
            // owner: "its still flashing in some spot" - an enemy's muzzle-flash sprites under continuous fire made a
            // lasting glow that flipped between halo and fire (flick 0.004 / 0.02-0.04) and lit the room on and off;
            // the gunfire already has its own light. A glow within 2 m of a gunfire light of the last second, or 4 m of
            // an explosion of the last 1.5 s, is that effect's sprites: never a steady light.
            // (fire textures too: muzzle flashes use one - mission 0: a "fire" at an enemy shooter, -74 -3 36)
            const bool at_effect = near_effect_light(p);
            if (at_effect) g_glow[best].sparky = true, g_glow[best].shot_f = f;
            // owner: "some explosions and bullet sparks flash leave lights open when it shouldnt" ("the new ppl light borrow
            // colors from nearby glow might be the cause"): their sprites (sparks, debris, smoke, embers) made glows that
            // outlived the "sparky" guess (1 s without a shot, or 2 s on screen) and got a light in their own colour after
            // the flash - lit while the debris faded, and held on for up to 60 s once out of view. The game's own effect
            // list says what they are: a glow at a live effect that is not a flame (IM_ impacts, MZ_ muzzle flashes, EX_
            // explosions, smoke ...) is that effect's sprites. It gives no light and is not held out of view until no
            // effect has been at it for 10 s (lamp halos never meet one; fires are the flame emitters' sites).
            static const bool eg_off = getenv("BLACK_PPL_EFFECTGLOW") && getenv("BLACK_PPL_EFFECTGLOW")[0] == '0';
            if (!eg_off && (at_effect || (burst && recent_shot) || near_effect_emitter(p, f))) {
                g_glow[best].effect_f = f;
                g_glow[best].effect = true;
            }
            if (burst && recent_shot) g_glow[best].shot_f = f;
            // owner: "sparks doesnt produce flash anymore" - the spark texture IS the fire texture (81F2B100), so the
            // texture cannot tell them apart - and "fire particle effect ... spawn after a car explosion": a glow born
            // within 6 m of an explosion of the last 3 s is that explosion's fire. Once the fireball is over (at_effect
            // ends after 1.5 s) it is a fire at once: steady, strobing, no spark flashes of its own.
            {
                Glow &bg = g_glow[best];
                if (f - bg.born < 90 && near_blast(p, 3000.0, 6.0f)) bg.firetex = true;
                if (bg.firetex && !at_effect) bg.fire = true, bg.sparky = false;
            }
            bool flashed_near = false; // owner: "when one bullet sparks, many flash appears": one flash per 2.5 m / 150 ms
            for (int wi = 16; wi < 32 && !flashed_near; wi++) {
                const WorldLight &wl = g_wl[wi];
                // owner: "sparks still play flash twice": 300 ms / 3 m (was 150 ms / 2.5 m)
                if (!wl.spark || g_glow_now - wl.at > 150.0 || g_glow_now < wl.at) continue; // owner: "put it at 100ms" (was 300), then "at 150ms"
                float dx = wl.pos[0] - p[0], dy = wl.pos[1] - p[1], dz = wl.pos[2] - p[2];
                flashed_near = dx * dx + dy * dy + dz * dz < 1.0f; // owner: "put it at one per 1m" (was 3 m)
            }
            const bool flashed_before = g_glow[best].flash_f && f - g_glow[best].flash_f < 9; // one flash per glow per 150 ms (was 400, then 100)
            // owner: "can we remove the ms limit ?": no time limits (they were 150 ms per spot within 1 m, and per glow):
            // every new spark sprite after a shot flashes. kSparkLimit = true brings them back.
            constexpr bool kSparkLimit = false;
            // owner: "instead of spawn one light at each sprite, can we adjust it to the emitter", "one light per
            // emitter": the flashes come from the impact emitters now (impact_flashes); the sprites only while the
            // game's effect list cannot be read
            if (!g_em_ok && burst && recent_shot && (!kSparkLimit || (!flashed_near && !flashed_before)) && !g_glow[best].firetex) {
                g_glow[best].flash_f = f;
                // owner: a ricochet should flash: a tiny, short flash in the sparks' colour
                WorldLight fl = {};
                memcpy(fl.pos, p, 12);
                fl.at = g_glow_now; // this frame's time: full strength in the frame it is first drawn
                // owner: "the sparks produce nearly nothing", "increase the values", then "the sparks are not instant
                // and the radius is too big": 1.5 m, full strength at once, then a very quick fade
                fl.gain = 3.2f; /* then "slightly less bright": 3.6 -> 3.2 */ // owner: "bullet sparks are still missing" - made and in a slot, but too faint and too brief to see; then "slightly more light for the bullet sparks": 3.0 -> 3.6
                {   // close to the eye (rounds hitting the player's cover): a quarter at 0.8 m, full from 3 m
                    float ex = p[0] - g_vp_eye[0], ey = p[1] - g_vp_eye[1], ez = p[2] - g_vp_eye[2];
                    float de = sqrtf(ex * ex + ey * ey + ez * ez);
                    fl.gain *= std::fmin(std::fmax(0.25f + 0.75f * (de - 0.8f) / 2.2f, 0.25f), 1.0f);
                }
                fl.reach = 2.3f; // (was 2.0: "slightly more light")
                fl.spark = true;
                fl.r = 0.6f + 0.8f * col[0], fl.g = 0.5f + 0.7f * col[1], fl.b = 0.3f + 0.5f * col[2];
                fl.rise_ms = 0, fl.hold_ms = 33, fl.decay_ms = 40, fl.life_ms = 170; // owner: "fade out slower" // full for 2 frames, then a very quick fade
                add_world_light(fl, false);
                g_spark_stat[0]++;
            }
            Glow &g = g_glow[best];
            if (f - g.seen > 3 && f - g.kept > 3) g.born = f; // a gap on screen: it starts over (continuous presence counts; out of view it was kept)
            for (int k = 0; k < 3; k++) g.pos[k] += (p[k] - g.pos[k]) * 0.3f, g.col[k] = col[k];
            // owner: "its still flashing in some spot" - enemy rounds hitting by a steady glow (mission 0's window,
            // -11 1 57) added their sparks to it: its level jumped and its flicker made it a "fire" that lit the room on
            // and off. While a glow gets bursts after shots (and 1 s after; shot_f), its kind and level stay as they
            // were; the sparks have their own flashes. A new glow starts that way too (shot_f = its birth).
            // owner: "make every fire sprite have a strobing orange glint, in mission 0 only the first fire with the car
            // had a glint": in a firefight the fires are born "after a shot" and their own flicker keeps counting as
            // spark bursts, so they stayed sparky. A glow present for 2 s on end is a fire or a lamp, shots or not.
            // (v13r: also next to gunfire - mission 5's ceiling-lamp bulbs stayed "sparky" through a firefight and gave
            // no glint; muzzle-flash sprites come in bursts, and a gap of 3 frames starts a glow over, so they never last)
            const bool burning = f - g.born >= 120 && !g.follow;
            if (f - g.shot_f > 60 || burning) {
                if (f - g.born > 0) g.flick += (std::fabs(level - g.level) - g.flick) * 0.05f; // how much it flickers (fires: a lot)
                if (g.flick > 0.008f) g.fire = true; // fire or halo, with hysteresis: it cannot flip from frame to frame
                else if (g.flick < 0.002f && !g.firetex) g.fire = false; // fire particles stay a fire
                g.level += (level - g.level) * 0.5f; // fires: the particle sum changes each frame - a flicker of its own
            } else g.level += (level - g.level) * (level < g.level ? 0.5f : 0.02f); // under fire: falls, rises slowly
            g.reach = reach;
            g.seen = f;
            g.lastw = a.w;
            g.basey += (a.lo[1] - g.basey) * (a.lo[1] < g.basey ? 0.3f : 0.02f); // the emitter: the lowest particle (slow to rise)
            if (g.sparky && ((f - g.shot_f > 60 && f - g.born >= 30) || burning)) g.sparky = false; // glows on: a fire
        }
    }
    uint32_t alive = 0;
    for (Glow &g : g_glow) {
        if (!g.used) continue;
        // a lasting glow (2 s, not sparky) out of view is kept as it was (the game draws no sprites off screen: it died
        // when the player looked away and came back seconds later); it fades only when on screen and not drawn
        const bool effect_now = g.effect_f && f - g.effect_f < 600; // an effect's sprites (10 s): not held out of view
        if (!g.sparky && !g.follow && !effect_now && f - g.born >= 120 && f - g.seen > 2 && f - g.seen < 3600) {
            float v[3];
            const bool in_view = world_to_view(g.pos, v) && v[2] > 0.5f && fabsf(v[0]) < v[2] * g_inv_p00 * 1.05f && fabsf(v[1]) < v[2] * g_inv_p11 * 1.05f;
            if (!in_view) { g.kept = f; g.kept_n++; alive++; continue; } // (60 s at most since last drawn: then a new level)
        }
        if (f - g.seen > 2) g.level *= 0.7f; // its sprites stopped: fade out
        if (f - g.seen > 30 || g.level < 0.01f) {
            static const bool glog = getenv("BLACK_PPL_GLOWLOG") != nullptr; // tests: each lit glow's life when it ends
            static uint32_t ng;
            if (glog && (g.lit || f - g.first >= 60) && ng++ < 400)
                logf("[ppl] glow ended at %.1f %.1f %.1f: %.1f s, lit %u frames, kept out of view %u, %s%s%s hue %.2f %.2f %.2f", g.pos[0], g.pos[1], g.pos[2], (f - g.first) / 60.0f, g.lit,
                     g.kept_n, g.effect ? "made by an effect" : "steady from the start", g.fire ? " fire" : "", g.firetex ? "(blast)" : "", g.col[0], g.col[1], g.col[2]);
            g.used = false;
            continue;
        }
        alive++;
    }
    g_glow_stat[2] = alive;
}

// The wall gate of lamps and lasting glows (owner: "the fire that is far off the room is causing glint flash inside
// the room"). The wall check's share (rays from the light to points around the camera) is smoothed, then switched
// with hysteresis - on above 0.35, off below 0.15 - and the light fades in / out over ~0.3 s. Unlike v12b's direct
// multiply, the share's frame-to-frame jumps as the camera moves never reach the light.
static float wall_gate(float t, float &vis, bool &on, float &gate)
{
    if (t >= 0.0f) vis = vis < 0.0f ? t : vis + (t - vis) * 0.05f; // owner: window glints flickered (lamps outside the room): slower
    if (vis >= 0.0f) {
        if (vis > 0.35f) on = true;
        else if (vis < 0.15f) on = false;
    }
    gate += ((on ? 1.0f : 0.0f) - gate) * 0.04f;
    return gate;
}


// ---- The game's own effect emitters (v12r) ----
// Owner: "flame glint didnt work at all, can we identify every emitters on the level". BLACK's effects (fires, smoke,
// fireballs, sparks, muzzle flashes) are instances in one manager, *0x2D1990 + 0x68AF0 (FUN_001780b0 -> FUN_00176950,
// ESI). Spawns are queued by FUN_0015f180 (+0x15000, count +0x1A018) and made live by FUN_00176620; the live list is
// the first [+0x1A008] (u16) entries of the u16 index array at [+0x1A000]; instance = manager + index * 0x70: up to 8
// sub-emitter pointers at +0x00, its 4x4 placement at +0x20 (position +0x50), its effect definition at +0x60. The
// manager's +0x1A00C points back at the system (checked).
// A FIRE is a live emitter older than 1 s with orange particles rising above it (within 3 m sideways, 1 m below to 6 m
// above): it gets a steady, strobing orange light 4 m above its origin (owner: "4m above the point of origin").
struct Emitter { uint32_t inst, def, born, seen, obj; float pos[3], score, maxscore, vis, gate; bool used, on, fire, impact, flame; char name[16]; };
Emitter g_em[128];
uint32_t g_em_live, g_em_fires, g_em_attached; // (g_em_ok: above, by g_glow_now)

// A live effect emitter (this frame's or the last) that is not a flame near p: within 6 m of an explosion (EX_*: its
// debris flies), 3 m of any other (impacts, muzzle flashes, smoke ...). Flames are fires (their sites give the light).
// A live explosion / burst effect (EX_*: grenades, a shot lamp's electrical burst EX_G_ELEC ...) within 6 m of p
static bool near_burst_emitter(const float p[3], uint32_t f)
{
    if (!g_em_ok) return false;
    for (const Emitter &e : g_em) {
        if (!e.used || f - e.seen > 1 || !(e.name[0] == 'E' && e.name[1] == 'X' && e.name[2] == '_')) continue;
        const float dx = e.pos[0] - p[0], dy = e.pos[1] - p[1], dz = e.pos[2] - p[2];
        if (dx * dx + dy * dy + dz * dz < 36.0f) return true;
    }
    return false;
}

static bool near_effect_emitter(const float p[3], uint32_t f)
{
    static const bool off = getenv("BLACK_PPL_EFFECTGLOW") && getenv("BLACK_PPL_EFFECTGLOW")[0] == '0'; // tests: the old rule (sparky only)
    if (!g_em_ok || off) return false;
    for (const Emitter &e : g_em) {
        if (!e.used || e.flame || f - e.seen > 1) continue;
        const float r = e.name[0] == 'E' && e.name[1] == 'X' && e.name[2] == '_' ? 6.0f : 3.0f;
        const float dx = e.pos[0] - p[0], dy = e.pos[1] - p[1], dz = e.pos[2] - p[2];
        if (dx * dx + dy * dy + dz * dz < r * r) return true;
    }
    return false;
}
// Effect instances live only a few seconds (mission 0: all under 5 s) - a burning fire is effects respawned at one spot.
// A fire SITE is a place where orange-rising emitters keep appearing: it burns from 0.5 s after it starts, and fades
// out over 2 s after the last one (the light: 4 m above it, strobing).
// owner: "make it 3x less big" (a ground pool ~5.3 m across), "bring it ... to 6m high", then "from 6m to 4.5m":
// 4.5 m above the flames' base with a reach of 7 m keeps that pool (sqrt(7^2 - 4.5^2) = 5.4 m)
// owner: "lower the glint from 4.5m to 2m": 2 m up, reach 5.8 m keeps the same pool (sqrt(5.8^2 - 2^2) = 5.4 m)
constexpr float kFireReach = 5.8f, kFireUp = 2.0f;
// owner: "if the flame emitters dies the glint dies with it ... the glint need to recognise its parent flame emitter":
// an emitter-born site keeps its parent (the effect instance + definition); the frame the parent leaves the game's
// live lists the site is marked dead and fades out in kFireDie frames (1/4 s)
constexpr uint32_t kFireDie = 15;
// owner: "the flame were gone but the glint stayed ... the emitters doesnt die right away", then "6s before the emitters
// dies": the glint ends 6 s before its emitter's end. The end is known ahead (BLACK_PPL_FLDUMP, mission 4): each of the
// instance's particle systems (pointers at +0x00..+0x1C, 1 once ended) holds its start time (+0x48), the game clock
// (+0x4C) and its lifetime (+0xA4), in seconds - FL_G_ISE_M02: 18.9 s (ps0, the emitter died at 18.7 s) and 10.7 s (ps1)
// then "youre maybe right for 7.6 sec": 7.6 s (FL_G_ISE_M02's flame system, ps1, ends ~7.6-8 s before the emitter)
constexpr float kFireEarly = 8.6f; // owner: "alright let make it 8.2s", then "lets settle for 8.6s"
// seconds until the effect instance ends (its last particle system), or -1 when not known
float effect_time_left(uint32_t inst)
{
    uint32_t sub[8];
    if (!safe_read(sub, inst, sizeof sub)) return -1.0f;
    float end = -1.0f, now = 0.0f;
    bool any = false;
    for (uint32_t ps : sub) {
        if (ps < 0x80000000u || ps >= 0x84000000u) continue;
        float t[2], life;
        if (!safe_read(t, ps + 0x48, 8) || !safe_read(&life, ps + 0xA4, 4)) continue;
        if (!(std::isfinite(t[0]) && std::isfinite(t[1]) && std::isfinite(life)) || life <= 0.0f || life > 3600.0f) return -1.0f; // endless: unknown
        end = std::fmax(end, t[0] + life), now = t[1], any = true;
    }
    return any ? end - now : -1.0f;
}
// The game's particle texture table (BLACK_PPL_FLDUMP, mission 4): 16-byte entries {texture, 0, id, 0} with ids in
// order (0x22 -> 81F2D280, 0x23 -> 81F2D880 = the flame texture, 0x24 -> 81F2DB00); a particle system's definition
// (+0x40) starts with that id in its high 16 bits. Found by a memory scan for a drawn fire texture's entry, kept while
// its entries still read back.
uint32_t g_ptex_base; // the entry of g_ptex_id0
uint32_t g_ptex_id0, g_ptex_n;
uint32_t g_ptex_scan_frame = 0xFFFFFFFFu;
static bool ptex_entry(uint32_t a, uint32_t &tex, uint32_t &id)
{
    uint32_t e[4];
    if (!safe_read(e, a, 16) || e[1] || e[3] || e[2] >= 0x1000 || e[0] < 0x80000000u || e[0] >= 0x84000000u) return false;
    tex = e[0], id = e[2];
    return true;
}
static void ptex_find(uint32_t f)
{
    if (g_ptex_scan_frame != 0xFFFFFFFFu && f - g_ptex_scan_frame < 3600) return; // at most every 60 s (a full scan: ~25 ms)
    g_ptex_scan_frame = f;
    g_ptex_n = 0;
    static uint32_t chunk[16384];
    for (uint32_t base = 0x80000000u; base < 0x84000000u; base += sizeof chunk) {
        if (!safe_read(chunk, base, sizeof chunk)) continue;
        for (uint32_t i = 0; i + 8 <= 16384; i++) {
            if (chunk[i + 1] || chunk[i + 3] || chunk[i + 5] || chunk[i + 7] || chunk[i + 2] >= 0x1000 || chunk[i + 6] != chunk[i + 2] + 1) continue;
            if (tex_fire_known(chunk[i]) != 1) continue; // the entry of a drawn fire texture, followed by the next id
            uint32_t a = base + i * 4, tex, id, want = chunk[i + 2];
            while (ptex_entry(a - 16, tex, id) && id + 1 == want) a -= 16, want = id; // back to the first entry
            uint32_t n = 0, b = a, prev = 0;
            while (ptex_entry(b, tex, id) && (n == 0 || id == prev + 1)) prev = id, b += 16, n++;
            g_ptex_base = a, g_ptex_n = n;
            ptex_entry(a, tex, g_ptex_id0);
            logf("[ppl] particle texture table at %08X: ids %u..%u", a, g_ptex_id0, g_ptex_id0 + n - 1);
            return;
        }
    }
}
static uint32_t ptex_for(uint32_t id, uint32_t f)
{
    uint32_t tex, eid;
    for (int pass = 0; pass < 2; pass++) {
        if (g_ptex_n && id >= g_ptex_id0 && id < g_ptex_id0 + g_ptex_n && ptex_entry(g_ptex_base + (id - g_ptex_id0) * 16, tex, eid) && eid == id)
            return tex;
        if (pass == 0) ptex_find(f);
    }
    return 0;
}
// a new fire site's parent, one line: each particle system's texture id, texture, fire or not, emission time, lifetime
void parent_systems_log(uint32_t id, uint32_t inst, const char *name)
{
    static uint32_t lines;
    if (lines >= 300) return;
    lines++;
    const uint32_t f = g_frame_count.load();
    uint32_t sub[8];
    if (!safe_read(sub, inst, sizeof sub)) return;
    char buf[900];
    int w = snprintf(buf, sizeof buf, "[ppl] fire site #%u: parent %s (inst %08X):", id, name, inst);
    for (int k = 0; k < 8 && w < 820; k++) {
        if (sub[k] < 0x80000000u || sub[k] >= 0x84000000u) continue;
        uint32_t def = 0, head = 0;
        float t[2] = {}, emit = 0, life = 0;
        safe_read(&def, sub[k] + 0x40, 4), safe_read(t, sub[k] + 0x48, 8), safe_read(&life, sub[k] + 0xA4, 4);
        if (def >= 0x80000000u && def < 0x84000000u) safe_read(&head, def, 4), safe_read(&emit, def + 8, 4);
        const uint32_t tex = ptex_for(head >> 16, f);
        const int fire = tex ? tex_fire_known(tex) : -1;
        w += snprintf(buf + w, sizeof buf - w, " | ps%d id %u tex %08X %s emit %.1f life %.1f age %.1f", k, head >> 16, tex,
                      fire == 1 ? "FIRE" : fire == 0 ? "other" : "?", emit, life, t[1] - t[0]);
    }
    logf("%s", buf);
}
// seconds since the instance's last flame system (a fire texture) stopped emitting: start +0x48 + the definition's
// emission time (+0x08), against the clock +0x4C (FL_G_ISE_M02: flames emit 10 s, its other system 15 s); < 0 while
// one emits; -1e9 when no flame system of it is known
float parent_flames_since(uint32_t inst, bool *endless)
{
    if (endless) *endless = false;
    const uint32_t f = g_frame_count.load();
    uint32_t sub[8];
    if (!safe_read(sub, inst, sizeof sub)) return -1e9f;
    float stop = -1e30f, now = 0.0f;
    bool any = false;
    for (uint32_t ps : sub) {
        if (ps < 0x80000000u || ps >= 0x84000000u) continue;
        uint32_t def = 0, head = 0;
        float t[2], emit;
        if (!safe_read(&def, ps + 0x40, 4) || !safe_read(t, ps + 0x48, 8) || !safe_read(&head, def, 4) || !safe_read(&emit, def + 8, 4)) continue;
        now = t[1];
        const uint32_t tex = ptex_for(head >> 16, f);
        if (!tex || tex_fire_known(tex) != 1 || !std::isfinite(emit) || emit <= 0.0f) continue;
        if (emit > 3600.0f) { // "forever" (gas tanks: 31536000 s = a year): its flames end by being drawn no more
            if (endless) *endless = true;
            continue;
        }
        stop = std::fmax(stop, t[0] + emit), any = true;
    }
    return any ? now - stop : -1e9f;
}
// owner: "disable the glint if it doesnt emit anymore flame texture after 0.5s" / "the glint need to check its parent
// emitters": the parent's particle systems with a fire texture (parent_flames_since) are its flames; the glint ends
// 0.5 s after the last of them stops emitting. Without a known flame system the 8.6 s rule above stays.
constexpr float kFireAfterFlames = 0.5f;
// Endless flame systems (gas tanks: they "emit" forever while their flames are long gone - screenshots, mission 1):
// the glint checks the flame quads drawn at it instead; none for kFireQuiet frames while it is on screen -> it fades
// out (quiet); flames drawn there again bring it back. Off screen the game draws no particles: no verdict.
constexpr uint32_t kFireQuiet = 30;
struct FireSite { float pos[3], vis, gate, lit, qlv; uint32_t born, seen, id, hold, hits, pinst, pdef, dead, flame_f; bool used, on, gone, quiet; };
FireSite g_fs[32];
uint32_t g_fs_ids;

// A level fire drawn this frame (env_fire_capture): the site within 1.5 m (3 m up / down) is refreshed - its origin the
// lowest point seen - or a new one starts; kept 30 s after its last draw: a fire is drawn only while on screen, and its glow on what is in view must not go
// out when the fire itself is behind the camera (2 s made sites expire and come back: #289 in one run).
void fire_site_from_draw(const float p[3])
{
    const uint32_t f = g_frame_count.load();
    FireSite *site = nullptr, *fr = nullptr;
    for (FireSite &x : g_fs) {
        if (x.used) {
            float dx = x.pos[0] - p[0], dy = x.pos[1] - p[1], dz = x.pos[2] - p[2];
            if (dx * dx + dz * dz < 2.25f && dy > -3.0f && dy < 3.0f) { site = &x; break; }
        } else if (!fr) fr = &x;
    }
    if (!site) {
        if (!fr) return;
        site = fr;
        *site = FireSite{};
        site->used = true, site->born = f, site->vis = -1.0f, site->id = ++g_fs_ids, site->hold = 1800, site->hits = 1;
        memcpy(site->pos, p, 12);
        static int logged;
        if (logged++ < 60) logf("[ppl] level fire at %.1f %.1f %.1f (site #%u, texture %p)", p[0], p[1], p[2], site->id, (const void *)g_st.textures[0]);
    }
    // owner: "theres glint all over the place except the flame emitters" - burning debris flying from an explosion
    // left a trail of sites (one every 50 ms along its path). A site lights once drawn in place 90 frames (hits >= 90,
    // is the light's test: hits counts frames here, 2 = lit); a moving fire's sites never get there
    if (site->hits < 99 && site->seen != f) site->hits++;
    site->seen = f;
    if (site->hold < 1800) site->hold = 1800;
    site->pos[0] += (p[0] - site->pos[0]) * 0.05f, site->pos[2] += (p[2] - site->pos[2]) * 0.05f;
    if (p[1] < site->pos[1]) site->pos[1] = p[1];
}

// Owner's screenshots: fires with no glint (a burning wreck, debris fires). No flame effect there: they are level
// FIRE HAZARDS - their flames are drawn elsewhere, and the game sets off a small, invisible kind-13 explosion at the
// fire every few seconds (its burn). Owner's log: 35 kind-13 blasts in 300 s at a few fixed spots (-78 1 25 x8,
// -87 0 40 x5, -84 -3 40 x5, -153 -2 31 x3). Two of them within 2 m (60 s apart at most: some repeat only every
// ~40 s) make a fire site, kept 75 s after the last. Returns true when the spot is a known fire (its blast flash is then left out: no pop each time).
bool fire_hazard_note(const float p[3])
{
    const uint32_t f = g_frame_count.load();
    FireSite *site = nullptr, *fr = nullptr;
    for (FireSite &x : g_fs) {
        if (x.used) {
            float dx = x.pos[0] - p[0], dy = x.pos[1] - p[1], dz = x.pos[2] - p[2];
            if (dx * dx + dz * dz < 4.0f && dy > -2.5f && dy < 2.5f) { site = &x; break; }
        } else if (!fr) fr = &x;
    }
    if (site) {
        if (site->hits < 99) site->hits = f - site->seen <= 3600 ? site->hits + 1 : 1; // some repeat only every ~40 s
        site->seen = f;
        if (site->hold < 4500) site->hold = 4500;
        return site->hits >= 2;
    }
    if (!fr) return false;
    *fr = FireSite{};
    fr->used = true, fr->born = f, fr->seen = f, fr->vis = -1.0f, fr->id = ++g_fs_ids, fr->hold = 4500, fr->hits = 1;
    memcpy(fr->pos, p, 12);
    return false;
}

// Once per definition: the readable strings in its first 0x300 bytes and in the first 64 bytes behind each pointer
// it holds - the effect's name (level data lists fxfire, fxfiresmoke, fxfirelitsmoke, fxpetrolexp, fxgasbang ...)
void name_effect_def(uint32_t def)
{
    static uint32_t seen[96];
    static int ns;
    for (int i = 0; i < ns; i++)
        if (seen[i] == def) return;
    if (ns >= 96) return;
    seen[ns++] = def;
    static uint8_t buf[0x300];
    if (!safe_read(buf, def, sizeof buf)) return;
    char out[1500];
    int w = snprintf(out, sizeof out, "[ppl] effect def %08x:", def);
    auto strings = [&](const uint8_t *b, int n, uint32_t base) {
        int run = 0;
        for (int i = 0; i <= n && w < 1400; i++) {
            const bool pr = i < n && b[i] >= 0x20 && b[i] < 0x7F;
            if (pr) { run++; continue; }
            if (run >= 4) w += snprintf(out + w, sizeof out - w, " [%x] \"%.*s\"", base + (i - run), run > 40 ? 40 : run, (const char *)b + i - run);
            run = 0;
        }
    };
    strings(buf, sizeof buf, 0);
    for (int o = 0; o + 4 <= (int)sizeof buf && w < 1400; o += 4) {
        uint32_t ptr;
        memcpy(&ptr, buf + o, 4);
        if (ptr < 0x80000000u || ptr >= 0x84000000u) continue;
        uint8_t tb[64];
        if (!safe_read(tb, ptr, sizeof tb)) continue;
        const int before = w;
        w += snprintf(out + w, sizeof out - w, " | +%x->", o);
        const int mark = w;
        strings(tb, sizeof tb, 0);
        if (w == mark) w = before; // nothing readable there
    }
    logf("%s", out);
}

// One spark flash per bullet impact (owner: "one light per emitter"): each hit makes one impact effect instance
// (IM_G_MET_M90 metal, IM_G_CON_M90 concrete, ...); the frame a new one appears in the live list, one flash at it.
// Not: hits on people (IM_A_*, blood) and the soft ground (water, mud, dirt, sand: splashes and dust). The tracker
// (g_em) has 128 slots and heavy fire keeps ~300 impacts alive: this keeps its own set of instances already seen.
struct ImpactSeen { uint32_t inst, def, seen; };
static ImpactSeen g_imp[2048];
static uint32_t g_imp_scan; // the last frame scanned (a gap: everything is taken as old, no burst of flashes)
static int impact_kind(uint32_t def) // 1 = sparks, 0 = no flash
{
    static std::unordered_map<uint32_t, int> kind;
    auto it = kind.find(def);
    if (it != kind.end()) return it->second;
    char nm[16] = {};
    int k = 0;
    // owner: "it seems to lit even when theres no metal sparks": metal only (IM_G_MET_*). Mission 4: 269 metal hits,
    // 82 concrete, 25 glass, 20 wood, 3 tree - concrete / glass / wood throw dust and chips, no sparks
    if (safe_read(nm, def, 15) && !strncmp(nm, "IM_G_MET", 8)) k = 1;
    kind.emplace(def, k);
    return k;
}
static void spark_flash_at(const float at[3])
{
    // owner: "gun flash light seems to skip wall check now": a spark flash has no wall check (it sits on the wall it
    // hit), and rounds hitting metal behind a wall flashed into the player's room. One line test from the eye to the
    // spark (0.4 m short of it): blocked -> no flash.
    {
        uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
        float d[3] = {at[0] - g_vp_eye[0], at[1] - g_vp_eye[1], at[2] - g_vp_eye[2]};
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len > 1.0f && world >= 0x80000000u && world < 0x84000000u) {
            float to[3];
            for (int k = 0; k < 3; k++) to[k] = g_vp_eye[k] + d[k] * (len - 0.4f) / len;
            const float fr = line_fraction(g_vp_eye, to, world, world + 0x30);
            if (fr > 0.0f && fr < 0.97f) return;
        }
    }
    WorldLight fl = {};
    // a little off the surface toward the eye: on the surface the wall it hit would face it edge-on (no light)
    float ex = g_vp_eye[0] - at[0], ey = g_vp_eye[1] - at[1], ez = g_vp_eye[2] - at[2];
    float de = sqrtf(ex * ex + ey * ey + ez * ez);
    const float off = de > 0.5f ? 0.3f / de : 0.0f;
    fl.pos[0] = at[0] + ex * off, fl.pos[1] = at[1] + ey * off, fl.pos[2] = at[2] + ez * off;
    fl.at = g_glow_now;
    fl.gain = 2.1f * std::fmin(std::fmax(0.25f + 0.75f * (de - 0.8f) / 2.2f, 0.25f), 1.0f); // as the sprite flashes; owner: "make the light less bright": 3.2 -> 2.6, then "20 % less bright again": 2.1
    fl.reach = 2.3f;
    fl.spark = true;
    fl.r = 1.32f, fl.g = 0.95f, fl.b = 0.5f; // the spark texture's warm white (0.89 0.63 0.37)
    fl.rise_ms = 0, fl.hold_ms = 33, fl.decay_ms = 40, fl.life_ms = 170;
    add_world_light(fl, false);
    g_spark_stat[0]++;
}
static void impact_flashes(uint32_t f, uint32_t mgr, const uint16_t *idx, uint32_t cnt)
{
    const bool warm = g_imp_scan == f - 1;
    g_imp_scan = f;
    if (f % 600 == 0) { // drop the ones gone (keeps the probe chains short): rebuild with the live ones
        static ImpactSeen keep[2048];
        int nk = 0;
        for (ImpactSeen &x : g_imp)
            if (x.inst && f - x.seen <= 1) keep[nk++] = x;
        memset(g_imp, 0, sizeof g_imp);
        for (int i = 0; i < nk; i++) {
            uint32_t h = ((keep[i].inst >> 4) * 2654435761u ^ keep[i].def) & 2047;
            while (g_imp[h].inst) h = (h + 1) & 2047;
            g_imp[h] = keep[i];
        }
    }
    int flashes = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        if (idx[i] >= 768) continue;
        const uint32_t inst = mgr + idx[i] * 0x70u;
        uint32_t def = 0;
        if (!safe_read(&def, inst + 0x60, 4) || def < 0x80000000u || def >= 0x84000000u) continue;
        uint32_t h = ((inst >> 4) * 2654435761u ^ def) & 2047, free_h = ~0u;
        bool found = false;
        for (int probe = 0; probe < 2048; probe++, h = (h + 1) & 2047) {
            ImpactSeen &x = g_imp[h];
            if (!x.inst) { if (free_h == ~0u) free_h = h; break; }
            if (x.inst == inst && x.def == def && f - x.seen <= 1) { x.seen = f, found = true; break; }
            if (free_h == ~0u && f - x.seen > 1) free_h = h; // gone: reusable
        }
        if (found || free_h == ~0u) continue;
        g_imp[free_h] = {inst, def, f};
        if (!warm || flashes >= 24 || impact_kind(def) != 1) continue; // (a cap for a frame of many hits)
        float m[3];
        if (!safe_read(m, inst + 0x50, 12) || !std::isfinite(m[0]) || !std::isfinite(m[1]) || !std::isfinite(m[2])) continue;
        spark_flash_at(m);
        flashes++;
    }
}

void update_emitters(uint32_t f)
{
    if (!ppl_level()) { g_em_ok = false; return; }
    static uint32_t done;
    if (done == f) return;
    done = f;
    g_em_ok = false;
    const uint32_t sys = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D1990); // the effects system (FUN_001edc20 / FUN_001f1080 pass it to FUN_001780b0)
    if (sys < 0x80000000u || sys >= 0x84000000u) {
        static int logged;
        if (f % 120 == 0 && logged++ < 8) logf("[ppl] emitters: no system (*0x2D1990 = %08x)", sys);
        return;
    }
    const uint32_t mgr = sys + 0x68AF0u;
    uint32_t back = 0, arr = 0;
    uint16_t cnt = 0;
    bool rb = safe_read(&back, mgr + 0x1A00C, 4);
    bool rc = safe_read(&cnt, mgr + 0x1A008, 2);
    bool ra = safe_read(&arr, mgr + 0x1A000, 4);
    if (!rb || back != sys || !rc || cnt > 768 || !ra) {
        static int logged;
        if (f % 120 == 0 && logged++ < 8)
            logf("[ppl] emitters: manager check failed - system %08x, manager %08x, back %08x (%d), count %u (%d), index array %08x (%d)", sys, mgr, back,
                 rb, cnt, rc, arr, ra);
        return;
    }
    static uint16_t idx[768];
    if (cnt && !safe_read(idx, arr, cnt * 2u)) return;
    g_em_ok = true;
    impact_flashes(f, mgr, idx, cnt);
    // owner: "put the sparks on the LOW setting of LIGHTING if it doesnt cost much": LOW reads the list for the metal
    // impacts' flashes (above) and stops here - no fires, glows or lamps (MED)
    if (!ppl_med()) { g_em_ok = false; return; }
    g_em_live = cnt;
    auto take = [&](uint32_t inst, uint32_t obj) {
        uint32_t def = 0;
        float m[3];
        if (!safe_read(&def, inst + 0x60, 4) || !safe_read(m, inst + 0x50, 12)) return;
        if (obj >= 0x80000000u && obj < 0x84000000u) { // attached: it rides on its object (position +0xA0)
            float op[3];
            if (safe_read(op, obj + 0xA0, 12) && std::isfinite(op[0])) memcpy(m, op, 12);
        } else obj = 0;
        if (!(std::isfinite(m[0]) && std::isfinite(m[1]) && std::isfinite(m[2]))) return;
        Emitter *e = nullptr, *fr = nullptr;
        for (Emitter &x : g_em) {
            if (x.used && x.inst == inst && x.def == def) { e = &x; break; }
            if (!x.used && !fr) fr = &x;
        }
        if (!e) {
            if (!fr) return;
            e = fr;
            *e = Emitter{};
            e->obj = obj;
            e->used = true, e->inst = inst, e->def = def, e->born = f, e->vis = -1.0f;
            name_effect_def(def); // owner: "do we know the name of which emitter is activated for the flame"
            // the definition's name at +0 (IM_G_MET_M90 = an impact on metal, EX_G_RPG = an explosion, ...)
            if (!safe_read(e->name, def, 15)) e->name[0] = 0;
            e->name[15] = 0;
            for (char &ch : e->name)
                if (ch && (ch < 0x20 || ch >= 0x7F)) ch = 0;
            // owner: "the flame effect seems to spawn near where the bullet lands": IM_* = bullet impacts, never fires
            e->impact = (e->name[0] == 'I' && e->name[1] == 'M' && e->name[2] == '_') ||
                        (e->name[0] == 'M' && e->name[1] == 'Z' && e->name[2] == '_'); // MZ_* = muzzle flashes (attached to shooters)
            // FL_* = FLAMES (owner's run: FL_W_CAR_M01 on each burning car, up to 249 s; FL_W_FIR_M05, a fire, 56 s)
            e->flame = e->name[0] == 'F' && e->name[1] == 'L' && e->name[2] == '_';
        }
        e->seen = f;
        memcpy(e->pos, m, 12);
    };
    for (uint32_t i = 0; i < cnt; i++)
        if (idx[i] < 768) take(mgr + idx[i] * 0x70u, 0);
    // The ATTACHED effects (owner: no car fire was in the list above): FUN_00169960 (the explosion's call when it
    // belongs to an object) queues them on a second manager, system + 0x65690, updated by FUN_00176bd0: live list =
    // the first [+0x3448] (u16) entries of the u16 index array at [+0x3440]; instance = A + index * 0x70 (as above),
    // its object at A + 0x2300 + index * 4 (position +0xA0), the attach mode at A + 0x2440 + index * 4.
    {
        const uint32_t A = sys + 0x65690u;
        uint16_t acnt = 0;
        uint32_t aarr = 0;
        static uint16_t aidx[80];
        if (safe_read(&acnt, A + 0x3448, 2) && acnt <= 80 && safe_read(&aarr, A + 0x3440, 4) && aarr >= 0x80000000u && aarr < 0x84000000u &&
            (!acnt || safe_read(aidx, aarr, acnt * 2u))) {
            g_em_attached = acnt;
            for (uint32_t i = 0; i < acnt; i++) {
                if (aidx[i] >= 80) continue;
                uint32_t obj = 0;
                safe_read(&obj, A + 0x2300 + aidx[i] * 4u, 4);
                take(A + aidx[i] * 0x70u, obj);
            }
        }
    }
    // what rose above each one last frame
    const int b = (f - 1) & 1;
    const bool have = g_fq_frame[b] == f - 1;
    uint32_t fires = 0;
    for (Emitter &e : g_em) {
        if (!e.used) continue;
        if (e.seen != f) { e.used = false; continue; }
        int nq = 0;
        if (have)
            for (int q = 0; q < g_fq_n[b]; q++) {
                const float *p = g_fq[b][q];
                float dx = p[0] - e.pos[0], dy = p[1] - e.pos[1], dz = p[2] - e.pos[2];
                if (dx * dx + dz * dz < 9.0f && dy > -1.0f && dy < 6.0f) nq++;
            }
        e.score += ((nq > 8 ? 8 : nq) / 8.0f - e.score) * 0.1f;
        e.maxscore = std::fmax(e.maxscore, e.score);
        if (f - e.born >= 60 && e.score > 0.15f) e.fire = true;
        else if (e.score < 0.05f) e.fire = false;
        if (e.fire) fires++;
        // a fire site: join the one within 3 m (6 m up / down), or start one. Only emitters 1 s old or more: the
        // impact effect (81f03a80 on mission 0: orange, never past 1.2 s) must not start sites where the player shoots
        // not at the player (the gun's own effects: mission 0 made a "fire" where the player stood) or at a shooter
        const float cx = e.pos[0] - g_vp_eye[0], cy = e.pos[1] - g_vp_eye[1], cz = e.pos[2] - g_vp_eye[2];
        const bool at_player = cx * cx + cy * cy + cz * cz < 9.0f;
        // owner: "the flame effect seems to spawn near where the bullet lands" - impact effects live up to ~4 s; the
        // owner's run: the car fires' instances lived ~40 s. A fire: alive 4 s or more, orange above it at some point.
        // a flame effect (FL_*) is a fire from its first 1/4 s; others need 4 s and orange above them
        // owner: "the glint show after almost every single explosion while it should appears at each flame emitters":
        // only FL_* (flame) effects make fire sites now - the orange / 4 s rule also took explosion effects (EX_G_GRD ...)
        if (e.flame && f - e.born >= 15 && !at_player) {
            FireSite *site = nullptr, *fr = nullptr;
            for (FireSite &x : g_fs) {
                // one site per flame emitter, found by its parent (was: by position, within 1 m)
                if (x.used) {
                    // an ended site stays bound (no new site for its emitter) until the emitter is gone
                    if (x.pinst == e.inst && x.pdef == e.def) { site = &x; break; }
                } else if (!fr) fr = &x;
            }
            if (!site && fr) {
                site = fr;
                *site = FireSite{};
                site->used = true, site->born = f, site->vis = -1.0f, site->id = ++g_fs_ids, site->hold = 120, site->hits = 99;
                site->pinst = e.inst, site->pdef = e.def, site->flame_f = f, site->qlv = 1.0f;
                memcpy(site->pos, e.pos, 12);
            }
            if (site) {
                site->seen = f;
                for (int k = 0; k < 3; k++) site->pos[k] += (e.pos[k] - site->pos[k]) * 0.05f;
                if (e.pos[1] < site->pos[1]) site->pos[1] = e.pos[1]; // the origin: the lowest
            }
        }
    }
    // the parent check: an emitter-born site whose emitter is gone this frame dies with it
    for (FireSite &x : g_fs) {
        if (!x.used || !x.pinst) continue;
        bool alive = false;
        for (const Emitter &e : g_em)
            if (e.used && e.seen == f && e.inst == x.pinst && e.def == x.pdef) { alive = true; break; }
        x.gone = !alive;
        static const bool pq_log = getenv("BLACK_PPL_FLDUMP") && getenv("BLACK_PPL_FLDUMP")[0] == '1';
        if (pq_log && (f - x.born) % 60 == 0) { // the quads drawn at the site last frame, per texture: count, mean colour
            const int pb = (f - 1) & 1;
            uint32_t tx[8] = {};
            int tn[8] = {}, nt = 0;
            float tc[8][4] = {};
            if (g_pq_frame[pb] == f - 1)
                for (int q = 0; q < g_pq_n[pb]; q++) {
                    const PartQuad &Q = g_pq[pb][q];
                    float dx = Q.p[0] - x.pos[0], dy = Q.p[1] - x.pos[1], dz = Q.p[2] - x.pos[2];
                    if (!(dx * dx + dz * dz < 16.0f && dy > -1.0f && dy < 8.0f)) continue;
                    int k = 0;
                    while (k < nt && tx[k] != Q.tex) k++;
                    if (k == nt) {
                        if (nt == 8) continue;
                        tx[nt++] = Q.tex;
                    }
                    tn[k]++, tc[k][0] += Q.c[0], tc[k][1] += Q.c[1], tc[k][2] += Q.c[2], tc[k][3] += Q.a;
                }
            char tb[700];
            int tw = 0;
            for (int k = 0; k < nt; k++)
                tw += snprintf(tb + tw, sizeof tb - tw, " | %08X%s x%d rgb %.2f %.2f %.2f a %.2f", tx[k], tex_fire_known(tx[k]) == 1 ? " FIRE" : "", tn[k],
                               tc[k][0] / tn[k], tc[k][1] / tn[k], tc[k][2] / tn[k], tc[k][3] / tn[k]);
            float cv[3] = {x.pos[0], x.pos[1] + 1.0f, x.pos[2]}, v[3];
            const bool vis = world_to_view(cv, v) && v[2] > 1.0f && fabsf(v[0]) < v[2] * g_inv_p00 && fabsf(v[1]) < v[2] * g_inv_p11;
            logf("[fld] site #%u age %.0fs %s:%s", x.id, (f - x.born) / 60.0f, vis ? "on screen" : "off screen", nt ? tb : " none");
        }
        if (alive && f - x.born == 120) // its particle systems exist by now (none in the first ~1 s)
            for (const Emitter &e : g_em)
                if (e.used && e.inst == x.pinst && e.def == x.pdef) { parent_systems_log(x.id, x.pinst, e.name); break; }
        if (x.dead) continue;
        // the parent's flames: seconds since its last flame system stopped emitting (< 0: still emitting); none known:
        // the 8.6 s rule
        bool endless = false;
        const float since_flames = alive ? parent_flames_since(x.pinst, &endless) : -1e9f;
        if (alive && endless) { // flames drawn at the site last frame?
            int nq = 0;
            if (have)
                for (int q = 0; q < g_fq_n[b] && !nq; q++) {
                    const float *pp = g_fq[b][q];
                    float dx = pp[0] - x.pos[0], dy = pp[1] - x.pos[1], dz = pp[2] - x.pos[2];
                    if (dx * dx + dz * dz < 16.0f && dy > -1.0f && dy < 8.0f) nq++;
                }
            if (nq) {
                if (x.quiet) {
                    static uint32_t bl;
                    if (bl++ < 200) logf("[ppl] fire site #%u: flames drawn again, glint back (age %.1fs)", x.id, (f - x.born) / 60.0f);
                }
                x.flame_f = f, x.quiet = false;
            } else if (!x.quiet && f - x.flame_f > kFireQuiet) {
                float cv[3] = {x.pos[0], x.pos[1] + 1.0f, x.pos[2]}, v[3];
                const bool on_screen = world_to_view(cv, v) && v[2] > 1.0f && v[2] < 60.0f && fabsf(v[0]) < v[2] * g_inv_p00 * 0.9f &&
                                       fabsf(v[1]) < v[2] * g_inv_p11 * 0.9f;
                if (on_screen) {
                    x.quiet = true;
                    static uint32_t ql;
                    if (ql++ < 200)
                        logf("[ppl] fire site #%u quiet: its flames are drawn no more (%.1fs), at %.1f %.1f %.1f, age %.1fs", x.id,
                             (f - x.flame_f) / 60.0f, x.pos[0], x.pos[1], x.pos[2], (f - x.born) / 60.0f);
                }
            }
        } else x.quiet = false;
        x.qlv += ((x.quiet ? 0.0f : 1.0f) - x.qlv) * 0.15f;
        const bool flames_known = since_flames > -1e8f;
        const float left = alive && !flames_known ? effect_time_left(x.pinst) : -1.0f;
        const bool ended = flames_known ? since_flames >= kFireAfterFlames : (left >= 0.0f && left < kFireEarly);
        if (alive && !ended) x.seen = f; // its parent burns: so does the site (also while the player stands in it)
        else {
            x.dead = f ? f : 1;
            static uint32_t died_lines;
            if (died_lines++ < 200)
                logf("[ppl] fire site #%u ended (%s, inst %08X) at %.1f %.1f %.1f after %.1fs", x.id,
                     !alive ? "its emitter died" : flames_known ? "its emitter's flames stopped 0.5 s ago" : "its emitter ends in 8.6 s", x.pinst, x.pos[0], x.pos[1], x.pos[2], (f - x.born) / 60.0f);
        }
    }
    {   // BLACK_PPL_FLDUMP=1 (diagnostic): each flame emitter's instance (0x70) and its particle systems (first 0xC0
        // bytes each), every 1/2 s - to find what tells its flames are gone (owner: "the flame were gone but the glint stayed")
        static const bool on = getenv("BLACK_PPL_FLDUMP") && getenv("BLACK_PPL_FLDUMP")[0] == '1';
        static uint32_t lines;
        if (on && f % 30 == 0 && lines < 20000)
            for (const Emitter &e : g_em) {
                if (!e.used || !e.flame || e.seen != f) continue;
                uint32_t q[28];
                if (!safe_read(q, e.inst, sizeof q)) continue;
                char hx[1400];
                int hw = 0;
                for (int i = 0; i < 28; i++) hw += snprintf(hx + hw, sizeof hx - hw, "%08x ", q[i]);
                logf("[fld] %08x %s age %.1f inst | %s", e.inst, e.name, (f - e.born) / 60.0f, hx), lines++;
                for (int k = 0; k < 8; k++) {
                    if (q[k] < 0x80000000u || q[k] >= 0x84000000u) continue;
                    uint32_t ps[128];
                    if (!safe_read(ps, q[k], sizeof ps)) continue;
                    static char hx2[1300];
                    hw = 0;
                    for (int i = 48; i < 128; i++) hw += snprintf(hx2 + hw, sizeof hx2 - hw, "%08x ", ps[i]);
                    logf("[fld] %08x %s age %.1f ps%d+c0 %08x | %s", e.inst, e.name, (f - e.born) / 60.0f, k, q[k], hx2), lines++;
                    hw = 0;
                    for (int i = 0; i < 48; i++) hw += snprintf(hx + hw, sizeof hx - hw, "%08x ", ps[i]);
                    logf("[fld] %08x %s age %.1f ps%d %08x | %s", e.inst, e.name, (f - e.born) / 60.0f, k, q[k], hx), lines++;
                    static bool scanned;
                    if (!scanned) { // where the flame texture handle is kept (a texture table indexed by the definitions' ids?)
                        scanned = true;
                        int hits = 0;
                        static uint32_t chunk[16384];
                        for (uint32_t base = 0x80000000u; base < 0x84000000u && hits < 40; base += sizeof chunk) {
                            if (!safe_read(chunk, base, sizeof chunk)) continue;
                            for (uint32_t i = 0; i < 16384 && hits < 40; i++)
                                if (chunk[i] == 0x81F2D880u || chunk[i] == 0x81F2DB00u || chunk[i] == 0x80C98180u) {
                                    uint32_t nb[8] = {};
                                    safe_read(nb, base + i * 4 - 16, 32);
                                    logf("[fld] tex %08x at %08x | %08x %08x %08x %08x [%08x] %08x %08x %08x", chunk[i], base + i * 4, nb[0], nb[1], nb[2], nb[3], nb[4], nb[5], nb[6], nb[7]);
                                    hits++;
                                }
                        }
                    }
                    static uint32_t seen_def[64];
                    static int nsd;
                    const uint32_t pd = ps[16];
                    bool known = false;
                    for (int i = 0; i < nsd; i++) known |= seen_def[i] == pd;
                    if (!known && nsd < 64 && pd >= 0x80000000u && pd < 0x84000000u) { // the system's definition, and one level of pointers in it
                        seen_def[nsd++] = pd;
                        uint32_t d[32];
                        if (safe_read(d, pd, sizeof d)) {
                            hw = 0;
                            for (int i = 0; i < 32; i++) hw += snprintf(hx + hw, sizeof hx - hw, "%08x ", d[i]);
                            logf("[fld] psdef %08x (%s ps%d) | %s", pd, e.name, k, hx), lines++;
                            for (int i = 0; i < 32; i++) {
                                if (d[i] < 0x80000000u || d[i] >= 0x84000000u || d[i] == pd) continue;
                                uint32_t g[32];
                                if (!safe_read(g, d[i], sizeof g)) continue;
                                char nm[33] = {};
                                memcpy(nm, g, 32);
                                for (char &ch : nm) if (ch && (ch < 0x20 || ch >= 0x7F)) ch = '.';
                                hw = 0;
                                for (int j = 0; j < 32; j++) hw += snprintf(hx + hw, sizeof hx - hw, "%08x ", g[j]);
                                logf("[fld]   psdef %08x +%02x -> %08x \"%s\" | %s", pd, i * 4, d[i], nm, hx), lines++;
                            }
                        }
                    }
                }
            }
    }
    for (FireSite &x : g_fs)
        if (x.used && (f - x.seen > x.hold || (x.dead && f - x.dead >= kFireDie && (x.gone || !x.pinst)))) x.used = false;
    g_em_fires = fires;
    static uint32_t last, lines;
    if (f - last >= 300 && lines < 200) { // census every 5 s
        last = f, lines++;
        char buf[1400];
        int w = snprintf(buf, sizeof buf, "[ppl] emitters: %u live + %u attached, %u fires |", g_em_live, g_em_attached, g_em_fires);
        int shown = 0;
        for (const Emitter &e : g_em)
            if (e.used && w < 1300 && shown < 14) {
                shown++;
                w += snprintf(buf + w, sizeof buf - w, " %s%s age %.1fs at %.1f %.1f %.1f orange %.2f%s |", e.name[0] ? e.name : "?",
                              e.obj ? " (on object)" : "", (f - e.born) / 60.0f, e.pos[0], e.pos[1], e.pos[2], e.score, e.fire ? " FIRE" : "");
            }
        logf("%s", buf);
        {   // the particle systems behind the effects (each instance: up to 8 at +0x00): pointer, its first 0x50 bytes,
            // and the name behind its definition pointer (+0x40) - to find the pool level fires live in
            static int dumps;
            for (const Emitter &e : g_em) {
                if (!e.used || dumps >= 40) continue;
                uint32_t sub[8];
                if (!safe_read(sub, e.inst, 32)) continue;
                for (int k = 0; k < 8 && dumps < 40; k++) {
                    if (sub[k] < 0x80000000u || sub[k] >= 0x84000000u) continue;
                    uint32_t q[20] = {};
                    if (!safe_read(q, sub[k], sizeof q)) continue;
                    char nm[17] = {};
                    if (q[16] >= 0x80000000u && q[16] < 0x84000000u) safe_read(nm, q[16], 16);
                    for (char &ch : nm)
                        if (ch && (ch < 0x20 || ch >= 0x7F)) ch = '.';
                    char hx[400];
                    int hw = 0;
                    for (int i = 0; i < 20; i++) hw += snprintf(hx + hw, sizeof hx - hw, "%08x ", q[i]);
                    logf("[ppl] particle system %08x (effect %s, slot %d): def name \"%s\" | %s", sub[k], e.name, k, nm, hx);
                    dumps++;
                }
            }
        }
        w = snprintf(buf, sizeof buf, "[ppl] attached effects:");
        for (const Emitter &e : g_em)
            if (e.used && e.obj && w < 1300)
                w += snprintf(buf + w, sizeof buf - w, " | %s on %08x age %.1fs at %.1f %.1f %.1f orange %.2f (max %.2f)%s", e.name[0] ? e.name : "?", e.obj,
                              (f - e.born) / 60.0f, e.pos[0], e.pos[1], e.pos[2], e.score, e.maxscore, e.fire ? " FIRE" : "");
        logf("%s", buf);
        // per definition: live count, oldest, mean orange score; fire sites
        struct DefSum { uint32_t def, n; float age, orange; const char *name; };
        DefSum ds[24];
        int nd = 0;
        for (const Emitter &e : g_em) {
            if (!e.used) continue;
            int j = 0;
            while (j < nd && ds[j].def != e.def) j++;
            if (j == nd) {
                if (nd == 24) continue;
                ds[nd++] = {e.def, 0, 0, 0, e.name};
            }
            ds[j].n++, ds[j].orange += e.score;
            ds[j].age = std::fmax(ds[j].age, (f - e.born) / 60.0f);
        }
        w = snprintf(buf, sizeof buf, "[ppl] emitter kinds:");
        for (int j = 0; j < nd && w < 1300; j++)
            w += snprintf(buf + w, sizeof buf - w, " | %s x%u oldest %.1fs orange %.2f", ds[j].name[0] ? ds[j].name : "?", ds[j].n, ds[j].age, ds[j].orange / ds[j].n);
        logf("%s", buf);
        w = snprintf(buf, sizeof buf, "[ppl] fire sites:");
        for (const FireSite &x : g_fs)
            if (x.used && w < 1300)
                w += snprintf(buf + w, sizeof buf - w, " | #%u at %.1f %.1f %.1f, %.1fs, last %.1fs ago", x.id, x.pos[0], x.pos[1], x.pos[2],
                              (f - x.born) / 60.0f, (f - x.seen) / 60.0f);
        logf("%s", buf);
    }
}

void frame_world_lights()
{
    static uint32_t frame = ~0u;
    uint32_t f = g_frame_count.load();
    if (f == frame) return;
    frame = f;
    double now = now_ms();
    collect_world_lights(now);
    // owner: "still delayed sparks": the glows (and their spark flashes) were updated after the world lights were
    // listed, so a flash missed its first frame and showed one frame later, already faded to ~30 %. First the glows.
    g_glow_now = now;
    update_glows(f);
    update_emitters(f);
    struct Cand { ViewLight v; float score; bool was; } c[512]; // was: picked last frame // 32 world lights + 24 glows + 128 lamps;
    int n = 0, live = 0, behind = 0, unplaced = 0;
    static int dg_cands, dg_sealed, dg_bfar, dg_bunpl; // (diagnostics: the per-second line)
    dg_bfar = dg_bunpl = 0;
    static const bool walls = !(getenv("BLACK_PPL_WALLS") && getenv("BLACK_PPL_WALLS")[0] == '0');
    int budget = 3;
    for (int i = 0; i < 32; i++) {
        WorldLight &l = g_wl[i];
        float lv = world_light_level(l, now);
        if (lv <= 0.01f) {
            // BLACK_PPL_ROUNDLOG=<weapon type> (tests; -1 all): each enemy round's light, when it has died - frames shown, frames waited for its wall check
            static const int rlog = getenv("BLACK_PPL_ROUNDLOG") ? atoi(getenv("BLACK_PPL_ROUNDLOG")) : 0; // a weapon type (-1: every one)
            if (rlog && i >= 16 && l.wtype > 0 && (rlog < 0 || rlog == l.wtype) && !l.reported && l.life_ms > 0 && now - l.at > l.life_ms) {
                l.reported = true;
                static uint32_t nr;
                if (nr++ < 400) logf("[ppl] round light (weapon type %d) at %.1f %.1f %.1f: shown %u frames, waited %u for its wall check (vis %.2f)", l.wtype, l.pos[0], l.pos[1], l.pos[2], l.shown, l.waited, l.vis);
            }
            continue;
        }
        live++;
        float v[3];
        if (!world_to_view(l.pos, v)) { unplaced++; continue; }
        float d2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (d2 > (l.reach + 60.0f) * (l.reach + 60.0f)) { behind++; continue; } // far beyond its reach from the eye
        if (walls && !l.spark) {
            float t = vis_for(l.pos, f, budget);
            if (t >= 0.0f) l.vis = l.vis < 0.0f ? t : l.vis + (t - l.vis) * 0.35f;
            if (l.vis < 0.0f) l.waited++;
            if (l.vis <= 0.02f) continue; // behind a wall, or not tested yet
            lv *= l.vis;
        }
        l.shown++;
        Cand &k = c[n++];
        memcpy(k.v.pos, v, 12);
        memcpy(k.v.wpos, l.pos, 12);
        k.v.reach = l.reach;
        k.v.col[0] = l.r * lv, k.v.col[1] = l.g * lv, k.v.col[2] = l.b * lv;
        k.v.steady = false; // explosions and gunfire: no fade-in (a flash must be at full strength at once)
        // (tests: BLACK_PPL_TEST_LAMP_REFLECT=1 makes the test lamp - the only light held for 1e9 ms - a lamp: reflections
        // only, its light taken as baked in; the lamps' shadow test)
        static const bool test_reflect = env_f("BLACK_PPL_TEST_LAMP_REFLECT", 0.0f) > 0.0f;
        k.v.spec_only = test_reflect && l.hold_ms > 1e8f;
        k.v.spark = l.spark;
        k.score = lv * l.reach * l.reach / (d2 > 1.0f ? d2 : 1.0f);
        // owner: "sometimes sparks doesnt produce light": with 1.5 m they lost the transient slot to the enemies'
        // muzzle flashes (2500 rounds by others in that playtest); the impact the player looks at comes first
        if (l.spark) k.score *= 4.0f;
    }
    // the game's glows (lamp halos, fires) as lights too (updated above)
    static const float glow_gain = env_f("BLACK_PPL_GLOW_GAIN", 1.0f);
    {   // the glows' wall checks: 4 a frame of their own, going round (up to 256 glows now: shared, they starved)
        int glow_budget = 4;
        static uint32_t gcur;
        for (int t = 0; t < kGlows && glow_budget > 0; t++) {
            Glow &g = g_glow[gcur++ % kGlows];
            if (!g.used || g.level < 0.02f || g.sparky || g.follow || f - g.born < 30) continue;
            float lp[3] = {g.pos[0], g.pos[1], g.pos[2]};
            if (g.fire) lp[1] = g.basey + 4.0f;
            vis_for(lp, f, glow_budget);
        }
    }
    for (Glow &g : g_glow) {
        if (!g.used || g.level < 0.02f || n >= 512) continue;
        // owner playtest 6: "the ricochet sparks are too big and last too long": a glow lights only after half a
        // second of continuous presence - fires and lamps; spark bursts (and the muzzle / explosion sprites, which
        // have lights of their own) never get there
        if (f - g.born < (g.firetex ? 10u : 30u) || g.sparky || g.follow) continue;
        if (g.effect_f && f - g.effect_f < 600 && !(g.fire && !g_em_ok)) continue; // an effect's sprites: no light of their own (the effect has its flash)
        if (g.fire && g_em_ok) continue; // the emitter fires below replace the particle-cluster guess
        if (!g.fire && !ppl_high()) continue; // a lamp halo: a reflect-only light (its glint) - LIGHTING HIGH only
        live++;
        // owner: "put the source of the light glint like 4m above the point of origin of the flame emitter": a fire's
        // light hangs 4 m above its emitter (the cluster's lowest particle), with a reach of at least 9 m
        float lp[3] = {g.pos[0], g.pos[1], g.pos[2]}, greach = g.reach;
        if (g.fire) lp[1] = g.basey + 4.0f, greach = std::fmax(greach, 9.0f);
        else greach *= lamp_reach_k(); // (a lamp halo)
        float v[3];
        if (!world_to_view(lp, v)) { unplaced++; continue; }
        float d2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (d2 > 400.0f * 400.0f) { behind++; continue; } // (was reach + 40 m: "a far greater distance"; 200 m: "much futher draw distance")
        float lv = g.level * glow_gain;
        // owner: "some light still turn off sometimes" / the wall check "only ... to detect which surface the light can
        // reflect on not for deciding if it on or off": no gate - the per-surface wall test (lamp_cubes_pick) keeps
        // it off the far side of walls
        if (walls) {
            int no_budget = 0; // (its state still kept: the rotating pass above checked it)
            (void)wall_gate(vis_for(lp, f, no_budget), g.vis, g.on, g.gate);
        }
        // owner: "the light source should stay on at all times to prevent diming and flashing bugs": lamps and lasting
        // glows are not dimmed by the wall check (its share moved with the camera); the shadow cube still darkens
        // what the strongest light cannot see
        g.lit++;
        Cand &k = c[n++];
        memcpy(k.v.pos, v, 12);
        memcpy(k.v.wpos, lp, 12);
        k.v.reach = greach;
        // owner: "the ppl light gonna adapt to it parent hue so the glint has the same color of the glow": the glow is
        // the light's parent (the light sits at it and follows it) and gives it its own hue, full strength (it was
        // 60 % the sprite's hue + 40 % a fixed warm orange)
        {
            const float gm = std::fmax(std::fmax(g.col[0], g.col[1]), std::fmax(g.col[2], 0.05f));
            for (int q = 0; q < 3; q++) k.v.col[q] = g.col[q] / gm * 0.84f * lv; // (-30 %: 1.2 -> 0.84)
        }
        if (g.fire) { // a strobing orange glint: x 0.6-1.4 at random each frame (owner: "a strobing orange glint")
            uint32_t hsh = (f * 2654435761u) ^ ((uint32_t)(&g - g_glow) * 40503u);
            hsh ^= hsh >> 13, hsh *= 0x5bd1e995u, hsh ^= hsh >> 15;
            const float strobe = 0.6f + 0.8f * (float)(hsh & 0xFFFF) / 65535.0f;
            for (int q = 0; q < 3; q++) k.v.col[q] *= strobe;
        }
        k.score = lv * greach * greach / (d2 > 1.0f ? d2 : 1.0f);
        k.v.steady = true;
        k.v.spec_only = !g.fire; // a steady halo: reflections only; a fire (flickers): light
        k.v.wvis = walls ? g.gate : 1.0f;
        k.v.spark = false;
    }
    // the game's fire sites (update_emitters): a strobing orange light 4 m above each origin, fading out over 2 s
    for (FireSite &e : g_fs) e.lit = 0.0f;
    for (FireSite &e : g_fs) {
        if (!e.used || f - e.born < 30 || e.hits < 2 || (e.hold == 1800 && e.hits < 90) || n >= 512) continue;
        live++;
        float lp[3] = {e.pos[0], e.pos[1] + kFireUp, e.pos[2]};
        // owner: "the flame glint can only be seen when very very close, we need to see them at a good distance":
        // reach 16 m (was 9), 1.6x brighter, ranked 2x for a slot, tested out to 100 m (the far ones light through the
        // lamp map below, with the same gate and pulse)
        const float reach = kFireReach;
        float v[3];
        if (!world_to_view(lp, v)) { unplaced++; continue; }
        float d2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (d2 > 100.0f * 100.0f) { behind++; continue; }
        // full, then fades from 0.5 s after the last effect (signed: f - seen - 30 in unsigned wrapped round while the
        // fire was being refreshed, made the level negative and dropped the light - the owner: "can only be seen very
        // very close and fade out")
        const int since = (int)(f - e.seen);
        float lv = std::fmin(1.0f, 1.0f - (float)(since - ((int)e.hold - 90)) / 90.0f) * glow_gain * 1.6f;
        if (e.dead) lv *= std::fmax(0.0f, 1.0f - (float)(f - e.dead) / (float)kFireDie); // its emitter died: out in 1/4 s
        if (e.pinst) lv *= e.qlv; // endless flames drawn no more: out (back when drawn again)
        if (walls) (void)wall_gate(vis_for(lp, f, budget), e.vis, e.on, e.gate); // no gate (as the glows above)
        // owner: "the glint to stay on and have a slow pulse with brightness": 80-100 %, one cycle in ~1.8 s, each
        // site a little out of step with the others
        const float strobe = 0.9f + 0.1f * sinf((float)f / 60.0f * 6.2831853f / 1.8f + (float)e.id * 1.7f);
        Cand &k = c[n++];
        memcpy(k.v.pos, v, 12);
        memcpy(k.v.wpos, lp, 12);
        k.v.reach = reach;
        k.v.col[0] = 1.3f * lv * strobe, k.v.col[1] = 0.7f * lv * strobe, k.v.col[2] = 0.25f * lv * strobe;
        e.lit = lv * strobe; // for the lamp map
        k.score = 2.0f * lv * reach * reach / (d2 > 1.0f ? d2 : 1.0f);
        k.v.steady = true, k.v.spec_only = false, k.v.spark = false;
    }
    // the bulbs: reflections in their own colour (their wall checks: 4 a frame of their own, going round)
    {
        int bulb_budget = 4;
        static uint32_t bcur;
        for (int t = 0; t < kBulbs && bulb_budget > 0; t++) {
            Bulb &B = g_bulb[bcur++ % kBulbs];
            if (!B.used || f - B.born < 60) continue;
            // the check's result only serves the colour read from the screen (bulb_read_colour: drawn this frame or the
            // last two, 1-50 m ahead, colour not read yet): no game line tests for the others (up to 40 a frame, rays of up
            // to 400 m - 1.2-1.5 ms of the game's collision code a frame at HIGH / ULTRA in the m5 corridor)
            if (B.col_read || B.tries >= 10 || f - B.seen > 2) continue;
            {
                auto mi = g_bulb_model.find(B.model);
                if (mi != g_bulb_model.end() && mi->second.n >= 6) continue; // its model's colour is settled
                float bv[3];
                if (!world_to_view(B.pos, bv) || bv[2] < 1.0f || bv[2] > 50.0f) continue;
            }
            float lp[3];
            bulb_light_pos(B, lp);
            vis_for(lp, f, bulb_budget);
        }
    }
    int out_budget = 2;
    for (Bulb &B : g_bulb) {
        if (!B.used) continue;
        if (f - B.seen > 3600) { // not drawn for 60 s (a new level): its draws are looked at again when drawn
            const int bi = (int)(&B - g_bulb);
            B.used = false;
            for (auto &kv : g_bulb_of)
                if (kv.second == bi) kv.second = kRecheck;
            continue;
        }
        if (f - B.born < 60 || n >= 512) continue; // in place for 1 s first (was 2)
        if (!ppl_high()) continue; // a bulb: a reflect-only light (its glint) - LIGHTING HIGH only
        live++;
        if (B.lens && !B.aimed && B.out <= 0.0f && out_budget > 0) { // a lamp standing low: its light over the floor, not under it
            const uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
            if (world >= 0x80000000 && world < 0x84000000) {
                out_budget--;
                const float a[3] = {B.pos[0], B.pos[1] - 0.15f, B.pos[2]}, b[3] = {B.pos[0], B.pos[1] - 1.3f, B.pos[2]};
                const float fr = line_fraction(a, b, world, world + 0x30);
                B.out = fr >= 0.0f && fr < 1.0f ? std::fmin(1.0f, std::fmax(0.02f, 0.15f + 1.15f * fr - 0.3f)) : 1.0f;
            }
        }
        if (B.aimed && B.out <= 0.0f && out_budget > 0) { // a wall right before it: the light stays 30 cm off it
            const uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
            if (world >= 0x80000000 && world < 0x84000000) {
                out_budget--;
                const float a[3] = {B.pos[0] + B.aim[0] * 0.15f, B.pos[1] + B.aim[1] * 0.15f, B.pos[2] + B.aim[2] * 0.15f};
                const float b[3] = {B.pos[0] + B.aim[0] * (kLampOut + 0.3f), B.pos[1] + B.aim[1] * (kLampOut + 0.3f), B.pos[2] + B.aim[2] * (kLampOut + 0.3f)};
                const float fr = line_fraction(a, b, world, world + 0x30);
                B.out = fr >= 0.0f && fr < 1.0f ? std::fmin(kLampOut, std::fmax(0.1f, 0.15f + (kLampOut + 0.15f) * fr - 0.3f)) : kLampOut;
            }
        }
        float lp[3];
        bulb_light_pos(B, lp);
        float v[3];
        if (!world_to_view(lp, v)) { dg_bunpl++; continue; }
        // a tube light: 4 m (owner: "had some fps drops" - 40 tubes in mission 4's hall, 8 m each, put most pixels in reach of 10+
        // lights: 16.7 ms a frame there on ULTRA vs 7.2 without them); a floodlight: 10 m (its beam is 15 m long)
        // (owner, mission 7: "ceiling lamp too" can be lamps - on ULTRA, whose lit pass only looks at the lamps near each region
        // of the screen, a tube reaches as far as a lamp and gives 3/4 of its light; BLACK_PPL_TUBE=0: as before)
        static const bool tubes = !(getenv("BLACK_PPL_TUBE") && getenv("BLACK_PPL_TUBE")[0] == '0');
        const bool tube_lamp = B.fixture && tubes && ppl_clustered();
        const float reach = (B.fixture && !tube_lamp ? 4.0f : B.aimed ? 10.0f : 8.0f) * lamp_reach_k(); // (x BLACK_PPL_LAMP_REACH)
        float d2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (!(d2 <= 400.0f * 400.0f)) { dg_bfar++; continue; } // (NaN too; 400 m: owner "much futher draw distance", was 200) // owner: "extend the drawing distance of the ppl glint by a far greater distance" (was 48 m)
        float lv = (tube_lamp ? 0.75f : B.level) * glow_gain;
        // owner: "its should stay on at all time even if the player cant see it yet": no wall gate for a bulb (its
        // wall check still runs - its state says when the bulb can be read from the screen)
        if (walls) {
            int no_budget = 0;
            (void)wall_gate(vis_for(lp, f, no_budget), B.vis, B.on, B.gate);
        }
        // its model's colour; not read yet: a neutral warm white meanwhile (it was no glint at all)
        auto mi = g_bulb_model.find(B.model);
        float mcol[3] = {1.0f, 0.85f, 0.65f}, mm = 1.0f;
        if (B.fixture) memcpy(mcol, B.col, 12); // a tube light: its texture's colour (never read from the screen)
        else if (mi != g_bulb_model.end() && mi->second.n > 0) {
            mm = 0;
            for (int q = 0; q < 3; q++) mcol[q] = mi->second.acc[q] / mi->second.n, mm = std::fmax(mm, mcol[q]);
        }
        Cand &k = c[n++];
        memcpy(k.v.pos, v, 12);
        memcpy(k.v.wpos, lp, 12);
        k.v.reach = reach;
        // owner: "reduce the brightness of the glint by 30 %": 1.2 -> 0.84
        for (int q = 0; q < 3; q++) k.v.col[q] = mcol[q] / (mm > 0 ? mm : 1) * 0.84f * lv;
        k.score = lv * reach * reach / (d2 > 1.0f ? d2 : 1.0f);
        k.v.steady = true, k.v.spec_only = true, k.v.spark = false;
        k.v.wvis = walls ? B.gate : 1.0f;
    }
    // lamps found in the light cones: steady lights. Their wall checks: 4 a frame of their own, the loop starting at
    // another lamp each frame (it always started at lamp 0 and shared 3 checks with every light: in a level with ~200
    // lamps the later ones were never checked - "vis -1", off for good). A lamp keeps its last result meanwhile.
    // owner: "lots of flickering": the loop itself started one lamp further each frame, and with ~460 lamps the
    // candidate list (192) filled - which lamps made it changed every frame. Now the CHECKS go round (4 a frame, a
    // cursor of their own) and the candidates are taken in a fixed order (512 room); a lamp reads its last check.
    {
        int lamp_budget = 4;
        static uint32_t cursor;
        for (int t = 0; t < kLamps && lamp_budget > 0; t++) {
            Lamp &L = g_lamp[cursor++ % kLamps];
            if (!L.used || !lamp_glints() || (L.tex && f - L.born < 120)) continue;
            float v[3];
            if (!world_to_view(L.pos, v)) continue;
            if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > (L.reach + 40.0f) * (L.reach + 40.0f)) continue;
            vis_for(L.pos, f, lamp_budget); // into the cache (12 frames)
        }
    }
    for (int li = 0; li < kLamps; li++) {
        Lamp &L = g_lamp[li];
        if (!L.used) continue;
        if (L.tex && f - L.born < 120) continue; // a textured ray: only once drawn in place for 2 s (not an enemy fading in)
        if (f - L.seen > 3600) { L.used = false; continue; } // its cone not drawn for 60 s (a new level)
        // owner: "windows still flickers" - mission 0's cone "lamps" are the sun shafts through the windows, so the
        // lamp sat on the glass and its reflection slid across the pane as the camera moved. Off unless BLACK_PPL_LAMPS=1.
        if (!lamp_glints()) continue;
        if (!lamps_on() && !ppl_high()) continue; // glints only (BLACK_PPL_LAMPS=2): LIGHTING HIGH only
        if (n >= 512) continue;
        live++;
        float v[3];
        if (!world_to_view(L.pos, v)) { unplaced++; continue; }
        float d2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        const float reach = L.reach * lamp_reach_k(); // (a cone lamp's beam length: x BLACK_PPL_LAMP_REACH)
        if (d2 > (reach + 40.0f) * (reach + 40.0f)) { behind++; continue; }
        float lv = L.level * glow_gain;
        const float lv0 = lv;
        int no_budget = 0; // the result of this frame's / a recent check, or none (-1: kept as it was)
        if (walls) lv *= wall_gate(vis_for(L.pos, f, no_budget), L.vis, L.on, L.gate);
        {
            static const bool tr = getenv("BLACK_PPL_TRACE") && getenv("BLACK_PPL_TRACE")[0] == '1';
            if (tr && d2 < 100.0f && f % 30 == 0) // a lamp within 10 m: its level, wall check, reach, colour
                logf("[trace] lamp near (%.1f m) at %.1f %.1f %.1f: level %.2f -> %.2f after the wall check (vis %.2f on %d gate %.2f), reach %.1f, col %.2f %.2f %.2f%s",
                     sqrtf(d2), L.pos[0], L.pos[1], L.pos[2], lv0, lv, L.vis, L.on, L.gate, L.reach, L.col[0], L.col[1], L.col[2], L.tex ? " (textured)" : "");
        }
        if (walls && lv <= 0.01f) continue;
        Cand &k = c[n++];
        memcpy(k.v.pos, v, 12);
        memcpy(k.v.wpos, L.pos, 12);
        k.v.reach = reach;
        // owner: "Yes, warm tint": the cones carry no colour (grey / white vertices, no combiner tint - the rays look warm
        // from the windows and the room behind them): their glints get a warm sunlight tint, same brightness
        static const float warm[3] = {1.0f * 1.18f, 0.82f * 1.18f, 0.55f * 1.18f};
        // owner: "make untextured cones glint with the default white color": every ray glints in its own colour now
        // (the cones' vertex colour: white / grey; a textured ray: its texture's) - the warm tint is no longer used
        (void)warm;
        // owner: "Yes, use the glow": a cone with no colour of its own (white / grey: mission 5's ceiling lamps) takes the
        // hue of a glow that has lasted 1 s within 4 m of it - its bulb's halo (orange there: 1.00 0.55 0.23). Taken
        // once and kept (no flicker as glows come and go).
        if (!L.tex && !L.hued && std::fmax(std::fmax(L.col[0], L.col[1]), L.col[2]) - std::fmin(std::fmin(L.col[0], L.col[1]), L.col[2]) < 0.1f) {
            const Glow *pick = nullptr;
            float best_sat = 0.15f; // a coloured glow only (a white halo leaves the lamp white)
            for (const Glow &g : g_glow) {
                if (!g.used || f - g.born < 20) continue; // lasted 1/3 s (was 1 s: most bulb glows were missed)
                float gx = g.pos[0] - L.pos[0], gy = g.pos[1] - L.pos[1], gz = g.pos[2] - L.pos[2];
                const float gm = std::fmax(std::fmax(g.col[0], g.col[1]), g.col[2]);
                if (gx * gx + gy * gy + gz * gz > 16.0f || gm < 0.05f) continue; // 4 m: the lamp hangs lower than its bulb
                const float sat = 1.0f - std::fmin(std::fmin(g.col[0], g.col[1]), g.col[2]) / gm;
                if (sat > best_sat) best_sat = sat, pick = &g;
            }
            if (pick) {
                const Glow &g = *pick;
                const float gm = std::fmax(std::fmax(g.col[0], g.col[1]), g.col[2]);
                for (int q = 0; q < 3; q++) L.hue[q] = g.col[q] / gm;
                L.hued = true;
                static uint32_t hl;
                if (hl++ < 40)
                    logf("[ppl] lamp at %.1f %.1f %.1f takes its glow's colour %.2f %.2f %.2f (glow at %.1f %.1f %.1f)", L.pos[0], L.pos[1], L.pos[2], L.hue[0],
                         L.hue[1], L.hue[2], g.pos[0], g.pos[1], g.pos[2]);
            }
        }
        for (int q = 0; q < 3; q++) k.v.col[q] = (L.hued ? L.hue[q] : L.col[q]) * 1.1f * lv;
        k.score = lv * reach * reach / (d2 > 1.0f ? d2 : 1.0f);
        k.v.steady = true;
        k.v.spec_only = !lamps_on(); // reflections only (BLACK_PPL_LAMPS=1: full light)
        k.v.wvis = walls ? L.gate : 1.0f;
        k.v.spark = false;
    }
    // slot 1 (the shadowed light, g_vl[0]) keeps the same light while it lives (within 0.5 m: a shooter's next
    // round too), unless another is 3x stronger: swapping the shadowed light frame to frame flickered
    // the picks of the last frame: a light picked then keeps a 1.6x bonus (close calls do not swap every frame), and a
    // steady light that was not picked fades in over ~8 frames instead of appearing at once
    static float prev_w[kVl][3], prev_fade[kVl];
    static int prev_n;
    auto prev_of = [&](const float *w) {
        for (int q = 0; q < prev_n; q++) {
            float dx = prev_w[q][0] - w[0], dy = prev_w[q][1] - w[1], dz = prev_w[q][2] - w[2];
            if (dx * dx + dy * dy + dz * dz < 0.25f) return q;
        }
        return -1;
    };
    // owner: "can we allow more light to be rendered at the same time, theres lots of flickering": a steady light that
    // lost its slot went dark at once (only a new one faded in). Now it fades out over ~8 frames, holding its slot
    // meanwhile: the leaving lights are taken out of the picks here and added after them (lv_*)
    static float leave_w[kVl][3], leave_fd[kVl];
    static int leave_n;
    ViewLight lv_v[kVl];
    float lv_fd[kVl];
    int lv_n = 0;
    for (int q = 0; q < leave_n; q++) {
        const float fd = leave_fd[q] - kSwapStep;
        for (int i = 0; i < n; i++) {
            float dx = c[i].v.wpos[0] - leave_w[q][0], dy = c[i].v.wpos[1] - leave_w[q][1], dz = c[i].v.wpos[2] - leave_w[q][2];
            if (!c[i].v.steady || dx * dx + dy * dy + dz * dz >= 0.25f) continue;
            if (fd > 0.0f) lv_v[lv_n] = c[i].v, lv_fd[lv_n++] = fd; // (gone from the candidates: out at once)
            c[i] = c[--n]; // faded out: not picked again this frame either
            break;
        }
    }
    int prev_alive = 0; // steady lights picked last frame that are still here
    for (int i = 0; i < n; i++) {
        c[i].was = prev_of(c[i].v.wpos) >= 0;
        if (c[i].was && c[i].v.steady) prev_alive++;
    }
    dg_cands = n;
    for (int i = 0; i < n;) // sealed lights (inside an object: lamp_cubes_pick) give no glint
        if (c[i].v.steady && g_sealed_n && is_sealed(c[i].v.wpos)) c[i] = c[--n];
        else i++;
    dg_sealed = dg_cands - n;
    for (int i = 0; i < n; i++)
        if (c[i].was)
            // steady lights: 3x (window glints swapped as the camera moved). owner: "lots of flickering" (mission 5:
            // ~500 lamps, picks changing ~4 a second): between refreshes (every 45 frames) a lit steady light keeps its
            // slot unless it is gone (blocked / out of range); the set changes at most every 0.75 s
            c[i].score *= c[i].v.steady ? (f % 45 == 0 ? 3.0f : 1000.0f) : 1.6f;
    static float keep_w[3];
    static bool keep_ok;
    g_vl_n = 0;
    if (keep_ok && n > 0) {
        int best = 0, kept = -1;
        for (int i = 0; i < n; i++) {
            if (c[i].score > c[best].score) best = i;
            float dx = c[i].v.wpos[0] - keep_w[0], dy = c[i].v.wpos[1] - keep_w[1], dz = c[i].v.wpos[2] - keep_w[2];
            if (dx * dx + dy * dy + dz * dz < 0.25f && (kept < 0 || c[i].score > c[kept].score)) kept = i;
        }
        // a steady one 3x stronger (judged at the refreshes: picked lights score x1000 between them): the shadow fades
        // out first, still from this light, then it is free to change (gunfire, an explosion: at once, as before - its
        // flash is over before a fade)
        static bool leaving;
        const bool stronger = kept >= 0 && c[best].score >= 3.0f * c[kept].score;
        if (stronger && c[best].v.steady) leaving = true;
        if (kept < 0) leaving = false;
        if (leaving) g_sh_fade -= kSwapStep;
        else if (kept >= 0) g_sh_fade = std::fmin(g_sh_fade + kSwapStep, 1.0f);
        const bool keep = kept >= 0 && (leaving ? g_sh_fade > 0.0f : !stronger);
        if (!keep) leaving = false;
        if (keep) {
            g_vl[g_vl_n++] = c[kept].v;
            c[kept] = c[--n];
        } else g_sh_fade = c[best].v.steady ? 0.0f : 1.0f; // a new one (or the old gone): its shadow fades in (a flash's at once)
    } else g_sh_fade = 0.0f;
    // separate slots for steady lights (lamps, bulbs, lamp halos, fires) and transient ones (gunfire, explosions,
    // sparks). owner: "lots of flickering": the groups used each other's free slots, so a lamp sat in a transient slot
    // while no gun fired and each shot put it out (back over 8 frames as the flash died). owner: "can we separate these
    // slots ? like for sparks, gunfire and explosion they have their own slot and lamps have also their own separate slot"
    {
        int st_tot = 0, tr_tot = 0, st = 0, tr = 0;
        for (int i = 0; i < g_vl_n; i++) (g_vl[i].steady ? st_tot : tr_tot)++, (g_vl[i].steady ? st : tr)++;
        for (int i = 0; i < n; i++) (c[i].v.steady ? st_tot : tr_tot)++;
        // owner: "can we increase the limits to have at least more slots for the flashes ?": 2 in 5 for transient lights -
        // shader model 3 32 slots: 20 steady / 12 transient (was 24 / 6, 2 to either); Wine's unrolled form 28 (was 12:
        // 6 / 4, 2 to either): 17 / 11; shader model 2 5 slots: 3 / 2 (level 5: the head lamp takes one)
        const int slots = ppl_max_slots();
        const int tr_max = slots > 5 ? slots * 2 / 5 : 2, st_max = slots - tr_max;
        // new steady lights: only into slots left free by ones that are gone, plus one at a refresh (every 45 frames) -
        // the set changes one light at a time (it swapped several at once: flicker)
        const int st_new_max = std::max(0, std::min(st_max, st_tot) - prev_alive) + (f % 45 == 0 ? 1 : 0);
        int st_new = 0;
        bool fresh[kVl] = {}; // a steady light new to the picks this frame
        while (g_vl_n < slots && n > 0) {
            int best = -1;
            for (int i = 0; i < n; i++) {
                if (c[i].v.steady ? st >= st_max : tr >= tr_max) continue;
                if (c[i].v.steady && !c[i].was && st_new >= st_new_max) continue;
                if (best < 0 || c[i].score > c[best].score) best = i;
            }
            if (best < 0) break;
            if (c[best].v.steady && !c[best].was) st_new++, fresh[g_vl_n] = true;
            (c[best].v.steady ? st : tr)++;
            g_vl[g_vl_n++] = c[best].v;
            c[best] = c[--n];
        }
        // the steady lights picked last frame that lost their slot now (still candidates): they start leaving
        for (int i = 0; i < n && lv_n < kVl; i++) {
            if (!c[i].v.steady || !c[i].was) continue;
            const int q = prev_of(c[i].v.wpos);
            if (q >= 0 && prev_fade[q] > kSwapStep) lv_v[lv_n] = c[i].v, lv_fd[lv_n++] = prev_fade[q] - kSwapStep;
        }
        // room for them: a new steady light waits (it comes in once a leaving one is out); then gunfire / sparks keep
        // their slots and the faintest leaving light goes out at once (counted: g_steady_cut)
        while (g_vl_n + lv_n > slots) {
            int w = -1;
            for (int i = g_vl_n - 1; i >= 0 && w < 0; i--)
                if (fresh[i]) w = i;
            if (w >= 0) {
                for (int i = w; i + 1 < g_vl_n; i++) g_vl[i] = g_vl[i + 1], fresh[i] = fresh[i + 1];
                g_vl_n--;
                continue;
            }
            int lo = 0;
            for (int i = 1; i < lv_n; i++)
                if (lv_fd[i] < lv_fd[lo]) lo = i;
            lv_v[lo] = lv_v[lv_n - 1], lv_fd[lo] = lv_fd[lv_n - 1], lv_n--;
            g_steady_cut++;
        }
    }
    const int main_n = g_vl_n;
    for (int i = 0; i < lv_n; i++) g_vl[g_vl_n++] = lv_v[i];
    g_steady_fading += lv_n;
    for (int i = 0; i < g_vl_n; i++)
        if (g_vl[i].spark) { g_spark_stat[1]++; break; }
    {   // steady picks that changed since the last frame (window glints flickering: log per second)
        static float last_w[kVl][3];
        static int last_n;
        int changed = 0;
        for (int i = 0; i < g_vl_n; i++) {
            if (!g_vl[i].steady) continue;
            bool was = false;
            for (int q = 0; q < last_n; q++) {
                float dx = last_w[q][0] - g_vl[i].wpos[0], dy = last_w[q][1] - g_vl[i].wpos[1], dz = last_w[q][2] - g_vl[i].wpos[2];
                if (dx * dx + dy * dy + dz * dz < 0.25f) was = true;
            }
            if (!was) changed++;
        }
        last_n = 0;
        for (int i = 0; i < g_vl_n; i++)
            if (g_vl[i].steady) memcpy(last_w[last_n++], g_vl[i].wpos, 12);
        g_steady_swaps += changed;
    }
    keep_ok = g_vl_n > 0;
    if (keep_ok) memcpy(keep_w, g_vl[0].wpos, 12);
    float new_fade[kVl];
    leave_n = 0;
    for (int i = 0; i < g_vl_n; i++) {
        int q = prev_of(g_vl[i].wpos);
        float fd = i >= main_n ? lv_fd[i - main_n] : g_vl[i].steady ? std::fmin((q >= 0 ? prev_fade[q] : 0.0f) + kSwapStep, 1.0f) : 1.0f;
        for (int k = 0; k < 3; k++) g_vl[i].col[k] *= fd;
        new_fade[i] = fd;
        if (i >= main_n) memcpy(leave_w[leave_n], g_vl[i].wpos, 12), leave_fd[leave_n++] = fd;
    }
    for (int i = 0; i < g_vl_n; i++) memcpy(prev_w[i], g_vl[i].wpos, 12), prev_fade[i] = new_fade[i];
    prev_n = g_vl_n;
    // owner: "can we drop the light depending on the slot and go back to regions ?" -> "perhaps only use explosions, sparks
    // and muzzle flash with the slots" -> "bullet sparks too in the slots": with the clustered pass the 3 world slots hold
    // only transient lights (the strongest 3: gunfire, explosions, bullet sparks - their cube shadow, soft wall test and
    // ray), every steady light (lamps, bulbs, halos, fires) the lists - none moves between a slot and the lists any more
    // (they were drawn a little differently there). g_world_slots: how many slots this frame (0-3); g_vl: those first
    g_world_slots = ppl_level() >= 5 ? 2 : 3;
    if (ppl_clustered()) {
        ViewLight tmp[kVl];
        int nt = 0, k = 0;
        for (int i = 0; i < g_vl_n && nt < 3; i++)
            if (!g_vl[i].steady) tmp[k++] = g_vl[i], nt++;
        for (int i = 0, t2 = 0; i < g_vl_n; i++)
            if (g_vl[i].steady || t2++ >= nt) tmp[k++] = g_vl[i];
        memcpy(g_vl, tmp, sizeof(ViewLight) * g_vl_n);
        g_world_slots = nt;
    }
    {   // the lamp (kLampLight: characters' lamp light, the bumps' relief): held on; a lamp 2.5x stronger takes over
        // while the old one fades out at the same time (g_lamp_old / g_lamp2_fade - owner on -262: "the shadows still
        // flickers and light still swap": the old one faded out first, then the new one in, so the light dipped at every
        // lamp passed - 40 changes on the corridor route), and each is held 1.5 s at least (it went back and forth)
        static float cur_w[3], old_w[3];
        static bool have, have_old;
        static uint32_t held;
        auto strength = [](const ViewLight &v) {
            return (0.299f * v.col[0] + 0.587f * v.col[1] + 0.114f * v.col[2]) * v.reach * v.reach / std::fmax(v.pos[0] * v.pos[0] + v.pos[1] * v.pos[1] + v.pos[2] * v.pos[2], 1.0f);
        };
        const int best = lamp_best();
        const int lim = g_world_slots + extra_cap();
        auto find = [&](const float *w) {
            for (int i = 0; i < g_vl_n && i < lim; i++) {
                const float dx = g_vl[i].wpos[0] - w[0], dy = g_vl[i].wpos[1] - w[1], dz = g_vl[i].wpos[2] - w[2];
                if (g_vl[i].spec_only && !g_vl[i].spark && dx * dx + dy * dy + dz * dz < 0.25f) return i;
            }
            return -1;
        };
        int ci = have ? find(cur_w) : -1, oi = have_old ? find(old_w) : -1;
        held++;
        if (ci < 0) { // gone (it faded as it left its slot): the strongest comes in
            ci = best, g_lamp_fade = 0.0f, held = 0;
            if (ci >= 0) memcpy(cur_w, g_vl[ci].wpos, 12);
        } else if (best >= 0 && best != ci && held >= 90 && oi < 0 && strength(g_vl[best]) > 2.5f * strength(g_vl[ci])) {
            memcpy(old_w, cur_w, 12), oi = ci, g_lamp2_fade = g_lamp_fade; // the old one fades out from where it is
            memcpy(cur_w, g_vl[best].wpos, 12), ci = best, g_lamp_fade = 0.0f, held = 0;
        }
        g_lamp2_fade = oi >= 0 && oi != ci ? std::fmax(g_lamp2_fade - kSwapStep, 0.0f) : 0.0f;
        if (g_lamp2_fade <= 0.0f) oi = -1;
        // (the unrolled form - Wine - has one lamp: the new one waits until the old one is out, as before)
        g_lamp_fade = ci < 0 ? 0.0f : g_ppl_flat && oi >= 0 ? 0.0f : std::fmin(g_lamp_fade + kSwapStep, 1.0f);
        have = ci >= 0, have_old = oi >= 0;
        g_lamp_cur = ci, g_lamp_old = oi;
        if (ci >= 0) g_lamp_fade_sum += g_lamp_fade + g_lamp2_fade, g_sh_fade_sum += std::fmax(g_sh_fade, 0.0f), g_fade_frames++;
    }
    {   // owner: "the light still come on and off ... it make the shadows flickers because it constantly switch between lights"
        static float lw[3], sw[3];
        static bool lok, sok;
        auto moved = [](const float *a, const float *b) {
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            return dx * dx + dy * dy + dz * dz > 0.25f;
        };
        const int li = lamp_pick();
        if (li >= 0 && (!lok || moved(lw, g_vl[li].wpos))) g_lamp_changes++;
        if (li < 0 && lok) g_lamp_changes++;
        lok = li >= 0;
        if (lok) memcpy(lw, g_vl[li].wpos, 12);
        const bool sh = g_vl_n > 0 && !g_vl[0].spark;
        if (sh && (!sok || moved(sw, g_vl[0].wpos))) g_shadow_changes++;
        sok = sh;
        if (sok) memcpy(sw, g_vl[0].wpos, 12);
    }
    // the lamp map (v12d): all lamps and lasting glows, near or far, minus the share a slot gives them
    static const bool map_on = !(getenv("BLACK_PPL_LAMPMAP") && getenv("BLACK_PPL_LAMPMAP")[0] == '0');
    if (map_on && g_vp_ok && ppl_med()) {
        static float acc[kMap * kMap][5];
        memset(acc, 0, sizeof acc);
        const float half = kMap * kCell * 0.5f;
        const float ox = floorf((g_vp_eye[0] - half) / kCell) * kCell, oz = floorf((g_vp_eye[2] - half) / kCell) * kCell;
        uint32_t painted = 0;
        auto splat = [&](const float *p, float r, const float *col) {
            float wgt = 1.0f;
            for (int i = 0; i < g_vl_n; i++) {
                if (!g_vl[i].steady) continue;
                float dx = g_vl[i].wpos[0] - p[0], dy = g_vl[i].wpos[1] - p[1], dz = g_vl[i].wpos[2] - p[2];
                if (dx * dx + dy * dy + dz * dz < 0.25f) wgt = 1.0f - new_fade[i];
            }
            if (wgt <= 0.01f || r <= 0.5f) return;
            painted++;
            int i0 = (int)floorf((p[0] - r - ox) / kCell), i1 = (int)ceilf((p[0] + r - ox) / kCell);
            int j0 = (int)floorf((p[2] - r - oz) / kCell), j1 = (int)ceilf((p[2] + r - oz) / kCell);
            if (i0 < 0) i0 = 0;
            if (j0 < 0) j0 = 0;
            if (i1 > kMap - 1) i1 = kMap - 1;
            if (j1 > kMap - 1) j1 = kMap - 1;
            const float r2 = r * r;
            for (int j = j0; j <= j1; j++)
                for (int i = i0; i <= i1; i++) {
                    float dx = ox + (i + 0.5f) * kCell - p[0], dz = oz + (j + 0.5f) * kCell - p[2];
                    float d2 = dx * dx + dz * dz;
                    if (d2 >= r2) continue;
                    float a = 1.0f - d2 / r2;
                    a *= a * wgt;
                    float *t = acc[j * kMap + i];
                    // owner: "a light source gets duplicated" (a wall burnt white): one light mesh gave 7 white lamps
                    // over 10 m and their pools added up; overlapping pools take the brightest, not the sum
                    t[0] = std::fmax(t[0], col[0] * a), t[1] = std::fmax(t[1], col[1] * a), t[2] = std::fmax(t[2], col[2] * a);
                    t[3] += p[1] * a, t[4] += a;
                }
        };
        for (Glow &g : g_glow) {
            if (!g.used || g.level < 0.02f || f - g.born < (g.firetex ? 10u : 30u) || g.sparky || g.follow || !g.fire) continue;
            float lv = g.level * glow_gain, col[3];
            col[0] = (0.6f * g.col[0] + 0.4f * 1.0f) * 1.3f * lv;
            col[1] = (0.6f * g.col[1] + 0.4f * 0.7f) * 1.3f * lv;
            col[2] = (0.6f * g.col[2] + 0.4f * 0.4f) * 1.3f * lv;
            if (walls) for (float &q : col) q *= g.gate; // the wall gate (frame_world_lights): no fire through walls
            splat(g.pos, g.reach, col);
        }
        for (FireSite &x : g_fs) { // the fire sites, far ones too (their level, gate and pulse from the slot pass: lit)
            if (!x.used || f - x.born < 30 || x.hits < 2 || (x.hold == 1800 && x.hits < 90) || x.lit <= 0.01f) continue;
            float lp[3] = {x.pos[0], x.pos[1] + kFireUp, x.pos[2]}, col[3] = {1.3f * x.lit, 0.7f * x.lit, 0.25f * x.lit};
            splat(lp, kFireReach, col);
        }
        for (Lamp &L : g_lamp) {
            if (!L.used || !lamps_on()) continue;
            float lv = L.level * glow_gain, col[3] = {L.col[0] * 1.1f * lv, L.col[1] * 1.1f * lv, L.col[2] * 1.1f * lv};
            splat(L.pos, L.reach * lamp_reach_k(), col);
        }
        static const float gain = env_f("BLACK_PPL_GAIN", 1.0f);
        const float camy = g_vp_eye[1];
        auto byte = [](float v) { return (uint32_t)(v <= 0.0f ? 0.0f : v >= 1.0f ? 255.0f : v * 255.0f + 0.5f); };
        for (int t = 0; t < kMap * kMap; t++) {
            const float *a = acc[t];
            if (a[4] <= 0.0f) { g_map_px[t] = 0x80000000u; continue; }
            float hn = (a[3] / a[4] - camy + 64.0f) / 128.0f; // the lights' mean height around the camera's (+-64 m)
            g_map_px[t] = byte(hn) << 24 | byte(a[0] * gain * 0.25f) << 16 | byte(a[1] * gain * 0.25f) << 8 | byte(a[2] * gain * 0.25f);
        }
        g_map_o[0] = ox, g_map_o[1] = oz, g_map_o[2] = camy;
        g_map_frame = f ? f : 1;
        g_map_lights = painted;
        if (!painted) g_map_frame = 0; // nothing to show: no texture update, nothing bound
    }
    // once a second while anything is lit: what the world lights are doing (playtest diagnostics)
    static uint32_t last_log, lines, late_log, late_lines;
    if (live && lines >= 400 && f - late_log >= 120 && late_lines < 600) { // only the picks (short: a log write can stall)
        late_log = f;
        late_lines++;
        char sb[400];
        int sw = snprintf(sb, sizeof sb, "[ppl] steady picks (eye %.1f %.1f %.1f):", g_vp_eye[0], g_vp_eye[1], g_vp_eye[2]);
        for (int i = 0; i < g_vl_n && sw < 340; i++)
            if (g_vl[i].steady) sw += snprintf(sb + sw, sizeof sb - sw, " | %.1f %.1f %.1f", g_vl[i].wpos[0], g_vl[i].wpos[1], g_vl[i].wpos[2]);
        logf("%s", sb);
    }
    if (live && f - last_log >= 60 && lines < 400) {
        last_log = f;
        lines++;
        char b[160] = "";
        if (g_vl_n) snprintf(b, sizeof b, " | top at view %+.1f %+.1f %+.1f (%.1f m), reach %.0f, level %.2f", g_vl[0].pos[0], g_vl[0].pos[1], g_vl[0].pos[2],
                             sqrtf(g_vl[0].pos[0] * g_vl[0].pos[0] + g_vl[0].pos[1] * g_vl[0].pos[1] + g_vl[0].pos[2] * g_vl[0].pos[2]), g_vl[0].reach, g_vl[0].col[0] / 1.6f);
        logf("[ppl] world lights frame %u: %d live, %d used, %d too far, %d unplaced (view rows %u frames old) | rounds by others %u, explosions %u | wall tests %u, %u blocked | cands %d, sealed out %d (list %d), bulbs far %d unplaced %d%s",
             f, live, g_vl_n, behind, unplaced, f - g_vp_frame, (unsigned)g_ppl_enemy_shot_n, (unsigned)g_ex_queue_n, g_vis_tests, g_vis_blocked, dg_cands, dg_sealed, g_sealed_n, dg_bfar, dg_bunpl, b);
        {
            const int ts = g_ls_kind[0], tt = g_ls_kind[1];
            static uint32_t ttot;
            ttot += tt;
            logf("[ppl] wall-tested now: %d steady, %d gunfire / sparks / explosions (%u flash-seconds so far)", ts, tt, ttot);
        }
        if (lines % 10 == 1) logf("[ppl] view: inv p00 %.4f p11 %.4f | rows %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f | eye %.1f %.1f %.1f", g_inv_p00, g_inv_p11,
             g_vp_rows[0][0], g_vp_rows[0][1], g_vp_rows[0][2], g_vp_rows[0][3], g_vp_rows[1][0], g_vp_rows[1][1], g_vp_rows[1][2], g_vp_rows[1][3], g_vp_rows[2][0],
             g_vp_rows[2][1], g_vp_rows[2][2], g_vp_rows[2][3], g_vp_eye[0], g_vp_eye[1], g_vp_eye[2]);
        logf("[ppl] glows: %u sprites caught so far, %u glows made, %u alive now | lamps: %u cone meshes (%u textured rays), %u lamps | lamp map: %u lights", g_glow_stat[0], g_glow_stat[1],
             g_glow_stat[2], g_lamp_stat[0], g_lamp_stat[2], g_lamp_stat[1], g_map_lights);
        logf("[ppl] sparks: player rounds %u, spark flashes made %u, frames a spark held a slot %u | steady lights newly picked %u, fading out %u light-frames, out at once %u | the lamp changed %u, the shadowed light %u (their mean share %.2f / %.2f)",
             (unsigned)g_ppl_player_shots, g_spark_stat[0], g_spark_stat[1], g_steady_swaps, g_steady_fading, g_steady_cut, g_lamp_changes, g_shadow_changes, g_fade_frames ? g_lamp_fade_sum / g_fade_frames : 0.0, g_fade_frames ? g_sh_fade_sum / g_fade_frames : 0.0);
        g_lamp_fade_sum = g_sh_fade_sum = 0.0, g_fade_frames = 0;
        {   // the steady picks now (kind, world position) - for the window glints
            char sb[400];
            int sw = snprintf(sb, sizeof sb, "[ppl] steady picks:");
            for (int i = 0; i < g_vl_n && sw < 340; i++)
                if (g_vl[i].steady)
                    sw += snprintf(sb + sw, sizeof sb - sw, " | %s at %.1f %.1f %.1f (%.1f m)", g_vl[i].spec_only ? "reflect" : "light", g_vl[i].wpos[0],
                                   g_vl[i].wpos[1], g_vl[i].wpos[2], sqrtf(g_vl[i].pos[0] * g_vl[i].pos[0] + g_vl[i].pos[1] * g_vl[i].pos[1] + g_vl[i].pos[2] * g_vl[i].pos[2]));
            logf("%s", sb);
        }
        // lasting glows and their flicker (fires light, lamp halos do not: kFireFlicker)
        char gb[1000] = "";
        int gw = 0;
        for (const Glow &g : g_glow)
            if (g.used && f - g.born >= 30 && gw < 900)
                gw += snprintf(gb + gw, sizeof gb - gw, " | %.0f %.0f %.0f lv %.2f flick %.4f hue %.2f %.2f %.2f age %.1fs shot %.1fs ago%s%s%s", g.pos[0], g.pos[1], g.pos[2], g.level, g.flick,
                               g.col[0], g.col[1], g.col[2], (f - g.born) / 60.0f, (f - g.shot_f) / 60.0f, g.follow ? " follow" : "",
                               g.sparky ? " sparky" : "", g.fire && !g.sparky ? (g.firetex ? " FIRE(blast)" : " FIRE") : "");
        if (gw) logf("[ppl] lasting glows%s", gb);
    }
}

// BLACK_PPL_PROBE=1: once every 600 frames, a census of one frame's draws by vertex layout, texture modes, blend
// and the selection's verdict (which surfaces the light pass takes, and why the others are skipped).
struct Census {
    uint32_t frame = 0;
    std::unordered_map<std::string, uint32_t> rows;
};
Census g_census;

void census(const VertexShader *vs, const char *verdict)
{
    static const bool on = getenv("BLACK_PPL_PROBE") && *getenv("BLACK_PPL_PROBE") == '1';
    if (!on) return;
    uint32_t f = g_frame_count.load();
    if (f != g_census.frame) {
        if (!g_census.rows.empty()) {
            logf("[ppl] census frame %u (%zu kinds):", g_census.frame, g_census.rows.size());
            for (auto &r : g_census.rows) logf("[ppl]   %4u x %s", r.second, r.first.c_str());
        }
        g_census.rows.clear();
        g_census.frame = f;
    }
    if (f % 600 != 300) return;
    const uint32_t *rs = render_state();
    char b[256];
    int w = 0;
    if (vs)
        for (uint32_t i = 0; i < vs->num_elements && w < 150; i++)
            w += snprintf(b + w, sizeof b - w, "v%u:%02x ", vs->elements[i].reg, vs->elements[i].xtype);
    else
        w += snprintf(b + w, sizeof b - w, "fvf/none ");
    // the model's origin from the camera (view space: row .w terms), to tell e.g. the partner's clone (a few m) from
    // the enemies; 5 m steps beyond 10 m
    const float (*c)[4] = g_st.vs_constants;
    float ox = c[10][3] * g_inv_p00, oy = c[11][3] * g_inv_p11, oz = c[13][3];
    int dist = (int)sqrtf(ox * ox + oy * oy + oz * oz);
    if (dist > 10) dist = dist / 5 * 5;
    snprintf(b + w, sizeof b - w, "| tex 0x%x blend %u (%x/%x) zw %u vm %u @%dm | %s", rs[XRS_PSTEXTUREMODES], rs[XRS_ALPHABLENDENABLE],
             rs[XRS_SRCBLEND], rs[XRS_DESTBLEND], rs[XRS_ZWRITEENABLE], g_fov_viewmodel, dist, verdict);
    g_census.rows[b]++;
}

} // namespace

void ppl_cancel() { g_draw_on = g_draw_gun = false; }

// LIGHTING LOW with no light to show: the light pass adds nothing (no world light, sheen or lamp map on LOW), but it ran on
// every pixel all the same - an HD 6800 took 20 ms a frame in mission 1 at 1080p. Such draws take their plain shader. The
// first draws of each of the game's pixel shaders stay lit, so the lit ones are made before the first shot, not at it.
// BLACK_PPL_IDLE=0: lit all the time, as before.
int g_ppl_low_n = 6; // the lights this lit LOW draw's shader has room for: 2 (the player's flash, the strongest light) or 6

static bool low_lights_idle()
{
    static const bool off = env_f("BLACK_PPL_IDLE", 1.0f) <= 0.0f || env_f("BLACK_PPL_DEBUG", 0.0f) != 0.0f;
    g_ppl_low_n = 6;
    if (off || ppl_level() != 1) return false;
    g_map_frame = 0; // a lamp map left from MED: not LOW's
    static std::unordered_map<uint32_t, uint8_t> warm;
    uint8_t &w = warm[g_st.pixel_shader];
    if (w < 4) { // both forms of the lit shader
        g_ppl_low_n = w & 1 ? 2 : 6;
        w++;
        return false;
    }
    frame_world_lights();
    int last = -1; // the last light with something in view to reach
    for (int i = 0; i < g_vl_n; i++) {
        const ViewLight &v = g_vl[i];
        // (one wholly behind the camera's plane reaches nothing in view)
        if (v.pos[2] > -fabsf(v.reach) && std::fmax(v.col[0], std::fmax(v.col[1], v.col[2])) > 0.0f) last = i;
    }
    if (last < 0 && !(flash_intensity() > 0.0f)) return true;
    g_ppl_low_n = last <= 0 ? 2 : 6;
    return false;
}

bool ppl_begin_draw(const VertexShader *vs, bool has_ps)
{
    g_draw_on = false;
    g_draw_gun = false;
    if (!ppl_level()) return false;
    if (!vs) { census(vs, "no vertex program"); return false; }
    if (!has_ps) { census(vs, "no pixel shader (fixed-function pixels)"); return false; }
    bool world = ppl_world_vs(vs), gun = g_fov_viewmodel != 0;
    if (world) capture_projection();
    // Any textured 3D draw: lightmapped level geometry, vertex-coloured ground (the cobbled quays: v0 v3 v9),
    // props and characters (v0 v2 v9, skinned too), multi-layer blends. 2D/screen draws use FLOAT2 positions.
    bool pos3 = false, uv = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) {
        const VertexElement &e = vs->elements[i];
        if (e.reg == 0 && (e.xtype == 0x32 || e.xtype == 0x42)) pos3 = true;
        if (e.reg == 9) uv = true;
    }
    if (!(pos3 && uv) || !g_inv_p00) { census(vs, "not a textured 3D layout"); return false; }
    const uint32_t *rs = render_state();
    // Blended: a surface layer (plain alpha blend, writes depth: the cobbled ground's top layer over its lit base)
    // is lit like the base. So is a plain alpha-blended mesh WITH NORMALS even without depth writes: characters drawn
    // in the game's fade mode - the partner's clone among them (owner: "the lighting doesn't work on the clone's
    // model"; its v0 v9 v2 parts came blended, depth write off). Effects stay unlit: additive glows and light shafts,
    // and particles / sprites (no normals).
    bool normals = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) normals |= vs->elements[i].reg == 2;
    bool plain_alpha = rs[XRS_SRCBLEND] == 0x302 && rs[XRS_DESTBLEND] == 0x303;
    bool layer = plain_alpha && (rs[XRS_ZWRITEENABLE] || normals);
    if (rs[XRS_ALPHABLENDENABLE] && !layer) { census(vs, "blended"); return false; }
    if ((rs[XRS_PSTEXTUREMODES] & 0x1F) != 1) { census(vs, "stage 0 not 2D"); return false; }
    Resource *t = g_st.textures[0];
    if (!t || resource_type(t) != RTYPE_TEXTURE || (((PixelContainer *)t)->Format & FMT_CUBEMAP)) { census(vs, "no 2D texture 0"); return false; }
    if (low_lights_idle()) { census(vs, "no light to show (LOW)"); return false; }
    census(vs, "LIT");
    g_draw_on = true;
    g_draw_gun = gun;
    static uint32_t frame, n, ng, logged;
    uint32_t f = g_frame_count.load();
    if (f != frame) {
        if (f / 600 != frame / 600 && logged++ < 40) logf("[ppl] frame %u: %u lit draws (%u first-person); player rounds %u, flash pulses %u", frame, n, ng, (unsigned)g_ppl_player_shots, g_flash_pulses);
        frame = f;
        n = ng = 0;
    }
    n++;
    if (gun) ng++;
    return true;
}

bool ppl_this_draw() { return g_draw_on; }

bool g_ppl_ps_sm3, g_ppl_sm3_want;
// Lit draws as a vs_3_0 / ps_3_0 pair (224 pixel constants): 12 world lights, the fog done in the shader (shader model
// 3 has no fixed-function fog). BLACK_PPL_SM3=0: the shader model 2 pass (5 lights, 3 on bump-mapped surfaces).
bool ppl_sm3_on() { static const bool on = !(getenv("BLACK_PPL_SM3") && getenv("BLACK_PPL_SM3")[0] == '0'); return on && ppl_med(); }
bool g_ppl_flat;
// owner: "there is improvement but still has light swap and shadow swap, look on the internet about shader model 3 per
// pixel lighting to see if we can render all lights" -> "Build stage 1": the lights past the slots no longer compete for
// 61 constant places (the strongest ~64 of ~100 candidates in the m5 corridor were picked each frame, so lamps swapped in
// and out as the player moved). LIGHTING ULTRA with the shadow mask: every candidate light goes into a texture with a
// list per screen region (clustered shading: Olsson et al. 2012, Persson 2013 - lists built on the CPU), and the pixel
// shader loops over its region's list only. Wine's unrolled form keeps the constant places. BLACK_PPL_CLUSTER=0: off
bool ppl_clustered_text() { static const bool off = getenv("BLACK_PPL_CLUSTER") && getenv("BLACK_PPL_CLUSTER")[0] == '0'; return !off && ppl_ultra_shader() && ppl_mask_on(); }
bool ppl_clustered() { return !g_ppl_flat && ppl_clustered_text(); }
static int extra_cap() { return ppl_clustered() ? kClExtra : kSm3Extra; } // the lights past the slots the shader gets
int ppl_max_slots() // (shader model 3 was 12, then 32; 5: the test head lamp; the unrolled form: 3 + kFlatExtra, ppl_sm3_flat)
{
    const int sm3 = 3 + (g_ppl_flat ? ppl_flat_extra() : extra_cap()); // (the unrolled form: was 4 + - one light picked and never drawn)
    return ppl_sm3_on() ? (ppl_level() >= 5 ? sm3 - 1 : sm3) : (ppl_level() >= 5 ? 4 : 5);
}
// The CO-OP page's LIGHTING (owner): 0 OFF; 1 LOW = the 0.9.0 lighting (muzzle flashes - the player's, the
// partner's, the enemies' - explosions, the wall check, shadows, bump; shader model 2); 2 MED = everything since:
// shader model 3 with 12 lights, spark flashes, flame-effect fires, lamp-halo glints, the world light, the lamp map;
// 3 = MED + the head lamp (tests, black.ini / BLACK_PPL only)
bool ppl_med() { return ppl_level() >= 2; }
// owner: "lets put a new HIGH setting option for LIGHTING and add the lights glint and sun glint exclusive to the HIGH
// setting": HIGH = MED + the reflect-only lights (lamps, bulbs, lamp halos) and the sun's highlight
bool ppl_high() { return ppl_level() >= 3; }
// owner: "Yes, fix HIGH": HIGH had no sun shadow at all and let the sun shine through walls (both came with ULTRA's shadow mask).
// MED and HIGH now have the sun's part of that mask: the level's and props' maps and the soldiers' ray, one half-size target in
// sampler 15 (their tenth tested light's). BLACK_PPL_SUNPASS=0: not
bool ppl_sun_pass() { static const bool off = getenv("BLACK_PPL_SUNPASS") && getenv("BLACK_PPL_SUNPASS")[0] == '0'; return !off && ppl_sm3_on() && ppl_mask_on(); }
bool ppl_sun_pass_now()
{
    static const int from = (int)env_f("BLACK_PPL_SUNPASS", 2.0f); // (3: HIGH only)
    return ppl_level() >= from && ppl_med() && ppl_level() < 4 && ppl_sun_pass();
}
// owner: "now lets try to add soft shadows and put it in a ULTRA setting in the LIGHTING option" ("Also character
// shadows"): ULTRA = HIGH + soft shadow edges from the cubes (the strongest light: a blocker search, then a filter as wide
// as the light's size makes it - sharp at contact, softer away; the lamps' cubes: the same, cheaper) and screen-space
// shadows: each light's ray from the pixel is traced through the last frame's depth (ppl_shadow.cpp ppl_depth_capture), so
// characters, props and anything else on screen cast too. Shader model 3 only (the ps_3_0 pass; sampler 15 takes the
// depth, so 9 lamp cubes are tested instead of 10). Level 5 = ULTRA + the test head lamp (was 4 = HIGH + it).
// The height of the floor under the camera (up to 8 m down, the game's own line test, 10 a second); none: -1e6
float ppl_floor_below()
{
    static uint32_t at;
    static float y = -1e6f;
    const uint32_t f = g_frame_count.load();
    if (at && f - at < 6) return y;
    at = f, y = -1e6f;
    const uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
    if (!g_vp_ok || world < 0x80000000 || world >= 0x84000000) return y;
    const float a[3] = {g_vp_eye[0], g_vp_eye[1], g_vp_eye[2]}, b[3] = {a[0], a[1] - 8.0f, a[2]};
    const float fr = line_fraction(a, b, world, world + 0x30);
    if (fr >= 0.0f && fr < 1.0f) y = a[1] - 8.0f * fr;
    return y;
}
// How much of a level surface has a floor close over it (0.05-1.2 m; the game's own line test, from above): mission 7's water under the
// floor grates against the open canal. -1: cannot be told now
float ppl_floor_over(const float (*p)[3], int n)
{
    const uint32_t world = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
    if (n < 1 || world < 0x80000000 || world >= 0x84000000) return -1.0f;
    int over = 0;
    for (int i = 0; i < n; i++) {
        const float a[3] = {p[i][0], p[i][1] + 1.2f, p[i][2]}, b[3] = {p[i][0], p[i][1] + 0.05f, p[i][2]};
        const float fr = line_fraction(a, b, world, world + 0x30);
        over += fr >= 0.0f && fr < 1.0f;
    }
    return (float)over / n;
}
bool ppl_ultra() { return ppl_level() >= 4 && ppl_sm3_on(); }
// tests: BLACK_PPL_ULTRA_SHADER=0 - ULTRA keeps HIGH's lit shader (the cost of the ULTRA shader alone)
bool ppl_ultra_shader() { static const bool off = getenv("BLACK_PPL_ULTRA_SHADER") && getenv("BLACK_PPL_ULTRA_SHADER")[0] == '0'; return !off && ppl_ultra(); }

// For ppl_shadow.cpp: the frame's world -> view rows, and whether the current draw is in world space (its
// camera position, solved from its model -> clip rows, is the frame's).
bool ppl_depth_params(float rows[3][4], float ab[2])
{
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 2) return false;
    memcpy(rows, g_vp_rows, sizeof g_vp_rows);
    ab[0] = g_vp_za, ab[1] = g_vp_zb;
    return true;
}

bool ppl_world_rows(float rows[3][4], float inv[2])
{
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 2) return false;
    memcpy(rows, g_vp_rows, sizeof g_vp_rows);
    inv[0] = g_inv_p00, inv[1] = g_inv_p11;
    return true;
}

bool ppl_draw_in_world_space()
{
    if (!g_vp_ok || g_frame_count.load() - g_vp_frame > 2) return false;
    float eye[3], fwd[3];
    if (!eye_from_mvp(g_st.vs_constants, eye, fwd)) return false;
    float dx = eye[0] - g_vp_eye[0], dy = eye[1] - g_vp_eye[1], dz = eye[2] - g_vp_eye[2];
    return dx * dx + dy * dy + dz * dz < 0.01f;
}

// owner: "props like barrels, crates and such should cast hard shadows too": a rigid draw in its own space has its
// model -> clip rows in c10-c13 like level geometry. With this frame's world -> clip rows (the camera pinned at the
// frame's first level draw, ppl_frame_prepare - never last frame's: a moving camera would move every prop) its
// model -> world rows: the x, y and w rows of both share the projection, so world = Vxyw^-1 (Mxyw model).
bool ppl_draw_model_to_world(float m[3][4])
{
    if (!g_vp_ok || g_vp_pin != g_frame_count.load()) return false;
    const float (*c)[4] = g_st.vs_constants;
    const float *R[3] = {g_vp_rows[0], g_vp_rows[1], g_vp_rows[2]}, *M[3] = {c[10], c[11], c[13]};
    const float det = R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) - R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
                      R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    if (!(fabsf(det) > 1e-12f)) return false;
    const float id = 1.0f / det;
    const float A[3][3] = {{(R[1][1] * R[2][2] - R[1][2] * R[2][1]) * id, (R[0][2] * R[2][1] - R[0][1] * R[2][2]) * id, (R[0][1] * R[1][2] - R[0][2] * R[1][1]) * id},
                           {(R[1][2] * R[2][0] - R[1][0] * R[2][2]) * id, (R[0][0] * R[2][2] - R[0][2] * R[2][0]) * id, (R[0][2] * R[1][0] - R[0][0] * R[1][2]) * id},
                           {(R[1][0] * R[2][1] - R[1][1] * R[2][0]) * id, (R[0][1] * R[2][0] - R[0][0] * R[2][1]) * id, (R[0][0] * R[1][1] - R[0][1] * R[1][0]) * id}};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0.0f;
            for (int k = 0; k < 3; k++) s += A[i][k] * (M[k][j] - (j == 3 ? R[k][3] : 0.0f));
            if (!std::isfinite(s)) return false;
            m[i][j] = s;
        }
    return true;
}

// Once a frame, before a draw applies its state (draw.cpp begin_draw): the world lights, and the shadow cube
// for the strongest one (ppl_shadow.cpp). BLACK_PPL_SHADOWS=0 = no shadows.
// ---- The lamps' wall test (v13z) ----
// owner: "enable the wall check for every light effect but it should only be used to detect which surface the light
// can reflect on not for deciding if it on or off". The 3 nearest steady lights (bulbs, lamp glows, fires) that do not
// have the big cube get a cached distance cube each (ppl_lamp_cube); a cube slot stays with its light while it is
// picked (no re-render as the set reorders). The lit pixel shader (shader model 3) sees whether the pixel is behind a
// wall from that light: no glint there. The light itself never goes off for it.
namespace {
constexpr int kLs = 32; // the cube pool (ppl_shadow.cpp kLampCubes)
constexpr int kLsN = 10; // lights tested per surface (samplers s6-s15; was 8 with 12 lights, now 32)
float g_ls_pos[kLs][3], g_ls_reach[kLs];
uint32_t g_ls_used[kLs]; // the frame it was last picked
int g_ls_vl[kLsN] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1}, g_ls_cube[kLsN] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1}; // shader slot k: its light in g_vl, its pool cube (-1: none)
bool g_ls_hard; // v15f: slot 0 is the lamp and its sharp cube is ready (sampler 6 <- ppl_lamp_hard_cube)
float g_ls_fade[kLsN]; // each tested light's level shadow, 0-1: fades in as it joins the tested set (ENVT)
}

// The lamp (kLampLight, c134-c136): the strongest reflect-only light at the camera (g_vl is sorted by strength), not a
// spark, within the lights the shader gets (slots + kSm3Extra). -1: none.
static int lamp_best()
{
    const int slots = g_world_slots; // (as ppl_upload)
    for (int i = 0; i < g_vl_n && i < slots + extra_cap(); i++)
        if (g_vl[i].spec_only && !g_vl[i].spark) return i;
    return -1;
}
// the lamp this frame (frame_world_lights: held on, faded at a change - g_lamp_fade)
static int lamp_pick() { return g_lamp_cur < g_vl_n ? g_lamp_cur : -1; }
static int lamp_old_pick() { return g_lamp_old < g_vl_n && g_lamp2_fade > 0.0f ? g_lamp_old : -1; } // (fading out)

static void lamp_cubes_pick()
{
    static const bool off = getenv("BLACK_PPL_LAMPWALLS") && getenv("BLACK_PPL_LAMPWALLS")[0] == '0';
    // owner: "some light still turn off sometimes": the camera's wall check no longer turns lamp halos and fires off;
    // the 8 nearest steady lights are tested per surface instead (was 3)
    for (int s = 0; s < kLsN; s++) g_ls_vl[s] = -1, g_ls_cube[s] = -1;
    g_ls_hard = false;
    if (off || !ppl_sm3_on()) return;
    const uint32_t f = g_frame_count.load();
    // ULTRA: sampler 15 holds the scene depth (9); with the shadow mask the lit shader reads no cube: all 10, in a stable set
    const bool mask = ppl_ultra_shader() && ppl_mask_on();
    const int lsn = (ppl_ultra_shader() && !mask) || (!ppl_ultra_shader() && ppl_sun_pass()) ? kLsN - 1 : kLsN;
    int cand[kLsN];
    float cd[kLsN];
    int nc = 0;
    // v15f: the lamp's cube is always slot 0 (sampler 6): its hard shadow (kLampLight) reads it after the light loops
    const int lamp = lamp_pick();
    if (lamp >= 0) cand[0] = lamp, cd[0] = -1.0f, nc = 1;
    // owner: "can we add wall check for enemies gun fire light and bullet sparks": every kind of light now (was steady
    // lights only) - the nearest 10; g_vl[0]: the big cube when it holds it (not the lamp: it needs its own). Since the
    // tested lamps cast their level shadows (ENVT; owner: "the lamp that cast shadow need to stay on at all time"),
    // gunfire, sparks and explosions take at most 3 of them: in a fight they pushed the lamps out and their shadows with them
    int st[kVl], tr[kVl], nst = 0, ntr = 0;
    for (int i = 0; i < g_vl_n; i++) {
        if (i == lamp || (i == 0 && ppl_shadow_has(g_vl[i].wpos))) continue;
        int *lst = g_vl[i].steady ? st : tr, &ln = g_vl[i].steady ? nst : ntr;
        const float d2 = g_vl[i].pos[0] * g_vl[i].pos[0] + g_vl[i].pos[1] * g_vl[i].pos[1] + g_vl[i].pos[2] * g_vl[i].pos[2];
        int at = ln++;
        while (at > 0) {
            const float *q = g_vl[lst[at - 1]].pos;
            if (q[0] * q[0] + q[1] * q[1] + q[2] * q[2] <= d2) break;
            lst[at] = lst[at - 1], at--;
        }
        lst[at] = i;
    }
    // the shadow mask (ULTRA): a stable set (owner on -262: "the shadows still flickers and light still swap" - the nearest 9
    // were picked anew each frame: a lamp walked past lost its wall test and its shadows at once, and gunfire took up to 3
    // of them in fights, pushing lamps out on every burst). Now 8 places for steady lights, 2 for gunfire / sparks /
    // explosions; a tested lamp counts as 1.4x nearer (it stays until another is clearly nearer), and one that is to go
    // fades out (24 frames) while it keeps its place - the new one comes in after it (fading in)
    static float ms_w[kLsN][3], ms_f[kLsN];
    static bool ms_out[kLsN];
    static int ms_n;
    float ms_fade_of[kVl];
    for (int i = 0; i < kVl; i++) ms_fade_of[i] = 1.0f;
    if (mask) {
        auto at_of = [&](const float *w) {
            for (int i = 0; i < g_vl_n; i++) {
                const float dx = g_vl[i].wpos[0] - w[0], dy = g_vl[i].wpos[1] - w[1], dz = g_vl[i].wpos[2] - w[2];
                if (g_vl[i].steady && dx * dx + dy * dy + dz * dz < 0.25f) return i;
            }
            return -1;
        };
        const int cap = std::max(0, lsn - 2 - nc); // steady places (the lamp has slot 0)
        bool was[kVl] = {};
        for (int k = 0; k < ms_n; k++) {
            const int i = at_of(ms_w[k]);
            if (i >= 0 && !ms_out[k]) was[i] = true;
        }
        float key[kVl];
        for (int k = 0; k < nst; k++) {
            const float *q = g_vl[st[k]].pos;
            key[k] = (q[0] * q[0] + q[1] * q[1] + q[2] * q[2]) * (was[st[k]] ? 0.5f : 1.0f);
        }
        for (int k = 1; k < nst; k++) // (by the biased distance)
            for (int j = k; j > 0 && key[j - 1] > key[j]; j--) std::swap(key[j - 1], key[j]), std::swap(st[j - 1], st[j]);
        bool want[kVl] = {};
        for (int k = 0; k < nst && k < cap; k++) want[st[k]] = true;
        float nw[kLsN][3], nf[kLsN];
        bool nout[kLsN];
        int nn = 0;
        bool placed[kVl] = {};
        for (int k = 0; k < ms_n && nn < cap; k++) { // the set so far: kept (fading in), or going (fading out)
            const int i = at_of(ms_w[k]);
            if (i < 0 || i == lamp || placed[i]) continue; // (gone: its light already faded out of its slot)
            const bool out = ms_out[k] || !want[i];
            const float fd = out ? ms_f[k] - kSwapStep : std::fmin(ms_f[k] + kSwapStep, 1.0f);
            if (fd <= 0.0f) continue;
            memcpy(nw[nn], g_vl[i].wpos, 12), nf[nn] = fd, nout[nn++] = out, placed[i] = true;
        }
        for (int k = 0; k < nst && nn < cap; k++) // new ones, nearest first, into the places left
            if (want[st[k]] && !placed[st[k]]) memcpy(nw[nn], g_vl[st[k]].wpos, 12), nf[nn] = kSwapStep, nout[nn++] = false, placed[st[k]] = true;
        memcpy(ms_w, nw, sizeof nw), memcpy(ms_f, nf, sizeof nf), memcpy(ms_out, nout, sizeof nout), ms_n = nn;
        for (int k = 0; k < ms_n && nc < lsn; k++) {
            const int i = at_of(ms_w[k]);
            if (i >= 0) ms_fade_of[i] = ms_f[k], cand[nc] = i, cd[nc++] = 0.0f;
        }
        // (gunfire, sparks, explosions: their maps in the atlas - the mask's c3.r)
    } else {
        ms_n = 0;
        const int tr_n = std::min(ntr, 3), st_n = std::min(nst, lsn - nc - tr_n);
        int si = 0, ti = 0;
        while (si < st_n && nc < lsn) cand[nc] = st[si++], cd[nc++] = 0.0f;
        while (ti < ntr && nc < lsn) cand[nc] = tr[ti++], cd[nc++] = 0.0f;
        while (si < nst && nc < lsn) cand[nc] = st[si++], cd[nc++] = 0.0f;
    }
    (void)cd;
    int cube_of[kLsN];
    for (int c = 0; c < kLsN; c++) cube_of[c] = -1;
    bool taken[kLs] = {};
    for (int c = 0; c < nc; c++) // the pool cube that already holds this light
        for (int s = 0; s < kLs; s++) {
            const float *w = g_vl[cand[c]].wpos;
            const float dx = w[0] - g_ls_pos[s][0], dy = w[1] - g_ls_pos[s][1], dz = w[2] - g_ls_pos[s][2];
            if (!taken[s] && g_ls_reach[s] > 0 && dx * dx + dy * dy + dz * dz < 0.25f) { cube_of[c] = s, taken[s] = true; break; }
        }
    for (int c = 0; c < nc; c++) {
        if (cube_of[c] < 0) { // a new light: the cube picked longest ago
            int lru = -1;
            for (int s = 0; s < kLs; s++)
                if (!taken[s] && (lru < 0 || g_ls_used[s] < g_ls_used[lru])) lru = s;
            if (lru < 0) continue;
            cube_of[c] = lru, taken[lru] = true;
            memcpy(g_ls_pos[lru], g_vl[cand[c]].wpos, 12);
            g_ls_reach[lru] = g_vl[cand[c]].reach;
        }
        const int s = cube_of[c];
        g_ls_used[s] = f;
        if (g_vl[cand[c]].reach > g_ls_reach[s] * 1.25f) g_ls_reach[s] = g_vl[cand[c]].reach; // grew: a cube that covers it
        const bool steady = g_vl[cand[c]].steady;
        if (!ppl_lamp_cube(s, g_ls_pos[s], g_ls_reach[s], steady)) continue;
        if (steady && ppl_lamp_cube_sealed(s)) { // inside an object: dropped from the next frame's picks, its cube freed
            memcpy(g_sealed[g_sealed_n++ % 64], g_vl[cand[c]].wpos, 12);
            g_ls_reach[s] = 0, g_ls_used[s] = 0;
            continue;
        }
        g_ls_vl[c] = cand[c], g_ls_cube[c] = s;
    }
    if (lamp >= 0 && g_ls_vl[0] == lamp && g_ls_cube[0] >= 0) g_ls_hard = ppl_lamp_hard_cube(g_ls_pos[g_ls_cube[0]], g_ls_reach[g_ls_cube[0]]);
    {   // each tested light's level shadow fades in as it joins (kept by its position: the lamp moving to another slot keeps it)
        static float pw[kLsN][3], pf[kLsN];
        static int pn;
        float nw[kLsN][3], nf[kLsN];
        int nn = 0;
        for (int q = 0; q < kLsN; q++) {
            g_ls_fade[q] = 0.0f;
            if (g_ls_vl[q] < 0 || g_ls_vl[q] >= g_vl_n) continue;
            const float *w = g_vl[g_ls_vl[q]].wpos;
            float fd = 0.0f;
            for (int k = 0; k < pn; k++) {
                const float dx = pw[k][0] - w[0], dy = pw[k][1] - w[1], dz = pw[k][2] - w[2];
                if (dx * dx + dy * dy + dz * dz < 0.25f) fd = pf[k];
            }
            fd = std::fmin(fd + kSwapStep, 1.0f);
            if (mask && g_ls_vl[q] != lamp) fd = g_vl[g_ls_vl[q]].steady ? ms_fade_of[g_ls_vl[q]] : 1.0f; // (the stable set's own fade)
            g_ls_fade[q] = fd;
            memcpy(nw[nn], w, 12), nf[nn++] = fd;
        }
        memcpy(pw, nw, sizeof nw), memcpy(pf, nf, sizeof nf), pn = nn;
    }
    g_ls_kind[0] = g_ls_kind[1] = 0;
    for (int q = 0; q < kLsN; q++)
        if (g_ls_vl[q] >= 0 && g_ls_vl[q] < g_vl_n) g_ls_kind[g_vl[g_ls_vl[q]].steady ? 0 : 1]++;
}

static void mask_frame(); // (below)
static IDirect3DTexture9 *cluster_build(IDirect3DDevice9 *d, int slots, float gain); // (below)
static void cluster_mask_inputs(PplMaskIn &in);
static int g_cl_tile[kVl]; // cluster_build: each light's shadow-atlas tile this frame (-1: none)

// this draw's rows as the frame's camera, when they are the world's
namespace {
bool pin_camera(uint32_t f)
{
    const float (*c)[4] = g_st.vs_constants;
    float eye[3], fwd[3];
    if (!eye_from_mvp(c, eye, fwd)) return false;
    float dx = eye[0] - g_cons_eye[0], dy = eye[1] - g_cons_eye[1], dz = eye[2] - g_cons_eye[2];
    if (dx * dx + dy * dy + dz * dz > 4.0f) return false;
    auto len = [](const float *v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    float l0 = len(c[10]), l1 = len(c[11]), l3 = len(c[13]);
    if (!(l0 > 1e-6f && l1 > 1e-6f && l3 > 1e-6f) || fabsf(l3 - 1.0f) > 0.02f) return false; // (a scaled space: not the world)
    g_inv_p00 = l3 / l0, g_inv_p11 = l3 / l1;
    memcpy(g_vp_rows[0], c[10], 16);
    memcpy(g_vp_rows[1], c[11], 16);
    memcpy(g_vp_rows[2], c[13], 16);
    { // depth = z / w with z = A w + B (a perspective projection): the screen-space shadows' metres (ULTRA)
        const float ww = c[13][0] * c[13][0] + c[13][1] * c[13][1] + c[13][2] * c[13][2];
        g_vp_za = ww > 1e-12f ? (c[12][0] * c[13][0] + c[12][1] * c[13][1] + c[12][2] * c[13][2]) / ww : 0.0f;
        g_vp_zb = c[12][3] - g_vp_za * c[13][3];
    }
    memcpy(g_vp_eye, eye, 12);
    memcpy(g_vp_fwd, fwd, 12);
    g_vp_ok = true;
    g_vp_frame = f;
    g_vp_pin = f;
    return true;
}
} // namespace

void ppl_frame_prepare(const VertexShader *vs)
{
    // owner playtest 4 ("explosions cause lighting flickers"): the camera was last frame's, and explosions shake
    // it. This frame's camera is pinned at its first draw whose camera position (solved from its model -> clip rows)
    // lies within 2 m of the one most level draws agreed on last frame (world space; the sky and moving pieces
    // have their own spaces). Lights and the shadow cube are made then, before the draw applies its state.
    static uint32_t frame = ~0u;
    uint32_t f = g_frame_count.load();
    if (f == frame || !vs || !g_cons_ok || !pin_camera(f)) return;
    frame = f;
    if (ppl_ultra() || ppl_sun_pass_now()) {
        IDirect3DSurface9 *ds = nullptr;
        if (SUCCEEDED(host3d::dev()->GetDepthStencilSurface(&ds)) && ds) ppl_depth_scene(ds), ds->Release();
    }
    frame_world_lights();
    static const bool off = getenv("BLACK_PPL_SHADOWS") && getenv("BLACK_PPL_SHADOWS")[0] == '0';
    // ULTRA with the shadow mask: the cube only for gunfire and explosions (the lamps' shadows are the mask's, each its own;
    // a lamp in slot 1 swapped the cube from lamp to lamp and to every burst of gunfire and back - 53 times on the corridor route)
    const bool cube_flash_only = ppl_ultra_shader() && ppl_mask_on();
    // (with the shadow mask: every flash, explosion and spark has its map in the atlas - mask_frame, cluster_build)
    if (!off && !(ppl_ultra_shader() && ppl_mask_on()) && g_vl_n && !g_vl[0].spark && !(cube_flash_only && g_vl[0].steady)) ppl_shadow_render(g_vl[0].wpos, g_vl[0].pos, g_vl[0].reach); // no cube for a spark flash (ppl_upload)
    if (!off) lamp_cubes_pick();
    if (ppl_clustered()) cluster_build(host3d::dev(), g_world_slots, env_f("BLACK_PPL_GAIN", 1.0f)); // (the mask pass reads its lists)
    mask_frame();
}

extern float g_sun[3], g_sun_w; // the world light (below)
extern float g_skysun[3], g_skysun_col[3];
extern bool g_skysun_ok;
float g_mv[32][3], g_mv_last[32][3]; int g_mv_n, g_mv_last_n; uint32_t g_mv_frame; // mover_seen
bool g_draw_char; // this draw has a vertex normal: a character / prop (ppl_sun_sample)
// owner: "the grass was flickering with light in mission 1": grass blades are thin alpha-tested quads, swaying, often
// seen edge-on, with no vertex normals - their normal (ddx / ddy of the position, flipped to face the eye) and the
// bump from a blade texture swing from pixel to pixel and frame to frame, so the sheen (Fresnel: strongest edge-on),
// the sun's relief and highlight and the lamps' glints lit them silver and sparkled. Alpha-tested level geometry
// (grass, leaves, fences, grates) is now lit as a character is: a soft wrap from the lights, no bump, no sheen, no
// world-light relief or highlight, no glints (v14i). BLACK_PPL_FOLIAGE=0: as before; =2: those draws tinted magenta.
bool g_draw_foliage;
namespace { void update_sun(uint32_t f); }

// view -> world rows: world_i = dot(rows[i].xyz, view) + rows[i].w (zeros before the first frame's rows)
static void ppl_view_to_world(float rows[3][4])
{
    if (!g_vp_ok) return;
    float R[3][3], t[3];
    const float s[3] = {g_inv_p00, g_inv_p11, 1.0f};
    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < 3; i++) R[r][i] = g_vp_rows[r][i] * s[r];
        t[r] = g_vp_rows[r][3] * s[r];
    }
    for (int i = 0; i < 3; i++) { // world = R^T (view - t)
        rows[i][0] = R[0][i], rows[i][1] = R[1][i], rows[i][2] = R[2][i];
        rows[i][3] = -(R[0][i] * t[0] + R[1][i] * t[1] + R[2][i] * t[2]);
    }
}

int ppl_ss_steps() { static const int steps = std::max(1, std::min((int)env_f("BLACK_PPL_SS_STEPS", 8.0f), 32)); return steps; } // a screen-space shadow ray's
// ULTRA's shadow mask (ppl_mask.cpp): this frame's lights for it - the world light, the tested lamps (as ppl_upload's
// c40-c42: steady reflect-only lamps with their cubes, x their fades), the slot lights that light (as its c24-c31)
// kBakeSwap where the sun's direction fits the painted light: missions 2, 3, 4 and 7 (their level folders)
static bool bake_swap_here()
{
    const int f = g_level_dir.load(std::memory_order_relaxed);
    if (bake_swap() == 1 && ppl_bake_on()) return false; // (their edges are cast again in the maps themselves: ppl_bake.cpp)
    return bake_swap() > 1 || (bake_swap() == 1 && (f == 3 || f == 4 || f == 5 || f == 8));
}

static void mask_frame()
{
    // mission 6's sun: what of the level it reaches (owner: "the sun light must have a geometry pass so it wont lit brushes that
    // it shouldnt like indoor brushes")
    float sunmap[3][4] = {};
    IDirect3DTexture9 *smt = g_skysun_ok && g_sun_w > 0.0f && g_vp_ok && ppl_med() ? ppl_sun_map(g_vp_eye, g_skysun, sunmap, kSunLow) : nullptr;
    const bool sunonly = !ppl_ultra_shader();
    if (!g_vp_ok || !ppl_mask_on() || (sunonly && !ppl_sun_pass_now())) return; // (BLACK_PPL_SS=0: the wall tests still, no rays - ppl_upload)
    static const float gain = env_f("BLACK_PPL_GAIN", 1.0f);
    static const float ss_len = env_f("BLACK_PPL_SS_LEN", 3.0f), ss_thick = env_f("BLACK_PPL_SS_THICK", 0.45f);
    static const float sunsh = env_f("BLACK_PPL_SUNSHADOW", 0.5f), lampsh = env_f("BLACK_PPL_LAMPSHADOW", 0.5f);
    static const float hard = std::fmax(env_f("BLACK_PPL_LAMPHARD", 0.7f), 0.0f);
    const int steps = ppl_ss_steps();
    auto lum = [](float r, float g, float b) { return 0.299f * r + 0.587f * g + 0.114f * b; };
    PplMaskIn in = {};
    std::fill(std::begin(in.lt), std::end(in.lt), -1.0f);
    memcpy(in.sun, g_sun, 12), in.sun[3] = sunsh > 0.0f && g_sun_w > 0.0f ? 1.0f : 0.0f;
    in.sunonly = sunonly, in.swap = bake_swap_here();
    const int slots = g_world_slots; // (as ppl_upload)
    if (!sunonly) {
    for (int q = 0; q < kMaskLamps && q < kLsN; q++) { // (as ppl_upload's c56-c68: lights the shader gets, with a cube)
        const int vi = g_ls_vl[q];
        if (vi < 0 || vi >= g_vl_n || vi >= slots + extra_cap()) continue;
        const int cb = g_ls_cube[q];
        if (cb < 0) continue;
        const ViewLight &v = g_vl[vi];
        memcpy(in.lp[q], g_ls_pos[cb], 12), in.lp[q][3] = g_ls_reach[cb];
        in.lr[q] = v.reach;
        in.lt[q] = (float)g_cl_tile[vi]; // (its glint past the cube's reach; read only with this frame's lists, cluster_mask_inputs)
        if (v.spec_only && v.steady) in.lb[q] = lum(v.col[0], v.col[1], v.col[2]) * gain * g_ls_fade[q]; // (c40-c42: lamps only)
        in.cube[q] = q == 0 && g_ls_hard ? ppl_lamp_hard_cube_tex() : ppl_lamp_cube_tex(cb); // (slot 0: the lamp's sharp cube, v15f)
    }
    float vw[3][4] = {};
    ppl_view_to_world(vw);
    const float fl = flash_intensity() * gain;
    if (fl > 0.0f && g_flash.reach > 0.0f) { // slot 0: the player's muzzle flash (view space)
        const float p[3] = {g_flash.x, g_flash.y, g_flash.z};
        for (int i = 0; i < 3; i++) in.sl[0][i] = vw[i][0] * p[0] + vw[i][1] * p[1] + vw[i][2] * p[2] + vw[i][3];
        in.sl[0][3] = g_flash.reach, in.sw[0] = lum(g_flash.r, g_flash.g, g_flash.b) * fl;
    }
    for (int i = 0; i < g_vl_n && i < slots; i++) {
        if (g_vl[i].spec_only) continue; // (glints: nothing of theirs to take away)
        memcpy(in.sl[1 + i], g_vl[i].wpos, 12), in.sl[1 + i][3] = g_vl[i].reach;
        in.sw[1 + i] = lum(g_vl[i].col[0], g_vl[i].col[1], g_vl[i].col[2]) * gain;
    }
    for (int i = 0; i < 4; i++) { // their walls: a map each in the atlas (the player's flash first: it always gets this frame's share)
        in.st[i][3] = -2.0f;
        if (!(in.sw[i] > 0.0f) || !(in.sl[i][3] > 0.0f)) continue;
        float fd = 0.0f, tr = 0.0f;
        const int at = ppl_atlas_tile(in.sl[i], in.sl[i][3], &fd, &tr, g_vp_eye, in.st[i], i == 0);
        in.st[i][3] = (float)at;
    }
    in.atlas = ppl_atlas_tex();
    }
    in.ss_len = ss_len, in.ss_thick = ss_thick, in.lampsh = lampsh, in.hard = hard, in.steps = steps;
    static const float soft_ls = env_f("BLACK_PPL_SOFT_LAMP", 0.15f), envs = env_f("BLACK_PPL_ENVSHADOW", 0.6f), envl = env_f("BLACK_PPL_ENVLEN", 4.0f);
    in.soft = soft_ls, in.glint_fr = glint_far(1), in.env_share = envs, in.env_len = envl;
    if (!sunonly) cluster_mask_inputs(in); // stage 2: every lamp's level shadow from the atlas, through the lists
    // owner: "the sun seems to cast shadows indoors while it shouldnt", "perhaps all sun need geometry pass for light and shadows",
    // "the shadow is small and only hang on the edge of the pillar": every mission's sun is tested against the whole level and the
    // settled props. Then: "the game already has baked in shadows" - the level (walls, trees, roofs) only keeps the sun's shine
    // out, what is not in the baked light casts: the settled props from their map, soldiers and the rest from the screen's depth
    static const bool worldsun = env_f("BLACK_PPL_WORLDSUN", 1.0f) > 0.0f; // 0: the world light's shadow from the screen's depth only
    if (!smt && worldsun && !g_skysun_ok && in.sun[3] > 0.0f && g_sun_w > 0.5f) {
        smt = ppl_sun_map(g_vp_eye, g_sun, sunmap, kSunWorld);
        if (smt) in.propmap = ppl_sun_map(g_vp_eye, g_sun, in.pm, kSunProps);
    }
    in.sunmap = smt, memcpy(in.sm, sunmap, sizeof in.sm);
    { // the 8 nearest soldiers of the frame the depth is from (their list turns over with the first one drawn)
        static const float rad = env_f("BLACK_PPL_MOVER_R", 1.35f), up = env_f("BLACK_PPL_MOVER_UP", 0.9f);
        const bool turned = g_mv_frame == g_frame_count.load();
        const float (*l)[3] = turned ? g_mv_last : g_mv;
        const int n = turned ? g_mv_last_n : g_frame_count.load() - g_mv_frame <= 2 ? g_mv_n : 0;
        std::pair<float, int> o[32];
        for (int i = 0; i < n; i++) {
            const float dx = l[i][0] - g_vp_eye[0], dy = l[i][1] - g_vp_eye[1], dz = l[i][2] - g_vp_eye[2];
            o[i] = {dx * dx + dy * dy + dz * dz, i};
        }
        std::sort(o, o + n);
        for (int i = 0; i < n && i < 8; i++) memcpy(in.mv[i], l[o[i].second], 12), in.mv[i][1] += up, in.mv[i][3] = rad;
    }
    ppl_mask_build(in);
    static uint32_t lamps, slots_n, frames;
    for (int q = 0; q < kMaskLamps; q++) lamps += in.lb[q] > 0.0f;
    for (int i = 0; i < 4; i++) slots_n += in.sw[i] > 0.0f;
    if (++frames == 600) { // (the mean over 10 s)
        logf("[ppl] shadow mask: %.1f lamps, %.1f slot lights a frame (sun %s)", lamps / 600.0, slots_n / 600.0, in.sun[3] > 0 ? "on" : "off");
        lamps = slots_n = frames = 0;
    }
}

// The lighting's own constants (pixel c23 and up, vertex c201 and up - no other code writes them; the present and
// overlay passes restore them with a state block): sent only when they changed since they were last sent. Perf
// (owner: "optimizations are needed"): ~90 registers went to the driver on every draw, the same for the whole frame.
namespace {
float g_ps_sent[256][4], g_vs_sent[256][4];
bool g_ps_ok[256], g_vs_ok[256];
}
void ppl_forget_consts()
{
    memset(g_ps_ok, 0, sizeof g_ps_ok);
    memset(g_vs_ok, 0, sizeof g_vs_ok);
}
// a shader bind writes the shader's own literal constants (def) over the registers: send ours again after it
void ppl_ps_const_lost(int reg) { g_ps_ok[reg] = false; }
void ppl_shader_changed(bool ps) { memset(ps ? g_ps_ok : g_vs_ok, 0, sizeof g_ps_ok); }
static void send_consts(IDirect3DDevice9 *d, bool ps, int reg, const float *v, int n)
{
    float (*sent)[4] = ps ? g_ps_sent : g_vs_sent;
    bool *ok = ps ? g_ps_ok : g_vs_ok;
    static const bool nocache = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 2); // tests: send every time
    bool same = !nocache;
    for (int i = 0; i < n && same; i++) same = ok[reg + i] && memcmp(sent[reg + i], v + i * 4, 16) == 0;
    static const bool check = getenv("BLACK_PPL_NOCACHE") && (atoi(getenv("BLACK_PPL_NOCACHE")) & 8); // tests: does the device hold it?
    if (check && same) {
        float cur[64][4];
        if (n <= 64 && SUCCEEDED(ps ? d->GetPixelShaderConstantF(reg, &cur[0][0], n) : d->GetVertexShaderConstantF(reg, &cur[0][0], n)) &&
            memcmp(cur, v, (size_t)n * 16) != 0) {
            static int nm;
            int r = 0;
            while (r < n - 1 && !memcmp(cur[r], v + r * 4, 16)) r++;
            if (nm++ < 40)
                logf("[ppl] %s constants c%d: device %g %g %g %g, cache %g %g %g %g (frame %u)", ps ? "pixel" : "vertex", reg + r, cur[r][0], cur[r][1], cur[r][2],
                     cur[r][3], v[r * 4], v[r * 4 + 1], v[r * 4 + 2], v[r * 4 + 3], g_frame_count.load());
        }
    }
    if (same) return;
    if (ps) d->SetPixelShaderConstantF(reg, v, n);
    else d->SetVertexShaderConstantF(reg, v, n);
    memcpy(sent[reg], v, (size_t)n * 16);
    for (int i = 0; i < n; i++) ok[reg + i] = true;
}

void ppl_upload_vs(IDirect3DDevice9 *d)
{
    // c201 1/P00, 1/P11; c202-c204 view -> world (rows); c205 the shadowed light in world space
    update_sun(g_frame_count.load());
    float k[7][4] = {{g_inv_p00, g_inv_p11, 0, 0}};
    // c206 the lamp map: its world x, z corner, 1 / its size, the camera height it was made for
    k[5][0] = g_map_o[0], k[5][1] = g_map_o[1], k[5][2] = 1.0f / (kMap * kCell), k[5][3] = g_map_o[2];
    ppl_view_to_world(&k[1]);
    if (g_vl_n) memcpy(k[4], g_vl[0].wpos, 12);
    // c207 the world light in view space (unit) and its strength
    static const float sun_gain_env = env_f("BLACK_PPL_SUN", 0.8f);
    const float sun_gain = ppl_med() ? sun_gain_env : 0.0f; // LIGHTING LOW: no world light
    if (g_vp_ok && sun_gain > 0.0f) {
        float v[3];
        for (int r = 0; r < 3; r++) v[r] = g_vp_rows[r][0] * g_sun[0] + g_vp_rows[r][1] * g_sun[1] + g_vp_rows[r][2] * g_sun[2];
        v[0] *= g_inv_p00, v[1] *= g_inv_p11;
        float n = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (n > 1e-6f) k[6][0] = v[0] / n, k[6][1] = v[1] / n, k[6][2] = v[2] / n, k[6][3] = g_draw_char || g_draw_foliage ? 0.0f : sun_gain * g_sun_w;
    }
    send_consts(d, false, 201, &k[0][0], 7);
}

// The ps_3_0 light pass takes these as constants (c51 / c52): its vertex shader has no room left to pass them
void ppl_view_up_and_sun(float up[4], float sun[4])
{
    up[0] = 0, up[1] = 1, up[2] = 0, up[3] = ppl_high() ? 1.0f : 0.0f; // .w: the sun's highlight (HIGH only)
    sun[0] = sun[1] = sun[2] = sun[3] = 0;
    if (!g_vp_ok) return;
    const float s[3] = {g_inv_p00, g_inv_p11, 1.0f};
    for (int r = 0; r < 3; r++) up[r] = g_vp_rows[r][1] * s[r]; // view-space up = R * (0, 1, 0)
    static const float sun_gain_env = env_f("BLACK_PPL_SUN", 0.8f);
    const float sun_gain = ppl_med() ? sun_gain_env : 0.0f; // LIGHTING LOW: no world light
    if (sun_gain <= 0.0f) return;
    float v[3];
    for (int r = 0; r < 3; r++) v[r] = (g_vp_rows[r][0] * g_sun[0] + g_vp_rows[r][1] * g_sun[1] + g_vp_rows[r][2] * g_sun[2]) * s[r];
    float n = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    // characters / props / guns: no world light of their own (the game's shading has it), but on ULTRA its strength for
    // its shadow (v15e, build_sm3's u3: a character in a wall's shadow loses the sun's share; BLACK_PPL_SUNCHAR=0: not)
    static const bool sun_char = env_f("BLACK_PPL_SUNCHAR", 1.0f) > 0.0f;
    const bool none = g_draw_foliage || (g_draw_char && !(sun_char && (ppl_ultra_shader() || ppl_sun_pass_now())));
    if (n > 1e-6f) sun[0] = v[0] / n, sun[1] = v[1] / n, sun[2] = v[2] / n, sun[3] = none ? 0.0f : sun_gain * g_sun_w;
}

// For ppl_water.cpp: view -> world rows, the 8 strongest world lights this frame (view position, reach; colour), 1 / P00, 1 / P11
void ppl_water_frame(float vw[3][4], float lights[16][4], int *nl, float inv[2])
{
    memset(vw, 0, 48);
    ppl_view_to_world(vw);
    static const float gain = env_f("BLACK_PPL_GAIN", 1.0f);
    int n = 0;
    for (int i = 0; i < g_vl_n && n < 8; i++, n++) {
        const ViewLight &v = g_vl[i];
        memcpy(lights[2 * n], v.pos, 12), lights[2 * n][3] = v.reach;
        for (int k = 0; k < 3; k++) lights[2 * n + 1][k] = v.col[k] * gain;
        lights[2 * n + 1][3] = 0;
    }
    *nl = n;
    inv[0] = g_inv_p00, inv[1] = g_inv_p11;
}

// The lamp map onto sampler 5 (made / refreshed on the first lit draw of a frame)
void lampmap_bind(IDirect3DDevice9 *d)
{
    if (!g_map_frame || g_map_failed) { ppl_stage_bind(d, 5, nullptr, 2); return; }
    if (!g_map_tex && FAILED(d->CreateTexture(kMap, kMap, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_map_tex, nullptr))) {
        g_map_tex = nullptr, g_map_failed = true;
        logf("[ppl] lamp map: no texture (CreateTexture failed): far lamps off");
        ppl_stage_bind(d, 5, nullptr, 2);
        return;
    }
    if (g_map_sent != g_map_frame) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_map_tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            for (int y = 0; y < kMap; y++) memcpy((uint8_t *)lr.pBits + (size_t)y * lr.Pitch, g_map_px + y * kMap, kMap * 4);
            g_map_tex->UnlockRect(0);
            g_map_sent = g_map_frame;
        }
    }
    ppl_stage_bind(d, 5, g_map_tex, 2);
}

static IDirect3DSurface9 *g_bulb_rt, *g_bulb_sys; // the screen colour of a bulb: 8 x 8 (ppl_before_present)

void ppl_lampmap_release()
{
    if (g_map_tex) g_map_tex->Release();
    g_map_tex = nullptr;
    g_map_sent = ~0u;
    if (g_bulb_rt) g_bulb_rt->Release();
    if (g_bulb_sys) g_bulb_sys->Release();
    g_bulb_rt = g_bulb_sys = nullptr;
}

// owner: "Read from screen" - a bulb's colour is in none of its draw's data (white vertices, no texture bound, no
// tint): its orange is made while it is drawn. Once per bulb, the finished frame is read where the bulb shows: the
// small square around it scaled into 8 x 8 on the GPU (anti-aliasing resolved), read back, the brighter half of the
// pixels averaged - the bulb, not what is around it. One bulb every 10 frames at most; a bulb in place for 2 s, its
// wall check clear, on screen and within 25 m; too dark (something in front): tried again later, 5 times at most.
void ppl_before_present(IDirect3DDevice9 *d, int w, int h)
{
    if (d) ps_prepare_known();
    if (!d || !ppl_med() || w <= 16 || h <= 16 || !g_vp_ok) return;
    const uint32_t f = g_frame_count.load();
    if (f % 3) return; // (was every 10 frames)
    Bulb *pick = nullptr;
    float sx = 0, sy = 0, rad = 0;
    for (Bulb &B : g_bulb) {
        // retries 2 s apart (the 5 tries went in 1/4 s from one view: a dim bulb never got its colour), 10 at most
        if (!B.used || B.col_read || B.tries >= 10 || f < B.retry || f - B.born < 60 || f - B.seen > 2 || !B.on || B.vis < 0.6f) continue;
        {
            auto mi = g_bulb_model.find(B.model);
            if (mi != g_bulb_model.end() && mi->second.n >= 6) { B.col_read = true; continue; } // its model's colour is settled
        }
        if (B.aimed) { // a floodlight from the side or from behind shows its case, not its lens
            const float x = g_vp_eye[0] - B.pos[0], y = g_vp_eye[1] - B.pos[1], z = g_vp_eye[2] - B.pos[2];
            if (x * B.aim[0] + y * B.aim[1] + z * B.aim[2] < 0.3f * sqrtf(x * x + y * y + z * z)) continue;
        }
        float v[3];
        if (!world_to_view(B.pos, v) || v[2] < 1.0f || v[2] > 50.0f) continue; // (was 25 m)
        const float nx = v[0] / (g_inv_p00 * v[2]), ny = v[1] / (g_inv_p11 * v[2]);
        if (fabsf(nx) > 0.9f || fabsf(ny) > 0.9f) continue;
        sx = (nx * 0.5f + 0.5f) * w, sy = (0.5f - ny * 0.5f) * h;
        rad = 0.15f * (h * 0.5f) / (g_inv_p11 * v[2]);
        // owner: "glint pick up the colors anymore": far bulbs (3 px) were mostly what is around them - 5 px at least
        if (rad < 5.0f) continue;
        rad = std::fmin(rad, 24.0f);
        pick = &B;
        break;
    }
    if (!pick) return;
    if (!g_bulb_rt && FAILED(d->CreateRenderTarget(8, 8, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_bulb_rt, nullptr))) return;
    if (!g_bulb_sys && FAILED(d->CreateOffscreenPlainSurface(8, 8, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &g_bulb_sys, nullptr))) return;
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    RECT r = {(LONG)(sx - rad), (LONG)(sy - rad), (LONG)(sx + rad) + 1, (LONG)(sy + rad) + 1};
    r.left = std::max<LONG>(r.left, 0), r.top = std::max<LONG>(r.top, 0), r.right = std::min<LONG>(r.right, w), r.bottom = std::min<LONG>(r.bottom, h);
    bool ok = r.right > r.left && r.bottom > r.top && SUCCEEDED(d->StretchRect(bb, &r, g_bulb_rt, nullptr, D3DTEXF_LINEAR)) &&
              SUCCEEDED(d->GetRenderTargetData(g_bulb_rt, g_bulb_sys));
    bb->Release();
    pick->tries++;
    pick->retry = f + 120;
    if (!ok) return;
    D3DLOCKED_RECT lr;
    if (FAILED(g_bulb_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return;
    float px[64][3], lum[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            uint32_t c;
            memcpy(&c, (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch + x * 4, 4);
            float *q = px[y * 8 + x];
            q[0] = ((c >> 16) & 255) / 255.0f, q[1] = ((c >> 8) & 255) / 255.0f, q[2] = (c & 255) / 255.0f;
            lum[y * 8 + x] = 0.299f * q[0] + 0.587f * q[1] + 0.114f * q[2];
        }
    g_bulb_sys->UnlockRect();
    float sorted[64];
    memcpy(sorted, lum, sizeof sorted);
    std::sort(sorted, sorted + 64);
    const float median = sorted[32];
    float acc[3] = {0, 0, 0}, wsum = 0;
    for (int i = 0; i < 64; i++)
        if (lum[i] >= median) {
            for (int k = 0; k < 3; k++) acc[k] += px[i][k] * lum[i];
            wsum += lum[i];
        }
    if (wsum <= 0) return;
    for (int k = 0; k < 3; k++) acc[k] /= wsum;
    const float m = std::fmax(std::fmax(acc[0], acc[1]), acc[2]);
    static uint32_t bl; // (20 lines: log writes can stall the game)
    if (m < 0.3f) { // too dark: something in front of it, off, or the level still fading in (readings at 30 s were grey) - later
        if (bl++ < 20) logf("[ppl] bulb at %.1f %.1f %.1f: screen colour too dark (%.2f %.2f %.2f), try %u", pick->pos[0], pick->pos[1], pick->pos[2], acc[0], acc[1], acc[2], pick->tries);
        return;
    }
    if (acc[1] < 0.2f * acc[0] && acc[2] < 0.2f * acc[0]) { // almost pure red: the hit effect tinting the frame (a test run under fire) - later
        if (bl++ < 20) logf("[ppl] bulb at %.1f %.1f %.1f: screen colour red (%.2f %.2f %.2f) - the hit effect? try %u", pick->pos[0], pick->pos[1], pick->pos[2], acc[0], acc[1], acc[2], pick->tries);
        return;
    }
    for (int k = 0; k < 3; k++) pick->col[k] = acc[k] / m;
    pick->col_read = true;
    {
        ModelCol &mc = g_bulb_model[pick->model];
        for (int k = 0; k < 3; k++) mc.acc[k] += pick->col[k];
        mc.n++;
    }
    if (bl++ < 20)
        logf("[ppl] bulb at %.1f %.1f %.1f: screen colour %.2f %.2f %.2f (pixel %.0f %.0f, %.0f px around, frame %u, %dx%d)", pick->pos[0], pick->pos[1], pick->pos[2], acc[0], acc[1],
             acc[2], sx, sy, rad, f, w, h);
}

// Everything is in view space (x right, y up, z forward, metres; the eye at 0): the vertex shader rebuilds it
// from its clip position, so skinned arms and the gun work like level geometry and no world matrix is needed.
extern int g_ps19; // pshader.h

// ---- The clustered light pass (ppl_clustered): the lights past the slots in a texture, a list per screen region ----
// One A32B32G32R32F texture, 1024 x 64 (kCl*), rebuilt once a frame (after frame_world_lights):
//   texels 0-2047: light i at 4i (view position, reach - negative: reflect-only), 4i + 1 (colour x gain, glint sharpness),
//     as the constant places had them (far glints' longer reach and sharper lobe included), 4i + 2 (world position, its
//     shadow-atlas tile + 0.99 x its fade-in, -1: none, -2: one of the tested lights - the mask's soft wall test serves;
//     stage 2), 4i + 3 (the tile's reach, its level-shadow brightness - lamps only - 1 if tested, the tile's fade-in);
//   from kClHead: one texel per region (x + kClX (y + kClY z)): its list's start (in indices, a multiple of 4) and length;
//   from kClIdx: the lists, 4 light numbers a texel.
// Regions: kClX x kClY screen tiles x kClZ depth slices (exponential, 0.5 m to 400 m). A light goes into every region
// whose view-space box its sphere (its glint's reach) touches - first test: the screen rectangle of its box and the
// slices of its depth range (that alone filled regions past kClMax: 35000 entries a frame dropped in the corridor);
// strongest first, kClMax a region at most.
constexpr int kClW = 1024, kClH = 64, kClX = 32, kClY = 18, kClZ = 16, kClMax = 64;
constexpr int kClHead = 2048, kClIdx = kClHead + kClX * kClY * kClZ;
constexpr float kClZn = 0.5f, kClZf = 400.0f;
namespace {
IDirect3DTexture9 *g_cl_tex;
bool g_cl_failed;
uint32_t g_cl_frame = ~0u;
float g_cl_consts[2][4]; // c48: P00, P11, slice scale, slice bias; c49: x on
struct ClStat { uint64_t lights, entries, full, frames, tiles; } g_cl_stat;
}
void ppl_cluster_release()
{
    if (g_cl_tex) g_cl_tex->Release();
    g_cl_tex = nullptr;
    g_cl_frame = ~0u;
}
static void cluster_mask_inputs(PplMaskIn &in)
{
    if (!ppl_clustered() || !g_cl_tex || !(g_cl_consts[1][0] > 0.0f) || g_cl_frame != g_frame_count.load()) return;
    in.cl = g_cl_tex, in.atlas = ppl_atlas_tex();
    memcpy(in.cl_consts, g_cl_consts[0], 16);
}
static IDirect3DTexture9 *cluster_build(IDirect3DDevice9 *d, int slots, float gain)
{
    const uint32_t f = g_frame_count.load();
    if (g_cl_frame == f) return g_cl_tex;
    g_cl_frame = f;
    std::fill(std::begin(g_cl_tile), std::end(g_cl_tile), -1);
    g_cl_consts[1][0] = 0.0f;
    if (g_cl_failed || !(g_inv_p00 > 0.0f) || !(g_inv_p11 > 0.0f)) return nullptr;
    if (!g_cl_tex && FAILED(d->CreateTexture(kClW, kClH, 1, D3DUSAGE_DYNAMIC, D3DFMT_A32B32G32R32F, D3DPOOL_DEFAULT, &g_cl_tex, nullptr))) {
        g_cl_failed = true;
        logf("[ppl] clustered lights: no A32B32G32R32F texture - the constant places");
        return nullptr;
    }
    static std::vector<float> tx(kClW * kClH * 4);
    std::fill(tx.begin(), tx.end(), 0.0f);
    float (*T)[4] = reinterpret_cast<float (*)[4]>(tx.data());
    const float p00 = 1.0f / g_inv_p00, p11 = 1.0f / g_inv_p11;
    const float zk = (float)kClZ / logf(kClZf / kClZn), zb = -logf(kClZn) * zk;
    const int nl = std::max(0, std::min(g_vl_n - slots, kClExtra));
    bool tested[kVl] = {}; // (the tested lights: the mask's soft wall test and level shadow)
    for (int q = 0; q < kLsN; q++)
        if (g_ls_vl[q] >= 0 && g_ls_vl[q] < kVl && g_ls_cube[q] >= 0) tested[g_ls_vl[q]] = true;
    uint32_t tiles = 0;
    static uint16_t cnt[kClX * kClY * kClZ];
    static uint16_t lst[kClX * kClY * kClZ][kClMax];
    memset(cnt, 0, sizeof cnt);
    uint32_t entries = 0, full = 0;
    float sz[kClZ + 1]; // the slices' depths
    for (int z = 0; z <= kClZ; z++) sz[z] = z == 0 ? 0.0f : z == kClZ ? 1e6f : kClZn * expf(z / zk);
    for (int i = 0; i < nl; i++) {
        const ViewLight &v = g_vl[slots + i];
        float r = v.reach, g = gain, ex = glint_far(0);
        if (v.spec_only) { // (as the constant places: far glints reach further, sharper, a little brighter)
            const float t = far_t(v);
            r *= 1.0f + (glint_far(1) - 1.0f) * t, ex += (glint_far(2) - ex) * t, g *= 1.0f + (glint_far(3) - 1.0f) * t;
        }
        float *P = T[4 * i], *K = T[4 * i + 1], *W = T[4 * i + 2], *X = T[4 * i + 3];
        memcpy(P, v.pos, 12), P[3] = v.spec_only ? -r : r;
        K[0] = v.col[0] * g, K[1] = v.col[1] * g, K[2] = v.col[2] * g;
        // stage 3: K.w = floor(its own reach x 10) x 64 + its glint's sharpness (< 64): the lamp light on characters and the
        // bumps' relief reach as far as the light itself (its glint further)
        K[3] = floorf(std::fmin(v.reach, 400.0f) * 10.0f) * 64.0f + std::fmin(ex, 63.0f);
        // stage 2: its map in the shadow atlas (lamps: steady lights; gunfire and sparks pass too fast) - the wall test for
        // the lights past the tested 10 and every lamp's level shadow (the mask pass)
        memcpy(W, v.wpos, 12), W[3] = tested[slots + i] ? -2.0f : -1.0f; // (W.w: -2 tested, -1 no map, else its tile + its fade-in x 0.99)
        X[2] = tested[slots + i] ? 1.0f : 0.0f;
        if (!v.steady || v.spark) {
            // owner: "the muzzle flash, explosion and sparks can leak": those past the 3 slots had no wall test. A map each, as the
            // lamps; not drawn yet: no light this frame
            float fd = 0.0f, tr = v.reach;
            const int at = ppl_atlas_tile(v.wpos, v.reach, &fd, &tr, g_vp_eye, W);
            if (at >= 0) W[3] = (float)at + 0.99f;
            else if (at == -1) K[0] = K[1] = K[2] = 0.0f;
        } else {
            float fd = 0.0f, tr = v.reach;
            // owner: "the lamps doesnt have proper shadow maps since it can leak through the brushes, especially in the dock level near the
            // stair": the map held the walls within the lamp's reach only, while its glint goes up to GLINT_FAR_REACH x further: every
            // wall past the reach was missing (the docks' lamp by the stairs: 47 % of its directions). Now it is drawn as far as
            // the glint can go; the reach itself (X[0]: the level shadow's falloff) stays the lamp's. BLACK_PPL_LAMPFAR=0: as before
            static const bool lampfar = env_f("BLACK_PPL_LAMPFAR", 1.0f) > 0.0f;
            const int at = ppl_atlas_tile(v.wpos, v.reach * (v.spec_only && lampfar ? glint_far(1) : 1.0f), &fd, &tr);
            if (lampfar && v.spec_only) g_cl_tile[slots + i] = at, tr = v.reach;
            if (at >= 0) {
                if (W[3] == -1.0f) W[3] = (float)at + 0.99f * fd;
                X[0] = tr, X[3] = fd;
                // its level shadow x its wall gate: a lamp in the next room has none of its light in this room's bake - its wall
                // took a share of the baked light up to ENVLEN behind it (with every lamp that darkened floors by the walls)
                if (v.spec_only) X[1] = (0.299f * v.col[0] + 0.587f * v.col[1] + 0.114f * v.col[2]) * gain * v.wvis;
                tiles++;
            }
        }
        if (K[0] + K[1] + K[2] <= 0.0f) continue;
        const float px = v.pos[0], py = v.pos[1], pz = v.pos[2];
        if (pz + r < 0.05f) continue; // behind the eye
        int x0 = 0, x1 = kClX - 1, y0 = 0, y1 = kClY - 1;
        const float zn = pz - r, zf = pz + r;
        if (zn > 0.1f) { // the box's screen rectangle (else: it reaches the eye - the whole screen)
            const float ax = std::fmin((px - r) / zn, (px - r) / zf) * p00, bx = std::fmax((px + r) / zn, (px + r) / zf) * p00;
            const float ay = std::fmin((py - r) / zn, (py - r) / zf) * p11, by = std::fmax((py + r) / zn, (py + r) / zf) * p11;
            if (ax > 1.0f || bx < -1.0f || ay > 1.0f || by < -1.0f) continue; // off screen
            x0 = std::max(0, (int)floorf((ax * 0.5f + 0.5f) * kClX)), x1 = std::min(kClX - 1, (int)floorf((bx * 0.5f + 0.5f) * kClX));
            y0 = std::max(0, (int)floorf((-by * 0.5f + 0.5f) * kClY)), y1 = std::min(kClY - 1, (int)floorf((-ay * 0.5f + 0.5f) * kClY));
        }
        const int z0 = std::max(0, std::min(kClZ - 1, (int)floorf(logf(std::fmax(zn, 0.05f)) * zk + zb)));
        const int z1 = std::max(0, std::min(kClZ - 1, (int)floorf(logf(std::fmax(zf, 0.05f)) * zk + zb)));
        const float r2 = r * r;
        for (int z = z0; z <= z1; z++) {
            const float za = sz[z], zc = sz[z + 1];
            const float dz = pz < za ? za - pz : pz > zc ? pz - zc : 0.0f;
            if (dz * dz >= r2) continue;
            for (int y = y0; y <= y1; y++) {
                // the region's box: the tile's rays (ndc / P) over the slice's depths
                const float ny0 = 1.0f - 2.0f * (y + 1) / kClY, ny1 = 1.0f - 2.0f * y / kClY;
                const float ya = std::fmin(std::fmin(ny0 * za, ny0 * zc), std::fmin(ny1 * za, ny1 * zc)) / p11;
                const float yb = std::fmax(std::fmax(ny0 * za, ny0 * zc), std::fmax(ny1 * za, ny1 * zc)) / p11;
                const float dy = py < ya ? ya - py : py > yb ? py - yb : 0.0f;
                if (dz * dz + dy * dy >= r2) continue;
                // the tiles in this row whose box meets [px - rr, px + rr] (rr: the sphere's half-width left here): a tile's
                // box runs from nx0 (zc if nx0 < 0, else za) / P00 to nx1 (za if nx1 < 0, else zc) / P00 - both rise with x
                const float rr = sqrtf(r2 - dz * dz - dy * dy), qa = px - rr, qb = px + rr;
                const float t1 = qa > 0.0f ? qa * p00 / zc : qa * p00 / std::fmax(za, 1e-3f); // nx1 > t1
                const float t0 = qb > 0.0f ? qb * p00 / std::fmax(za, 1e-3f) : qb * p00 / zc; // nx0 < t0
                const int xa = std::max(x0, (int)floorf((t1 + 1.0f) * kClX * 0.5f)), xb = std::min(x1, (int)ceilf((t0 + 1.0f) * kClX * 0.5f) - 1);
                for (int x = xa; x <= xb; x++) {
                    const int c = x + kClX * (y + kClY * z);
                    if (cnt[c] < kClMax) lst[c][cnt[c]++] = (uint16_t)i, entries++;
                    else full++;
                }
            }
        }
    }
    int at = 0; // in indices
    const int cap = (kClW * kClH - kClIdx) * 4;
    for (int c = 0; c < kClX * kClY * kClZ; c++) {
        int n = cnt[c];
        if (at + n > cap) n = std::max(0, cap - at), full += cnt[c] - n;
        float *H = T[kClHead + c];
        H[0] = (float)at, H[1] = (float)n;
        for (int k = 0; k < n; k++) T[kClIdx + (at + k) / 4][(at + k) % 4] = (float)lst[c][k];
        at += (n + 3) & ~3;
    }
    D3DLOCKED_RECT lr;
    if (FAILED(g_cl_tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) return nullptr;
    for (int y = 0; y < kClH; y++) memcpy((uint8_t *)lr.pBits + y * lr.Pitch, &tx[y * kClW * 4], kClW * 16);
    g_cl_tex->UnlockRect(0);
    g_cl_consts[0][0] = p00, g_cl_consts[0][1] = p11, g_cl_consts[0][2] = zk, g_cl_consts[0][3] = zb;
    g_cl_consts[1][0] = 1.0f, g_cl_consts[1][2] = (float)nl;
    g_cl_stat.lights += nl, g_cl_stat.entries += entries, g_cl_stat.full += full, g_cl_stat.frames++, g_cl_stat.tiles += tiles;
    if (g_cl_stat.frames == 600) {
        logf("[ppl] clustered lights: %.1f lights a frame (%.1f with a shadow-atlas map), %.0f region entries, %.1f dropped (a region full)",
             g_cl_stat.lights / 600.0, g_cl_stat.tiles / 600.0, g_cl_stat.entries / 600.0, g_cl_stat.full / 600.0);
        g_cl_stat = {};
    }
    return g_cl_tex;
}

void ppl_upload(IDirect3DDevice9 *d)
{
    static const float bump = env_f("BLACK_PPL_BUMP", 0.03f);   // height of full white over black, metres
    static const float gain = env_f("BLACK_PPL_GAIN", 1.0f);
    static const float gun_gain = env_f("BLACK_PPL_GUN", 0.5f); // the gun sits right at the flash
    static const float dbg_mode = env_f("BLACK_PPL_DEBUG", 0.0f);
    static const float dbg = dbg_mode >= 2 ? -0.35f : dbg_mode > 0 ? 0.35f : 0.0f; // c28.w: < 0 = shadows only
    frame_world_lights();
    float k[9][4] = {}; // c23..c31 (ps_2_a has 32 constants; the game's combiners use c0-c22)
    // c23 texel size of texture 0, bump height, this draw's light gain
    uint32_t w = 1, h = 1, dd, lv;
    pixel_container_dims((PixelContainer *)g_st.textures[0], &w, &h, &dd, &lv);
    k[0][0] = 1.0f / (float)(w ? w : 1), k[0][1] = 1.0f / (float)(h ? h : 1), k[0][2] = g_draw_char ? -1.0f : g_draw_foliage ? -2.0f : bump; // (foliage too: soft light, no bump; -2: it takes the lamps' shadow)
    // owner: "there is visible square on the clone model when ppl light come on": the pixel shader's normal is the
    // triangle's (ddx / ddy of the position), so a low-poly character lit its facets one by one, and the bump from a
    // low-res texture added texel squares. A draw with a vertex normal (characters, props, the gun) now sends -1 here:
    // no bump, a soft wrap term that hardly follows the facets, no highlight (the shader, ppl_ps_epilogue_base)
    k[0][3] = g_draw_gun ? gun_gain : 1.0f;
    float (*L)[4] = &k[1], (*C)[4] = &k[5]; // c24..c27 position + reach, c28..c31 colour
    for (int i = 0; i < 4; i++) L[i][3] = 1.0f;  // unused slots: zero colour
    // slot 0: the player's muzzle flash, the fired weapon's profile (flash_intensity)
    float fl = flash_intensity() * gain;
    L[0][0] = g_flash.x, L[0][1] = g_flash.y, L[0][2] = g_flash.z, L[0][3] = g_flash.reach;
    if (g_draw_gun) { // the gun's visible faces look back at the eye: light it from above the barrel, between eye and muzzle
        L[0][0] = 0.10f, L[0][1] = 0.10f, L[0][2] = 0.5f, L[0][3] = 2.5f;
    }
    C[0][0] = g_flash.r * fl, C[0][1] = g_flash.g * fl, C[0][2] = g_flash.b * fl, C[0][3] = dbg; // .w: the debug tint
    static const bool fol_tint = env_f("BLACK_PPL_FOLIAGE", 1.0f) >= 2.0f;
    if (fol_tint && g_draw_foliage) C[0][3] = 0.35f; // BLACK_PPL_FOLIAGE=2: the draws lit as foliage, magenta
    // slots 1-3: the strongest world lights here (explosions, other characters' muzzle flashes); level 2 keeps
    // slot 3 for the head lamp (at the eye, 14 m reach, dim cool white)
    int slots = g_world_slots; // (5: the test head lamp takes slot 3; was 4 before ULTRA; the clustered pass: transient lights only, 0-3)
    for (int i = 0; i < g_vl_n && i < slots; i++) {
        memcpy(L[1 + i], g_vl[i].pos, 12);
        L[1 + i][3] = g_vl[i].spec_only ? -g_vl[i].reach : g_vl[i].reach;
        C[1 + i][0] = g_vl[i].col[0] * gain, C[1 + i][1] = g_vl[i].col[1] * gain, C[1 + i][2] = g_vl[i].col[2] * gain;
        C[1 + i][3] = 0.0f; // .w of slot 1: its shadow cube is bound (below)
    }
    if (ppl_level() >= 5) {
        float hl = 0.45f * gain;
        L[3][0] = L[3][1] = L[3][2] = 0.0f, L[3][3] = 14.0f;
        C[3][0] = hl, C[3][1] = hl, C[3][2] = hl * 1.05f, C[3][3] = 0.8f;
    }
    // slot 1 = g_vl[0], if the cube is for it. Not for a spark flash (owner: sparks on LOW "if it doesnt cost much"):
    // each new spark that was the strongest light rebuilt the cube (15-20k triangles into 6 faces) for a light that
    // sits on the surface it hit and lives 170 ms
    if (g_vl_n && !g_vl[0].spark && ppl_shadow_bind(d, g_vl[0].wpos)) C[1][3] = std::fmin(std::fmax(g_sh_fade, 0.0f), 1.0f); // (faded at a change)
    // world lights 4-5 in c19-c22 (the bump-map matrices: free when no stage bump-maps; ppl_ps_decls(true)). Set
    // after upload_ps_constants, which sends c0-c22 again on every draw.
    if (g_ppl_ps_sm3 && ppl_clustered()) { // the lights past the slots: the clustered texture (s10), c48-c49
        IDirect3DTexture9 *ct = cluster_build(d, slots, gain);
        ppl_stage_bind(d, 10, ct, 3);
        ppl_stage_bind(d, 11, ppl_atlas_tex(), 3); // stage 2: the lamps' shadow atlas
        send_consts(d, true, 48, &g_cl_consts[0][0], 2);
    } else if (g_ppl_ps_sm3 && ppl_ultra_shader()) { // (no clustered pass: c49.x 0 - the held lamp lights, kLampLight)
        static const float z[2][4] = {};
        send_consts(d, true, 48, &z[0][0], 2);
    }
    if (g_ppl_ps_sm3) { // ps_3_0: world lights 4-12 in c32-c40 (position, reach) / c41-c49 (colour), the fog switch c50
        // world lights 4-32: c70-c98 position + reach, c99-c127 colour, c128.x how many (the shader's loop stops there);
        // 33-36: c137-c140 / c141-c144, c128.y how many; 37-44: c145-c152 / c153-c160, c128.z how many (their own short
        // loops, kSm3Tail / kSm3Tail2)
        // 45-52: c188-c195 / c196-c203, 53-60: c204-c211 / c212-c219, 61-64: c32-c35 / c36-c39, c128.w / c161.x / c161.y
        // how many (kSm3Tail3)
        static_assert(kSm3Extra == 61, "c70-c128 hold 29 lights, c137-c144 4, c145-c160 8, c188-c219 16, c32-c39 the last 4");
        float x[59][4] = {}, y[24][4] = {}, z[32][4] = {}, w[8][4] = {}, n2[4] = {}; // y: c137-c160, z: c188-c219, w: c32-c39
        int ne = 0;
        const bool cl = ppl_clustered(); // (the constant places: none - the clustered pass has them all)
        for (int i = 0; i < 29; i++) x[i][3] = 1.0f;
        for (int i = 0; i < 4; i++) y[i][3] = 1.0f;
        for (int i = 0; i < 8; i++) y[8 + i][3] = 1.0f, z[i][3] = 1.0f, z[16 + i][3] = 1.0f;
        for (int i = 0; i < 4; i++) w[i][3] = 1.0f;
        for (int i = 0; !cl && i < kSm3Extra && slots + i < g_vl_n; i++, ne++) {
            const ViewLight &v = g_vl[slots + i];
            float *P = i < 29 ? x[i] : i < 33 ? y[i - 29] : i < 41 ? y[8 + i - 33] : i < 49 ? z[i - 41] : i < 57 ? z[16 + i - 49] : w[i - 57];
            float *K = i < 29 ? x[29 + i] : i < 33 ? y[4 + i - 29] : i < 41 ? y[16 + i - 33] : i < 49 ? z[8 + i - 41] : i < 57 ? z[24 + i - 49] : w[4 + i - 57];
            float r = v.reach, g = gain, ex = glint_far(0);
            if (v.spec_only) { // owner: "each PPL Lamps lighting only render very very close, we should be able to seem them far"
                const float t = far_t(v);
                r *= 1.0f + (glint_far(1) - 1.0f) * t, ex += (glint_far(2) - ex) * t, g *= 1.0f + (glint_far(3) - 1.0f) * t;
            }
            memcpy(P, v.pos, 12), P[3] = v.spec_only ? -r : r;
            K[0] = v.col[0] * g, K[1] = v.col[1] * g, K[2] = v.col[2] * g, K[3] = ex; // .w: its glint's sharpness
        }
        x[58][0] = (float)std::min(ne, 29), x[58][1] = (float)std::min(std::max(ne - 29, 0), 4), x[58][2] = (float)std::min(std::max(ne - 33, 0), 8);
        x[58][3] = (float)std::min(std::max(ne - 41, 0), 8), n2[0] = (float)std::min(std::max(ne - 49, 0), 8), n2[1] = (float)std::max(ne - 57, 0);
        send_consts(d, true, 70, &x[0][0], 59);
        send_consts(d, true, 137, &y[0][0], 24);
        send_consts(d, true, 188, &z[0][0], 32);
        send_consts(d, true, 32, &w[0][0], 8);
        send_consts(d, true, 161, n2, 1);
        // c134 the lamp (view space, reach), c135 its shader light id (the cube wall test) and brightness, c136 its colour:
        // the strongest reflect-only light at the camera (g_vl is sorted by strength here) - it casts on ULTRA (v15c) and
        // lights (kLampLight: characters, the bumps' relief) on HIGH and ULTRA. Picked here, not per pixel: a "strongest so
        // far" carried through the shader's light loops made the m5 corridor 5x slower (41 ms against 7.2 ms; c2fa31a's
        // "brightest glint" was the same). Only reflect-only lights (HIGH and up) are picked: none on MED (x = -1).
        // v15f: c135.z > 0 = its cube is in slot 0 (sampler 6, lamp_cubes_pick): the hard shadow of the level geometry
        // (the value: that cube's texel a metre away - the bias);
        // c135.w the debug tint of it (BLACK_PPL_ENVDBG=1)
        static const float envdbg = env_f("BLACK_PPL_ENVDBG", 0.0f);
        float lm[3][4] = {{0, 0, 0, 1.0f}, {-1.0f, 0, 0, envdbg}, {}};
        const ViewLight *cast = nullptr;
        int li = lamp_pick();
        float lfade = g_lamp_fade;
        if (g_ppl_flat && lamp_old_pick() >= 0) li = lamp_old_pick(), lfade = g_lamp2_fade; // (one lamp: the old one while it fades out)
        if (li >= 0) {
            const ViewLight &v = g_vl[li];
            memcpy(lm[0], v.pos, 12), lm[0][3] = v.reach;
            lm[1][0] = li < slots ? 1.0f + li : 4.0f + (li - slots);
            lm[1][1] = (0.299f * v.col[0] + 0.587f * v.col[1] + 0.114f * v.col[2]) * gain * lfade;
            lm[1][2] = g_ls_vl[0] != li || g_ls_cube[0] < 0 ? 0.0f : 2.0f / (g_ls_hard ? (float)ppl_lamp_hard_res() : 256.0f); // its texel (m a metre)
            for (int q = 0; q < 3; q++) lm[2][q] = v.col[q] * gain * lfade;
            cast = &v;
        }
        static float cast_w[3] = {1e9f, 1e9f, 1e9f};
        static uint32_t cast_n;
        if (cast && cast_n < 200 && fabsf(cast->wpos[0] - cast_w[0]) + fabsf(cast->wpos[1] - cast_w[1]) + fabsf(cast->wpos[2] - cast_w[2]) > 0.5f) {
            memcpy(cast_w, cast->wpos, 12), cast_n++; // a new lamp (the first 200)
            logf("[ppl] the lamp: at %.1f %.1f %.1f lights%s (reach %.1f m, colour %.2f %.2f %.2f, %.1f m away), hard shadow %s", cast->wpos[0], cast->wpos[1],
                 cast->wpos[2], ppl_ultra_shader() ? " and casts" : "", cast->reach, lm[2][0], lm[2][1], lm[2][2],
                 sqrtf(lm[0][0] * lm[0][0] + lm[0][1] * lm[0][1] + lm[0][2] * lm[0][2]), lm[1][2] > 0 ? "on" : "off (no cube)");
        }
        send_consts(d, true, 134, &lm[0][0], 3);
        {   // c45-c47 the lamp it took over from, fading out (kLampLight2; no hard cube of its own)
            float l2[3][4] = {{0, 0, 0, 1.0f}, {-1.0f, 0, 0, 0}, {}};
            const int lo = lamp_old_pick();
            if (lo >= 0) {
                const ViewLight &v = g_vl[lo];
                memcpy(l2[0], v.pos, 12), l2[0][3] = v.reach;
                l2[1][0] = lo < slots ? 1.0f + lo : 4.0f + (lo - slots);
                l2[1][1] = (0.299f * v.col[0] + 0.587f * v.col[1] + 0.114f * v.col[2]) * gain * g_lamp2_fade;
                for (int q = 0; q < 3; q++) l2[2][q] = v.col[q] * gain * g_lamp2_fade;
            }
            send_consts(d, true, 45, &l2[0][0], 3);
        }
        const float fog[4] = {render_state()[XRS_FOGENABLE] ? 1.0f : 0.0f, 0, 0, 0};
        send_consts(d, true, 50, fog, 1);
        float us[2][4] = {};
        ppl_view_up_and_sun(us[0], us[1]);
        send_consts(d, true, 51, &us[0][0], 2);
        // c53-c55 view -> world rows, c56-c58 the lamp cubes' lights (world, reach), c59 which shader light each is
        // (1-3: pplL[1..3], 4-32: pplL3[0..28]; -1 none)
        // c53-c55 view -> world, c56-c63 the tested lights (world, reach), c64-c65 their shader light ids, c66.x debug
        float lw[17][4] = {}; // c53-c55 view -> world, c56-c65 the tested lights, c66-c68 their ids, c69.x debug
        ppl_view_to_world(lw);
        for (int s = 0; s < kLsN; s++) {
            const int vi = g_ls_vl[s];
            float id = -1.0f;
            if (vi >= 0 && vi < g_vl_n) id = vi < slots ? 1.0f + vi : vi - slots < extra_cap() ? 4.0f + (vi - slots) : -1.0f;
            const int cb = id >= 0 ? g_ls_cube[s] : -1;
            if (cb >= 0) memcpy(lw[3 + s], g_ls_pos[cb], 12), lw[3 + s][3] = g_ls_reach[cb];
            else lw[3 + s][3] = 1.0f;
            lw[13 + s / 4][s % 4] = id;
            if (s == 0 && g_ls_hard) ppl_lamp_hard_cube_bind(d); // v15f: the lamp's sharp cube
            else if (!(!ppl_ultra_shader() && s == kLsN - 1 && ppl_sun_pass()) && !(ppl_ultra_shader() && (s == kLsN - 1 || (s > 0 && ppl_mask_on())))) ppl_lamp_cube_bind(d, s, cb); // (ULTRA: sampler 15 holds the depth; with the mask, s7-s9 its wall tests)
        }
        static const bool lsdbg = getenv("BLACK_PPL_LAMPWALLS") && getenv("BLACK_PPL_LAMPWALLS")[0] == '2';
        for (int s = kLsN; s < 12; s++) lw[13 + s / 4][s % 4] = -1.0f;
        lw[16][0] = lsdbg ? 1.0f : -1.0f; // BLACK_PPL_LAMPWALLS=2: red = a tested lamp's reach behind a wall, green = in its sight
        send_consts(d, true, 53, &lw[0][0], 17);
        {   // c40-c42 each tested lamp's brightness (its level shadow, ENVT; 0: not a lamp), c43 the shadow's share, reach behind, debug
            static const float envk = env_f("BLACK_PPL_ENVSHADOW", 0.6f), envl = env_f("BLACK_PPL_ENVLEN", 4.0f), envd = env_f("BLACK_PPL_ENVDBG", 0.0f);
            float eb[4][4] = {};
            for (int q = 0; q < kLsN; q++) {
                const int vi = g_ls_vl[q];
                if (vi < 0 || vi >= g_vl_n || lw[13 + q / 4][q % 4] < 0 || !g_vl[vi].spec_only || !g_vl[vi].steady) continue;
                const ViewLight &v = g_vl[vi];
                eb[q / 4][q % 4] = (0.299f * v.col[0] + 0.587f * v.col[1] + 0.114f * v.col[2]) * gain * g_ls_fade[q];
            }
            eb[3][0] = envk, eb[3][1] = envl, eb[3][3] = envd;
            send_consts(d, true, 40, &eb[0][0], 4);
        }
        if (ppl_ultra_shader()) { // c129-c131 the depth's frame (world -> clip x / y / w), c132-c133 the shadows' sizes; s15 the depth
            static const float ss_len = env_f("BLACK_PPL_SS_LEN", 3.0f);     // how far a ray is traced (m)
            static const float ss_thick = env_f("BLACK_PPL_SS_THICK", 0.45f); // how thick a surface in the depth is taken to be (m)
            static const float soft1 = env_f("BLACK_PPL_SOFT", 0.35f);        // the strongest light's size (m): its penumbrae
            static const float soft_ls = env_f("BLACK_PPL_SOFT_LAMP", 0.15f); // the lamps' (m)
            static const float ssdbg = env_f("BLACK_PPL_SSDBG", 0.0f);        // 1: the reprojection error (red), 2: screen-space shadow (magenta)
            static const bool ss_off = env_f("BLACK_PPL_SS", 1.0f) <= 0.0f;   // 0: no screen-space shadows (the soft cubes stay)
            float u[7][4] = {}, mk[4] = {};
            const bool mask = ppl_mask_on(); // (ppl_mask.cpp: s15 the shadow mask, s7-s9 the wall tests, c44 its size / 1 / size)
            IDirect3DTexture9 *more[3] = {};
            IDirect3DTexture9 *mt = mask ? ppl_mask_tex(u, mk, more) : nullptr;
            IDirect3DTexture9 *dt = mask ? (ss_off ? nullptr : mt) : ss_off ? nullptr : ppl_depth_tex(u);
            u[3][0] = dt && !g_draw_gun ? 1.0f : 0.0f, u[3][1] = ss_len, u[3][2] = ss_thick, u[3][3] = soft1;
            if (mask) u[3][1] = g_skysun_ok ? 0.0f : 0.5f, u[3][2] = bake_swap_here() && !g_draw_foliage ? 1.0f : 0.0f; // (the relief left in the shade; kBakeSwap)
            static const float sunsh = env_f("BLACK_PPL_SUNSHADOW", 0.5f);  // the world light's shadow: share of the baked light taken (0: off)
            // (not on alpha-tested surfaces - grass, fences: the blades shadowed each other in specks, and they sway)
            static const float lampsh = env_f("BLACK_PPL_LAMPSHADOW", 0.5f); // the lamps' shadow: the same, for the strongest lamp here
            const bool at = render_state()[XRS_ALPHATESTENABLE] != 0;
            // (the lamps' on alpha-tested surfaces too: the m5 corridor's grating floor is one - and "foliage" (ppl_sun_sample:
            // every alpha-tested draw but a character's) - and it is where a ceiling lamp puts a person's shadow)
            u[4][0] = soft_ls, u[4][1] = ssdbg, u[4][2] = at ? 0.0f : sunsh, u[4][3] = lampsh;
            send_consts(d, true, 129, &u[0][0], 5); // (c134-c136, the lamp: with the world lights above)
            if (mask) {
                send_consts(d, true, 44, mk, 1);
                ppl_stage_bind(d, 15, mt, 3); // (the wall tests need it with the rays off too)
                for (int t = 0; t < 3; t++) ppl_stage_bind(d, 7 + t, more[t], 3);
            }
            if (!mask) ppl_stage_bind(d, 15, dt, 3);
        } else if (ppl_sun_pass()) { // MED / HIGH: the sun's part of the mask, s15 (c129-c133, c44 as above)
            static const float sunsh = env_f("BLACK_PPL_SUNSHADOW", 0.5f), ssdbg = env_f("BLACK_PPL_SSDBG", 0.0f);
            float u[5][4] = {}, mk[4] = {};
            IDirect3DTexture9 *more[3] = {}, *mt = ppl_sun_pass_now() ? ppl_mask_tex(u, mk, more) : nullptr;
            u[3][0] = mt && !g_draw_gun ? 1.0f : 0.0f, u[3][1] = g_skysun_ok ? 0.0f : 0.5f, u[3][2] = bake_swap_here() && !g_draw_foliage ? 1.0f : 0.0f;
            u[4][1] = ssdbg, u[4][2] = render_state()[XRS_ALPHATESTENABLE] != 0 ? 0.0f : sunsh;
            send_consts(d, true, 129, &u[0][0], 5);
            send_consts(d, true, 44, mk, 1);
            ppl_stage_bind(d, 15, mt, 3);
        }
    } else if (!ppl_ps_bump(render_state()[XRS_PSTEXTUREMODES])) {
        float x[4][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}, {}, {}}; // c19-20 position + reach, c21-22 colour
        for (int i = 0; i < 2 && slots + i < g_vl_n; i++) {
            const ViewLight &v = g_vl[slots + i];
            memcpy(x[i], v.pos, 12), x[i][3] = v.spec_only ? -v.reach : v.reach;
            x[2 + i][0] = v.col[0] * gain, x[2 + i][1] = v.col[1] * gain, x[2 + i][2] = v.col[2] * gain;
        }
        static float sent[4][4];
        if (g_ps19 != 2 || memcmp(sent, x, sizeof x) != 0) {
            d->SetPixelShaderConstantF(19, &x[0][0], 4);
            memcpy(sent, x, sizeof x);
            g_ps19 = 2;
        }
    }
    lampmap_bind(d);
    send_consts(d, true, 23, &k[0][0], 9);
}


// ---- The world light (v12g) ----
// Owner: "just track the world light source that light up the whole map instead". BLACK has no runtime sun: level
// light is baked. Characters and props get a per-object quadratic irradiance in their vertex program:
//   light = dot(1, n * c4 + n.xx/yy/xy * c2 + n.xz/yz * c3) x colour c5      (n: the object-space normal, v2)
// c4.xyz, the linear term, points to where the light comes from (in object space). Each such draw's c4 goes to view
// space with its model->clip rows (c10 / P00, c11 / P11, c13), then to world space; the frame's mean is smoothed into
// g_sun. The lit pixel shader adds relief along it (bumped minus flat Lambert: no extra brightness) and a gloss
// highlight, scaled by the baked light. No light slot, no pixel constant (the direction rides in the .w of
// TEXCOORD4-7). BLACK_PPL_SUN = strength (0.8; 0 = off).
float g_sun[3] = {0.3f, 0.9f, 0.3f}; // world, unit: towards the light
float g_sun_w;                         // confidence 0..1 (rises while characters are drawn, falls slowly)
// owner (mission 6, the low sun on the water): "can we move the sun ppl light to the actual sun position and color so it can
// reflect appropriatly on the water" - the world light came from the characters' shading (there: 54 degrees up; the sun sits
// just above the hills). "we can just adjust mission 6 for now and leave the others missions as they were before".
// Mission 6 (Graznei bridge; files levels\level_07): its sun is a flat glowing mesh standing in the level, 740 x 300 m, 1.6 km
// from the start (three additive, untextured pieces; found by where every blended draw's vertices are) - owner: "moving much
// further in the level bring the light more to the right": a fixed direction was right at one place only. The light comes from
// the mesh's middle, as seen from the camera. BLACK_PPL_SKYSUN=0 off
// owner, near the bridge's far end: "the sun light still need some adjustment too" - 4 degrees right of the glow. The level has
// TWO suns: past the bridge's middle its second half's own mesh is drawn, 93 m along from the first (both seen white at their
// brightest, measured on screenshots from five places: within 0.35 degrees). The one drawn last is the light's
// (sky_sun_draw).
float g_skysun[3], g_skysun_col[3] = {0.9f, 0.95f, 1.0f};
bool g_skysun_ok;
namespace {
float g_sun_acc[3];
uint32_t g_sun_acc_n, g_sun_frame, g_sun_total;
float g_sun_spread; // the last frame's mean resultant length (1: all samples agree)
}

// Its white part is 480 m across and reaches 210 m over its middle (measured on screenshots: width x distance the same from
// every place). BLACK_PPL_SUNDISC scales it (1; 0: a point, as before), BLACK_PPL_SUNDISC_GAIN its brightness on the water
void ppl_sun_disc(float disc[4])
{
    memset(disc, 0, 16);
    static const float k = env_f("BLACK_PPL_SUNDISC", 1.0f), gain = env_f("BLACK_PPL_SUNDISC_GAIN", 2.5f);
    if (!g_skysun_ok || !g_vp_ok || k <= 0.0f) return;
    const float x = g_m6_sun[0] - g_vp_eye[0], z = g_m6_sun[2] - g_vp_eye[2], d = std::fmax(sqrtf(x * x + z * z), 300.0f);
    disc[0] = 240.0f * k / d, disc[1] = 210.0f * k / d, disc[2] = gain;
}

// The soldiers drawn this frame (every skinned draw's model origin, a soldier's pieces once): what the sun's short ray may hit
// (ppl_mask.cpp). It read whatever stood in the picture's depth, so a tree trunk or a wall cast a shadow that came and went with
// the view, on top of the painted one (owner: "these shadows keeps moving depending where the player look at")
static void mover_seen(const VertexShader *vs)
{
    bool skin = false;
    for (uint32_t i = 0; i < vs->num_elements; i++) skin |= vs->elements[i].reg == 1 || vs->elements[i].reg == 4;
    if (!skin || !g_draw_char || render_state()[XRS_ALPHATESTENABLE]) return; // (the grass is skinned too: patches 10 m apart, 8 nearest of them left no room)
    const uint32_t f = g_frame_count.load();
    if (f != g_mv_frame) memcpy(g_mv_last, g_mv, sizeof g_mv), g_mv_last_n = f - g_mv_frame <= 2 ? g_mv_n : 0, g_mv_n = 0, g_mv_frame = f;
    const float (*c)[4] = g_st.vs_constants;
    const float v[3] = {c[10][3] * g_inv_p00, c[11][3] * g_inv_p11, c[13][3]};
    const float s[3] = {g_inv_p00, g_inv_p11, 1.0f}; // (view -> world: the rotation's transpose, as below)
    float w[3];
    for (int i = 0; i < 3; i++) w[i] = g_vp_eye[i] + g_vp_rows[0][i] * s[0] * v[0] + g_vp_rows[1][i] * s[1] * v[1] + g_vp_rows[2][i] * s[2] * v[2];
    if (fabsf(w[0] - g_vp_eye[0]) + fabsf(w[1] - g_vp_eye[1]) + fabsf(w[2] - g_vp_eye[2]) < 0.05f) return; // the player's own arms: at the camera
    for (int i = 0; i < g_mv_n; i++) {
        const float dx = w[0] - g_mv[i][0], dy = w[1] - g_mv[i][1], dz = w[2] - g_mv[i][2];
        if (dx * dx + dy * dy + dz * dz < 0.09f) return;
    }
    if (g_mv_n >= 32 || !(fabsf(w[0]) < 1e5f) || (fabsf(w[0]) + fabsf(w[1]) + fabsf(w[2]) < 0.01f)) return;
    memcpy(g_mv[g_mv_n++], w, 12);
    static int said;
    if (said < 24 && f % 120 == 0) said++, logf("[ppl] soldier drawn at %.2f %.2f %.2f (eye %.2f %.2f %.2f, floor under it %.2f)", w[0], w[1], w[2], g_vp_eye[0], g_vp_eye[1], g_vp_eye[2], ppl_floor_below());
}

void ppl_sun_sample(const VertexShader *vs)
{
    // owner: "bumps are way too extreme on characters": a draw with a vertex normal (characters, props, guns - level
    // geometry has none) gets no world-light relief and a third of the bump height (ppl_upload / ppl_upload_vs)
    g_draw_char = false;
    if (vs)
        for (uint32_t i = 0; i < vs->num_elements; i++)
            if (vs->elements[i].reg == 2) g_draw_char = true;
    static const float fol = env_f("BLACK_PPL_FOLIAGE", 1.0f);
    g_draw_foliage = fol > 0.0f && !g_draw_char && render_state()[XRS_ALPHATESTENABLE] != 0;
    { // (tests: BLACK_PPL_SUNDBG=1 - where the world light falls on the screen, on the screenshots' frames)
        static const bool dbg = getenv("BLACK_PPL_SUNDBG") && getenv("BLACK_PPL_SUNDBG")[0] == '1';
        static uint32_t last;
        const uint32_t f = g_frame_count.load();
        if (dbg && g_vp_ok && !g_fov_viewmodel && f != last && f % 60 <= 1) {
            const float p[3] = {g_vp_eye[0] + g_sun[0] * 1000.0f, g_vp_eye[1] + g_sun[1] * 1000.0f, g_vp_eye[2] + g_sun[2] * 1000.0f};
            float v[3];
            if (world_to_view(p, v) && v[2] > 0.0f)
                last = f, logf("[sundbg] f %u eye %.1f %.1f %.1f fwd %.4f %.4f %.4f sun on screen %.4f %.4f", f, g_vp_eye[0], g_vp_eye[1], g_vp_eye[2], g_vp_fwd[0], g_vp_fwd[1],
                               g_vp_fwd[2], v[0] / v[2] / g_inv_p00 * 0.5f + 0.5f, 0.5f - v[1] / v[2] / g_inv_p11 * 0.5f);
        }
    }
    // owner: "the whole room pulses" (mission 0, first room): the first-person arms and gun were sampled too - their
    // lighting is in the gun's own space, which turns with the camera, so the "sun" swung from straight up to
    // sideways and below the horizon as the player looked around, and the relief / glint on the walls with it
    if (!vs || !vs->program || !g_vp_ok || g_fov_viewmodel) return;
    if (ppl_ultra_shader() || ppl_sun_pass_now()) mover_seen(vs);
    static std::unordered_map<const VertexShader *, int> reg_of;
    auto it = reg_of.find(vs);
    int reg = -1;
    if (it == reg_of.end()) {
        for (uint32_t i = 0; i < vs->program_insts; i++) { // "mul rX.xyz, v2, cK": K is the linear irradiance term
            VshInst in;
            vsh_decode(vs->program + i * 4, in);
            if (in.mac == MAC_MUL && in.a.mux == MUX_V && in.v == 2 && in.b.mux == MUX_C && !in.b.neg) { reg = in.cnst; break; }
            if (in.final) break;
        }
        reg_of[vs] = reg;
    } else reg = it->second;
    if (reg < 0 || reg >= 192) return;
    const float (*c)[4] = g_st.vs_constants;
    const float d[3] = {c[reg][0], c[reg][1], c[reg][2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 1e-6f) return;
    // object -> view (x / P00, y / P11, w), then view -> world (the frame's rows, as ppl_upload_vs)
    float dv[3] = {(c[10][0] * d[0] + c[10][1] * d[1] + c[10][2] * d[2]) * g_inv_p00,
                   (c[11][0] * d[0] + c[11][1] * d[1] + c[11][2] * d[2]) * g_inv_p11,
                   c[13][0] * d[0] + c[13][1] * d[1] + c[13][2] * d[2]};
    const float s[3] = {g_inv_p00, g_inv_p11, 1.0f};
    float w[3] = {0, 0, 0};
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < 3; i++) w[i] += g_vp_rows[r][i] * s[r] * dv[r];
    float m = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (m < 1e-6f || w[1] / m < 0.15f) return; // light from below the horizon: not the level's light (sky, lamps above)
    for (int i = 0; i < 3; i++) g_sun_acc[i] += w[i] / m;
    g_sun_acc_n++;
    g_sun_total++;
}

namespace {
// owner (mission 6, played after mission 7): "i noticed many light sources above the water" - mission 7's tunnel lamps: a lamp
// not drawn for 60 s was let go, so the next level had the last one's for its first minute. Another level's files being
// opened empties every list of places found in the level, the draws they were learnt from too (each is looked at afresh).
void level_changed(int from, int to)
{
    int bulbs = 0, lamps = 0, fires = 0;
    for (Bulb &B : g_bulb) bulbs += B.used, B = Bulb{};
    for (Lamp &L : g_lamp) lamps += L.used, L = Lamp{};
    for (FireSite &x : g_fs) fires += x.used, x = FireSite{};
    g_bulb_of.clear(), g_bulb_p0.clear(), g_lens.clear(), g_cone_lamps.clear();
    g_moving_models.clear(), g_moving_tex.clear();
    g_beam_seen.clear(), g_beam_bright.clear(), g_beam_faded.clear(), g_beam_gen++;
    g_apex_n = 0, g_apex_gen++;
    g_spot_n = 0;
    logf("[ppl] level folder %d -> %d: %d bulbs, %d lamps, %d fires of the last level let go", from, to, bulbs, lamps, fires);
}

// BLACK_PPL_SUNFIT=<frames> (test): where is the sun the level's shadows were baked with? The sun goes through 160 directions
// over the upper half of the sky, each held that many frames (frame number f shows direction (f + half) / hold % 160), and level
// pixels show red the baked light, green what that direction would light (map x facing), blue 255 = a level pixel. Shots at
// multiples of the hold, scored by work\\gpuc\\sunfit.py: the direction whose green goes with the red
void sun_fit_dir(int i, float v[3])
{
    v[1] = 0.12f + 0.87f * (i + 0.5f) / 160.0f;
    const float r = sqrtf(1.0f - v[1] * v[1]), a = i * 2.39996323f;
    v[0] = r * cosf(a), v[2] = r * sinf(a);
}

// Once a frame (ppl_frame_prepare): last frame's samples into g_sun
void update_sun(uint32_t f)
{
    if (g_sun_frame == f) return;
    g_sun_frame = f;
    {
        static int level = -1;
        const int now = g_level_dir.load(std::memory_order_relaxed);
        static const float test = env_f("BLACK_PPL_LEVELTEST", 0.0f); // (tests: as if the level changed, at this frame)
        if (now != level || (test > 0.0f && f == (uint32_t)test)) level_changed(level, now), level = now;
    }
    {
        static const bool on = !(getenv("BLACK_PPL_SKYSUN") && getenv("BLACK_PPL_SKYSUN")[0] == '0');
        const bool m6 = on && g_level_dir.load(std::memory_order_relaxed) == 7;
        if (m6 != g_skysun_ok) {
            const float warm[3] = {1.0f, 1.0f, 0.85f}, cool[3] = {0.9f, 0.95f, 1.0f}; // (the glow's own colour; elsewhere as before)
            memcpy(g_skysun_col, m6 ? warm : cool, 12);
            g_skysun_ok = m6;
            g_sun_w = 0.0f; // (the next level's world light starts from its own characters)
            memcpy(g_m6_sun, kM6Suns[0].p, 12), g_m6_lo = 0; // (until one is drawn)
        }
        if (m6 && g_vp_ok) {
            float v[3], n = 0;
            for (int q = 0; q < 3; q++) v[q] = g_m6_sun[q] - g_vp_eye[q], n += v[q] * v[q];
            n = sqrtf(n);
            for (int q = 0; q < 3; q++) g_skysun[q] = v[q] / std::fmax(n, 1.0f);
        }
    }
    if (g_skysun_ok) {
        memcpy(g_sun, g_skysun, 12), g_sun_w = 1.0f;
        g_sun_acc[0] = g_sun_acc[1] = g_sun_acc[2] = 0, g_sun_acc_n = 0;
        return;
    }
    // owner: "these shadows keeps moving depending where the player look at, they should be hard shadows that dont move at all",
    // "the sun lighting has been doing this for all the levels in the game since we introduced it". The direction was the mean of
    // the characters' and props' own lighting on screen, so it swung with the view (20-39 degrees within a mission, in 1186 logs)
    // and its strength went with them. Now one direction a level. Then: "i guess well need to find a sun position from the skybox
    // in the remaining levels": no sun disc was seen in those skies (glow and light shafts only), so it comes from the painted
    // light: 160 directions tried from 1-4 places a mission and scored against the light maps (BLACK_PPL_SUNFIT, sunfit.ps1),
    // later measured again from the whole levels (below). BLACK_PPL_SUNFIX=0: as before
    static const bool fixed = !(getenv("BLACK_PPL_SUNFIX") && getenv("BLACK_PPL_SUNFIX")[0] == '0');
    const int folder = g_level_dir.load(std::memory_order_relaxed);
    if (fixed && folder >= 0) {
        // by level folder - NOT mission + 1: missions 0-7 are folders 0, 1, 5, 3, 4, 6, 7, 8 (2: never seen opened). Since the
        // whole level's triangles and light maps can be read (ppl_recast.cpp): the direction whose shadows explain the most of the
        // painting, 500 tried and refined; it stands out 3 - 16 times over the mean direction in every level
        static const float kLevelSun[9][3] = {{0.759f, 0.195f, 0.621f},    // mission 0: a low sun
                                              {-0.633f, 0.528f, 0.567f},   // mission 1
                                              {-0.17f, 0.95f, 0.15f},      // (none)
                                              {-0.738f, 0.627f, 0.250f},   // mission 3
                                              {-0.157f, 0.430f, -0.889f},  // mission 4
                                              {-0.628f, 0.778f, 0.030f},   // mission 2
                                              {-0.439f, 0.682f, 0.585f},   // mission 5
                                              {0.510f, 0.349f, -0.786f},   // mission 6 (has its own, above)
                                              {0.199f, 0.736f, 0.647f}};   // mission 7
        // Owner, of the first build with these: "the sun light doesnt cast shadow anymore". The painting's sun stands so low that
        // it reaches 0 % of the ground along the owner's walk in mission 0 (74 % with the old one), and only where it does do
        // soldiers and props cast. The maps have its shadows; the live sun keeps its compass direction and stands as high as it
        // takes to reach the ground about as often as before (degrees; 0: as measured. work/gpuc/rebake/open.cpp)
        static const float kLiveUp[9] = {65, 50, 0, 0, 40, 0, 65, 0, 60};
        const int at = folder < 9 ? folder : 2;
        const float *v = kLevelSun[at];
        float t[3] = {};
        if (kLiveUp[at] > 0.0f && ppl_bake_on()) { // (kBakeSwap, there with the new maps off, needs the painting's own)
            const float e = kLiveUp[at] * 0.01745329f, h = cosf(e) / std::fmax(hypotf(v[0], v[2]), 1e-3f);
            t[0] = v[0] * h, t[1] = sinf(e), t[2] = v[2] * h, v = t;
        }
        static const char *const te = getenv("BLACK_PPL_SUNDIR"); // (tests: "x,y,z")
        if (te && sscanf(te, "%f,%f,%f", &t[0], &t[1], &t[2]) == 3) v = t;
        if (const int hold = sun_fit_hold()) sun_fit_dir((int)((f + hold / 2) / hold % 160), t), v = t;
        const float n = std::fmax(sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), 1e-3f);
        for (int i = 0; i < 3; i++) g_sun[i] = v[i] / n;
        g_sun_w = 1.0f;
        g_sun_acc[0] = g_sun_acc[1] = g_sun_acc[2] = 0, g_sun_acc_n = 0;
        static int said = -2;
        if (said != folder) said = folder, logf("[ppl] sun: level folder %d, fixed at %+.2f %+.2f %+.2f", folder, g_sun[0], g_sun[1], g_sun[2]);
        return;
    }
    if (g_sun_acc_n) {
        float m = sqrtf(g_sun_acc[0] * g_sun_acc[0] + g_sun_acc[1] * g_sun_acc[1] + g_sun_acc[2] * g_sun_acc[2]);
        g_sun_spread = m / g_sun_acc_n;
        if (m > 1e-6f) {
            // the first sample sets it, then ~5 s smoothing (owner: window glints "flickers when you move or look in
            // other directions" - the mean follows which characters / props are on screen)
            const float k = g_sun_w < 0.05f ? 1.0f : 0.003f;
            float n2 = 0;
            for (int i = 0; i < 3; i++) g_sun[i] += (g_sun_acc[i] / m - g_sun[i]) * k, n2 += g_sun[i] * g_sun[i];
            float n = sqrtf(n2);
            if (n > 1e-6f)
                for (int i = 0; i < 3; i++) g_sun[i] /= n;
            if (g_sun[1] < 0.3f) { // keep it well above the horizon (it lights floors and walls from above)
                float hz = sqrtf(g_sun[0] * g_sun[0] + g_sun[2] * g_sun[2]), want = sqrtf(1.0f - 0.09f);
                if (hz > 1e-6f) g_sun[0] *= want / hz, g_sun[2] *= want / hz;
                g_sun[1] = 0.3f;
            }
            g_sun_w = std::fmin(g_sun_w + 0.05f, 1.0f);
        }
    } else g_sun_w *= 0.998f; // no characters drawn: keep the last direction, fade over ~10 s
    static uint32_t last, lines;
    if (f - last >= 120 && lines < 300) {
        last = f, lines++;
        logf("[ppl] sun: world dir %+.2f %+.2f %+.2f, confidence %.2f | %u samples last frame (agreement %.2f), %u so far", g_sun[0],
             g_sun[1], g_sun[2], g_sun_w, g_sun_acc_n, g_sun_spread, g_sun_total);
    }
    static const bool trace = getenv("BLACK_PPL_TRACE") && getenv("BLACK_PPL_TRACE")[0] == '1';
    if (trace) { // BLACK_PPL_TRACE=1 (diagnostic): every frame, the world light and the strongest dynamic lights
        char tb[600];
        int tw = snprintf(tb, sizeof tb, "[trace] f %u sun %+.2f %+.2f %+.2f w %.2f n %u | eye %.2f %.2f %.2f fwd %+.2f %+.2f %+.2f rows f%u up %+.2f %+.2f %+.2f | lights %d:", f,
                          g_sun[0], g_sun[1], g_sun[2], g_sun_w, g_sun_acc_n, g_vp_eye[0], g_vp_eye[1], g_vp_eye[2], g_vp_fwd[0], g_vp_fwd[1], g_vp_fwd[2],
                          g_vp_frame, g_vp_rows[0][1], g_vp_rows[1][1], g_vp_rows[2][1], g_vl_n);
        for (int i = 0; i < g_vl_n && i < 4 && tw < 520; i++)
            tw += snprintf(tb + tw, sizeof tb - tw, " (%.1f %.1f %.1f r%.1f c%.2f%s%s)", g_vl[i].wpos[0], g_vl[i].wpos[1], g_vl[i].wpos[2], g_vl[i].reach,
                           g_vl[i].col[0] + g_vl[i].col[1] + g_vl[i].col[2], g_vl[i].spark ? " spark" : "", g_vl[i].steady ? " steady" : "");
        logf("%s", tb);
    }
    g_sun_acc[0] = g_sun_acc[1] = g_sun_acc[2] = 0;
    g_sun_acc_n = 0;
}
} // namespace

void ppl_probe(const VertexShader *vs)
{
    static const bool on = getenv("BLACK_PPL_PROBE") && *getenv("BLACK_PPL_PROBE") == '1';
    if (!on || !vs || !vs->program) return;
    static std::unordered_map<const VertexShader *, int> reg_of;
    auto it = reg_of.find(vs);
    int reg = -1;
    if (it == reg_of.end()) {
        for (uint32_t i = 0; i < vs->program_insts; i++) {   // "add rX.xyz, v0, -cK": K is a point light position
            VshInst in;
            vsh_decode(vs->program + i * 4, in);
            if (in.mac == MAC_ADD && in.a.mux == MUX_V && in.v == 0 && in.c.mux == MUX_C && in.c.neg) { reg = in.cnst; break; }
            if (in.final) break;
        }
        reg_of[vs] = reg;
    } else reg = it->second;
    if (reg < 0 || reg + 3 >= 192) return;
    static uint32_t last_frame;
    static int lines;
    uint32_t f = g_frame_count.load();
    if (f - last_frame < 30 || lines > 400) return;
    last_frame = f;
    lines++;
    const float (*c)[4] = g_st.vs_constants;
    float eye[3] = {}, fwd[3] = {};
    eye_from_mvp(c, eye, fwd);
    logf("[ppl] probe frame %u vs %p light c%d %+.2f %+.2f %+.2f %+.2f | c%d %+.3f %+.3f %+.3f %+.3f | c%d %.2f %.2f %.2f %.2f | c%d %.2f %.2f %.2f "
         "%.2f | eye %+.2f %+.2f %+.2f shots %u",
         f, vs, reg, c[reg][0], c[reg][1], c[reg][2], c[reg][3], reg + 1, c[reg + 1][0], c[reg + 1][1], c[reg + 1][2], c[reg + 1][3],
         reg + 2, c[reg + 2][0], c[reg + 2][1], c[reg + 2][2], c[reg + 2][3], reg + 3, c[reg + 3][0], c[reg + 3][1], c[reg + 3][2],
         c[reg + 3][3], eye[0], eye[1], eye[2], (unsigned)g_ppl_player_shots);
}

bool ppl_ps_bump(uint32_t tex_modes)
{
    for (int i = 0; i < 4; i++) {
        uint32_t m = (tex_modes >> (5 * i)) & 0x1F;
        if (m == 6 || m == 7) return true; // BUMPENVMAP (_LUM): uses bumpMat c19-c22
    }
    return false;
}

// one tested light's tap: lsv[h].c = the pixel is in its sight (the cube holds a farther surface; bias 0.1 m + 3 %)
// Past the cube's reach (a reflect-only light's long glint, far_t): seen when nothing within its reach is in that
// direction (the cube's clear: 1) - a wall by the lamp blocks its long glint too (owner: "glint and light also seems
// to leaks through the level geometry without a pass"; a cube over the whole glint reach cost the corridor 3.5 ms)
// (and its level shadow at once - envk, ENVT below: keeping the 10 depths for later ran out of registers, X4505)
#define LSTAP(i, h, c) "    { float3 sd = Pw - pplLsP[" #i "].xyz; float sl = length(sd); float z = texCUBE(pplLS" #i ", sd).r; lsv[" #h "]." #c " = z > min((sl - 0.1 - 0.03 * sl) / pplLsP[" #i "].w, 0.999);\n" ENVT(i, h, c) "    }\n"

// ULTRA (v14q): a tested light's soft tap (pplLsSoft: blockers searched, then a filter as wide as the penumbra there)
#define LSTAPU(i, h, c) "    { float z; lsv[" #h "]." #c " = pplLsSoft(pplLS" #i ", pplLsP[" #i "], Pw, Nw, rc, z);\n" ENVT(i, h, c) "    }\n"
// owner: "ok so the lamp that cast shadow need to stay on at all time": every tested lamp's level-geometry shadow (was the
// one lamp's, kLampLight: it moved from lamp to lamp as the player walked - faded in -259, still "off" between). Its share
// of the baked light is taken where its cube says something stands between (the lamp's brightness x reach falloff x
// facing, a fixed 0.75 on characters and props), up to BLACK_PPL_ENVLEN behind what blocks it - as kLampLight did for
// the one lamp. Reuses the wall test's taps: one function call a tested light, no new texture reads.
#define ENVT(i, h, c) "      envk *= 1 - pplEnvK(lsv[" #h "]." #c ", z, pplLsP[" #i "], pplLsB[" #h "]." #c ", Pw, NwE, ch7);\n"

// ULTRA's declarations, after mode 2's (sampler 15 becomes the scene depth): the soft cubes and the screen-space trace
static void glint_tokens(std::string &t); // (below)
static const char *kUltraDecls =
    "float4 pplPV[3] : register(c129);\n" // the depth's frame: world -> clip x, y, w rows
    "float4 pplSS : register(c132);\n"    // x: screen-space shadows on (this draw), y: ray length (m), z: thickness (m), w: the strongest light's size (m)
    "float4 pplSS2 : register(c133);\n"   // x: the lamps' size (m), y: debug (1 the reprojection, 2 the screen-space shadow), z: the world light's shadow, w: the lamps'
    "float3 pplDirW(float3 v) { return float3(dot(pplVW[0].xyz, v), dot(pplVW[1].xyz, v), dot(pplVW[2].xyz, v)); }\n"
    "static const float2 kPD[12] = {\n"   // a Poisson disc
    "  float2(-0.326212, -0.405805), float2(-0.840144, -0.073580), float2(-0.695914, 0.457137), float2(-0.203345, 0.620716),\n"
    "  float2(0.962340, -0.194983), float2(0.473434, -0.480026), float2(0.519456, 0.767022), float2(0.185461, -0.893124),\n"
    "  float2(0.507431, 0.064425), float2(0.896420, 0.412458), float2(-0.321940, -0.932615), float2(-0.791559, -0.597705) };\n"
    "float3 pplToW(float3 v) { return float3(dot(pplVW[0].xyz, v) + pplVW[0].w, dot(pplVW[1].xyz, v) + pplVW[1].w, dot(pplVW[2].xyz, v) + pplVW[2].w); }\n"
    "float2 pplRot(float2 p, float2 rc) { return float2(p.x * rc.x - p.y * rc.y, p.x * rc.y + p.y * rc.x); }\n"
    // a distance cube's soft visibility: 4 taps on a ring find the blockers (none: lit; all: in shadow), their mean distance
    // gives the penumbra's width there (the light's size x (receiver - blocker) / blocker: sharp at contact, wide away),
    // then 12 taps filter over it. The pattern turns per pixel (rc). slope: the receiver's tilt to the light (more bias for
    // the taps beside the pixel)
    "float pplSoftCube(samplerCUBE c, float3 sd, float sl, float reach, float ref, float slope, float sz, float2 rc) {\n"
    "  float3 sn = sd / max(sl, 1e-4);\n"
    "  float3 t1 = normalize(cross(sn, abs(sn.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0))); float3 t2 = cross(sn, t1);\n"
    "  float rs = 0.05 * sl, bs = 0, bn = 0, br = ref - slope * rs / reach;\n"
    "  [unroll] for (int k = 0; k < 4; k++) {\n"
    "    float2 o = pplRot(kPD[k * 3], rc) * rs;\n"
    "    float z = texCUBElod(c, float4(sd + t1 * o.x + t2 * o.y, 0)).r;\n"
    "    if (z < br) { bs += z; bn += 1; }\n"
    "  }\n"
    "  float v = bn > 3.5 ? 0 : 1;\n"
    "  [branch] if (bn > 0.5 && bn < 3.5) {\n"
    "    float db = bs / bn * reach;\n"
    "    float pen = clamp(sz * (sl - db) / max(db, 0.1), 0.004 * sl, 0.06 * sl);\n"
    "    v = 0;\n"
    "    [loop] for (int j = 0; j < 12; j++) {\n"
    "      float2 o = pplRot(kPD[j], rc) * pen;\n"
    "      v += texCUBElod(c, float4(sd + t1 * o.x + t2 * o.y, 0)).r > ref - slope * length(o) / reach;\n"
    "    }\n"
    "    v /= 12;\n"
    "  }\n"
    "  return v;\n"
    "}\n"
    // a tested light (lamp cube; lp = world position, reach), cheaper than the strongest light's (9 of them, every lit
    // pixel): 5 taps - the centre, and a cross turned per pixel as wide as the penumbra the centre's blocker gives (behind
    // a blocker: the light's size x (receiver - blocker) / blocker; in the light: narrow), so edges soften toward the shadow
    "float pplLsSoft(samplerCUBE c, float4 lp, float3 Pw, float3 Nw, float2 rc, out float zo) {\n"
    "  float3 sd = Pw - lp.xyz; float sl = length(sd);\n"
    "  float v = 1; zo = 1;\n"
    "  [branch] if (lp.w > 0 && sl < lp.w) {\n"
    "    float3 sn = sd / max(sl, 1e-4);\n"
    "    float cs = saturate(dot(Nw, -sn)); float slope = min(sqrt(1 - cs * cs) / max(cs, 0.25), 4);\n"
    "    float ref = (sl - 0.1 - 0.03 * sl) / lp.w;\n"
    "    float z0 = texCUBElod(c, float4(sd, 0)).r; zo = z0;\n"
    "    float db = min(z0 * lp.w, sl);\n"
    "    float pen = clamp(pplSS2.x * (sl - db) / max(db, 0.1), 0.006 * sl, 0.04 * sl);\n"
    "    float3 t1 = normalize(cross(sn, abs(sn.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0))); float3 t2 = cross(sn, t1);\n"
    "    float rb = ref - slope * pen / lp.w;\n"
    "    float3 o1 = (t1 * rc.x + t2 * rc.y) * pen, o2 = (t2 * rc.x - t1 * rc.y) * pen;\n"
    "    v = ((z0 > ref) + (texCUBElod(c, float4(sd + o1, 0)).r > rb) + (texCUBElod(c, float4(sd - o1, 0)).r > rb)\n"
    "        + (texCUBElod(c, float4(sd + o2, 0)).r > rb) + (texCUBElod(c, float4(sd - o2, 0)).r > rb)) * 0.2;\n"
    "  } else if (lp.w > 0 && sl < lp.w * GLINT_FR) v = texCUBElod(c, float4(sd, 0)).r > 0.999;\n" // past its reach: as LSTAP
    "  return v;\n"
    "}\n"
    // the screen-space shadow of a light at Lw for the pixel at Pw: the ray toward it, stepped through the last frame's depth
    // (reprojected). A step behind the stored surface by less than the thickness is in an object's shadow; near ones count
    // more. Depths under 0.9 m (the first-person gun and arms) do not cast. 2 hits = full shadow.
    "float pplSsVis(float3 Pw, float3 Lw, float jit) {\n"
    "  float3 d = Lw - Pw; float dl = length(d);\n"
    "  float len = min(dl - 0.25, pplSS.y);\n"
    "  float occ = 0;\n"
    "  [branch] if (pplSS.x > 0 && len > 0.1) {\n"
    "    d /= dl;\n"
    "    float st = len / SS_STEPS;\n"
    "    [loop] for (int i = 0; i < SS_STEPS; i++) {\n"
    "      float t = 0.06 + (i + jit) * st;\n"
    "      float4 S = float4(Pw + d * t, 1);\n"
    "      float w = dot(pplPV[2], S);\n"
    "      float2 uv = float2(dot(pplPV[0], S), dot(pplPV[1], S)) / max(w, 0.2) * float2(0.5, -0.5) + 0.5;\n"
    "      [branch] if (w < 0.2 || any(abs(uv - 0.5) > 0.5)) break;\n"
    "      float zs = tex2Dlod(pplDepth, float4(uv, 0, 0)).r;\n"
    "      float dz = w - zs;\n"
    "      occ += saturate((dz - 0.03 - 0.012 * w) * 12) * saturate((pplSS.z - dz) * 6) * (zs > 0.9) * saturate(1.25 - t / pplSS.y);\n"
    "    }\n"
    "  }\n"
    "  return saturate(1 - occ * 0.6);\n"
    "}\n";

// BLACK_PPL_SSMASK (ppl_mask.cpp): the shadow mask at the pixel - reprojected into its frame, the 4 texels around blended
// bilinearly, each weighted down by how far its depth is from the pixel's (an edge: the texels on the pixel's side of it
// count; none near: the nearest depth's). r the world light's visibility, g the share the lamps' shadows take, b the
// slot lights' visibility, a its depth. Off screen, or the shadows off for this draw: no shadow (1, 0, 1).
static const char *kMaskUp =
    "float4 pplMk : register(c44);\n" // the mask's size, 1 / size
    // where the pixel falls in the mask (b: the texel up-left of it) and the 4 texels' weights (0: no mask / off screen)
    // owner on -266: "the shadow mask cant keep up with player movements" - the mask is the last frame's view: what this
    // frame sees beyond it (walking forward, the floor at the bottom corners; turning, a side strip) got no shadow and no
    // wall test, a lighter wedge cut along the last view's edge. Now it takes the mask's nearest edge texels there
    // (their depth not compared), as screen-space reprojection does for what the last frame did not see.
    "float4 pplMkW(float3 Pw, out float2 b) {\n"
    "  float4 S = float4(Pw, 1); float w = dot(pplPV[2], S);\n"
    "  float2 uv = float2(dot(pplPV[0], S), dot(pplPV[1], S)) / max(w, 0.05) * float2(0.5, -0.5) + 0.5;\n"
    "  float seen = w > 0.05 && all(abs(uv - 0.5) < 0.5);\n"
    "  float2 t = clamp(saturate(uv) * pplMk.xy - 0.5, 0, pplMk.xy - 2); float2 f = frac(t); b = (t - f + 0.5) * pplMk.zw;\n"
    "  float4 k = 0;\n"
    "  [branch] if (pplMk.x > 0) {\n"
    "    float4 d = float4(tex2Dlod(pplMask, float4(b, 0, 0)).a, tex2Dlod(pplMask, float4(b + float2(pplMk.z, 0), 0, 0)).a,\n"
    "                      tex2Dlod(pplMask, float4(b + float2(0, pplMk.w), 0, 0)).a, tex2Dlod(pplMask, float4(b + pplMk.zw, 0, 0)).a);\n"
    "    float4 e = abs(d - w) / (0.01 * w + 0.02) * seen;\n"
    "    k = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y) / (1 + 16 * e * e) + 1e-6;\n"
    "    k /= dot(k, 1);\n"
    "  }\n"
    "  return k;\n"
    "}\n"
    "float4 pplMkS(sampler2D s, float2 b, float4 k) {\n"
    "  return tex2Dlod(s, float4(b, 0, 0)) * k.x + tex2Dlod(s, float4(b + float2(pplMk.z, 0), 0, 0)) * k.y\n"
    "       + tex2Dlod(s, float4(b + float2(0, pplMk.w), 0, 0)) * k.z + tex2Dlod(s, float4(b + pplMk.zw, 0, 0)) * k.w;\n"
    "}\n"
    // the rays' results (r world light, g the lamps' share taken, b slot lights; this draw's shadows off: none)
    "float4 pplMaskUp(float3 Pw) {\n"
    "  float2 b; float4 k = pplMkW(Pw, b);\n"
    "  float4 o = float4(1, 0, 1, 1);\n" // (b: how much sun falls around here, Wide; a: the sun map - 0 where the level is between the pixel and mission 6's sun; 1 elsewhere)
    "  [branch] if (pplSS.x > 0 && k.x + k.y + k.z + k.w > 0.5) { o = pplMkS(pplMask, b, k); o.ba = pplMkS(pplMask3, b, k).ba; }\n"
    "  return o;\n"
    "}\n"
    // the tested lights' wall tests (lsv) and their level shadow (envk), and the slot lights' rays (sb)
    "void pplMaskLs(float3 Pw, out float4 l0, out float4 l1, out float4 l2, out float sb, out float ek, out float slw) {\n" // slw: the slot lights past the walls (their atlas maps)
    "  l0 = 1; l1 = 1; l2 = 1; sb = 1; ek = 1; slw = 1;\n"
    "  float2 b; float4 k = pplMkW(Pw, b);\n"
    "  [branch] if (k.x + k.y + k.z + k.w > 0.5) {\n"
    "    l0 = pplMkS(pplMask1, b, k); l1 = pplMkS(pplMask2, b, k);\n"
    "    float4 m3 = pplMkS(pplMask3, b, k); slw = m3.x; ek = m3.y;\n"
    "    sb = pplSS.x > 0 ? pplMkS(pplMask, b, k).b : 1;\n"
    "  }\n"
    "}\n";

// owner: "cant we just take that layer and convert it for PPL lighting", then of the first try (darker, the sunlit faces lost): "maybe
// both layers were on at the same time adding just more" - they were: that one blurred the painted shadows, which kept their
// darkness, and took the sun's on top. Now each shadow is there once: where the sun's maps have a shadow's edge near (Wide) the
// painted light around the pixel (13 texels over the same 1.2 m) is parted into its bright and its dark, and the maps say which
// of the two this pixel has. It stays between the two, so nothing gets darker than it was painted; where the painted light has
// no edge near (a lamp's pool, one even shade) or the maps none, it is left as it is. pplBkW: how much was given to the maps
// (the props' own shadow, already in it, is not taken again)
static const char *kBakeSwap =
    "static float pplBkW = 0; static float4 pplSmC = float4(1, 0, 1, 1); static float pplSmOn = 0;\n"
    "float4 pplBake(sampler2D s, float4 t1, float2 uv, float3 P) {\n"
    "  float3 Px = ddx(P), Py = ddy(P); float2 Ux = ddx(uv), Uy = ddy(uv);\n"
    "  float3 N = cross(Px, Py); N *= rsqrt(max(dot(N, N), 1e-20)); N = dot(N, P) > 0 ? -N : N;\n"
    "  float3 Pw = float3(dot(pplVW[0].xyz, P) + pplVW[0].w, dot(pplVW[1].xyz, P) + pplVW[1].w, dot(pplVW[2].xyz, P) + pplVW[2].w);\n"
    "  pplSmC = pplMaskUp(Pw); pplSmOn = 1;\n"
    "  float w = smoothstep(0.1, 0.6, 4 * pplSmC.b * (1 - pplSmC.b)) * pplSS.z * saturate(dot(N, pplSunS.xyz) * 5) * (pplTex.z >= 0);\n"
    "  [branch] if (w > 0.01) {\n"
    "    float3 Up = float3(pplVW[1].x, pplVW[1].y, pplVW[1].z), Sd = float3(pplVW[0].x, pplVW[0].y, pplVW[0].z);\n" // (the world's up and x axis seen from the camera: the pattern stays put in the world)
    "    float3 T = normalize(cross(N, abs(dot(N, Up)) < 0.9 ? Up : Sd)), B = cross(N, T);\n"
    "    float a = dot(Px, Px), b = dot(Px, Py), c = dot(Py, Py), q = 1.2 / max(a * c - b * b, 1e-20);\n"
    "    float2 uT = (Ux * (c * dot(T, Px) - b * dot(T, Py)) + Uy * (a * dot(T, Py) - b * dot(T, Px))) * q;\n"
    "    float2 uB = (Ux * (c * dot(B, Px) - b * dot(B, Py)) + Uy * (a * dot(B, Py) - b * dot(B, Px))) * q;\n"
    // (12 places: three, each at four quarter turns - Wine's compiler gives every literal a constant of its own: with 24 of
    // them ULTRA's unrolled form passed c223 and DXVK refused it, those surfaces washed out white)
    "    const float2 kp[3] = { float2(0.32, 0.15), float2(0.31, 0.63), float2(0.93, 0.27) };\n"
    "    const float3 LUM = float3(0.299, 0.587, 0.114);\n"
    "    float4 v[12]; float f0 = t1.a * (1 - dot(t1.rgb, LUM)), mn = f0, mx = f0;\n"
    "    [unroll] for (int m = 0; m < 3; m++) { float2 g = uT * kp[m].x + uB * kp[m].y, h = uB * kp[m].x - uT * kp[m].y;\n"
    "      v[m * 4] = tex2Dlod(s, float4(uv + g, 0, 0)); v[m * 4 + 1] = tex2Dlod(s, float4(uv - g, 0, 0));\n"
    "      v[m * 4 + 2] = tex2Dlod(s, float4(uv + h, 0, 0)); v[m * 4 + 3] = tex2Dlod(s, float4(uv - h, 0, 0)); }\n"
    "    [unroll] for (int i = 0; i < 12; i++) {\n"
    "      float f = v[i].a * (1 - dot(v[i].rgb, LUM)); mn = min(mn, f); mx = max(mx, f); }\n"
    "    float md = (mn + mx) * 0.5, sh = 4 / max(mx - mn, 0.01), kh = saturate((f0 - md) * sh + 0.5);\n"
    "    float4 hi = t1 * kh, lo = t1 * (1 - kh); float nh = kh;\n"
    "    [unroll] for (int j = 0; j < 12; j++) { float k = saturate((v[j].a * (1 - dot(v[j].rgb, LUM)) - md) * sh + 0.5); hi += v[j] * k; lo += v[j] * (1 - k); nh += k; }\n"
    "    hi /= max(nh, 0.01); lo /= max(13 - nh, 0.01);\n"
    "    pplBkW = w * smoothstep(0.1, 0.3, (mx - mn) / max(mx, 0.05)) * smoothstep(0.04, 0.12, mx - mn);\n"
    "    t1 = lerp(t1, lerp(lo, hi, pplSmC.a * pplSmC.r), pplBkW);\n"
    "  }\n"
    "  return t1;\n"
    "}\n";
const char *ppl_ps_bake()
{
    return bake_swap() > 0 && ppl_mask_on() && ppl_sun_pass() ? "  t1 = pplBake(s2d1, t1, tc[1].xy, I.tc4.xyz);\n" : "";
}

// Owner: "are the baked in shadows stored in texture or another layer, if its on another layer we can try to turn it off and test
// with the sun shadows only". Another layer: level geometry is (t0 - t1) * t1.a, t1 the level's light map on its own coordinates
// (v10). BLACK_PPL_NOBAKE=<k> (test, ULTRA): every light map reads as one even light of strength k, and the sun alone shades
const char *ppl_ps_bake_test()
{
    static char b[1000];
    if (!b[0] && bake_test()) {
        int n = snprintf(b, sizeof b, "  if (pplTex.z >= 0) {\n    pplFit.x = saturate(t1.a * (1 - dot(t1.rgb, float3(0.299, 0.587, 0.114))));\n");
        if (no_bake() > 0.0f) n += snprintf(b + n, sizeof b - n, "    t1 = float4(0, 0, 0, %.3f);\n", no_bake());
        snprintf(b + n, sizeof b - n, "  }\n");
    }
    return b;
}

const char *ppl_ps_decls(int mode)
{
    if (mode == 3) { // ps_3_0 ULTRA: mode 2's, sampler 15 = the scene depth (9 lamp cubes), the shadows' helpers
        static const std::string u = [] {
            std::string s = ppl_ps_decls(22);
            const char *k = "samplerCUBE pplLS9 : register(s15);\n";
            const size_t at = s.find(k);
            if (at != std::string::npos) s.replace(at, strlen(k), ppl_mask_on() ? "sampler2D pplMask : register(s15);\n" : "sampler2D pplDepth : register(s15);\n");
            std::string x = kUltraDecls;
            if (ppl_mask_on()) { // (ppl_mask.cpp) the mask read: pplSsVis has no depth to trace through
                const size_t f = x.find("float pplSsVis(");
                if (f != std::string::npos) x.erase(f);
                x += kMaskUp, x += kBakeSwap;
                if (ppl_clustered_text())
                    x += "float4 pplCl0 : register(c48);\n" // the clustered lights: P00, P11, the depth slice's scale and bias
                         "float4 pplCl1 : register(c49);\n" // x: on
                         "float2 pplClUV(float a) { float y = floor(a / 1024); return float2((a - y * 1024 + 0.5) / 1024, (y + 0.5) / 64); }\n"
                         // the shadow atlas: direction d from the lamp folded into its octahedral tile t (16 x 16 tiles of 512)
                         "float2 pplAtUV(float3 d, float t) {\n"
                         "  d /= abs(d.x) + abs(d.y) + abs(d.z) + 1e-9;\n"
                         "  float2 e = d.z >= 0 ? d.xy : (1 - abs(d.yx)) * (d.xy >= 0 ? 1 : -1);\n"
                         "  float ty = floor(t / 16);\n"
                         "  return (float2(t - ty * 16, ty) * 512 + clamp((e * 0.5 + 0.5) * 512, 0.5, 511.5)) / 8192;\n"
                         "}\n";
                for (int i = 1; i <= 8; i++) { // s7-s14: no cubes (the wall tests come from the mask: s7-s9)
                    char k2[64], r2[64];
                    snprintf(k2, sizeof k2, "samplerCUBE pplLS%d : register(s%d);\n", i, 6 + i);
                    snprintf(r2, sizeof r2, i <= 3 ? "sampler2D pplMask%d : register(s%d);\n" : "", i, 6 + i);
                    if (i == 4 && ppl_clustered_text()) snprintf(r2, sizeof r2, "sampler2D pplClT : register(s10);\n"); // (the clustered lights)
                    if (i == 5 && ppl_clustered_text()) snprintf(r2, sizeof r2, "sampler2D pplAt : register(s11);\n"); // (the shadow atlas)
                    const size_t a = s.find(k2);
                    if (a != std::string::npos) s.replace(a, strlen(k2), r2);
                }
            }
            char v[16];
            snprintf(v, sizeof v, "%d", (int)env_f("BLACK_PPL_SS_STEPS", 8.0f));
            for (size_t q; (q = x.find("SS_STEPS")) != std::string::npos;) x.replace(q, 8, v);
            glint_tokens(x); // GLINT_FR (pplLsSoft)
            if (bake_test()) x += "static float3 pplFit = float3(-1, 0, 0);\n";
            return s + x;
        }();
        return u.c_str();
    }
    if (mode == 2) { // MED / HIGH: with the sun's part of the shadow mask in the tenth cube's place
        static const std::string h = [] {
            std::string s = ppl_ps_decls(22);
            const char *k = "samplerCUBE pplLS9 : register(s15);\n";
            const size_t at = s.find(k);
            if (at == std::string::npos || !ppl_sun_pass()) return s;
            s.replace(at, strlen(k), "sampler2D pplMask : register(s15);\n");
            s += "float4 pplPV[3] : register(c129); float4 pplSS : register(c132); float4 pplSS2 : register(c133);\n"; // (as kUltraDecls)
            std::string m = kMaskUp;
            m.erase(m.find("float4 pplMaskUp("));
            return s + m +
                   "float4 pplMaskUp(float3 Pw) {\n" // (as ULTRA's: r the sun's shadow, b the sun around here, a the sun past the level)
                   "  float2 b; float4 k = pplMkW(Pw, b); float4 o = float4(1, 0, 1, 1);\n"
                   "  [branch] if (pplSS.x > 0 && k.x + k.y + k.z + k.w > 0.5) { float4 m = pplMkS(pplMask, b, k); o = float4(m.r, 0, m.g, m.b); }\n"
                   "  return o;\n"
                   "}\n" + kBakeSwap;
        }();
        return h.c_str();
    }
    if (mode == 22)
        return "float4 pplTex : register(c23);\n"
               "float4 pplL[4] : register(c24);\n"
               "float4 pplC[4] : register(c28);\n"
               "float4 pplL3[29] : register(c70);\n" // world lights 4-32: position, reach (ps_3_0; kSm3Extra)
               "float4 pplC3[29] : register(c99);\n" // their colour
               "float4 pplN : register(c128);\n"     // x: how many of them, y: how many of 33-36, z: of 37-44, w: of 45-52
               "float4 pplL4[4] : register(c137);\n" // world lights 33-36: position, reach (kSm3Tail)
               "float4 pplC4[4] : register(c141);\n" // their colour
               "float4 pplL5[8] : register(c145);\n" // world lights 37-44: position, reach (kSm3Tail2)
               "float4 pplC5[8] : register(c153);\n" // their colour
               // owner: "put the ppl light limit to 64": lights 45-64 in the free registers, small arrays as 33-44
               "float4 pplL6[8] : register(c188);\n" // world lights 45-52: position, reach (kSm3Tail3)
               "float4 pplC6[8] : register(c196);\n" // their colour
               "float4 pplL7[8] : register(c204);\n" // world lights 53-60
               "float4 pplC7[8] : register(c212);\n"
               "float4 pplL8[4] : register(c32);\n"  // world lights 61-64
               "float4 pplC8[4] : register(c36);\n"
               "float4 pplN2 : register(c161);\n"    // x: how many of 53-60, y: of 61-64 (pplN.w: of 45-52)
               "float4 pplFog : register(c50);\n"   // x: the game's fog is on (shader model 3 has no fixed-function fog)
               "float4 pplUpS : register(c51);\n"   // the view-space up (the lamp map; shader model 2 takes it from TEXCOORD7)
               "float4 pplSunS : register(c52);\n"  // the world light: view direction, strength (shader model 2: TEXCOORD4-7 .w)
               "float4 pplVW[3] : register(c53);\n"  // view -> world rows (the lamps' wall test, v13z)
               "float4 pplLsP[10] : register(c56);\n" // the tested lights: world position, reach
               "float4 pplLsI[3] : register(c66);\n" // which shader light each cube is for (-1: none)
               "float4 pplLsDbg : register(c69);\n"  // x > 0: the wall test's debug tint
               "float4 pplLsB[3] : register(c40);\n" // each tested light's brightness (0: not a lamp - no level shadow; ENVT)
               "float4 pplEnv : register(c43);\n"    // x: the share its shadow takes (BLACK_PPL_ENVSHADOW), y: how far behind what blocks it (m), w: debug tint
               "float pplEnvK(float vis, float z, float4 lp, float b, float3 Pw, float3 Nw, float ch7) {\n"
               "  float3 sd = Pw - lp.xyz; float sl = length(sd); float r2 = lp.w * lp.w;\n"
               "  float f = saturate(1 - sl * sl / max(r2, 1e-4)); f *= f;\n"
               "  float fac = ch7 > 0 ? 0.75 : saturate(dot(Nw, -sd / max(sl, 1e-4)) * 4);\n"
               "  return pplEnv.x * saturate(2 * f * b * fac) * (1 - vis) * saturate(pplEnv.y - (sl - z * lp.w)) * (sl < lp.w);\n"
               "}\n"
               "float4 pplLm : register(c134);\n"    // the lamp (the strongest reflect-only light here): view-space position, reach
               "float4 pplLmI : register(c135);\n"   // x: its shader light id (-1: none), y: its brightness
               "float4 pplLm2 : register(c45);\n"    // the lamp it took over from, fading out: as pplLm / pplLmI / pplLmC (kLampLight2)
               "float4 pplLmI2 : register(c46);\n"
               "float4 pplLmC2 : register(c47);\n"
               "float4 pplLmC : register(c136);\n"   // its colour (kLampLight)
               "samplerCUBE pplShadow : register(s4);\n"
               "sampler2D pplMap : register(s5);\n"
               "samplerCUBE pplLS0 : register(s6);\n"
               "samplerCUBE pplLS1 : register(s7);\n"
               "samplerCUBE pplLS2 : register(s8);\n"
               "samplerCUBE pplLS3 : register(s9);\n"
               "samplerCUBE pplLS4 : register(s10);\n"
               "samplerCUBE pplLS5 : register(s11);\n"
               "samplerCUBE pplLS6 : register(s12);\n"
               "samplerCUBE pplLS7 : register(s13);\n"
               "samplerCUBE pplLS8 : register(s14);\n"
               "samplerCUBE pplLS9 : register(s15);\n";
    if (mode == 1)
        return "float4 pplTex : register(c23);\n"
               "float4 pplL[4] : register(c24);\n"
               "float4 pplC[4] : register(c28);\n"
               "float4 pplL2[2] : register(c19);\n" // world lights 4-5: position, reach (in the bump matrices' place)
               "float4 pplC2[2] : register(c21);\n" // their colour
               "samplerCUBE pplShadow : register(s4);\n"
               "sampler2D pplMap : register(s5);\n";
    // ps_2_a has 32 constants; the game's combiner constants take c0-c22, so the pass lives in c23-c31.
    return "float4 pplTex : register(c23);\n"   // texel size of texture 0, bump height, this draw's light gain
           "float4 pplL[4] : register(c24);\n"  // view-space position, reach (0: the player's flash; 1-3 world lights / lamp)
           "float4 pplC[4] : register(c28);\n"  // colour x level; pplC[0].w = BLACK_PPL_DEBUG tint, pplC[1].w = shadowed
           "samplerCUBE pplShadow : register(s4);\n" // slot 1's distance cube (view-space axes; ppl_shadow.cpp)
           "sampler2D pplMap : register(s5);\n";     // the lamp map (rgb / 4, a = the lights' height; I.tc6, I.tc7)
}

// Mikkelsen 2010 ("Bump Mapping Unparametrized Surfaces on the GPU"): no tangents needed. The height
// gradient is taken in texture space (central differences on the diffuse luminance) and carried to
// screen space with the UV derivatives, then applied with the position derivatives.
static const char *ppl_ps_epilogue_base();

// owner: "make them feel less like spot and make them broader but with less brightness": the reflect-only lights'
// highlight (lamps, bulbs, lamp halos) - exponent 8 (was 24: about 1.7x wider), 1.4 (was 2.5: ~56 % of the peak)
static void glint_tokens(std::string &t)
{
    char v[32];
    auto put = [&](const char *key, float val) {
        snprintf(v, sizeof v, "%.3f", val);
        for (size_t at; (at = t.find(key)) != std::string::npos;) t.replace(at, strlen(key), v);
    };
    put("GLINT_EXP", env_f("BLACK_PPL_GLINT_EXP", 16.0f));
    // owner: "lamps bulbs are too bright and their glint are too intense since we have light now, i recall having bigger
    // glint because before we counted on the baked in lighting to do the lighting": 16 / 0.8 (was 8 / 1.4; v14d's 8 /
    // 1.1 made them broad when the baked light did all the lighting)
    put("GLINT_K", env_f("BLACK_PPL_GLINT_GAIN", 0.8f)); // (1.1: owner "need to be slightly brighter"; 1.4)
    put("GLINT_FR", glint_far(1)); // a reflect-only light's longest glint / its reach (pplLsSoft)
    put("LAMPCHR_K", env_f("BLACK_PPL_LAMPCHR", 0.5f));        // the lamp's light on characters (kLampLight)
    put("LAMPRELIEF_K", env_f("BLACK_PPL_LAMPRELIEF", 2.0f));  // its relief on level surfaces
    put("ENVSH_K", 0.0f);   // v15f's one-lamp level shadow (kLampLight): now every tested lamp's (ENVT, pplEnv.x = BLACK_PPL_ENVSHADOW)
    put("ENVLEN_K", env_f("BLACK_PPL_ENVLEN", 4.0f));          // how far behind what blocks it (m)
}

// owner: "make lamps cast shadows too": the lamps, bulbs and halos light nothing of their own (their light is in the
// level's baked lighting: owner, v13r), so a character's or prop's shadow from one takes a share of the baked light, as
// the world light's does (BLACK_PPL_LAMPSHADOW). The lamp: the one ppl_upload picks (c134-c135); its share at a pixel:
// reach falloff x facing x brightness x its cube's wall test - level surfaces and alpha-tested ones (grating floors), not
// characters. One trace a pixel, as before: toward the world light or toward the lamp, whichever's shadow would take
// more there (in daylight mostly the sun's: it washes a lamp's shadow out). Cost (m5 corridor, 3840x2160, RTX 3060):
// frame 7.5-7.9 -> 8.6-8.8 ms, the frames that wait on the GPU 85 -> 170-190 of 1190 (a second trace of its own cost
// the same). ppl_sm3_flat: no trace (kShadowTrace) and no lamp weight (kLampWeight0 to 1).
static const char *kLampWeight0 = "      float3 L0 = pplLm.xyz - P; float d0 = dot(L0, L0);\n";
static const char *kLampWeight1 = " * (abs(pplTex.z + 1) > 0.5);\n"; // (pplTex.z -1: a character; level 0+, foliage -2)
static const char *kShadowTrace = "sv = pplSsVis(Pw, kl > ks ? pplToW(pplLm.xyz) : Pw + normalize(pplDirW(Ls)) * 50, jit);";

// Owner: "for the HIGH and ULTRA, can we actually produce a real lighting effect instead of glints ?" The lamps, bulbs
// and halos are reflect-only lights (glints) because their light is in the level's baked lighting (v12f: adding it lit
// every wall twice). The lamp (c134-c136: the strongest of them at the camera) now lights, after the light loops:
// - characters, props and guns (pplTex.z -1: no lightmap, the game lights each with one value for the whole object): its
//   real light, softly wrapped like every light on them, x BLACK_PPL_LAMPCHR (0.5: that one value already holds some
//   of the lamp); not foliage (-2: alpha-tested level surfaces, baked);
// - level surfaces: its direction, not more light - the baked colour x (bumped - flat facing) x BLACK_PPL_LAMPRELIEF (2),
//   like the world light's relief: the bumps' sides toward the lamp brighter, the far sides darker, the mean the baked
//   light's; in the lamp's colour (the far sides lose its tint, as they would in the bake).
// On ULTRA where the lamp's shadow is traced (v15c: kl > ks), what blocks it blocks this light too. Not per light inside
// the loops: one more register there in every ULTRA shader (29 -> 30, 31 -> 32) made the m5 corridor 50 ms a frame (9.5).
// v15f (owner: "instead of the light source casting soft shadows, can we change it to casting environment shadows like
// F.E.A.R ?", "to be precise hard shadows"): the level geometry casts the lamp's shadow, hard. Its cube (the static level
// geometry seen from it, 256 x 256 a face; lamp_cubes_pick puts it in slot 0, sampler 6) is read once here, after the
// loops (the pixel's world position worked out again: keeping the loops' Pw alive would add registers in them), one
// tap, no filter: the edge is a texel's; the bias 2 cm + a texel (c135.z x distance) x (0.5 + the slope's tangent) - the
// wall test's 0.1 m + 3 % hid everything within 25 cm of a wall 5 m away (a junction box, a pipe). Where a pillar, a door frame, a crate or a wall stands between the lamp and the
// pixel, the lamp's share of the baked light is taken (BLACK_PPL_ENVSHADOW: 0.6 at full; x reach falloff x brightness x
// facing, a fixed 0.75 on characters and props - their N is per triangle), up to BLACK_PPL_ENVLEN (4 m) behind what
// blocks it (a room behind a wall has none of the lamp in its bake), and the lamp's own light (the relief, characters)
// stops at that edge too. HIGH and ULTRA, Wine's unrolled form too (no screen-space trace needed). BLACK_PPL_ENVDBG=1
// tints what it takes in blue.
static const char *kLampLight =
    "      {\n"
    "        float3 L1 = pplLm.xyz - P; float d1 = dot(L1, L1);\n"
    "        float f1 = saturate(1 - d1 / (pplLm.w * pplLm.w)); f1 *= f1 * (pplLmI.x >= 0);\n"
    "        L1 *= rsqrt(max(d1, 1e-6)); float n1 = dot(N, L1);\n"
    "        float lv = LSVIS(pplLmI.x);\n"
    "        [branch] if (pplLmI.z > 0 && f1 > 0.001) {\n"
    "          float3 e1 = float3(dot(pplVW[0].xyz, P) + pplVW[0].w, dot(pplVW[1].xyz, P) + pplVW[1].w, dot(pplVW[2].xyz, P) + pplVW[2].w) - pplLsP[0].xyz;\n"
    "          float el = length(e1), ez = texCUBElod(pplLS0, float4(e1, 0)).r * pplLsP[0].w;\n"
    "          float c1 = saturate(n1), tn = sqrt(1 - c1 * c1) / max(c1, 0.2);\n"
    "          lv = ez > el - 0.02 - pplLmI.z * el * (0.5 + tn);\n"
    "          float ke = ENVSH_K * saturate(2 * f1 * pplLmI.y * (pplTex.z > -1.5 && chr > 0 ? 0.75 : saturate(n1 * 4))) * (1 - lv) * saturate(ENVLEN_K - (el - ez));\n"
    "          res.rgb *= 1 - ke;\n"
    "          if (pplLmI.w > 0) res.rgb = lerp(res.rgb, float3(0, 0.3, 1), saturate(ke * 2) * 0.8);\n"
    "        }\n"
    "        f1 *= lv * pplTex.w LAMP_SHADOW;\n"
    "        [branch] if (f1 > 0.001) res.rgb = saturate(res.rgb + f1 * pplLmC.rgb * (chr > 0 ? t0.rgb * (saturate(n1 * 0.35 + 0.65) * LAMPCHR_K * (pplTex.z > -1.5))\n"
    "                                                                           : res.rgb * ((saturate(dot(Nb, L1)) - saturate(n1)) * LAMPRELIEF_K)));\n"
    "      }\n";

static std::string lamp_hard()
{
    const float t = env_f("BLACK_PPL_LAMPHARD", 0.7f);
    if (t <= 0.0f) return "";
    char b[64];
    snprintf(b, sizeof b, " if (kl > ks) sv = sv >= %.3f;", t);
    return b;
}

// world lights 33-36 (build_sm3; not in the unrolled form: ppl_sm3_flat cuts it)
static const char *kSm3Tail =
    "    [loop] for (int lq = 0; lq < 4; lq++) {\n"
    "      if (lq >= pplN.y) break;\n"
    "      float3 L = pplL4[lq].xyz - P; float d2 = dot(L, L); float r2 = pplL4[lq].w * pplL4[lq].w;\n"
    "      [branch] if (d2 < r2) {\n"
    "      float a = saturate(1 - d2 / r2); a *= a;\n"
    "      L *= rsqrt(max(d2, 1e-6));\n"
    "      float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
    "      float sp = pow(saturate(dot(Nb, normalize(L + V))), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n      float spb = pow(saturate(dot(Nb, normalize(L + V))), pplC4[lq].w) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
    "      add += pplC4[lq].rgb * a * (pplL4[lq].w > 0 ? t0.rgb * ndl + sp : spb) * LSVIS(33 + lq);\n"
    "      }\n"
    "    }\n";
// world lights 37-44 (owner: "with these optimizations we made, can we try to push the limit over 40"): an 8-light
// array of their own - 8 compares a read, the 29's loop as it was (one array of 37 was 45.7 ms a frame on Windows)
static const char *kSm3Tail2 =
    "    [loop] for (int lr = 0; lr < 8; lr++) {\n"
    "      if (lr >= pplN.z) break;\n"
    "      float3 L = pplL5[lr].xyz - P; float d2 = dot(L, L); float r2 = pplL5[lr].w * pplL5[lr].w;\n"
    "      [branch] if (d2 < r2) {\n"
    "      float a = saturate(1 - d2 / r2); a *= a;\n"
    "      L *= rsqrt(max(d2, 1e-6));\n"
    "      float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
    "      float sp = pow(saturate(dot(Nb, normalize(L + V))), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n      float spb = pow(saturate(dot(Nb, normalize(L + V))), pplC5[lr].w) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
    "      add += pplC5[lr].rgb * a * (pplL5[lr].w > 0 ? t0.rgb * ndl + sp : spb) * LSVIS(37 + lr);\n"
    "      }\n"
    "    }\n";

// world lights 45-64 (owner: "put the ppl light limit to 64"): kSm3Tail2's loop for pplL6 / pplL7 / pplL8 (not in the
// unrolled form: ppl_sm3_flat cuts them)
static std::string sm3_tail(const char *var, const char *larr, const char *carr, const char *count, int base, int n)
{
    std::string s = kSm3Tail2;
    auto all = [&](const std::string &a, const std::string &b) {
        for (size_t at = 0; (at = s.find(a, at)) != std::string::npos; at += b.size()) s.replace(at, a.size(), b);
    };
    all("37 + lr", std::to_string(base) + " + lr");
    all("pplN.z", count);
    all("lr < 8", std::string("lr < ") + std::to_string(n));
    all("pplL5", larr), all("pplC5", carr);
    all("lr", var);
    return s;
}
static std::string kSm3Tail3() { return sm3_tail("la", "pplL6", "pplC6", "pplN.w", 45, 8) + sm3_tail("lb", "pplL7", "pplC7", "pplN2.x", 53, 8) + sm3_tail("lc", "pplL8", "pplC8", "pplN2.y", 61, 4); }

// the constant places' loops (world lights 4-64: the 29's loop and kSm3Tail / 2 / 3)
static std::string const_loops()
{
    return std::string("    [loop] for (int lk = 0; lk < 29; lk++) {\n"
                       "      if (lk >= pplN.x) break;\n"
                       "      float3 L = pplL3[lk].xyz - P; float d2 = dot(L, L); float r2 = pplL3[lk].w * pplL3[lk].w;\n"
                       "      [branch] if (d2 < r2) {\n"
                       "      float a = saturate(1 - d2 / r2); a *= a;\n"
                       "      L *= rsqrt(max(d2, 1e-6));\n"
                       "      float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
                       "      float sp = pow(saturate(dot(Nb, normalize(L + V))), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n      float spb = pow(saturate(dot(Nb, normalize(L + V))), pplC3[lk].w) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
                       "      add += pplC3[lk].rgb * a * (pplL3[lk].w > 0 ? t0.rgb * ndl + sp : spb) * LSVIS(4 + lk);\n"
                       "      }\n"
                       "    }\n") + kSm3Tail + kSm3Tail2 + kSm3Tail3();
}
// the clustered pass (ppl_clustered, cluster_build): the pixel's region from its view position, then its list - each light
// read from the texture (no constant array: no compare per element). Marked for ppl_sm3_flat (the constant places back)
// BLACK_PPL_CLDBG (tests): 1 every light as well, red where the lists differ; 2 red where a wall test (the atlas, the
// tested lights' soft one) blocks a light's reach, green the light the lists add
static int cl_dbg() { static const int v = getenv("BLACK_PPL_CLDBG") ? atoi(getenv("BLACK_PPL_CLDBG")) : 0; return v; }
static std::string cl_body(const char *acc) // one light from the texture (id), into acc
{
    // (the wall test first, to one number: Wd / Xd are out before the shading's temporaries - with all of them live the
    // ULTRA pass ran out of registers, X4505; a light behind a wall here is not shaded at all)
    return std::string("          float4 Ld = tex2Dlod(pplClT, float4(pplClUV(id * 4), 0, 0));\n"
                       "          float3 L = Ld.xyz - P; float d2 = dot(L, L); float r2 = Ld.w * Ld.w;\n"
                       "          [branch] if (d2 < r2) {\n"
                       // its wall test: a tested light's soft one (the mask), else its atlas map's (one tap; fading in), else none
                       "          float wv = 1;\n"
                       "          {\n"
                       "            float4 Wd = tex2Dlod(pplClT, float4(pplClUV(id * 4 + 2), 0, 0));\n"
                       "            [branch] if (Wd.w < -1.5) wv = LSVIS(4 + id);\n"
                       "            else [branch] if (Wd.w >= 0) {\n" // (the atlas in metres: 60000 where nothing is within reach)
                       "              float3 sd = Pw - Wd.xyz; float sl = length(sd); float tf = floor(Wd.w);\n"
                       // (the margin grows with the surface's slant to the lamp - a texel is ~0.5 degree: with the maps out to the glints'
                       // reach, ~20 m, walls seen flat on from the lamp shadowed themselves in a diamond pattern)
                       "              float cs = saturate(dot(N, L) / max(sl, 1e-3));\n"
                       "              float mg = 0.03 + 0.009 * min(sqrt(1 - cs * cs) / max(cs, 0.2), 5);\n"
                       "              wv = lerp(1, tex2Dlod(pplAt, float4(pplAtUV(sd, tf), 0, 0)).r > sl - 0.1 - mg * sl, (Wd.w - tf) / 0.99);\n"
                       "            }\n"
                       "          }\n"
                       + std::string(cl_dbg() == 2 ? "          adbg += (1 - wv) * saturate(1 - d2 / r2);\n" : "") +
                       "          [branch] if (wv > 0.001) {\n"
                       "          float4 Kd = tex2Dlod(pplClT, float4(pplClUV(id * 4 + 1), 0, 0));\n"
                       "          float a = saturate(1 - d2 / r2); a *= a * wv;\n"
                       "          L *= rsqrt(max(d2, 1e-6));\n"
                       "          float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
                       "          float3 H = normalize(L + V);\n"
                       "          float sp = pow(saturate(dot(Nb, H)), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n"
                       "          float kq = floor(Kd.w / 64);\n"
                       "          float spb = pow(saturate(dot(Nb, H)), Kd.w - kq * 64) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
                       "          ") + acc + " += Kd.rgb * a * (Ld.w > 0 ? t0.rgb * ndl + sp : spb);\n"
                       // stage 3 (owner: "build stage 3"): every lamp lights characters and gives the bumps their relief, as
                       // kLampLight did for the one held lamp (it changed lamp as the player walked: crossfaded, still a swap)
                       "          [branch] if (Ld.w < 0) {\n"
                       "            float rq = kq * 0.1; float f1 = saturate(1 - d2 / (rq * rq)); f1 *= f1 * wv;\n"
                       "            " + acc + " += Kd.rgb * f1 * (chr > 0 ? t0.rgb * (saturate(dot(N, L) * 0.35 + 0.65) * LAMPCHR_K * (pplTex.z > -1.5))\n"
                       "                                                : res.rgb * ((saturate(dot(Nb, L)) - saturate(dot(N, L))) * LAMPRELIEF_K));\n"
                       "          }\n"
                       "          }\n"
                       "          }\n";
}
static const std::string kClLoop = [] {
    std::string s =
    "    // cl {\n"
    "    [branch] if (pplCl1.x > 0) {\n"
    "      float3 acl = 0; float adbg = 0;\n"
    "      float2 cn = P.xy * pplCl0.xy / max(P.z, 0.05);\n"
    "      float2 ct = clamp(floor((cn * float2(0.5, -0.5) + 0.5) * float2(32, 18)), 0, float2(31, 17));\n"
    "      float cz = clamp(floor(log(max(P.z, 0.05)) * pplCl0.z + pplCl0.w), 0, 15);\n"
    "      float4 hd = tex2Dlod(pplClT, float4(pplClUV(2048 + ct.x + 32 * (ct.y + 18 * cz)), 0, 0));\n"
    "      [loop] for (int lj = 0; lj < 64; lj += 4) {\n"
    "        if (lj >= hd.y) break;\n"
    "        float4 ids = tex2Dlod(pplClT, float4(pplClUV(11264 + (hd.x + lj) * 0.25), 0, 0));\n"
    "        [loop] for (int lu = 0; lu < 4; lu++) {\n"
    "          if (lj + lu >= hd.y) break;\n"
    "          float id = ids.x; ids = ids.yzwx;\n" + cl_body("acl") +
    "        }\n"
    "      }\n"
    "      add += acl;\n";
    // BLACK_PPL_CLDBG=1 (tests): every light in the texture as well, ignoring the lists - red where the two differ
    // (a light missing from this pixel's region), green: how much the lights add here
    if (cl_dbg() == 2) s += "      add = float3(saturate(adbg), saturate(dot(acl, 1) * 2), 0) * 2;\n";
    if (cl_dbg() == 1)
        s += "      float3 abf = 0;\n"
             "      [loop] for (int lb2 = 0; lb2 < 512; lb2++) {\n"
             "        if (lb2 >= pplCl1.z) break;\n"
             "        float id = lb2;\n" + cl_body("abf") +
             "      }\n"
             "      add = float3(saturate(length(acl - abf) * 40), saturate(dot(acl, 1) * 2), 0) * 2;\n";
    s += "    }\n"
         "    // } cl\n";
    return s;
}();

// The ps_3_0 epilogue (mode 2), and its LIGHTING ULTRA variant (mode 3: soft cube shadows, screen-space shadows)
static std::string build_sm3(bool ultra)
{
    std::string s = ppl_ps_epilogue_base();
    size_t at = s.find("    {\n      float4 lm = tex2D(pplMap");
    if (at == std::string::npos) return s;
    { // the lamp's light (kLampLight): in the world light's block, before its relief (on ULTRA after the shadows, u3 below)
        const char *k = "      float3 Up = normalize(I.tc7.xyz);";
        const size_t p = s.find(k);
        std::string t = kLampLight;
        const size_t q = t.find(" LAMP_SHADOW");
        t.replace(q, 12, !ultra ? "" : ppl_mask_on() ? " * lmv" : " * (kl > ks ? sv : 1)");
        { // the lamp it took over from, fading out (c45-c47; its hard-cube branch never runs: pplLmI2.z is 0)
            std::string t2 = t;
            static const char *const r2[3][2] = {{"pplLmI", "pplLmI2"}, {"pplLmC", "pplLmC2"}, {"pplLm.", "pplLm2."}};
            for (const auto &r : r2)
                for (size_t at = 0; (at = t2.find(r[0], at)) != std::string::npos; at += strlen(r[1])) t2.replace(at, strlen(r[0]), r[1]);
            t += "      // lamp2 {\n" + t2 + "      // } lamp2\n";
            if (ultra && ppl_clustered_text())
                t = // stage 3: the slot lights' lamp light (the 3 strongest - most often the lamp the held one was; the clustered
                    // loop gives every other lamp's): a lamp moving between a slot and the lists keeps its light
                    "      [branch] if (pplCl1.x > 0) {\n"
                    "        [unroll] for (int ls = 1; ls < 4; ls++) {\n"
                    "          float3 L1 = pplL[ls].xyz - P; float d1 = dot(L1, L1); float r1 = pplL[ls].w;\n"
                    "          [branch] if (r1 < 0 && d1 < r1 * r1) {\n"
                    "            float f1 = saturate(1 - d1 / (r1 * r1)); f1 *= f1 * pplTex.w * LSVIS(ls);\n"
                    "            L1 *= rsqrt(max(d1, 1e-6)); float n1 = dot(N, L1);\n"
                    "            res.rgb = saturate(res.rgb + f1 * pplC[ls].rgb * (chr > 0 ? t0.rgb * (saturate(n1 * 0.35 + 0.65) * LAMPCHR_K * (pplTex.z > -1.5))\n"
                    "                                                                   : res.rgb * ((saturate(dot(Nb, L1)) - saturate(n1)) * LAMPRELIEF_K)));\n"
                    "          }\n"
                    "        }\n"
                    "      }\n"
                    "      [branch] if (pplCl1.x <= 0) { // (the held lamp: only without the clustered pass - stage 3 lights with every lamp)\n" + t + "      }\n";
        }
        if (p != std::string::npos) s.insert(p, t);
        else logf("[ppl] shader model 3 light pass: the lamp's light has no place (check build_sm3)");
    }
    // world lights 4-32 (no shadow): a real loop that stops at the count in use, each light only where it reaches.
    // Microsoft's compiler reads a constant array at a loop index through a compare per element (no relative addressing
    // in its pixel shaders): one array of 37 lights (c137 up) took the m5 corridor to 45.7 ms a frame against 9.95 (32
    // temporaries, was 30); unrolled, Windows' D3D9 refused the shader (CreatePixelShader failed: those surfaces washed
    // out white). owner: "we can try to increase light limits to 36": lights 33-36 have their own array and loop
    // (kSm3Tail) - 4 compares a read there, the 29's loop as it was
    s.insert(at, ultra && ppl_clustered_text() ? kClLoop : const_loops()); // (HIGH: no sampler free - the constant places)
    // ULTRA: the slot lights' loop runs as a loop (was unrolled 4 times: the screen-space trace and the soft cube would be
    // compiled 4 times over); only these lights - the player's flash and the 3 strongest at the camera - get the
    // screen-space shadow (a trace for each of up to 32 lights cost ~20 ms a frame at 3840x2160 in the m5 corridor)
    if (ultra) {
        const char *ul = "    [unroll] for (int li = 0; li < 4; li++) {\n";
        const size_t pu = s.find(ul);
        if (pu != std::string::npos) s.replace(pu, strlen(ul), "    [loop] for (int li = 0; li < 4; li++) {\n");
    }
    // the lamps' wall test (v13z): the pixel in world space, its distance to each cube's light against the cube
    {
        const char *k = "    float3 add = 0; float shadowed = 0;\n";
        size_t a2 = s.find(k);
        if (a2 != std::string::npos && !ultra)
            s.insert(a2 + strlen(k), std::string(
                     "    float3 Pw = float3(dot(pplVW[0].xyz, P) + pplVW[0].w, dot(pplVW[1].xyz, P) + pplVW[1].w, dot(pplVW[2].xyz, P) + pplVW[2].w);\n"
                     "    float4 lsv[3] = {float4(1, 1, 1, 1), float4(1, 1, 1, 1), float4(1, 1, 1, 1)};\n"
                     "    float3 NwE = normalize(float3(dot(pplVW[0].xyz, N), dot(pplVW[1].xyz, N), dot(pplVW[2].xyz, N)));\n"
                     "    float ch7 = pplTex.z > -1.5 && chr > 0; float envk = 1;\n"
                     LSTAP(0, 0, x) LSTAP(1, 0, y) LSTAP(2, 0, z) LSTAP(3, 0, w) LSTAP(4, 1, x) LSTAP(5, 1, y) LSTAP(6, 1, z) LSTAP(7, 1, w)
                     LSTAP(8, 2, x)) + (ppl_sun_pass() ? "" : LSTAP(9, 2, y)) +
                     "    res.rgb *= envk;\n"
                     "    if (pplEnv.w > 0) res.rgb = lerp(res.rgb, float3(0, 0.3, 1), saturate((1 - envk) * 2) * 0.8);\n");
        if (a2 != std::string::npos && ultra) // ULTRA: soft taps for 9 lights (sampler 15 holds the depth); the per-pixel
            s.insert(a2 + strlen(k),          // pattern turn (interleaved gradient noise) and the world normal first
                     "    float3 Pw = float3(dot(pplVW[0].xyz, P) + pplVW[0].w, dot(pplVW[1].xyz, P) + pplVW[1].w, dot(pplVW[2].xyz, P) + pplVW[2].w);\n"
                     "    float jit = frac(52.9829189 * frac(dot(I.vpos, float2(0.06711056, 0.00583715))));\n"
                     "    float2 rc; sincos(jit * 6.2831853, rc.y, rc.x);\n"
                     "    float3 Nw = normalize(float3(dot(pplVW[0].xyz, N), dot(pplVW[1].xyz, N), dot(pplVW[2].xyz, N)));\n"
                     + std::string(ppl_mask_on() ? // (ppl_mask.cpp: the wall tests, level shadow and slot lights' rays, done at half size)
                                   "    float4 lsv[3]; float ssb, envk, slw; pplMaskLs(Pw, lsv[0], lsv[1], lsv[2], ssb, envk, slw);\n"
                                   : "    float ssmin = 1;\n"
                                     "    float4 lsv[3] = {float4(1, 1, 1, 1), float4(1, 1, 1, 1), float4(1, 1, 1, 1)};\n"
                                     "    float3 NwE = Nw; float ch7 = pplTex.z > -1.5 && chr > 0; float envk = 1;\n"
                                     LSTAPU(0, 0, x) LSTAPU(1, 0, y) LSTAPU(2, 0, z) LSTAPU(3, 0, w) LSTAPU(4, 1, x) LSTAPU(5, 1, y) LSTAPU(6, 1, z) LSTAPU(7, 1, w)
                                     LSTAPU(8, 2, x)) +
                     "    res.rgb *= envk;\n"
                     "    if (pplEnv.w > 0) res.rgb = lerp(res.rgb, float3(0, 0.3, 1), saturate((1 - envk) * 2) * 0.8);\n");
        if (!ultra && ppl_sun_pass()) { // MED / HIGH: the sun past the level, the props' and soldiers' shadow from it (as ULTRA's, below)
            const char *ur = "res.rgb * (1 + sk * 2 * (fb - ff))", *u3 = "      float fb = saturate(dot(Nb, Ls)), ff = saturate(dot(N, Ls));\n";
            const size_t pr = s.find(ur);
            if (pr != std::string::npos) s.replace(pr, strlen(ur), "res.rgb * (1 + sk0 * lerp(pplSS.y, 1, sm.a * sm.r) * 2 * (fb - ff))");
            const size_t p3 = s.find(u3);
            if (p3 != std::string::npos)
                s.insert(p3 + strlen(u3),
                         "      float4 sm = pplSmOn > 0 ? pplSmC : pplMaskUp(Pw);\n"
                         "      float sk0 = sk; sk *= max(sm.a, 0.001);\n"
                         "      float ks = pplSS2.z * saturate(sk0 * 1.25) * (chr > 0 ? 0.75 : saturate(ff * 3) * (ff > 0.02)) * (pplTex.z > -1.5 && sk > 0) * (1 - pplBkW);\n"
                         "      res.rgb *= 1 - saturate(ks * (1 - sm.r));\n"
                         "      if (pplSS2.y > 2.5 && pplSS2.y < 6.5) res.rgb = lerp(res.rgb, float3(0, 1, 1), saturate(ks * (1 - sm.r) * 1.6));\n" // BLACK_PPL_SSDBG=3, =5, =7: as ULTRA's
                         "      if (pplSS2.y > 4.5) res.rgb = pplSS2.y > 6.5 ? lerp(dot(res.rgb, 0.33), float3(1, 0, 1), pplBkW * 0.7) : sm.a;\n"
                         "      sk *= sm.r;\n");
            if (pr == std::string::npos || p3 == std::string::npos) logf("[ppl] MED / HIGH shader: the sun's place was not found - check build_sm3");
        }
        if (ultra) {
            // the slot lights: a screen-space shadow each (where they reach)
            const char *u1 = "      add += pplC[li].rgb * a * (pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh;\n";
            size_t p1 = s.find(u1);
            if (p1 != std::string::npos)
                s.replace(p1, strlen(u1), ppl_mask_on() ? "      add += pplC[li].rgb * a * (pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh * slw * (chr == 0 && pplL[li].w > 0 ? ssb : 1);\n" :
                          "      float ssv = 1;\n"
                          // (not glint-only lights, not on characters / foliage, not where the light adds little)
                          "      [branch] if (chr == 0 && pplL[li].w > 0 && a * dot(pplC[li].rgb, LUM) > 0.01) { ssv = pplSsVis(Pw, pplToW(pplL[li].xyz), jit); ssmin = min(ssmin, ssv); }\n"
                          "      add += pplC[li].rgb * a * (pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh * LSVIS(li) * ssv;\n");
            // the strongest light's cube: contact-hardening soft shadow (was 4 taps at a fixed 1.5 % of the distance)
            const char *u2 = "        float vis = (texCUBE(pplShadow, sd + t1 * o).r > ref) + (texCUBE(pplShadow, sd - t1 * o).r > ref)\n"
                             "                  + (texCUBE(pplShadow, sd + t2 * o).r > ref) + (texCUBE(pplShadow, sd - t2 * o).r > ref);\n"
                             "        sh = lerp(1, vis * 0.25, pplC[1].w);\n";
            size_t p2 = s.find(u2);
            if (p2 != std::string::npos)
                s.replace(p2, strlen(u2),
                          "        float cs = saturate(dot(Nw, -sn)); float slope = min(sqrt(1 - cs * cs) / max(cs, 0.25), 4);\n"
                          "        [branch] if (pplC[1].w > 0 && a > 0) sh = lerp(1, pplSoftCube(pplShadow, sd, sl, abs(pplL[1].w), ref, slope, pplSS.w, rc), pplC[1].w);\n");
            // owner: "we dont see shadows cast from props and human models on ultra": the screen-space shadows were traced for
            // the slot lights that light only - the player's flash, explosions, fires (the lamps and halos give glints, no
            // light: nothing of theirs to take away). The world light (the level's dominant light, from the characters'
            // shading: the sun outdoors) now casts too: the ray toward it through the depth; where a character or prop
            // blocks it, a share of the baked light is taken (pplSS2.z, BLACK_PPL_SUNSHADOW) and its relief / highlight off
            // v15e (owner: "can we apply it to the sun glint too ?" -> "Build both"): characters, props and guns take the
            // world light's shadow too (a soldier stepping into a wall's or a tree's shadow loses the sun's share of his
            // light): ppl_view_up_and_sun sends them the sun's strength on ULTRA (BLACK_PPL_SUNCHAR), not foliage (-2). On
            // them a fixed 0.75 instead of the facing term: their N is each triangle's (no vertex normal in the pixel
            // shader), and the facing cut the shadow into triangles with hard edges (first build, BLACK_PPL_SSDBG=3 on the
            // squadmate's legs); now its edges are the trace's. The side turned away from the sun takes it too (its ray runs
            // into the body: its own shadow). The sun's highlight and sheen stay off them (ppl_ps_epilogue_raw: x (1 - chr))
            if (ppl_mask_on()) { // the relief: half of it stays in the shade (a wall out of the sun lost its bumps and went flat)
                const char *ur = "res.rgb * (1 + sk * 2 * (fb - ff))";
                const size_t pr = s.find(ur);
                if (pr != std::string::npos) s.replace(pr, strlen(ur), "res.rgb * (1 + sk0 * lerp(pplSS.y, 1, sm.a * sm.r) * 2 * (fb - ff))");
            }
            const char *u3 = "      float fb = saturate(dot(Nb, Ls)), ff = saturate(dot(N, Ls));\n";
            size_t p3 = s.find(u3);
            if (p3 != std::string::npos)
                s.insert(p3 + strlen(u3), ppl_mask_on() ? std::string(kLampWeight0) +
                         "      float kl = saturate(1 - d0 / (pplLm.w * pplLm.w)); kl *= kl;\n"
                         "      kl = pplSS2.w * saturate(2 * kl * saturate(dot(N, L0) * rsqrt(max(d0, 1e-6)) * 4) * pplLmI.y * LSVIS(pplLmI.x))" + kLampWeight1 +
                         "      float4 sm = pplSmOn > 0 ? pplSmC : pplMaskUp(Pw);\n"
                         "      float sk0 = sk; sk *= max(sm.a, 0.001);\n" // (no sun here: no relief, no glint, no sun shadow of a person; > 0: the sheen is not the sun's)
                         "      float ks = pplSS2.z * saturate(sk0 * 1.25) * (chr > 0 ? 0.75 : saturate(ff * 3) * (ff > 0.02)) * (pplTex.z > -1.5 && sk > 0) * (1 - pplBkW);\n"
                         // BLACK_PPL_SSMASK (ppl_mask.cpp): the world light's shadow and all the tested lamps' at once - their
                         // shares of the baked light add up (two lamps blocked: both taken; was the one that took more here)
                         "      float sv = sm.r, tlm = sm.g * (abs(pplTex.z + 1) > 0.5);\n"
                         "      res.rgb *= 1 - saturate(ks * (1 - sv) + tlm);\n"
                         // BLACK_PPL_SSDBG=3: the world light's in cyan, the lamps' in orange; =4: the lamp's share (red), the lamps' shadow (blue)
                         "      if (pplSS2.y > 2.5 && pplSS2.y < 6.5) res.rgb = lerp(lerp(res.rgb, float3(0, 1, 1), saturate(ks * (1 - sv) * 1.6)), float3(1, 0.5, 0), saturate(tlm * 1.6));\n"
                         "      if (pplSS2.y > 3.5 && pplSS2.y < 6.5) res.rgb = pplSS2.y > 5.5 ? lerp(float3(1, 0, 0), res.rgb, slw) : pplSS2.y > 4.5 ? sm.a : float3(saturate(kl * 2), 0, saturate(tlm * 2));\n" // (=5: the sun map; =6: red where a wall stops gunfire / sparks / explosions)
                         "      if (pplSS2.y > 6.5) res.rgb = lerp(dot(res.rgb, 0.33), float3(1, 0, 1), pplBkW * 0.7);\n" // (=7: where the painted light is given to the maps)
                         + (sun_fit_hold() ? "      pplFit.yz = float2(sm.a * ff, chr <= 0 && pplFit.x >= 0);\n" : "")
                         + (no_bake() > 0.0f ? "      if (pplFit.x >= 0) res.rgb *= lerp(0.5, 1.2, sm.a * sv * saturate(ff * 1.5));\n" : "") +
                         "      sk *= sv;\n"
                         "      float lmv = saturate(1 - tlm / max(kl, 0.02));\n" // the lamp's own light (kLampLight): out where the lamps' shadows are
                         : std::string(kLampWeight0) +
                         "      float kl = saturate(1 - d0 / (pplLm.w * pplLm.w)); kl *= kl;\n"
                         "      kl = pplSS2.w * saturate(2 * kl * saturate(dot(N, L0) * rsqrt(max(d0, 1e-6)) * 4) * pplLmI.y * LSVIS(pplLmI.x))" + kLampWeight1 +
                         "      float ks = pplSS2.z * saturate(sk * 1.25) * (chr > 0 ? 0.75 : saturate(ff * 3) * (ff > 0.02)) * (pplTex.z > -1.5 && sk > 0);\n"
                         "      float sv = 1;\n"
                         "      [branch] if (max(kl, ks) > 0.01) {\n"
                         // v15f ("hard shadows"): the lamp's trace gives in or out, no penumbra (BLACK_PPL_LAMPHARD: the
                         // visibility under which a pixel is in its shadow, 0.7 = one firm hit; 0: soft as before)
                         "        " + kShadowTrace + lamp_hard() + " ssmin = min(ssmin, sv);\n"
                         "      }\n"
                         "      res.rgb *= 1 - max(kl, ks) * (1 - sv);\n"
                         // BLACK_PPL_SSDBG=3: the world light's in cyan, the lamp's in orange; =4: the lamp's share (red), the shadow (blue)
                         "      if (pplSS2.y > 2.5) res.rgb = lerp(res.rgb, kl > ks ? float3(1, 0.5, 0) : float3(0, 1, 1), (1 - sv) * 0.8);\n"
                         "      if (pplSS2.y > 3.5) res.rgb = float3(saturate(kl * 2), 0, 1 - sv);\n"
                         "      sk *= kl > ks ? 1 : sv;\n");
            static int miss;
            if ((p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos) && miss++ < 1)
                logf("[ppl] ULTRA shader: a piece was not found (slots %d, cube %d, world light %d) - check build_sm3", p1 != std::string::npos,
                     p2 != std::string::npos, p3 != std::string::npos);
        }
        const char *b = "(pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh;";
        size_t a3 = s.find(b);
        if (a3 != std::string::npos) s.replace(a3, strlen(b), "(pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh * LSVIS(li);");
        if (ultra && ppl_clustered_text()) { // stage 2: the lamps' wall tests read before the clustered loop - lsv is not kept live
            // through it (with the atlas test in the loop the pass ran out of registers, X4505)
            const size_t c0 = s.find("    // cl {\n");
            if (c0 != std::string::npos) {
                static const char *const rl[2][2] = {{"LSVIS(pplLmI.x)", "lmvis"}, {"LSVIS(pplLmI2.x)", "lmvis2"}};
                for (const auto &r : rl)
                    for (size_t q = c0; (q = s.find(r[0], q)) != std::string::npos;) s.replace(q, strlen(r[0]), r[1]);
                s.insert(c0, "    float lmvis = LSVIS(pplLmI.x), lmvis2 = LSVIS(pplLmI2.x);\n");
            }
        }
        const char *m = "LSVIS(";
        for (size_t a4; (a4 = s.find(m)) != std::string::npos;) { // LSVIS(x) -> the cube that is for light x, or 1
            size_t e = s.find(')', a4);
            std::string x = s.substr(a4 + 6, e - a4 - 6);
            // the ids are unique: 1 - the miss of the one cube that is for light x (0 for none)
            std::string r = "(1 - dot((float4)(" + x + " == pplLsI[0]), 1 - lsv[0]) - dot((float4)(" + x + " == pplLsI[1]), 1 - lsv[1]) - dot((float4)(" + x +
                            " == pplLsI[2]), 1 - lsv[2]))";
            s.replace(a4, e - a4 + 1, r);
        }
    }
    {
        const char *k = "    res.rgb = saturate(res.rgb + add * pplTex.w);\n";
        size_t a5 = s.find(k);
        if (a5 != std::string::npos && !(ultra && ppl_clustered_text())) // (BLACK_PPL_LAMPWALLS=2; not with stage 2: it kept lsv live)
            s.insert(a5 + strlen(k),
                     "    if (pplLsDbg.x > 0) {\n"
                     "      float4 dl[3] = {float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0)};\n"
                     "      [unroll] for (int q = 0; q < 10; q++) dl[q / 4][q % 4] = pplLsI[q / 4][q % 4] >= 0 && length(Pw - pplLsP[q].xyz) < pplLsP[q].w;\n"
                     "      res.rgb = lerp(res.rgb, float3(1, 0, 0), 0.6 * saturate(dot(dl[0], 1 - lsv[0]) + dot(dl[1], 1 - lsv[1]) + dot(dl[2], 1 - lsv[2])));\n"
                     "      res.g = saturate(res.g + 0.25 * saturate(dot(dl[0], lsv[0]) + dot(dl[1], lsv[1]) + dot(dl[2], lsv[2])));\n"
                     "    }\n");
        if (a5 != std::string::npos && ultra && ppl_mask_on()) // the same from the shadow mask (magenta: the world light's, slot
            s.insert(a5 + strlen(k),                            // lights' and the lamps' together)
                     "    if (pplSS2.y > 0 && pplSS2.y < 2.5) {\n"
                     "      float4 S = float4(Pw, 1); float w = dot(pplPV[2], S); float4 m = pplMaskUp(Pw);\n"
                     "      float e = pplSS.x > 0 ? abs(m.a - w) / max(w, 0.1) * 20 : 1;\n"
                     "      res.rgb = pplSS2.y < 1.5 ? float3(saturate(e), saturate(1 - e) * 0.35, 0) : lerp(res.rgb, float3(1, 0, 1), saturate(1 - m.r + m.g) * 0.8);\n"
                     "    }\n");
        else if (a5 != std::string::npos && ultra) // BLACK_PPL_SSDBG=1: the reprojection (dark green: the depth agrees; red: 5 % or more
            s.insert(a5 + strlen(k),           // off, or no depth); =2: the screen-space shadow (magenta)
                     "    if (pplSS2.y > 0) {\n"
                     "      float4 S = float4(Pw, 1); float w = dot(pplPV[2], S);\n"
                     "      float2 uv = float2(dot(pplPV[0], S), dot(pplPV[1], S)) / max(w, 0.01) * float2(0.5, -0.5) + 0.5;\n"
                     "      float e = pplSS.x > 0 ? abs(tex2Dlod(pplDepth, float4(uv, 0, 0)).r - w) / max(w, 0.1) * 20 : 1;\n"
                     "      res.rgb = pplSS2.y < 1.5 ? float3(saturate(e), saturate(1 - e) * 0.35, 0) : lerp(res.rgb, float3(1, 0, 1), (1 - ssmin) * 0.8);\n"
                     "    }\n");
    }
    s += "  if (pplFog.x > 0) res.rgb = lerp(fogColor.rgb, res.rgb, saturate(I.tc7.x));\n"; // the fog factor (TEXCOORD7.x)
    if (ultra && sun_fit_hold()) s += "  res.rgb = pplFit;\n";
    auto swap = [&](const char *a, const char *b) { // every occurrence (the sheen uses the up vector too)
        for (size_t at = 0; (at = s.find(a, at)) != std::string::npos; at += strlen(b)) s.replace(at, strlen(a), b);
    };
    swap("normalize(I.tc7.xyz)", "normalize(pplUpS.xyz)");
    swap("1.0 /*sun on*/", "pplUpS.w"); // the sun's highlight: LIGHTING HIGH only
    swap("float3 Ls = float3(I.tc4.w, I.tc5.w, I.tc6.w); float sk = I.tc7.w;", "float3 Ls = pplSunS.xyz; float sk = pplSunS.w;");
    glint_tokens(s);
    return s;
}

// The ps_3_0 light pass for a compiler that builds no loop it cannot unroll and has no texCUBElod: Wine's (vkd3d-shader
// 1.18, Proton; pshader.cpp takes this when the plain compile fails). Every loop unrolled and every branch flattened,
// the full pass came to ~9000 instructions at ULTRA (~4500 HIGH), and DXVK builds a pipeline per shader and render-state
// set on the render thread: owner (Linux host, ULTRA): "lots of stuttering on the host side on Linux, even freezing for
// 2 s on some intense scenes" - 1.3-3.8 s stalls after a teleport into a new area (reproduced on Windows with vkd3d +
// DXVK: a 6.3 s freeze, then 1.7 s stalls). So this form draws kFlatExtra world lights past the 4 slots (ppl_max_slots
// picks that many: the strongest; the 29 were ~3700 instructions) and no screen-space shadows (~2750); the soft cube
// shadows stay.
int ppl_flat_extra()
{
    static const int n = getenv("BLACK_PPL_FLAT_LIGHTS") ? std::max(0, std::min(atoi(getenv("BLACK_PPL_FLAT_LIGHTS")), 29)) : kFlatExtra; // (one loop: the 29's)
    return n;
}

std::string ppl_sm3_flat(const std::string &lit)
{
    std::string s = lit;
    static int miss;
    auto rep = [&](const char *a, const char *b, bool must) {
        const size_t p = s.find(a);
        if (p != std::string::npos) s.replace(p, strlen(a), b);
        else if (must && miss++ < 3) logf("[ppl] unrolled light pass: a piece was not found (%.40s) - check ppl_sm3_flat", a);
    };
    { // the clustered pass (ppl_clustered): the unrolled form has the constant places
        const size_t a = s.find("    // cl {\n"), e = a == std::string::npos ? a : s.find("    // } cl\n", a);
        if (e != std::string::npos) {
            std::string c = const_loops();
            for (size_t q = 0; (q = c.find("LSVIS(", q)) != std::string::npos;) { // (LSVIS spelled out, as in the shader by now)
                const size_t r = c.find(')', q);
                const std::string x = c.substr(q + 6, r - q - 6);
                const std::string v = "(1 - dot((float4)(" + x + " == pplLsI[0]), 1 - lsv[0]) - dot((float4)(" + x + " == pplLsI[1]), 1 - lsv[1]) - dot((float4)(" + x +
                                      " == pplLsI[2]), 1 - lsv[2]))";
                c.replace(q, r - q + 1, v);
                q += v.size();
            }
            glint_tokens(c);
            s.replace(a, e + strlen("    // } cl\n") - a, c);
        }
    }
    char n[64];
    snprintf(n, sizeof n, "[loop] for (int lk = 0; lk < %d; lk++) {\n", ppl_flat_extra());
    rep("[loop] for (int lk = 0; lk < 29; lk++) {\n", n, true);
    for (const char *h : {"    [loop] for (int lq = 0; lq < 4; lq++) {\n", "    [loop] for (int lr = 0; lr < 8; lr++) {\n", "    [loop] for (int la = 0; la < 8; la++) {\n",
                           "    [loop] for (int lb = 0; lb < 8; lb++) {\n", "    [loop] for (int lc = 0; lc < 4; lc++) {\n"}) {
        // lights 33-64 (kSm3Tail / kSm3Tail2, their LSVIS spelled out by now): never picked here
        const char *t = "      }\n    }\n";
        const size_t a = s.find(h), e = a == std::string::npos ? a : s.find(t, a);
        if (e != std::string::npos) s.erase(a, e + strlen(t) - a);
        else if (miss++ < 3) logf("[ppl] unrolled light pass: lights past 32 were not found - check ppl_sm3_flat");
    }
    // and their declarations (33-64 up to c219): Wine's compiler puts its literals after the highest declared constant,
    // which went past c223 (DXVK: "Invalid PS float constant index 243", CreatePixelShader failed)
    for (const char *dcl : {"float4 pplL6[8] : register(c188);", "float4 pplC6[8] : register(c196);", "float4 pplL7[8] : register(c204);",
                            "float4 pplC7[8] : register(c212);", "float4 pplL8[4] : register(c32);", "float4 pplC8[4] : register(c36);",
                            "float4 pplL4[4] : register(c137);", "float4 pplC4[4] : register(c141);", "float4 pplL5[8] : register(c145);",
                            "float4 pplC5[8] : register(c153);", // (-276: 24 places more for literals - ULTRA was at c220)
                            "float4 pplN2 : register(c161);"}) {
        const size_t a = s.find(dcl);
        if (a != std::string::npos) s.erase(a, strlen(dcl));
    }
    { // no second lamp (kLampLight2): with it and the shadow mask's reads the unrolled form ran Wine + DXVK at 35 % speed
        const size_t a = s.find("      // lamp2 {\n"), e = a == std::string::npos ? a : s.find("      // } lamp2\n", a);
        if (e != std::string::npos) s.erase(a, e + strlen("      // } lamp2\n") - a);
    }
    rep("ssv = pplSsVis(Pw, pplToW(pplL[li].xyz), jit);", "ssv = 1;", s.find("pplDepth") != std::string::npos); // ULTRA only
    if (s.find("pplDepth") != std::string::npos) { // (the world light's and the lamp's too: no trace, no lamp weight)
        rep(kShadowTrace, "sv = 1;", true);
        const size_t a = s.find(kLampWeight0), e = a == std::string::npos ? a : s.find(kLampWeight1, a);
        if (e != std::string::npos) s.replace(a, e + strlen(kLampWeight1) - a, "      float kl = 0;\n");
        else if (miss++ < 3) logf("[ppl] unrolled light pass: the lamp's shadow weight was not found - check ppl_sm3_flat");
    }
    return "#define loop unroll\n"
           "#define texCUBElod(s, c) texCUBEgrad(s, (c).xyz, float3(0, 0, 0), float3(0, 0, 0))\n" + s;
}

const char *ppl_ps_epilogue(int mode)
{
    if (mode == 3) {
        static const std::string u = build_sm3(true);
        return u.c_str();
    }
    if (mode == 2) { // ps_3_0: 9 more lights, then the fog (vertex fog factor: 1 = clear)
        static const std::string sm3 = build_sm3(false);
        return sm3.c_str();
    }
    if (mode != 1) return ppl_ps_epilogue_base();
    // not ppl_ps_epilogue(false) inside: re-entering this static's initialisation hung the game ("the game froze")
    static const std::string with2 = [] {
        std::string s = ppl_ps_epilogue_base();
        size_t at = s.find("    {\n      float4 lm = tex2D(pplMap");
        if (at == std::string::npos) return s;
        s.insert(at, "    [unroll] for (int lj = 0; lj < 2; lj++) {\n" // world lights 4-5: no shadow
                     "      float3 L = pplL2[lj].xyz - P; float d2 = dot(L, L); float a = saturate(1 - d2 / (pplL2[lj].w * pplL2[lj].w)); a *= a;\n"
                     "      L *= rsqrt(max(d2, 1e-6));\n"
                     "      float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
                     "      float sp = pow(saturate(dot(Nb, normalize(L + V))), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n      float spb = pow(saturate(dot(Nb, normalize(L + V))), GLINT_EXP) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
                     "      add += pplC2[lj].rgb * a * (pplL2[lj].w > 0 ? t0.rgb * ndl + sp : spb);\n"
                     "    }\n");
        glint_tokens(s);
        return s;
    }();
    return with2.c_str();
}

// LIGHTING LOW's light pass: without what LOW never shows (the lamp map, the world light and sheen, reflect-only lights),
// and with 2 lights instead of 6 when no more are there - ps_2_a runs all of it on every pixel. The picture is the same.
std::string ppl_low_epilogue(int lights, bool extra)
{
    std::string s = lights > 2 && extra ? ppl_ps_epilogue(1) : ppl_ps_epilogue(0);
    const std::string full = s;
    auto cut = [&](const char *from, const char *end) {
        const size_t a = s.find(from), b = a == std::string::npos ? a : s.find(end, a);
        if (b == std::string::npos) return false;
        s.erase(a, b + strlen(end) - a);
        return true;
    };
    bool ok = cut("    {\n      float4 lm = tex2D(pplMap", "* up * t0.rgb;\n    }\n") && cut("    {\n      float3 Ls = float3(", "upw * bake);\n    }\n");
    while (cut("      float spb = ", ";\n")) {}
    for (size_t a; (a = s.find(" : spb)")) != std::string::npos;) s.replace(a, 7, " : 0)");
    if (lights <= 2) {
        const size_t a = s.find("li < 4");
        if (a != std::string::npos) s.replace(a, 6, "li < 2");
        else ok = false;
    }
    if (ok) return s;
    static int miss;
    if (miss++ < 1) logf("[ppl] LOW shader: a piece was not found - the full light pass instead (check ppl_low_epilogue)");
    return full;
}

static const char *ppl_ps_epilogue_raw();
// The tuning values go into the shader text once (BLACK_PPL_SHEEN / BLACK_PPL_SUNSPEC: test without a rebuild)
static const char *ppl_ps_epilogue_base()
{
    static const std::string s = [] {
        std::string t = ppl_ps_epilogue_raw();
        char v[32];
        auto put = [&](const char *key, float val) {
            snprintf(v, sizeof v, "%.3f", val);
            for (size_t at; (at = t.find(key)) != std::string::npos;) t.replace(at, strlen(key), v);
        };
        put("SHEEN_K", env_f("BLACK_PPL_SHEEN", 0.5f));
        put("SUNSPEC_K", env_f("BLACK_PPL_SUNSPEC", 1.0f));
        put("SUNTILT_K", env_f("BLACK_PPL_SUNTILT", 2.5f)); // the bumps' share of the sun highlight's normal (v14h)
        put("SUNEXP_K", env_f("BLACK_PPL_SUNEXP", 12.0f));  // its sharpness (was 32 + a quarter of 6)
        for (size_t at; (at = t.find("SUN_ON")) != std::string::npos;) t.replace(at, 6, "1.0 /*sun on*/"); // shader model 3: pplUpS.w
        glint_tokens(t);
        return t;
    }();
    return s.c_str();
}
static const char *ppl_ps_epilogue_raw()
{
    return "  {\n"
           "    float3 P = I.tc4.xyz;\n"
           "    float2 uv = I.tc0.xy / (I.tc0.w == 0 ? 1 : I.tc0.w);\n"
           "    const float3 LUM = float3(0.299, 0.587, 0.114);\n"
           "    float hl = dot(tex2D(s2d0, uv - float2(pplTex.x, 0)).rgb, LUM), hr = dot(tex2D(s2d0, uv + float2(pplTex.x, 0)).rgb, LUM);\n"
           "    float hd = dot(tex2D(s2d0, uv - float2(0, pplTex.y)).rgb, LUM), hu = dot(tex2D(s2d0, uv + float2(0, pplTex.y)).rgb, LUM);\n"
           "    float2 dh = float2(hr - hl, hu - hd) / (2 * pplTex.xy) * max(pplTex.z, 0);\n"
           "    float chr = pplTex.z < 0;\n" // a character (or prop / gun): soft light, no facets
           "    float3 dp1 = ddx(P), dp2 = ddy(P);\n"
           "    float2 duv1 = ddx(uv), duv2 = ddy(uv);\n"
           "    float3 N = normalize(cross(dp1, dp2));\n"
           "    float3 V = -P;\n" // the eye is the view-space origin
           "    N = dot(N, V) < 0 ? -N : N;\n"
           "    float3 R1 = cross(dp2, N), R2 = cross(N, dp1);\n"
           "    float det = dot(dp1, R1);\n"
           "    float dBs = dot(dh, duv1), dBt = dot(dh, duv2);\n"
           "    float3 grad = sign(det) * (dBs * R1 + dBt * R2);\n"
           "    float3 Nb = normalize(abs(det) * N - grad);\n"
           "    V = normalize(V);\n"
           "    float gloss = dot(t0.rgb, LUM);\n"
           "    float3 add = 0; float shadowed = 0;\n"
           "    [unroll] for (int li = 0; li < 4; li++) {\n"
           "      float3 L = pplL[li].xyz - P; float d2 = dot(L, L); float a = saturate(1 - d2 / (pplL[li].w * pplL[li].w)); a *= a;\n"
           "      L *= rsqrt(max(d2, 1e-6));\n"
           "      float ndl = chr > 0 ? saturate(dot(N, L) * 0.35 + 0.65) : saturate(dot(Nb, L)) * saturate(dot(N, L) * 8);\n"
           "      float sp = pow(saturate(dot(Nb, normalize(L + V))), 24) * 0.5 * gloss * (ndl > 0) * (1 - chr);\n      float spb = pow(saturate(dot(Nb, normalize(L + V))), GLINT_EXP) * 0.5 * gloss * (ndl > 0) * (1 - chr) * GLINT_K;\n"
           "      float sh = 1;\n"
           "      if (li == 1) {\n"  // the shadow cube: 4 taps around the light -> pixel direction
           "        float3 sd = I.tc5.xyz; float sl = length(sd); float3 sn = sd / max(sl, 1e-4);\n"  // world axes
           "        float3 t1 = normalize(cross(sn, abs(sn.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0))); float3 t2 = cross(sn, t1);\n"
           "        float o = 0.015 * sl, ref = (sl - 0.08 - 0.02 * sl) / abs(pplL[1].w);\n"
           "        float vis = (texCUBE(pplShadow, sd + t1 * o).r > ref) + (texCUBE(pplShadow, sd - t1 * o).r > ref)\n"
           "                  + (texCUBE(pplShadow, sd + t2 * o).r > ref) + (texCUBE(pplShadow, sd - t2 * o).r > ref);\n"
           "        sh = lerp(1, vis * 0.25, pplC[1].w);\n"
           "        shadowed = (1 - sh) * (a > 0) * (ndl > 0);\n"
           "      }\n"
           "      add += pplC[li].rgb * a * (pplL[li].w > 0 ? t0.rgb * ndl + sp : spb) * sh;\n"
           "    }\n"
           // the lamp map: every lamp and fire, far ones too; flat (the lights hang above: floors full, walls 40 %)
           "    {\n"
           "      float4 lm = tex2D(pplMap, I.tc6.xy);\n"
           "      float dh = abs(I.tc6.z - lm.a) * 128;\n"
           "      float hat = saturate(1 - max(dh - 3, 0) / 6);\n"
           "      float up = 0.4 + 0.6 * saturate(dot(Nb, normalize(I.tc7.xyz)));\n"
           "      add += lm.rgb * 4 * hat * up * t0.rgb;\n"
           "    }\n"
           "    res.rgb = saturate(res.rgb + add * pplTex.w);\n"
           // the world light (v12g): relief (bumped minus flat Lambert) and a highlight, scaled by the baked light
           "    {\n"
           "      float3 Ls = float3(I.tc4.w, I.tc5.w, I.tc6.w); float sk = I.tc7.w;\n"
           "      float fb = saturate(dot(Nb, Ls)), ff = saturate(dot(N, Ls));\n"
           // owner: "i just need the surface to shine more": the sun glint, a sharp lobe plus a broad one, stronger.
           // Then (v14h) "the suns highlight show each facet edge with glint over, it glossy and show the terrain low
           // poly": level geometry has no vertex normals, N is each triangle's flat normal, so a highlight from it lit
           // whole triangles and stopped at their edges. Its normal is now the world's up plus only the bump's slope (the
           // bumped normal's tilt off the triangle): the same on every triangle, so no edges; the texture's bumps still
           // catch the sun, most where the ground mirrors it. The broad lobe is gone and the peak is lower (less gloss).
           // v14j (owner, a shot-up farmhouse wall in mission 1: "we can see triangle with different light glint volume
           // flickering"): v14h kept the own normal only within 3 degrees of plumb or level, so a damaged wall's pieces,
           // a few degrees off, flipped one by one to the ground's normal - each triangle its own highlight, changing as
           // the sun estimate moved. Now no cut-off: steep surfaces (walls) take their horizontal facing plus the bumps
           // (a plumb wall: its own bumped normal as before; a piece leaning in or out: the same), ground-like ones the
           // up (down under ceilings) plus the bumps (a level floor: its own bumped normal as before; slopes: the bumps
           // x BLACK_PPL_SUNTILT). Between 37 and 66 degrees of slope the two highlights (not the two normals: a blended
           // normal is the face's own tilt again, and rock faces facing the sun lit up whole) are mixed smoothly.
           "      float3 Up = normalize(I.tc7.xyz); float nu = dot(N, Up), ua = abs(nu);\n"
           "      float3 tilt = Nb / max(dot(Nb, N), 0.2) - N;\n"
           "      float3 Nh = N - Up * nu; Nh *= rsqrt(max(dot(Nh, Nh), 1e-6));\n"
           "      float3 Nw = normalize(Nh + tilt);\n"
           "      float3 Ng = normalize(Up * (nu < 0 ? -1 : 1) + tilt * lerp(1, SUNTILT_K, saturate(sqrt(saturate(1 - ua * ua)) * 6)));\n"
           "      float3 Hs = normalize(Ls + V);\n"
           "      float sh = lerp(pow(saturate(dot(Nw, Hs)), SUNEXP_K), pow(saturate(dot(Ng, Hs)), SUNEXP_K), smoothstep(0.4, 0.8, ua));\n"
           // owner (mission 6): "there is this glint that appears on the surface" - an upright ray on the hill in front of the sun:
           // the ground's normal above is the world's up, so a slope turned away from the sun mirrored it as level ground does.
           // The triangle's own normal now says whether the light can reach it: whole when it faces it, none 5 degrees past edge-on
           "      sh *= saturate(1 + dot(N, Ls) * 12);\n"
           "      float ssp = sh * gloss * SUNSPEC_K * 1.2 * SUN_ON * (1 - chr);\n"
           "      float lum = dot(res.rgb, LUM);\n"
           "      res.rgb = saturate(res.rgb * (1 + sk * 2 * (fb - ff)) + sk * ssp * (0.25 + lum) * float3(1, 0.96, 0.88));\n"
           // the sheen of the baked light: the light at this pixel is about the final colour over the texture's own
           // brightness; reflected with Fresnel (more at grazing angles), more where the reflection looks up toward the
           // lamps and the sky the level was lit by. Level surfaces on MED only (sk: 0 on LOW; characters: not here (1 - chr), sk
           // on them on ULTRA for the sun's shadow, v15e).
           "      float tl = dot(t0.rgb, LUM);\n"
           "      float3 bake = min(res.rgb / max(tl, 0.1), 1.5);\n"
           "      float fr = 0.04 + 0.96 * pow(1 - saturate(dot(Nb, V)), 5);\n"
           "      float3 R = reflect(-V, Nb);\n"
           "      float upw = 0.35 + 0.65 * saturate(dot(R, normalize(I.tc7.xyz)));\n"
           "      res.rgb = saturate(res.rgb + (sk > 0) * (1 - chr) * SHEEN_K * gloss * fr * upw * bake);\n"
           "    }\n"
           // BLACK_PPL_DEBUG=1: lit surfaces tinted magenta (c28.w > 0); =2: only what the shadow cube darkens (c28.w < 0)
           "    res.rgb = lerp(res.rgb, float3(1, 0, 1), pplC[0].w > 0 ? pplC[0].w : -pplC[0].w * 2 * shadowed);\n"
           "  }\n";
}

// body blood (blood.cpp): the camera this file keeps (capture_projection: lit draws, or ppl_capture_camera with LIGHTING off)
bool ppl_world_to_view(const float X[3], float v[3]) { return world_to_view(X, v); }
bool ppl_camera_eye(float eye[3])
{
    if (!g_vp_ok) return false;
    memcpy(eye, g_vp_eye, 12);
    return true;
}
bool ppl_inv_proj(float *inv_p00, float *inv_p11)
{
    if (!(g_inv_p00 > 0.0f) || !(g_inv_p11 > 0.0f)) return false;
    *inv_p00 = g_inv_p00, *inv_p11 = g_inv_p11;
    return true;
}

} // namespace xd3d
