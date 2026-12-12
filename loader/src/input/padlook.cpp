// MODERN AIM (black.ini modern_aim, the CO-OP options): the pad's look stick turns the view the way current console
// shooters do, instead of through the game's own stick path. Off = the original game.
//
// The game's path (FUN_001ec450 -> FUN_001bd3f0, see input/mouselook.cpp): each look channel is cut below 0.1 on its
// own (a square dead zone with a jump at its edge), a turn speed ramp builds up while the stick is held (+0xC0 / +0xC4
// into +0xD0 / +0xD4, added to the deflection), the power curve +0xC8, then smoothing +0xCC (lag), x0.7 while aiming
// ([[ctrl+0x8C]+0x29C]+0x105), the scope's zoom factor, frame time.
//
// MODERN AIM, at each pad poll:
//   - the look stick's axes are found through the game's live binding table (turn left / right = actions 5 / 6, look
//     up / down = 7 / 8; channels 4-11 are the stick halves), so the game's controller presets still apply; the
//     vertical sign is the game's: (down - up), negated with the invert flag ctrl+0x101 (FUN_001ec450);
//   - radial dead zone pad_deadzone, the rest rescaled to 0..1 (no jump), response curve pad_curve (2 = "standard");
//   - the speed at once, no ramp, the same for yaw and pitch: at full deflection LOW 104, MED 130, HIGH 160 deg/s
//     x pad_sens, yaw x pad_yaw (1), x the frame time (owner 20261212: yaw 200, then 160 deg/s with pitch at 0.65 of
//     it - turning was faster than aiming up and down; both at 104 then made MED and HIGH too slow);
//   - the level also slows the fine aim: the curved deflection c is scaled by share + (1 - share) * c (LOW 0.6, MED
//     0.8, HIGH 1.0), so a small push turns at 60 / 80 / 100 % of the level's full speed and a full push at all of it;
//   - turn boost: the stick held at the horizontal edge (|yaw input| >= 0.9) for pad_boost_delay s ramps the yaw
//     speed up to x pad_boost over pad_boost_ramp s; it resets when the stick leaves the edge or turns the other way;
//   - x pad_ads while aiming (the game's own aim check); the view update multiplies by the scope's zoom factor, as
//     for the mouse.
// The angles are added to the mouse angle of this frame (mouselook_add_frame) and the look axes are zeroed, so the
// game's ramp and smoothing see a centred stick and reset. The weapon sway follows these angles like the mouse's
// (ml_sway). Purely local input: co-op sync is unchanged.
// If the binding table puts a look action on a button, or a look axis is shared with another action, the game's own
// path stays (logged once).
#include "input/padlook.h"

#include "common.h"
#include "input/bindings.h"
#include "input/mouselook.h"
#include "settings.h"
#include "xbe.h"

#include <algorithm>
#include <cmath>

namespace {

float g_edge_time;   // seconds the stick has been at the horizontal edge
int g_edge_dir;      // which way (+1 left, -1 right)
int g_was_level;     // the level last logged
int g_fallback = -1; // the reason the game's path stays (logged when it changes)

// channels 4-11: {axis (0 lx, 1 ly, 2 rx, 3 ry), the sign that pushes it} (as bindings.cpp press_channel)
const float kLevelSpeed[4] = {0.0f, 0.6f, 0.8f, 1.0f}; // OFF, LOW, MED, HIGH
const float kLevelFull[4] = {0.0f, 104.0f, 130.0f, 160.0f}; // deg/s at full deflection
const char *const kLevelName[4] = {"OFF", "LOW", "MED", "HIGH"};

int level() { return g_cfg.modern_aim < 0 ? 0 : g_cfg.modern_aim > 3 ? 3 : g_cfg.modern_aim; }

const int8_t kAxis[8][2] = {{1, 1}, {1, -1}, {0, -1}, {0, 1}, {3, 1}, {3, -1}, {2, -1}, {2, 1}};

// The axis of a pair of opposite actions and the sign of (first - second) on it; -1 if they are not one full axis.
int look_axis(const int32_t *t, int pos, int neg, float *sign)
{
    int a = t[pos], b = t[neg];
    if (a < 4 || a > 11 || b < 4 || b > 11) return -1;
    if (kAxis[a - 4][0] != kAxis[b - 4][0] || kAxis[a - 4][1] == kAxis[b - 4][1]) return -1;
    *sign = kAxis[a - 4][1];
    return kAxis[a - 4][0];
}

float game_dt()
{
    uint32_t clock = *(const uint32_t *)(uintptr_t)xbe_va(0x002D45D4);
    float dt = clock ? *(const float *)(uintptr_t)(clock + 0x1C) : 0.0f;
    return dt > 0.0f && dt < 0.2f ? dt : 0.0f;
}

bool aiming(const uint8_t *ctrl)
{
    uint32_t p = *(const uint32_t *)(ctrl + 0x8C);
    uint32_t q = p ? *(const uint32_t *)(uintptr_t)(p + 0x29C) : 0;
    return q && *(const uint8_t *)(uintptr_t)(q + 0x105) != 0;
}

void reset()
{
    g_edge_time = 0.0f;
    g_edge_dir = 0;
}

} // namespace

void padlook_set(int level)
{
    g_cfg.modern_aim = level < 0 ? 0 : level > 3 ? 3 : level;
    settings_save();
}

const char *padlook_name() { return kLevelName[level()]; }

void padlook_poll(int16_t &lx, int16_t &ly, int16_t &rx, int16_t &ry, bool look)
{
    if (level() != g_was_level) {
        g_was_level = level();
        if (g_was_level) logf("[input] MODERN AIM %s: the look stick turns the view directly (full push %.0f deg/s, fine aim x%.1f)", kLevelName[g_was_level], kLevelFull[g_was_level], kLevelSpeed[g_was_level]);
        else logf("[input] MODERN AIM OFF: the game's own stick aim");
        g_fallback = -1;
        reset();
    }
    uint8_t *ctrl = mouselook_ctrl();
    const int32_t *t = bindings::binding_table();
    if (!level() || !t || !ctrl || !bindings::in_play()) { // menus keep the stick (they read it)
        reset();
        return;
    }
    float hs, vs;
    int ha = look_axis(t, 5, 6, &hs), va = look_axis(t, 8, 7, &vs); // + = left; + = down
    int why = ha < 0 || va < 0 || ha == va ? 1 : 0;
    for (int a = 1; !why && a <= 4; a++) // a move action on a look axis: zeroing it would stop the move
        if (t[a] >= 4 && t[a] <= 11 && (kAxis[t[a] - 4][0] == ha || kAxis[t[a] - 4][0] == va)) why = 2;
    if (why != g_fallback) {
        g_fallback = why;
        if (why) logf("[input] MODERN AIM: the controller layout's look actions are not two whole stick axes (%d) - the game's stick aim stays", why);
        else logf("[input] MODERN AIM: look stick axes %d / %d", ha, va);
    }
    if (why) return;

    int16_t *axes[4] = {&lx, &ly, &rx, &ry};
    float h = hs * *axes[ha] / 32767.0f, v = vs * *axes[va] / 32767.0f;
    if (ctrl[0x101]) v = -v; // the game's invert setting, as FUN_001ec450 applies it
    *axes[ha] = 0;
    *axes[va] = 0;

    float dz = std::clamp(g_cfg.pad_deadzone, 0.0f, 0.5f);
    float mag = sqrtf(h * h + v * v);
    float lvl = 1.0f; // the level's share of the speed at this deflection (1 at full)
    if (mag <= dz) {
        h = v = 0.0f;
    } else {
        float n = std::min((mag - dz) / (1.0f - dz), 1.0f);
        float c = powf(n, std::clamp(g_cfg.pad_curve, 0.5f, 4.0f));
        h = h / mag * c;
        v = v / mag * c;
        float share = kLevelSpeed[level()];
        lvl = share + (1.0f - share) * c;
    }

    float dt = game_dt();
    int dir = h >= 0.9f ? 1 : h <= -0.9f ? -1 : 0;
    if (dir && dir == g_edge_dir) g_edge_time += dt;
    else g_edge_time = 0.0f;
    g_edge_dir = dir;
    float ramp = g_cfg.pad_boost_ramp > 0.001f ? g_cfg.pad_boost_ramp : 0.001f;
    float k = std::clamp((g_edge_time - g_cfg.pad_boost_delay) / ramp, 0.0f, 1.0f);
    float boost = 1.0f + k * (std::max(g_cfg.pad_boost, 1.0f) - 1.0f);

    if (!look || dt <= 0.0f) return;
    float rate = kLevelFull[level()] * lvl * g_cfg.pad_sens * (aiming(ctrl) ? g_cfg.pad_ads : 1.0f);
    mouselook_add_frame(h * rate * g_cfg.pad_yaw * boost * dt, v * rate * dt);
}
