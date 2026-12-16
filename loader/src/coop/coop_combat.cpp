// Combat: revive, hit reaction, pellets / shot sync, damage, explosions, projectiles (rockets /
// grenades), melee, difficulty.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
void coop_revive_step(uint32_t ctrl)
{
    static int cfg; static float radius = 2.5f; static int bleed_ms = 15000, revive_ms = 5000;
    if (!cfg) {
        cfg = 1; char e[16] = {0};
        if (GetEnvironmentVariableA("COOP_REVIVE_RADIUS", e, sizeof e)) radius = (float)atof(e);
        if (GetEnvironmentVariableA("COOP_BLEED_MS", e, sizeof e)) bleed_ms = atoi(e);
        if (GetEnvironmentVariableA("COOP_REVIVE_MS", e, sizeof e)) revive_ms = atoi(e);
        if (revive_ms < 100) revive_ms = 100;
    }
    uint64_t now = GetTickCount64();
    static uint64_t last;
    int dt = last ? (int)(now - last > 200 ? 200 : now - last) : 0;
    last = now;
    bool peer_fresh = g_coop_host_ms && now - g_coop_host_ms <= 400;
    // the downed side: the countdown
    static int was_down;
    if (!g_coop_downed) {
        if (was_down) logf("coop: revive: we are up again");
        was_down = 0; g_coop_bled = 0; g_coop_bleed_left_ms = bleed_ms;
    } else {
        if (!was_down) {
            was_down = 1; g_coop_bled = 0; g_coop_bleed_left_ms = bleed_ms;
            logf("coop: revive: we are down - %d s for the partner to revive us", bleed_ms / 1000);
        }
        bool being = peer_fresh && g_coop_peer_revive > 0;
        static int bl;
        if (being != (bl != 0)) { bl = being; logf("coop: revive: the partner %s reviving us (%d ms left)", being ? "started" : "stopped", g_coop_bleed_left_ms); }
        if (!g_coop_bled && !being) {
            g_coop_bleed_left_ms -= dt;
            if (g_coop_bleed_left_ms <= 0) {
                g_coop_bleed_left_ms = 0; g_coop_bled = 1;
                logf("coop: revive: we BLED OUT - back when a main objective is completed");
            }
        }
    }
    // the standing side: the revive
    static int prog; static uint64_t cool, no_hp_log;
    uint32_t po = (ctrl >= 0x80000000 && ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C) : 0;
    bool can = !g_coop_downed && peer_fresh && g_coop_peer_downed == 1 && now >= cool && g_coop_sock != INVALID_SOCKET &&
               po >= 0x80000000 && po < 0x84000000;
    float hd = 99.0f, dy = 99.0f, f[3] = {0, 0, 0}, pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
    if (can) {
        for (int k = 0; k < 3; k++) f[k] = *(volatile float *)(uintptr_t)(po + 0xA0 + 4 * k);
        float dx = f[0] - pf[0], dz = f[2] - pf[2];
        hd = sqrtf(dx * dx + dz * dz); dy = fabsf(f[1] - pf[1]);
    }
    if (!can || hd > radius || dy > 2.0f) {
        if (prog) logf("coop: revive: interrupted at %d ms (%.1f m from the partner%s)", prog, hd, can ? "" : ", not possible now");
        prog = 0; g_coop_revive_prog = 0;
        return;
    }
    float hp = *(volatile float *)(uintptr_t)(po + 0x2F0);
    float mx = (po == g_player_max_obj && g_player_max_hp > 1.0f) ? g_player_max_hp : 1200.0f;
    // REVIVE COST (owner 20261120, the host's lobby option): OFF = a revive costs nothing (and low health does not block it)
    float cost = g_coop_revcost_on ? 0.25f * mx : 0.0f;
    if (cost > 0.0f && hp <= cost + 0.5f) {
        if (prog) logf("coop: revive: stopped - our health %.0f is 25 %% or less", hp);
        prog = 0; g_coop_revive_prog = 0;
        strncpy(g_coop_warn_msg, "NOT ENOUGH HEALTH TO REVIVE - YOU NEED MORE THAN 25%", sizeof g_coop_warn_msg - 1);
        g_coop_warn_msg_until = now + 700;
        if (now - no_hp_log > 3000) { no_hp_log = now; logf("coop: revive: next to the partner but our health %.0f / %.0f is 25 %% or less - no revive", hp, mx); }
        return;
    }
    if (!prog) logf("coop: revive: started (%.1f m from the partner, our health %.0f / %.0f)", hd, hp, mx);
    prog += dt ? dt : 1;
    g_coop_revive_prog = prog >= revive_ms ? 1000 : (prog * 1000 / revive_ms > 0 ? prog * 1000 / revive_ms : 1);
    if (prog < revive_ms) return;
    // done: pay 25 % and stand the partner up at their downed spot, facing us (pushed off our feet when we stand on it)
    *(volatile float *)(uintptr_t)(po + 0x2F0) = hp - cost;
    struct { uint32_t magic, seq; float feet[3]; float yaw; uint32_t kind; } rp;
    rp.magic = 0x53524C43; rp.seq = ++g_coop_calls; rp.kind = 1;
    float ax = pf[0] - f[0], az = pf[2] - f[2], al = sqrtf(ax * ax + az * az);
    if (al < 0.01f) { float yr = cpu_of(ctrl + 0x18) * 0.0174532925f; ax = sinf(yr); az = cosf(yr); al = 1.0f; }
    ax /= al; az /= al;                               // from us to the downed spot
    float push = hd < 1.0f ? 1.0f - hd : 0.0f;        // keep 1 m between the two bodies
    rp.feet[0] = pf[0] + ax * push; rp.feet[1] = pf[1]; rp.feet[2] = pf[2] + az * push;
    rp.yaw = 57.2957795f * atan2f(-ax, -az);          // the revived player faces us
    for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&rp, (int)sizeof rp, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    logf("coop: revive: DONE - the partner stands up at %.1f %.1f %.1f; our health %.0f -> %.0f (%s)", rp.feet[0], rp.feet[1], rp.feet[2], hp, hp - cost,
         cost > 0.0f ? "-25 %" : "REVIVE COST off");
    strncpy(g_coop_info_msg, cost > 0.0f ? "PARTNER REVIVED - 25% OF YOUR HEALTH USED" : "PARTNER REVIVED", sizeof g_coop_info_msg - 1);
    g_coop_info_msg_until = now + 3000;
    g_coop_peer_downed = 0; cool = now + 2500; prog = 0; g_coop_revive_prog = 0;
}

// called from read_pad (input/xinput.cpp) every poll with the FULLY merged input (pad,
// scripted presses, keyboard/mouse bindings). While the peer is downed and we are up,
// X is the revive key: its press edge sends "CLRS", and X is eaten so it does not also
// fire its normal game action.
void coop_notify_x_press(unsigned char analogButtons[8])
{
    static unsigned char prev = 0;
    unsigned char now = analogButtons[2];   // X
    bool edge = now > 127 && prev <= 127;
    prev = now;
    // RESPAWN RULE (owner): a downed player now comes back when a MAIN objective is completed (coop_main_obj_poll),
    // not by the survivor's X. COOP_X_REVIVE=1 brings the old X revive back (tests).
    static int xr = -1;
    if (xr < 0) { char e[8] = {0}; xr = GetEnvironmentVariableA("COOP_X_REVIVE", e, sizeof e) && e[0] == '1'; }
    bool reviver = xr && !g_coop_downed && g_coop_peer_downed && g_coop_sock != INVALID_SOCKET;
    if (reviver) analogButtons[2] = 0;      // X belongs to the revive while the peer is down
    if (!edge || !reviver) return;
    uint32_t ctrl = g_coop_last_ctrl;
    if (ctrl < 0x80000000 || ctrl >= 0x84000000) return;
    uint32_t po = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
    if (po < 0x80000000 || po >= 0x84000000) return;
    struct { uint32_t magic, seq; float feet[3]; float yaw; } rp;
    rp.magic = 0x53524C43;   // "CLRS"
    rp.seq = ++g_coop_calls;
    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
    rp.feet[0] = f[0]; rp.feet[1] = f[1]; rp.feet[2] = f[2];
    rp.yaw = cpu_of(ctrl + 0x18);
    sendto(g_coop_sock, (const char *)&rp, (int)sizeof rp, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    logf("coop: respawn request sent for the downed peer (our feet %.1f %.1f %.1f)", rp.feet[0], rp.feet[1], rp.feet[2]);
}
bool coop_hr_enabled(void)
{
    if (g_hr_on < 0) { char e[8] = {0}; g_hr_on = !(GetEnvironmentVariableA("COOP_HITRATE", e, sizeof e) && e[0] == '0'); }
    return g_hr_on == 1 && g_cfg.coop_role == 1;
}
int coop_hr_moving(int k, uint32_t body)
{
    if (body < 0x80000000 || body >= 0x84000000) return 0;
    HrTarget &t = g_hr_t[k];
    const volatile float *f = (const volatile float *)(uintptr_t)(body + 0xA0);
    uint64_t now = GetTickCount64();
    if (!t.ms) { t.pos[0] = f[0]; t.pos[1] = f[1]; t.pos[2] = f[2]; t.ms = now; return 0; }
    if (now - t.ms >= 200) {
        float dx = f[0] - t.pos[0], dz = f[2] - t.pos[2];
        float sp = sqrtf(dx * dx + dz * dz) * 1000.0f / (float)(now - t.ms);
        t.speed = sp < 30.0f ? sp : t.speed;   // a teleport is not a speed
        t.pos[0] = f[0]; t.pos[1] = f[1]; t.pos[2] = f[2]; t.ms = now;
    }
    return t.speed > 1.0f ? 1 : 0;
}
void coop_hr_log(const char *why)
{
    if (!coop_hr_enabled()) return;
    auto pc = [](uint32_t h, uint32_t s) { return s ? 100.0f * (float)h / (float)s : 0.0f; };
    logf("coop: hit rate (%s): HOST still %u shots %u hits (%.0f%%), moving %u / %u (%.0f%%) | JOINER still %u / %u (%.0f%%), moving %u / %u (%.0f%%) | shots at others %u",
         why, g_hr_shots[0][0], g_hr_hits[0][0], pc(g_hr_hits[0][0], g_hr_shots[0][0]), g_hr_shots[0][1], g_hr_hits[0][1], pc(g_hr_hits[0][1], g_hr_shots[0][1]),
         g_hr_shots[1][0], g_hr_hits[1][0], pc(g_hr_hits[1][0], g_hr_shots[1][0]), g_hr_shots[1][1], g_hr_hits[1][1], pc(g_hr_hits[1][1], g_hr_shots[1][1]), g_hr_other);
    g_hr_log_ms = GetTickCount64();
}
// REACTION PROBE (owner 20261119: "find the reaction timers" - for a CO-OP difficulty 1.5x faster reaction). Diagnostics
// only, HOST, COOP_REACT_PROBE=1: the first 12 enemies are recorded EVERY FRAME for 20 s from the moment they show up:
// the brain / link (body +0x324, 0x1FE0 B), the body (0x400 B) and the weapon (body +0x278 +0x28, 0x100 B), with the time
// and the shot count (the pellet hook). Files react_<n>_<body>.bin in the working folder; header {"RPRB", body, link,
// host registry idx (+0x378), clone idx, frame size}; frames {double ms; uint32 weapon, shots; link; body; weapon}.
// The offline diff (local\react_scan.py) looks for fields that tick down / up between "target set" (+0x2A8) and the
// first shot.

ReactRec g_react[12]; int g_react_n;
int coop_react_on(void) { static int on = -1; if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_REACT_PROBE", e, sizeof e) && e[0] == '1'; } return on; }
void coop_react_shot(uint32_t owner)
{
    for (int i = 0; i < g_react_n; i++) if (g_react[i].body == owner) g_react[i].shots++;
}
void coop_react_probe(uint32_t b, uint32_t link, uint32_t me)
{
    if (!coop_react_on()) return;
    ReactRec *r = nullptr;
    for (int i = 0; i < g_react_n; i++) if (g_react[i].body == b) r = &g_react[i];
    uint64_t now = GetTickCount64();
    if (!r) {
        if (g_react_n >= 12) return;
        r = &g_react[g_react_n++];
        memset(r, 0, sizeof *r);
        r->body = b; r->link = link; r->t0 = now;
        char fn[64]; snprintf(fn, sizeof fn, "react_%d_%08x.bin", g_react_n, b);
        r->f = fopen(fn, "wb");
        if (!r->f) { logf("coop: react probe: cannot open %s", fn); return; }
        uint32_t hi = 0xFFFFFFFF, ci = 0xFFFFFFFF;
        coop_safe_copy(&hi, me + 0x378, 4);
        if (g_p10_gdst) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
        uint32_t hdr[6] = {0x42525052, b, link, hi, ci, 8 + 8 + 0x1FE0 + 0x400 + 0x100 + 0x800};
        fwrite(hdr, 4, 6, r->f);
        logf("coop: react probe: recording enemy %08x (link %08x) to %s - host idx %d, clone idx %d", b, link, fn, (int)hi, (int)ci);
    }
    if (!r->f) return;
    if (now - r->t0 > 20000 || link != r->link) {
        fclose(r->f); r->f = nullptr;
        logf("coop: react probe: enemy %08x done - %u frames, %u shots", b, r->frames, r->shots);
        return;
    }
    static uint8_t buf[8 + 8 + 0x1FE0 + 0x400 + 0x100 + 0x800];
    memset(buf, 0, sizeof buf);
    double t = (double)(now - r->t0);
    memcpy(buf, &t, 8);
    uint32_t W = 0; coop_safe_copy(&W, b + 0x278 + 0x28, 4);
    memcpy(buf + 8, &W, 4); memcpy(buf + 12, &r->shots, 4);
    coop_safe_copy(buf + 16, link, 0x1FE0);
    coop_safe_copy(buf + 16 + 0x1FE0, b, 0x400);
    if (W >= 0x80000000 && W < 0x84000000) coop_safe_copy(buf + 16 + 0x1FE0 + 0x400, W, 0x100);
    uint32_t bh = 0; coop_safe_copy(&bh, link + 0x648, 4);   // the combat behaviour object (set when the enemy engages)
    if (bh >= 0x80000000 && bh < 0x84000000) coop_safe_copy(buf + 16 + 0x1FE0 + 0x400 + 0x100, bh, 0x800);
    fwrite(buf, 1, sizeof buf, r->f);
    r->frames++;
}

void coop_hr_shot(uint32_t shooter, uint32_t pobj)
{
    if (!coop_hr_enabled()) return;
    uint32_t br = 0, ti = 0xFFFFFFFF, hi = 0xFFFFFFFE, ci = 0xFFFFFFFD;
    coop_safe_copy(&br, shooter + 0x324, 4);
    if (br >= 0x80000000 && br < 0x84000000) coop_safe_copy(&ti, br + 0x2A8, 4);
    if (pobj >= 0x80000000 && pobj < 0x84000000) coop_safe_copy(&hi, pobj + 0x378, 4);
    if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
    if (ti == hi) g_hr_shots[0][coop_hr_moving(0, pobj)]++;
    else if (ti == ci) g_hr_shots[1][coop_hr_moving(1, g_p10_gdst)]++;
    else g_hr_other++;
    if (GetTickCount64() - g_hr_log_ms > 30000) coop_hr_log("30 s");
}
// AIM MISS (owner 20261120: "some enemies take their time to start shooting at the joiner"; hit rates in mission 1:
// HOST still 8-31 %, JOINER still 1-3 %). Log only, HOST: for every enemy pellet whose shooter targets a player (brain
// +0x2A8 vs +0x378), how far the final ray passes that player's chest (feet + 1.3 m) and how far the weapon's aim point
// (W +0x10) is from it. "coop: aim miss (30 s): HOST n .. ray mean .. m (<0.4 m ..%) aim pt mean .. | JOINER ...".
double g_am_ray[2], g_am_pt[2]; uint32_t g_am_n[2], g_am_close[2]; uint64_t g_am_log;
// HITBOX PROBE (owner 20261120: "apply the same hitbox from the host to the joiner model"): the last enemy ray at each
// player - its closest pass to the player's vertical axis (horizontal distance) and the height there above the feet;
// a hit on that player logs it ("coop: hitbox: HOST hit by .. - ray passed .. m from the axis at .. m height").

HbRay g_hb_last[2];
void coop_hb_note(int k, uint32_t shooter, const float *feet, const volatile float *o, const volatile float *d)
{
    float dxz = d[0] * d[0] + d[2] * d[2];
    if (dxz < 1e-6f) return;
    float t = ((feet[0] - o[0]) * d[0] + (feet[2] - o[2]) * d[2]) / dxz;
    float px = o[0] + t * d[0] - feet[0], pz = o[2] + t * d[2] - feet[2];
    HbRay &r = g_hb_last[k];
    r.shooter = shooter; r.ms = GetTickCount64(); r.horiz = sqrtf(px * px + pz * pz); r.height = o[1] + t * d[1] - feet[1];
}
void coop_aim_miss(uint32_t shooter, uint32_t pobj, uint32_t W, const volatile float *o, const volatile float *d)
{
    if (g_cfg.coop_role != 1) return;
    uint32_t br = 0, ti = 0xFFFFFFFF, hi = 0xFFFFFFFE, ci = 0xFFFFFFFD;
    coop_safe_copy(&br, shooter + 0x324, 4);
    if (br >= 0x80000000 && br < 0x84000000) coop_safe_copy(&ti, br + 0x2A8, 4);
    if (pobj >= 0x80000000 && pobj < 0x84000000) coop_safe_copy(&hi, pobj + 0x378, 4);
    if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
    int k = ti == hi ? 0 : ti == ci ? 1 : -1;
    if (k < 0) return;
    uint32_t tb = k == 0 ? pobj : g_p10_gdst;
    float f[3] = {0};
    if (!coop_safe_copy(f, tb + 0xA0, 12)) return;
    float c[3] = {f[0] - o[0], f[1] + 1.3f - o[1], f[2] - o[2]};
    float t = c[0] * d[0] + c[1] * d[1] + c[2] * d[2];
    float q[3] = {c[0] - t * d[0], c[1] - t * d[1], c[2] - t * d[2]};
    float m = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
    const volatile float *ap = (const volatile float *)(uintptr_t)(W + 0x10);
    float pd[3] = {ap[0] - f[0], ap[1] - (f[1] + 1.3f), ap[2] - f[2]};
    float pm = sqrtf(pd[0] * pd[0] + pd[1] * pd[1] + pd[2] * pd[2]);
    float dist = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
    coop_hb_note(k, shooter, f, o, d);
    g_am_n[k]++; g_am_ray[k] += m; g_am_pt[k] += pm; if (m < 0.4f) g_am_close[k]++;
    static int sl[2];
    if (sl[k] < 40 && (g_am_n[k] % 5) == 1) { sl[k]++;
        logf("coop: aim miss: %s shooter %08x dist %.1f m - ray passes the chest at %.2f m (behind %s), aim point off by %.2f m (%.2f %.2f %.2f)",
             k ? "JOINER" : "HOST", shooter, dist, m, t < 0.0f ? "the shooter" : "ok", pm, pd[0], pd[1], pd[2]); }
    uint64_t now = GetTickCount64();
    if (now - g_am_log > 30000) {
        g_am_log = now;
        logf("coop: aim miss (30 s): HOST n %u ray mean %.2f m (<0.4 m %u%%) aim pt mean %.2f m | JOINER n %u ray mean %.2f m (<0.4 m %u%%) aim pt mean %.2f m",
             g_am_n[0], g_am_n[0] ? g_am_ray[0] / g_am_n[0] : 0.0, g_am_n[0] ? 100 * g_am_close[0] / g_am_n[0] : 0, g_am_n[0] ? g_am_pt[0] / g_am_n[0] : 0.0,
             g_am_n[1], g_am_n[1] ? g_am_ray[1] / g_am_n[1] : 0.0, g_am_n[1] ? 100 * g_am_close[1] / g_am_n[1] : 0, g_am_n[1] ? g_am_pt[1] / g_am_n[1] : 0.0);
    }
}
void coop_hr_hit(int k, uint32_t attacker, uint32_t pobj)
{
    if (!coop_hr_enabled() || attacker < 0x80000000 || attacker >= 0x84000000 || !is_enemy(attacker, pobj)) return;
    g_hr_hits[k][coop_hr_moving(k, k == 0 ? pobj : g_p10_gdst)]++;
    {   const HbRay &r = g_hb_last[k & 1];
        static uint32_t hl[2];
        if (r.shooter == attacker && GetTickCount64() - r.ms < 300 && hl[k & 1]++ < 150)
            logf("coop: hitbox: %s hit by %08x - its ray passed %.2f m from the axis at %.2f m height", k ? "JOINER clone" : "HOST", attacker, r.horiz, r.height); }
}
// PARTNER GUN SOUND (owner two-PC play 20261129, mission 6: "the remington doesn't play sound on the self model";
// "perhaps use the glock sound that plays on the player's first-person firing and do the same for the remington").
// Each gun's sound block (def [W+0xE8] -> [+0x10]) holds two sound pairs: +0x8 / +0xC = the ENEMY (third-person) shot
// (FUN_001db860, the enemies' fire code; loaded with the level's enemy weapon bank, i.e. only for guns an enemy of the
// level carries) and +0x10 / +0x14 = the PLAYER's first-person shot (FUN_001dbd50's player branch; loaded with the gun
// bank of the gun the LOCAL player holds). The partner's model fires through the enemy code: the Remington in mission 6
// (and the Glock in mission 1) has neither loaded on the watching PC -> silent. -108 played the first-person pair
// blindly (log fed6dbbf 9731828c every round, nothing heard: not loaded). Now each pair is looked up first the way
// FUN_00169960 does (sound system ESI = [0x2D1990] + 0x65690, bank list [+0x3450]: dictionaries +0x8 / +0xC, thiscall
// FUN_00017fc0(lo, hi), RET 8) and the first LOADED sound plays: (1) the gun's enemy sound - the game plays it itself,
// nothing added; (2) its first-person sound (both carry the same gun); (3) the enemy sound of another gun of this level
// (an enemy-carried shotgun first, else any enemy gun) - a partner's shot is never silent. Played with FUN_00169960(lo,
// hi, emitter = the weapon's owner, 1 = at the emitter, 5), stdcall RET 0x14. COOP_PARTNER_FPSOUND=0 = off.
volatile uint32_t g_fps_fn, g_fps_lo, g_fps_hi, g_fps_obj, g_fps_esi;
__declspec(naked) void coop_thunk_fpsound()
{
    __asm {
        pushad
        mov esi, dword ptr [g_fps_esi]
        push 0                              // sound class 0 like the enemies' shot (FUN_001db860); -110 used the player's 5: queued, never heard
        push 1
        push dword ptr [g_fps_obj]
        push dword ptr [g_fps_hi]
        push dword ptr [g_fps_lo]
        call dword ptr [g_fps_fn]           // RET 0x14
        popad
        ret
    }
}
volatile uint32_t g_slk_fn, g_slk_dict, g_slk_lo, g_slk_hi, g_slk_ret;
__declspec(naked) void coop_thunk_soundlookup()
{
    __asm {
        pushad
        mov ecx, dword ptr [g_slk_dict]
        push dword ptr [g_slk_hi]
        push dword ptr [g_slk_lo]
        call dword ptr [g_slk_fn]           // thiscall, RET 8
        mov dword ptr [g_slk_ret], eax
        popad
        ret
    }
}
extern "C" void coop_on_pellet(void)
{
    uint32_t ctx = g_pel_ctx;
    if (ctx < 0x80000000 || ctx >= 0x84000000) return;
    uint32_t W = *(volatile uint32_t *)(uintptr_t)(ctx + 4);
    if (W < 0x80000000 || W >= 0x84000000) return;
    uint32_t owner = *(volatile uint32_t *)(uintptr_t)(W + 0xF0);
    volatile float *o = (volatile float *)(uintptr_t)g_pel_org;
    volatile float *d = (volatile float *)(uintptr_t)g_pel_dir;
    uint32_t ctrl = g_coop_last_ctrl;
    uint32_t pobj = (ctrl >= 0x10000 && ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C) : 0;
    static uint32_t ln;
    // PHASE 3: enemy bullets. Host: record every enemy pellet (sent as CLER). Joiner: a
    // puppet's pellet takes the next host ray for that body (fresh < 400 ms), so a host
    // bullet that would hit the joiner's clone hits the joiner's real player here.
    if (g_cfg.coop_role && owner && owner != g_p10_gdst && is_enemy(owner, pobj)) coop_shot_sound_probe(ctx, W, "enemy");
    if ((g_cfg.coop_role || g_cfg.enemy_test_clone) && owner && is_synced_npc(owner, pobj)) {
        const bool foe = is_enemy(owner, pobj);   // ally sync: a squadmate's rays ride CLER too; the rest below is for enemies
        if (foe) {   // ENEMY ACCURACY (owner 20261120: "make the enemies slightly more accurate"). FUN_001cef40 aims an NPC pellet at
            // the weapon's aim point (W +0x10, a float4 like the origin) and scatters it by W +0xE4; here the scatter is
            // pulled in: dir = aim + (dir - aim) * k, renormalised. HOST (it decides the bullets), CO-OP difficulty only,
            // k = COOP_ENEMY_SPREAD (default 0.8 = 20 % tighter; 1 = off; when set it applies in any mode).
            static float k = -1.0f; static int forced;
            if (k < 0.0f) { char e[16] = {0}; if (GetEnvironmentVariableA("COOP_ENEMY_SPREAD", e, sizeof e)) { k = (float)atof(e); forced = 1; } else k = 0.8f;
                            if (k < 0.0f) k = 0.0f; if (k > 2.0f) k = 2.0f; }
            if (k != 1.0f && g_cfg.coop_role == 1 && (forced || g_coop_diffmode_on)) {
                const volatile float *ap = (const volatile float *)(uintptr_t)(W + 0x10);
                float a[3] = {ap[0] - o[0], ap[1] - o[1], ap[2] - o[2]};
                float al = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
                if (al > 0.5f && al < 1000.0f) {
                    float n[3], nl;
                    for (int q = 0; q < 3; q++) { a[q] /= al; n[q] = a[q] + (d[q] - a[q]) * k; }
                    nl = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (nl > 0.01f) {
                        static int sl;
                        if (sl++ < 20) logf("coop: enemy spread x%.2f: %08x d %.3f %.3f %.3f aim %.3f %.3f %.3f -> %.3f %.3f %.3f", k, owner,
                                            d[0], d[1], d[2], a[0], a[1], a[2], n[0] / nl, n[1] / nl, n[2] / nl);
                        for (int q = 0; q < 3; q++) d[q] = n[q] / nl;
                    }
                }
            }
        }
        {   // CLONE HITBOX (owner 20261120: "apply the same hitbox from the host to the joiner model"). Measured (local,
            // the same route each way): enemy rays that hit the HOST passed up to ~0.4 m from its axis (p90 0.41) at 0.25 -
            // 1.75 m above the feet; rays that hit the joiner's CLONE (an NPC body: per-bone boxes) only at 0.75 - 1.75 m,
            // p90 0.32 m - no hips / legs, a thinner body. HOST: an enemy ray passing the clone's axis within
            // COOP_CLONE_HITBOX (radius, default 0.5 m: 0.4 gave 5.9 %, 0.55 9.5 % vs the host 8 % on the same route) between 0.2 and 1.8 m height is turned onto the clone's axis at that
            // height (clamped to the torso 0.95 - 1.6 m, which the NPC boxes cover), so it hits like the host would be hit;
            // walls still stop it (the game's ray test runs after this). 0 = off.
            static float hbr = -1.0f;
            if (hbr < 0.0f) { char e[16] = {0}; hbr = GetEnvironmentVariableA("COOP_CLONE_HITBOX", e, sizeof e) ? (float)atof(e) : 0.5f; if (hbr < 0.0f) hbr = 0.0f; }
            if (foe && hbr > 0.0f && g_cfg.coop_role == 1 && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000 && owner != g_p10_gdst &&
                *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) == 0 && *(volatile float *)(uintptr_t)(g_p10_gdst + 0x2F0) > 0.0f) {
                float f[3];
                if (coop_safe_copy(f, g_p10_gdst + 0xA0, 12)) {
                    float dxz = d[0] * d[0] + d[2] * d[2];
                    if (dxz > 1e-6f) {
                        float t = ((f[0] - o[0]) * d[0] + (f[2] - o[2]) * d[2]) / dxz;
                        float px = o[0] + t * d[0] - f[0], pz = o[2] + t * d[2] - f[2];
                        float hz = sqrtf(px * px + pz * pz), hy = o[1] + t * d[1] - f[1];
                        if (t > 0.5f && hz > 0.05f && hz <= hbr && hy >= 0.2f && hy <= 1.8f) {
                            float ty = hy < 0.95f ? 0.95f : hy > 1.6f ? 1.6f : hy;
                            float a[3] = {f[0] - o[0], f[1] + ty - o[1], f[2] - o[2]};
                            float al = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
                            if (al > 0.1f) {
                                static uint32_t hl, hn;
                                hn++;
                                if (hl < 30 && (hn % 4) == 1) { hl++; logf("coop: clone hitbox: enemy %08x ray passed %.2f m from the clone's axis at %.2f m -> onto its body at %.2f m (%u so far)", owner, hz, hy, ty, hn); }
                                for (int q = 0; q < 3; q++) d[q] = a[q] / al;
                            }
                        }
                    }
                }
            }
        }
        if (foe) {
            coop_hr_shot(owner, pobj);
            coop_aim_miss(owner, pobj, W, o, d);   // diagnostics: how far enemy rays miss each player
            coop_react_shot(owner);   // the reaction probe (diagnostics)
        }
        if (g_cfg.coop_role == 0 && g_cfg.enemy_test_clone) {
            // solo variant: aim at the LOCAL player's chest - do enemy bullets damage a player at all?
            const volatile float *pf = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            float t[3] = {pf[0] - o[0], pf[1] + 1.3f - o[1], pf[2] - o[2]};
            float l = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
            if (l > 0.1f) {
                // en128: from the dock the deck blocks the line (and 4 m back along it is still
                // under the deck floor) -> a HORIZONTAL pellet at chest height from 4 m away
                float h = sqrtf(t[0] * t[0] + t[2] * t[2]);
                if (h < 0.1f) h = 1.0f;
                d[0] = t[0] / h; d[1] = 0.0f; d[2] = t[2] / h;
                o[0] = pf[0] - 4.0f * d[0]; o[1] = pf[1] + 1.3f; o[2] = pf[2] - 4.0f * d[2];
            }
        }
        if (g_cfg.coop_role == 1 && g_cfg.enemy_test_clone && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) {
            // test: aim this enemy pellet at the joiner's clone chest (the clone is immortal here)
            const volatile float *cf = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
            float t[3] = {cf[0] - o[0], cf[1] + 1.3f - o[1], cf[2] - o[2]};
            float l = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
            if (l > 0.1f) { d[0] = t[0] / l; d[1] = t[1] / l; d[2] = t[2] / l; }
        }
        if (g_cfg.coop_role == 1 && g_enray_out_n < 64) {
            EnemyRay &e = g_enray_out[g_enray_out_n++];
            e.body = owner;
            for (int k = 0; k < 3; k++) { e.r.o[k] = o[k]; e.r.d[k] = d[k]; }
            e.tok = 0; e.tp[0] = e.tp[1] = e.tp[2] = 0.0f;
            {   // the shooter's target is the joiner's clone -> send where the clone's chest was (the joiner re-aims at its real self)
                uint32_t br = 0, ti = 0xFFFFFFFF, ci = 0xFFFFFFFD; float cf[3];
                coop_safe_copy(&br, owner + 0x324, 4);
                if (br >= 0x80000000 && br < 0x84000000) coop_safe_copy(&ti, br + 0x2A8, 4);
                if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
                if (ti == ci && coop_safe_copy(cf, g_p10_gdst + 0xA0, 12)) { e.tok = 1; e.tp[0] = cf[0]; e.tp[1] = cf[1] + 1.3f; e.tp[2] = cf[2]; }
            }
        } else if (g_cfg.coop_role == 2) {
            uint64_t now = GetTickCount64();
            int found = -1;
            for (int i = g_enray_r; i != g_enray_w; i++) {
                if (now - g_enray_ms[i & 127] > 400) { if (i == g_enray_r) g_enray_r++; continue; }
                if (g_enray_in[i & 127].body == owner) { found = i; break; }
            }
            if (found >= 0) {
                const ShotRay &r = g_enray_in[found & 127].r;
                static uint32_t el;
                if (el++ < 30) logf("coop: enemy ray: puppet %08x pellet o %.2f %.2f %.2f d %.3f %.3f %.3f -> HOST o %.2f %.2f %.2f d %.3f %.3f %.3f",
                                    owner, o[0], o[1], o[2], d[0], d[1], d[2], r.o[0], r.o[1], r.o[2], r.d[0], r.d[1], r.d[2]);
                for (int k = 0; k < 3; k++) { o[k] = r.o[k]; d[k] = r.d[k]; }
                {   // RAY SHIFT (owner 20261120: "when the joiner moves it seems to confuse the enemies or they miss"). The
                    // host's enemy aimed at our CLONE, which trails us by the network delay, so on our screen a moving
                    // joiner saw the rays land behind them. The damage stays host-decided (CLHT, from the clone); this is
                    // what we SEE: the ray keeps its muzzle and passes our real chest exactly as far off as it passed the
                    // clone's chest on the host. COOP_RAY_SHIFT=0 = off.
                    static int rs = -1; if (rs < 0) { char e[8] = {0}; rs = !(GetEnvironmentVariableA("COOP_RAY_SHIFT", e, sizeof e) && e[0] == '0'); }
                    const EnemyRay &er = g_enray_in[found & 127];
                    if (rs && er.tok && pobj >= 0x80000000 && pobj < 0x84000000) {
                        const volatile float *pf = (const volatile float *)(uintptr_t)(pobj + 0xA0);
                        float me[3] = {pf[0], pf[1] + 1.3f, pf[2]};
                        float sh[3] = {me[0] - er.tp[0], me[1] - er.tp[1], me[2] - er.tp[2]};
                        float shl = sqrtf(sh[0] * sh[0] + sh[1] * sh[1] + sh[2] * sh[2]);
                        float c[3] = {er.tp[0] - o[0], er.tp[1] - o[1], er.tp[2] - o[2]};
                        float t = c[0] * d[0] + c[1] * d[1] + c[2] * d[2];
                        if (shl > 0.05f && shl < 6.0f && t > 0.5f) {
                            float aim[3], al;
                            for (int k = 0; k < 3; k++) aim[k] = o[k] + d[k] * t + sh[k] - o[k];   // the ray's point at the clone + our offset
                            al = sqrtf(aim[0] * aim[0] + aim[1] * aim[1] + aim[2] * aim[2]);
                            if (al > 0.1f) {
                                static uint32_t sl;
                                if (sl++ < 30) logf("coop: ray shift: puppet %08x ray moved %.2f m onto our real position (the clone was %.1f m from the muzzle)", owner, shl, t);
                                for (int k = 0; k < 3; k++) d[k] = aim[k] / al;
                                g_enray_stats[4]++;
                            }
                        }
                    }
                }
                g_enray_in[found & 127].body = 0;            // consumed
                while (g_enray_r != g_enray_w && g_enray_in[g_enray_r & 127].body == 0) g_enray_r++;
                g_enray_stats[2]++;
            } else g_enray_stats[3]++;
        }
    }
    if (owner && owner != pobj && owner != g_p10_gdst && pobj >= 0x80000000 && pobj < 0x84000000) {
        // phase 3 diagnostics: an ENEMY pellet - how close does its ray pass the player's chest?
        static uint32_t en;
        if (en++ < 80) {
            const volatile float *pf = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            float c[3] = {pf[0] - o[0], pf[1] + 1.3f - o[1], pf[2] - o[2]};
            float t = c[0] * d[0] + c[1] * d[1] + c[2] * d[2];
            float q[3] = {c[0] - t * d[0], c[1] - t * d[1], c[2] - t * d[2]};
            logf("coop: enemy pellet %08x (team %u) o %.1f %.1f %.1f d %.3f %.3f %.3f | passes the player chest at %.2f m (along %.1f m)",
                 owner, *(volatile uint32_t *)(uintptr_t)(owner + 0x39C), o[0], o[1], o[2], d[0], d[1], d[2],
                 sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]), t);
        }
    }
    if (owner && owner == pobj) {
        if (g_shot_out_n < 64) {
            ShotRay &r = g_shot_out[g_shot_out_n++];
            for (int k = 0; k < 3; k++) { r.o[k] = o[k]; r.d[k] = d[k]; }
        }
        if (ln++ < 40) logf("coop: hit sync: PLAYER pellet o %.2f %.2f %.2f d %.3f %.3f %.3f", o[0], o[1], o[2], d[0], d[1], d[2]);
    } else if (owner && (owner == g_p10_gdst || coop_is_self(owner)) && g_kill_ray_on) {
        for (int k = 0; k < 3; k++) { o[k] = g_kill_ray.o[k]; d[k] = g_kill_ray.d[k]; }
        g_kill_ray_on = 0;
    } else if (owner && owner == g_p10_gdst) {
        uint64_t now = GetTickCount64();
        coop_shot_sound_probe(ctx, W, "partner's model");
        coop_partner_shot_sound(ctx, W);
        coop_partner_sniper_sound(ctx, W, owner, now);
        {   // the partner's shotgun round (more than one pellet) -> the shotgunner's fire motion on their model
            uint32_t st = *(volatile uint32_t *)(uintptr_t)(ctx + 0xC), pel = 1;
            if (st >= 0x80000000 && st < 0x84000000) pel = *(volatile uint32_t *)(uintptr_t)st;
            if ((pel > 1 && pel <= 64) || coop_sg_env(1)) coop_sg_fire_shot(now, pel);
            else { extern void coop_recoil_shot(uint64_t now, uint32_t W); coop_recoil_shot(now, W); }   // the recoil kick (coop_partner.cpp)
            coop_partner_fp_sound(W, owner, now);   // a gun no enemy here carries: its own firing sound
        }
        while (g_shot_in_r != g_shot_in_w && now - g_shot_in_ms[g_shot_in_r & 63] > 400) { g_shot_in_r++; g_shot_stats[3]++; }  // stale
        if (g_shot_in_r != g_shot_in_w && !g_cfg.shot_test_npc) {
            const ShotRay &r = g_shot_in[g_shot_in_r & 63]; g_shot_in_r++;
            if (ln++ < 40) logf("coop: hit sync: CLONE pellet o %.2f %.2f %.2f d %.3f %.3f %.3f -> REMOTE o %.2f %.2f %.2f d %.3f %.3f %.3f",
                                o[0], o[1], o[2], d[0], d[1], d[2], r.o[0], r.o[1], r.o[2], r.d[0], r.d[1], r.d[2]);
            for (int k = 0; k < 3; k++) { o[k] = r.o[k]; d[k] = r.d[k]; }
            g_shot_stats[2]++;
            {   // cr1 (owner two-PC play 20261122: "clones don't generate ray when they are very close to each other" - no
                // bullet trail and no impact): the partner's shot starts at the partner's eye; with OUR player right next to
                // them the ray met our own body first (the game's bullet test stops there, our player takes no damage from
                // the partner) - nothing further on. When the ray passes through our body (a 0.6 m column, feet to 1.9 m)
                // within its first 3 m, it now starts just past our body.
                const volatile float *pf = (pobj >= 0x80000000 && pobj < 0x84000000) ? (const volatile float *)(uintptr_t)(pobj + 0xA0) : nullptr;
                if (pf) {
                    const float R = 0.6f;
                    float ox = o[0] - pf[0], oz = o[2] - pf[2];
                    float a = d[0] * d[0] + d[2] * d[2], b = 2.0f * (ox * d[0] + oz * d[2]), c = ox * ox + oz * oz - R * R;
                    float disc = b * b - 4.0f * a * c;
                    if (a > 1e-6f && disc > 0.0f) {
                        float sq = sqrtf(disc), t0 = (-b - sq) / (2.0f * a), t1 = (-b + sq) / (2.0f * a);
                        float tin = t0 > 0.0f ? t0 : 0.0f;
                        float hy = o[1] + tin * d[1] - pf[1];
                        if (t1 > 0.0f && tin < 3.0f && hy > -0.2f && hy < 1.9f) {
                            float adv = t1 + 0.05f;
                            for (int k = 0; k < 3; k++) o[k] += d[k] * adv;
                            static uint32_t cn;
                            if (cn++ % 200 == 0) logf("coop: clone ray: our body stood in the partner's shot (%.2f m from its start) - the shot now starts %.2f m on, past us (%u so far)", tin, adv, cn);
                        }
                    }
                }
            }
        } else if (g_cfg.shot_test_npc) {
            if (g_shot_in_r != g_shot_in_w) { g_shot_in_r++; g_shot_stats[2]++; }   // test owns the aim; still drain the queue
            // solo test: aim this pellet at the nearest live ENEMY (team != the clone's,
            // health > 0) chest; log its health so the damage is visible in the log
            uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
            uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
            uint32_t best = 0; float bd = 1e30f;
            for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++) {
                uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
                if (b < 0x80000000 || b >= 0x84000000 || b == owner) continue;
                if (*(volatile uint32_t *)(uintptr_t)(b + 0x39C) == *(volatile uint32_t *)(uintptr_t)(owner + 0x39C)) continue;
                float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
                if (!(hp > 0.0f) || hp > 1e30f) continue;
                const volatile float *f = (const volatile float *)(uintptr_t)(b + 0xA0);
                float dx = f[0] - o[0], dz = f[2] - o[2], dd = dx * dx + dz * dz;
                if (dd < bd) { bd = dd; best = b; }
            }
            if (best) {
                const volatile float *f = (const volatile float *)(uintptr_t)(best + 0xA0);
                float t[3] = {f[0] - o[0], f[1] + 1.2f - o[1], f[2] - o[2]};
                float l = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                if (l > 0.1f) { d[0] = t[0] / l; d[1] = t[1] / l; d[2] = t[2] / l; }
                static uint32_t tn;
                if (tn++ < 60) logf("coop: shot-test: clone pellet -> enemy %08x at %.1f m, its health %.1f", best, l,
                                    *(volatile float *)(uintptr_t)(best + 0x2F0));
            }
        } else {
            if (ln++ < 40) logf("coop: hit sync: CLONE pellet with no remote ray queued (own aim) o %.2f %.2f %.2f d %.3f %.3f %.3f",
                                o[0], o[1], o[2], d[0], d[1], d[2]);
        }
    }
}
void coop_shot_recv(const ShotRay *rays, int n)
{
    for (int i = 0; i < n; i++) {
        if (g_shot_in_w - g_shot_in_r >= 64) g_shot_in_r++;   // full: drop the oldest
        g_shot_in_ms[g_shot_in_w & 63] = GetTickCount64();
        g_shot_in[g_shot_in_w & 63] = rays[i]; g_shot_in_w++;
        g_shot_stats[1]++;
    }
}
// CATCH-UP: the host runs slower than the joiner in the two-copy setup (hit115: the
// clone fired ~8 pellets/s vs the joiner's 15), so rays the clone's own fire did not
// use within 60 ms are fired through the game's shot routine FUN_001dbd50(ammo ctx)
// (stdcall RET 4, no register inputs) with the clone's CURRENT ammo object - the
// pellet hook then swaps in the queued ray (raycast, damage, impacts, sound included).
volatile uint32_t g_shot_fn, g_shot_ctx_arg;
__declspec(naked) void coop_thunk_shot()
{
    __asm {
        pushad
        push dword ptr [g_shot_ctx_arg]
        call dword ptr [g_shot_fn]          // RET 4
        popad
        ret
    }
}
// ENEMY RAY CATCH-UP (play 20261113_213151: "enemies inside a building didn't sync their firing, standing
// there doing nothing on the joiner"): puppets fire through their OWN weapon state machine (link +0x41 = the
// host's trigger) and each pellet takes the host's ray; 1145 of 2865 host rays were never taken (no local
// shot - e.g. a puppet whose weapon logic did not run). A host ray still waiting after 100 ms makes its puppet
// fire once through FUN_001dbd50 (the clone catch-up's call): the pellet hook then uses that ray (muzzle
// flash, sound, tracer, the host's direction). 3 shots per frame, live puppets only.
void coop_enray_catchup(void)
{
    if (g_cfg.coop_role != 2) return;
    if (!g_shot_fn) g_shot_fn = xbe_va(0x001DBD50);
    uint64_t now = GetTickCount64();
    static uint32_t nforced;
    int budget = 3;
    for (int i = g_enray_r; i != g_enray_w && budget > 0; i++) {
        EnemyRay &e = g_enray_in[i & 127];
        uint32_t b = e.body;
        if (!b) continue;
        uint64_t age = now - g_enray_ms[i & 127];
        if (age < 100 || age > 400) continue;
        bool pup = false;
        for (int k = 0; k < g_pl_n; k++) if (g_pl[k].body == b && g_pl[k].link) pup = true;
        float hp = 0; uint32_t life = 1;
        if (!pup || !coop_safe_copy(&hp, b + 0x2F0, 4) || !(hp > 0.0f) || !coop_safe_copy(&life, b + 0x384, 4) || life != 0) continue;
        uint32_t W = 0, ctx = 0;
        if (!coop_safe_copy(&W, b + 0x278 + 0x28, 4) || W < 0x80000000 || W >= 0x84000000) continue;
        if (!coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000) continue;
        int16_t clip = *(volatile int16_t *)(uintptr_t)(ctx + 0x18);
        if (clip < 2) *(volatile int16_t *)(uintptr_t)(ctx + 0x18) = 2;   // never a dry pull
        g_shot_ctx_arg = ctx;
        coop_thunk_shot();
        budget--; nforced++;
        if (nforced <= 30 || (nforced % 200) == 0)
            logf("coop: enemy ray: puppet %08x had not fired the host's shot after %llu ms -> forced shot (%u forced; ray %s)",
                 b, (unsigned long long)age, nforced, e.body == 0 ? "used" : "still waiting");
    }
}
void coop_shot_catchup(uint32_t body)
{
    if (body < 0x80000000 || body >= 0x84000000) return;
    uint32_t W = *(volatile uint32_t *)(uintptr_t)(body + 0x278 + 0x28);
    if (W < 0x80000000 || W >= 0x84000000) return;
    uint32_t ctx = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
    if (ctx < 0x80000000 || ctx >= 0x84000000) return;
    if (!g_shot_fn) g_shot_fn = xbe_va(0x001DBD50);
    uint64_t now = GetTickCount64();
    for (int k = 0; k < 4 && g_shot_in_r != g_shot_in_w; k++) {
        while (g_shot_in_r != g_shot_in_w && now - g_shot_in_ms[g_shot_in_r & 63] > 400) { g_shot_in_r++; g_shot_stats[3]++; }
        if (g_shot_in_r == g_shot_in_w || (!g_shot_rays_only && now - g_shot_in_ms[g_shot_in_r & 63] < 60)) break;
        g_shot_ctx_arg = ctx;
        int before = g_shot_in_r;
        // rays-only: this call IS the shot - make sure the clip cannot block it (the fire block puts the
        // peer's clip count back right after)
        if (g_shot_rays_only && *(volatile int16_t *)(uintptr_t)(ctx + 0x18) < 2) *(volatile int16_t *)(uintptr_t)(ctx + 0x18) = 2;
        // cr2 (owner two-PC play 20261122: "muzzle flash, bullets ray and sound still don't spawn" with the players close
        // together): for a non-player shooter FUN_001dbd50 first tests whether the shot's origin lies inside the PLAYER's
        // column (world [*0x2D45D4] +0xD0 position, +0x310 height, +0x340 radius) - a point-blank shot: it counts as a hit
        // on the player and returns before the muzzle flash, sound, trail and impacts. The partner's clone standing next
        // to us met that test on every shot (and partners never hurt each other: nothing at all). For the clone's
        // replayed shots the test now looks 1 km up (restored right after the call).
        uint32_t Wd = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        bool lift = Wd >= 0x80000000 && Wd < 0x84000000;
        float py = lift ? *(volatile float *)(uintptr_t)(Wd + 0xD4) : 0.0f;
        if (lift) *(volatile float *)(uintptr_t)(Wd + 0xD4) = py + 1000.0f;
        coop_thunk_shot();
        if (lift) *(volatile float *)(uintptr_t)(Wd + 0xD4) = py;
        g_shot_stats[4]++;
        if (g_shot_in_r == before) {   // the pellet did not take the ray (en121: test mode fired 1128 replays) -> drop it, stop
            g_shot_in_r++; g_shot_stats[3]++;
            static int warned;
            if (!warned++) logf("coop: hit sync: catch-up shot used no ray - dropped, catch-up stopped this frame");
            break;
        }
    }
}
volatile uint32_t g_kill_final_body;
bool coop_puppet_immune(uint32_t v, int which, uint32_t args )
{
    if (g_cfg.coop_role != 2 || v < 0x80000000 || v >= 0x84000000 || v == g_p10_gdst) return false;
    if (*(volatile uint32_t *)(uintptr_t)v != 0x0028C1E8) return false;           // pawns only
    // play 20261116 #27 (joiner AV 0x1da294, write 0xd8, ecx 0): a kill shot's damage reached a puppet whose
    // death chain was ALREADY mid-flight (the death-pose swap had zeroed the body's link) and FUN_001da240
    // wrote the death-voice index into the null link. #28: the kill shot's damage lands ONE FRAME LATE (the
    // pellet impact processes on the next step) - a killing-flag block that ignored the attacker refused the
    // kill's own deferred damage and the kills never landed ("STILL ALIVE" loops). The rules now:
    // - a DYING body (life +0x384 != 0): NO local damage at all (the second death branch is the crash);
    // - a KILLING body (the kill sync's hp 0.01, life 0): OUR weapons' damage passes (the kill's own shot,
    //   deferred), the relayed enemy pellets do not.
    uint32_t life27 = 0;
    if (coop_safe_copy(&life27, v + 0x384, 4) && life27 != 0) return true;
    if (v == g_kill_final_body) return false;   // the kill sync's final melee hit (8 forced shots missed)
    if (coop_enid_is_killing(v)) {
        uint32_t att = 0;
        // the attacker's place depends on the damage call: bullet +0x20 = the 7th argument (+0x18); directional / melee
        // +0x48 (hit vec, dir, damage, attacker) = the 4th (+0x0C). Local test 20261201: the host's MELEE kill replayed here
        // (attacker = the host's clone) was read at +0x18 (not the attacker) and refused - the kill needed 8 missed shots
        // and the final hit, 2 s late.
        if (args >= 0x10000) coop_safe_copy(&att, (uintptr_t)args + ((which & 3) == 3 ? 0x0C : 0x18), 4);
        if (!(att == g_p10_gdst || coop_is_self(att))) return true;
    }
    if (*(volatile uint8_t *)(uintptr_t)(v + 0x3B0) != 1) return false;           // our immune marker
    if (g_pi_hits[which & 3]++ < 8) {
        static const char *nm[4] = {"bullet +0x20", "debris +0x24", "explosion +0x2C", "directional +0x48"};
        const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)args;
        if (args >= 0x10000)
            logf("coop: puppet shield: local %s damage on puppet %08x skipped (host owns its health) | ret %08x args %08x %08x %08x %08x %08x %08x %08x",
                 nm[which & 3], v, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        else logf("coop: puppet shield: local %s damage on puppet %08x skipped (host owns its health)", nm[which & 3], v);
    }
    return true;
}
void coop_threat_add(uint32_t enemy, uint32_t attacker, float dmg);
extern "C" void coop_on_pawn_damage(void)
{
    if (coop_is_self(g_dmg_victim)) { g_dmg_skip = 1; return; }   // the self model takes no damage
    g_dmg_skip = (g_p10_gdst && g_dmg_victim == g_p10_gdst) ? 1 : 0;
    // tg8: the game clears the clone link's +0x4D ("may hurt now") in the clone's own update, after our
    // per-frame write - by the time a queued bullet is applied it read 0 and the hit was rejected (kill
    // shots: 1 landed, 15 gave up). Every bullet the clone fires is a real one (the peer's shot or a
    // host-ordered kill): set the flag right here, at the damage call, when the attacker is the clone.
    if (g_dmg_args >= 0x10000 && g_p10_gdst) {
        const volatile uint32_t *da = (const volatile uint32_t *)(uintptr_t)g_dmg_args;
        if (da[6] == g_p10_gdst || (coop_is_self(da[6]) && g_kill_ray_on)) {
            uint32_t cl = *(volatile uint32_t *)(uintptr_t)(da[6] + 0x324);
            if (cl >= 0x10000) *(volatile uint8_t *)(uintptr_t)(cl + 0x4D) = 1;
        }
    }
    if (g_dmg_victim == g_kill_dbg_victim && g_dmg_args >= 0x10000) {
        const volatile uint32_t *ka = (const volatile uint32_t *)(uintptr_t)g_dmg_args;
        float kd; uint32_t kv = ka[3]; memcpy(&kd, &kv, 4);
        uint32_t al = (ka[6] >= 0x80000000 && ka[6] < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(ka[6] + 0x324) : 0;
        static int kl;
        if (kl++ < 40) logf("coop: kill shot: BULLET DAMAGE reached %08x: dmg %.1f attacker %08x (link %08x +4D %d) | victim hp %.3f +3B0 %u",
                            g_dmg_victim, kd, ka[6], al, al >= 0x10000 ? (int)*(volatile uint8_t *)(uintptr_t)(al + 0x4D) : -1,
                            *(volatile float *)(uintptr_t)(g_dmg_victim + 0x2F0), *(volatile uint8_t *)(uintptr_t)(g_dmg_victim + 0x3B0));
    }
    if (!g_dmg_skip && coop_puppet_immune(g_dmg_victim, 0, g_dmg_args)) { g_dmg_skip = 1; return; }
    if (g_cfg.coop_role == 1 && g_dmg_victim != g_p10_gdst && g_dmg_args >= 0x10000) {   // aggro: threat bookkeeping
        const volatile uint32_t *ta = (const volatile uint32_t *)(uintptr_t)g_dmg_args;
        float td; uint32_t tv = ta[3]; memcpy(&td, &tv, 4);
        coop_threat_add(g_dmg_victim, ta[6], td);
        float v4[4], p4[4];
        if (coop_safe_copy(v4, ta[1], 16) && coop_safe_copy(p4, ta[2], 16)) {
            int slot = -1;
            for (int q = 0; q < 32; q++) if (g_lasthit[q].body == g_dmg_victim) slot = q;
            if (slot < 0) slot = (int)(g_lasthit_w++ & 31);
            LastHit &lh = g_lasthit[slot];
            // play 20261113_214731: the host's MELEE kills reached the joiner as bullet deaths - a real melee
            // strike also runs the bullet damage right after vt+0x48. A melee / blast cause from the last
            // 0.5 s is kept.
            if (lh.body == g_dmg_victim && lh.cause >= 2 && GetTickCount64() - lh.ms < 500) goto lasthit_done;
            lh.body = g_dmg_victim; lh.ms = GetTickCount64();
            // kd1: arg 1 (vec) is the HIT POINT (world; victim feet + ~1 m), arg 2 (part) the SHOT DIRECTION
            // (unit; matches attacker -> victim: 0.60 0.80 vs 0.56 0.83)
            memcpy(lh.pt, v4, 12); memcpy(lh.dir, p4, 12);
            lh.cause = 1;
        lasthit_done:;
            static int vl;
            uint32_t att = ta[6];
            if (vl++ < 12 && att >= 0x80000000 && att < 0x84000000) {   // which way does vec point? (vs attacker -> victim)
                const volatile float *A = (const volatile float *)(uintptr_t)(att + 0xA0), *V = (const volatile float *)(uintptr_t)(g_dmg_victim + 0xA0);
                float ex = V[0] - A[0], ez = V[2] - A[2], el = sqrtf(ex * ex + ez * ez), vl2 = sqrtf(v4[0] * v4[0] + v4[2] * v4[2]);
                logf("coop: kill dir: hit on %08x vec %.2f %.2f %.2f | attacker->victim %.2f %.2f | dot %.2f | point %.1f %.1f %.1f (victim feet %.1f %.1f %.1f)",
                     g_dmg_victim, v4[0], v4[1], v4[2], el > 0 ? ex / el : 0, el > 0 ? ez / el : 0, (el > 0 && vl2 > 0) ? (v4[0] * ex + v4[2] * ez) / (el * vl2) : 0,
                     p4[0], p4[1], p4[2], V[0], V[1], V[2]);
            }
        }
    }
    if (g_cfg.coop_role != 1 || g_dmg_victim != g_p10_gdst || !g_p10_gdst) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_dmg_args;   // [0] = return address
    uint32_t vecp = a[1], part = a[2], p5 = a[4], p6 = a[5], att = a[6];
    float dmg = *(const volatile float *)&a[3];
    if (att < 0x80000000 || att >= 0x84000000 || vecp < 0x10000) return;
    uint32_t al = *(volatile uint32_t *)(uintptr_t)(att + 0x324);
    bool may = al >= 0x80000000 && al < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(al + 0x4D) != 0;
    static uint32_t ln;
    if (ln++ < 30) logf("coop: hit relay: clone hit by %08x dmg %.1f part %08x p5 %u p6 %u (may hurt %d)", att, dmg, part, p5, p6, (int)may);
    {   // hit-rate counter: an enemy bullet on the joiner's clone
        uint32_t po0 = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
        coop_hr_hit(1, att, po0);
    }
    {   // play 20261113_190252: a SQUADMATE (team 0, the clone's own team) shot the clone and the joiner took
        // the hit (11 of 30 relayed hits came from 801e39a0). Allies never hurt the player in the game:
        // a hit from the clone's own team is never relayed.
        // play 20261113_191753: the clone's own +0x39C was 1 until 75 s (coop "ally" sets it to 0 later) -> the
        // team of OUR PLAYER is the reference: the squad roster slot 3 (registry + 0x22980) = the local player.
        uint32_t at = 0xFFFFFFFF, ct = 0xFFFFFFFE, R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
        coop_safe_copy(&at, att + 0x39C, 4);
        if (coop_safe_copy(&me, R + 0x22980, 4) && me) coop_safe_copy(&ct, me + 0x39C, 4);
        else coop_safe_copy(&ct, g_p10_gdst + 0x39C, 4);
        if (at == ct) {
            static uint32_t fl;
            if (fl++ < 20) logf("coop: hit relay: clone hit by %08x of the clone's own team %u (an ally) - not relayed", att, at);
            return;
        }
    }
    if (!may) {
        // play 20261114_165540 (owner: "enemies don't damage the joiner"): the clone is a SQUAD soldier now (own spawn,
        // type 0x1E) and the game never sets "may hurt" (+0x4D) for an enemy fighting a squadmate (they are meant to
        // survive) - hitsA: 30+ hits on the clone, all "may hurt 0", none relayed (the enemy-built clone: 58). The clone
        // stands for a PLAYER: a hit from an enemy whose current TARGET is the clone counts (the target the aggro code
        // reads: brain +0x2A8 -> registry *0x2D1988 +0xFB0 + idx * 0xC, [0] == 0, [4] = the body). Stray shots aimed at
        // the real squadmates still never hurt the joiner.
        uint32_t reg = *(volatile uint32_t *)(uintptr_t)0x2D1988, tgt = 0; int idx = -1;
        if (reg >= 0x80000000 && reg < 0x84000000 && coop_safe_copy(&idx, al + 0x2A8, 4) && idx >= 0 && idx < 4096) {
            uint32_t rec[2] = {1, 0};
            if (coop_safe_copy(rec, reg + 0xFB0 + idx * 0xC, 8) && rec[0] == 0) tgt = rec[1];
        }
        static uint32_t tl;
        if (tl++ < 20) logf("coop: hit relay: may-hurt 0 - the attacker's target is %08x (%s)", tgt, tgt == g_p10_gdst ? "the clone: relayed" : "not the clone: dropped");
        if (tgt != g_p10_gdst) return;
    }
    if (g_hit_out_n >= 16) return;
    HitMsg &h = g_hit_out[g_hit_out_n++];
    for (int k = 0; k < 4; k++) h.vec[k] = *(const volatile float *)(uintptr_t)(vecp + 4 * k);
    h.part = part; h.p5 = p5; h.p6 = p6; h.attacker = att; h.dmg = dmg;
    h.pvec_ok = coop_safe_copy(h.pvec, part, 16) ? 1u : 0u;
    if (!h.pvec_ok) for (int k = 0; k < 4; k++) h.pvec[k] = h.vec[k];
}
__declspec(naked) void coop_thunk_pawn_damage()
{
    __asm {
        pushad
        mov dword ptr [g_dmg_victim], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_dmg_args], eax
        call coop_on_pawn_damage
        popad
        cmp dword ptr [g_dmg_skip], 0
        jne skipdmg
        push ebp                           // displaced: 55
        mov ebp, esp                       // displaced: 8B EC
        and esp, 0xFFFFFFF0                // displaced: 83 E4 F0
        jmp dword ptr [g_dmg_resume]
    skipdmg:
        ret 0x1C                           // thiscall callee-clean: ret + 7 stack args
    }
}
// clone shield entry hooks on the other two damage virtuals (no relay needed yet;
// explosions/stealth relay joins the grenade round).
volatile uint32_t g_xd_victim, g_xd_resume, g_xd_args, g_sd_args;
// review step: log the REAL arguments of non-bullet hits on the clone (the explosion /
// melee relay needs to know which args are pointers before translating them).
void log_shield_hit(const char *which, uint32_t args, int nargs)
{
    static int n;
    if (n++ >= 24 || args < 0x10000) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)args;   // [0] = return address
    char buf[600]; int o = snprintf(buf, sizeof buf, "coop: clone shield: %s hit on the clone, ret %08x args", which, a[0]);
    for (int i = 1; i <= nargs && o < 560; i++) {
        uint32_t v = a[i];
        o += snprintf(buf + o, sizeof buf - o, " [%d]=%08x", i + 1, v);
        if ((v >= 0x80000000 && v < 0x84000000) || (v >= 0x00100000 && v < 0x10000000)) {
            const volatile float *f = (const volatile float *)(uintptr_t)v;
            o += snprintf(buf + o, sizeof buf - o, "{%.2f %.2f %.2f %.2f}", f[0], f[1], f[2], f[3]);
        } else {
            o += snprintf(buf + o, sizeof buf - o, "(%.2f)", *(const volatile float *)&a[i]);
        }
    }
    logf("%s", buf);
}
// SEH-guarded copy (no C++ objects in this frame): false when the source is unreadable
bool coop_safe_copy(void *dst, uint32_t src, size_t n)
{
    __try { memcpy(dst, (const void *)(uintptr_t)src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool coop_is_game_object(uint32_t v)
{
    uint32_t vt = 0;
    if (v < 0x80000000 || v >= 0x84000000 || !coop_safe_copy(&vt, v, 4)) return false;
    return vt == 0x0028C1E8 || vt == 0x0028CFE0;   // pawn / player damage vtables
}
// host: queue a non-bullet hit on the joiner's clone (called BEFORE the shield skip)
uint64_t g_last_rocket_ms;   // host: the last local rocket blast (kind 2) - the joiner takes rocket blasts itself
void coop_xd_capture(uint32_t slot, uint32_t args, int nargs, const char *which)
{
    if (g_cfg.coop_role != 1 || args < 0x10000 || g_xd_out_n >= 4) return;
    if (slot == 0x2C && g_last_rocket_ms && GetTickCount64() - g_last_rocket_ms < 1500) {
        static int rl;
        if (rl++ < 20) logf("coop: xd relay: blast on the clone right after a rocket - not relayed (the joiner takes rocket blasts from the replay)");
        return;
    }
    XdMsg &m = g_xd_out[g_xd_out_n];
    memset(&m, 0, sizeof m);
    m.slot = slot; m.nargs = (uint32_t)nargs;
    m.host_clone = g_p10_gdst;
    m.host_player = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)args;   // [0] = return address
    // xd192: guessing pointers from values crashed the joiner (a pointer outside the
    // guessed ranges travelled raw). The layouts are known from the decompiles:
    //  +0x2C (FUN_001df830 / player FUN_001ed2b0): hitvec*, dir*, dmg, vec*, -, kind, falloff
    //  +0x48 (FUN_001dfa90 / player FUN_001ed5d0): hitvec*, dir* (4 floats), dmg, attacker
    // VECTOR args are always sent as copies (zeros if unreadable - never a raw host
    // address); every other arg is checked for a game object (remapped on the joiner).
    const uint32_t vec_mask = slot == 0x2C ? 0x0Bu : 0x03u;
    m.ptrmask = vec_mask;
    for (int i = 0; i < nargs; i++) {
        uint32_t v = a[1 + i];
        m.raw[i] = v;
        if (vec_mask & (1u << i)) { if (!coop_safe_copy(m.data[i], v, sizeof m.data[i])) memset(m.data[i], 0, sizeof m.data[i]); }
        else if (coop_is_game_object(v)) m.objmask |= 1u << i;
    }
    g_xd_out_n++;
    g_xd_stats[0]++;
    static int ln;
    if (ln++ < 20) {
        float dmg = 0; memcpy(&dmg, &m.raw[2], 4);
        logf("coop: xd relay: %s hit on the joiner's clone queued (slot +0x%X dmg %.1f, ptr mask %x obj mask %x, ret %08x)",
             which, slot, dmg, m.ptrmask, m.objmask, a[0]);
    }
}
// GRENADE / BLAST DEATHS (owner: "enemies' death reaction from grenades"): the host remembers an enemy's
// last BLAST (vt+0x2C FUN_001df830 thiscall: hitvec*, dir*, dmg, vec*, p6, kind, falloff; RET 0x1C) and
// sends it with the death (CLKD cause 2); the joiner then kills its puppet with that same call (full damage,
// no falloff) instead of a bullet - the game's own blast death and ragdoll.
void coop_note_blast(uint32_t victim, uint32_t args)
{
    if (g_cfg.coop_role != 1 || victim == g_p10_gdst || args < 0x10000) return;
    uint32_t vt = 0; if (!coop_safe_copy(&vt, victim, 4) || vt != 0x0028C1E8) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)args;   // [0] ret, [1..7] args
    // play 20261113_212058: blasts reach vt+0x2C with args 7/8 = 0/1, 3/2 ... (never "falloff 3" as assumed -
    // 0 blasts were noted). A blast is the queued-blast apply FUN_001ce790 -> vt+0x2C, return address 0x1ce812.
    if (a[0] != 0x001CE812) return;
    int slot = -1;
    for (int q = 0; q < 32; q++) if (g_lasthit[q].body == victim) slot = q;
    if (slot < 0) slot = (int)(g_lasthit_w++ & 31);
    LastHit &lh = g_lasthit[slot]; lh.body = victim; lh.cause = 2; lh.ms = GetTickCount64();
    const int vi[3] = {1, 2, 4};
    for (int k = 0; k < 3; k++) if (!coop_safe_copy(lh.bv[k], a[vi[k]], 16)) memset(lh.bv[k], 0, 16);
    for (int k = 0; k < 7; k++) lh.braw[k] = a[1 + k];
    memcpy(lh.pt, lh.bv[0], 12);
    float l = sqrtf(lh.bv[1][0] * lh.bv[1][0] + lh.bv[1][1] * lh.bv[1][1] + lh.bv[1][2] * lh.bv[1][2]);
    for (int k = 0; k < 3; k++) lh.dir[k] = l > 1e-3f ? lh.bv[1][k] / l : 0.0f;
    static int bl;
    float dmg; memcpy(&dmg, &lh.braw[2], 4);
    if (bl++ < 20) logf("coop: kill dir: BLAST on %08x dmg %.1f kind %u falloff %u at %.1f %.1f %.1f", victim, dmg, lh.braw[5], lh.braw[6], lh.pt[0], lh.pt[1], lh.pt[2]);
}
extern "C" void coop_on_generic_damage(void)
{
    if (coop_is_self(g_xd_victim)) { g_dmg_skip = 1; return; }
    coop_note_blast(g_xd_victim, g_xd_args);
    g_dmg_skip = (g_p10_gdst && g_xd_victim == g_p10_gdst) ? 1 : 0;
    if (!g_dmg_skip && coop_puppet_immune(g_xd_victim, 2, g_xd_args)) { g_dmg_skip = 1; return; }
    if (g_dmg_skip) { log_shield_hit("generic FUN_001df830", g_xd_args, 7); coop_xd_capture(0x2C, g_xd_args, 7, "explosion/generic"); }
}
__declspec(naked) void coop_thunk_generic_damage()   // FUN_001df830 (vt+0x2C): bullets/generic/explosions
{
    __asm {
        pushad
        mov dword ptr [g_xd_victim], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_xd_args], eax
        call coop_on_generic_damage
        popad
        cmp dword ptr [g_dmg_skip], 0
        jne skipx
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_xd_resume]
    skipx:
        ret 0x1C
    }
}
volatile uint32_t g_sd_victim, g_sd_resume;   // (g_sd_args declared above)
// MELEE SYNC (owner: "check if melee attacks are synced"). vt+0x48 FUN_001dfa90 (thiscall: hitvec*, dir*,
// dmg, attacker; RET 0x10) = the players' melee strikes / takedowns on enemies (it ignores team-0 victims,
// so enemy melee never hurts a player - vanilla; enemies' close hits are bullets, already synced).
//  - JOINER: our player's melee hit on a PUPPET (skipped here by the puppet shield) -> "CLML" to the host
//    {host body, hitvec, dir, dmg}; the host applies it to its real enemy through vt+0x48 with the clone as
//    the attacker.
//  - HOST: a melee hit is an enemy's last hit (cause 3); on its death the joiner's puppet gets the same
//    vt+0x48 hit (the game's melee death) instead of a bullet.
void coop_melee_note(uint32_t victim, uint32_t args)
{
    if (args < 0x10000) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)args;   // [0] ret, [1] hitvec*, [2] dir*, [3] dmg, [4] attacker
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (g_cfg.coop_role == 2) {
        if (!me || a[4] != me || g_ml_out_n >= 4) return;
        // play 20261113_214731: g_hmap kept STALE pairs for a re-used body (801e57a0 -> 801e71e0, then
        // 801e53e0, already dead on the host) -> 3 of 6 melee hits were lost. The host body comes from the
        // enemy ID (the host's current enemy record with our puppet's id).
        uint32_t hb = 0, id = coop_enid_of(victim);
        for (int i = 0; i < 48 && id; i++) if (g_idhost[i].id == id) hb = g_idhost[i].host;
        if (!hb) { g_ml_stats[2]++; return; }
        MeleeMsg &m = g_ml_out[g_ml_out_n++];
        m.host_body = hb;
        if (!coop_safe_copy(m.hv, a[1], 16)) memset(m.hv, 0, 16);
        if (!coop_safe_copy(m.dir, a[2], 16)) { memset(m.dir, 0, 16); m.dir[2] = 1.0f; }
        memcpy(&m.dmg, (const void *)&a[3], 4);
        g_ml_stats[0]++;
        static int ml;
        if (ml++ < 30) logf("coop: melee sync: OUR melee hit on puppet %08x (host %08x) dmg %.1f -> host", victim, hb, m.dmg);
    } else if (g_cfg.coop_role == 1 && victim != g_p10_gdst) {
        uint32_t vt = 0; if (!coop_safe_copy(&vt, victim, 4) || vt != 0x0028C1E8) return;
        int slot = -1;
        for (int q = 0; q < 32; q++) if (g_lasthit[q].body == victim) slot = q;
        if (slot < 0) slot = (int)(g_lasthit_w++ & 31);
        LastHit &lh = g_lasthit[slot]; lh.body = victim; lh.cause = 3; lh.ms = GetTickCount64();
        if (!coop_safe_copy(lh.bv[0], a[1], 16)) memset(lh.bv[0], 0, 16);
        if (!coop_safe_copy(lh.bv[1], a[2], 16)) memset(lh.bv[1], 0, 16);
        memset(lh.bv[2], 0, 16);
        for (int k = 0; k < 4; k++) lh.braw[k] = a[1 + k];
        memcpy(lh.pt, lh.bv[0], 12);
        float l = sqrtf(lh.bv[1][0] * lh.bv[1][0] + lh.bv[1][1] * lh.bv[1][1] + lh.bv[1][2] * lh.bv[1][2]);
        for (int k = 0; k < 3; k++) lh.dir[k] = l > 1e-3f ? lh.bv[1][k] / l : 0.0f;
        static int hl;
        float dmg; memcpy(&dmg, (const void *)&a[3], 4);
        if (hl++ < 20) logf("coop: melee sync: melee hit on enemy %08x by %08x dmg %.1f (noted as its last hit)", victim, a[4], dmg);
    }
}
extern "C" void coop_on_stealth_damage(void)
{
    if (coop_is_self(g_sd_victim)) { g_dmg_skip = 1; return; }
    coop_melee_note(g_sd_victim, g_sd_args);
    g_dmg_skip = (g_p10_gdst && g_sd_victim == g_p10_gdst) ? 1 : 0;
    if (!g_dmg_skip && coop_puppet_immune(g_sd_victim, 3, g_sd_args)) { g_dmg_skip = 1; return; }
    if (g_dmg_skip) { log_shield_hit("stealth FUN_001dfa90", g_sd_args, 4); coop_xd_capture(0x48, g_sd_args, 4, "melee/directional"); }
}
__declspec(naked) void coop_thunk_stealth_damage()   // FUN_001dfa90 (vt+0x48): directional/stealth kills
{
    __asm {
        pushad
        mov dword ptr [g_sd_victim], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_sd_args], eax
        call coop_on_stealth_damage
        popad
        cmp dword ptr [g_dmg_skip], 0
        jne skips
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_sd_resume]
    skips:
        ret 0x10
    }
}
// debris/physics impact damage FUN_001dfc30 (pawn vt+0x24, called by the physics contact pass
// FUN_000e0aa0 with (contact, dir, dmg, other body); RET 0x10): puppets skip it on the joiner.
// DAY 11 FIX (playtest 20261112_205905, joiner invisible to the host): the debris thunk used to
// check ONLY coop_puppet_immune - which returns false for the clone (v == g_p10_gdst) and only
// applies on role == 2 - so on the HOST the clone took debris/physics-impact damage. The LAN
// drive hard-places the clone across a height drop (the Veblensk yard descent, ~13 s into the
// ghost route); the physics contact pass dealt a fatal impact hit, the death chain ran
// (watch2 stack: FUN_000e0aa0 -> FUN_001dfc30 -> FUN_002059a0 -> FUN_002055f0 -> life 1 ->
// FUN_001e68b0 -> life 2, brain freed), and the despawned body stopped being drawn.
volatile uint32_t g_pd24_victim, g_pd24_resume, g_pd24_skip;
extern "C" void coop_on_debris_damage(void)
{
    if (coop_is_self(g_pd24_victim)) { g_pd24_skip = 1; return; }
    if (g_p10_gdst && g_pd24_victim == g_p10_gdst) {
        static int ln;
        if (ln++ < 12) logf("coop: clone shield: debris/physics-impact hit on the clone skipped (puppet: real health is on the other machine)");
        g_pd24_skip = 1;
        return;
    }
    g_pd24_skip = coop_puppet_immune(g_pd24_victim, 1) ? 1 : 0;
}
__declspec(naked) void coop_thunk_debris_damage()
{
    __asm {
        pushad
        mov dword ptr [g_pd24_victim], ecx
        call coop_on_debris_damage
        popad
        cmp dword ptr [g_pd24_skip], 0
        jne skipd
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_pd24_resume]
    skipd:
        ret 0x10
    }
}
// (The day-11 fall / void death guards on FUN_00205b20 / FUN_002056a0 were removed on day 12: the
// CLONE DEATH GUARD (install_death_guard) covers those two and the other three death variants, and
// installed first, so these two only logged "bytes mismatch - not installed".)
// ===== SIGHT-RECORD TRACE (day 12, COOP_SIGHT_TRACE=1) =====
// How enemies PERCEIVE the player, the RE state: FUN_00195450 (143 bytes, VA 0x195450) is the
// single funnel for ALL awareness records - its only live caller is FUN_0019fea0 (distance
// weight) <- FUN_001a22b0 (noise broadcast; callers 1A811E = AI shout inside FUN_001a80a0,
// 1DBE06 = weapon fire). The XBE also holds a direct-apply wrapper FUN_001cc900 (thiscall:
// ECX = AI object, EDI = stimulus class, EBX = entity, stack = [weight(float), pos*];
// body: lea esi,[ecx+0x700]; push eax/edx; call FUN_00195450; ret 0x10) - but it has ZERO
// references anywhere in the image (no E8/E9, no stored pointer, not in any jump table):
// dead/outlined code, likely the outline of an inlined caller. FUN_00191590 (the awareness
// consumer) shows the slot layout: list base = link+0x700, per slot stride 0x20: +0x84 =
// position-cell id from FUN_0018c560(pawn pos +0xa0), +0x88 = entity; team check at
// entity+0x39C; it returns the entity's LIVE pos +0xa0..+0xac as the "seen" position.
// This trace logs every record that flows through the funnel with its caller chain, so a
// run where an enemy spots a silent player shows exactly which code produced the record
// (noise ret 1A231E vs anything else). Prologue 51 0F 57 C0 0F 2F 44 24 08 55
// (push ecx; xorps; comiss xmm0,[esp+8] = the weight>0 check; push ebp) - re-executed in
// full, resume site+0xA (E9 rel32 + 5 NOPs; the comiss cannot be split).
volatile uint32_t g_st_resume;
int g_st_logn;
extern "C" void coop_sight_trace(uint32_t esi, uint32_t edi, uint32_t ebx, uint32_t retaddr,
                                 uint32_t wbits, uint32_t posptr, const uint32_t *espptr)
{
    float weight;
    memcpy(&weight, &wbits, 4);
    if (!(weight > 0.0f) || g_st_logn >= 800) return;
    g_st_logn++;
    // Entry state (from FUN_0019fea0's call site, raw-decoded): ESI = the AI agent (pawn at
    // [agent], body at [pawn+0x8C], awareness list at agent+0x700), EBX = the entity body,
    // EDI = the broadcast distance class (1/2/3), [esp+4] = weight, [esp+8] = the entity body
    // again (its +0xA0 IS the position - the game passes the body as the position carrier).
    uint32_t pawn = 0, pawnbody = 0, ateam = 0x7FFFFFFF, kind = 0x7FFFFFFF, eteam = 0x7FFFFFFF;
    if (esi >= 0x80000000u && esi < 0x84000000u) {
        pawn = *(volatile uint32_t *)(uintptr_t)esi;
        if (pawn >= 0x80000000u && pawn < 0x84000000u) {
            pawnbody = *(volatile uint32_t *)(uintptr_t)(pawn + 0x8C);
            if (pawnbody >= 0x80000000u && pawnbody < 0x84000000u)
                ateam = *(volatile uint32_t *)(uintptr_t)(pawnbody + 0x39C);
        }
    }
    // sp10: EBX is the CALLER's source-position buffer (a stack address), not the entity; the entity
    // body is the stack arg [esp+8] = posptr
    float px = 0, py = 0, pz = 0, sx = 0, sy = 0, sz = 0;
    uint32_t ent = posptr;
    if (ent >= 0x80000000u && ent < 0x84000000u) {
        coop_safe_copy(&kind, ent + 0xC4, 4);
        coop_safe_copy(&eteam, ent + 0x39C, 4);
        float p3[3] = {0, 0, 0}; coop_safe_copy(p3, ent + 0xA0, 12); px = p3[0]; py = p3[1]; pz = p3[2];
    }
    { float s3[3] = {0, 0, 0}; if (ebx >= 0x10000) coop_safe_copy(s3, ebx, 12); sx = s3[0]; sy = s3[1]; sz = s3[2]; }
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    const char *who = ent == me ? " = OUR PLAYER" : (ent == g_p10_gdst ? " = THE CLONE" : "");
    logf("coop: sight: agent %08x pawn %08x <- ent %08x%s k %u te E%u/A%u dcls %u w %.2f pos %.1f %.1f %.1f srcpos %.1f %.1f %.1f (ret %08x)",
         esi, pawn, ent, who, kind, eteam, ateam, edi, weight, px, py, pz, sx, sy, sz, retaddr);
    if (g_st_logn <= 80 && espptr) log_stack_trace(espptr);   // full chain for the first records
}
__declspec(naked) void coop_thunk_sight_trace()
{
    __asm {
        pushad
        // pushad slot map (EAX pushed FIRST = highest address): [B+0x00]=EDI [B+0x04]=ESI
        // [B+0x0C]=origESP [B+0x10]=EBX [B+0x1C]=EAX; above: [B+0x20]=ret [B+0x24]=weight [B+0x28]=entity
        lea eax, [esp + 0x20]        // espptr = &retaddr (cdecl arg 7, pushed first)
        push eax
        push dword ptr [esp + 0x2C]  // entity (arg 6)
        push dword ptr [esp + 0x2C]  // weight (arg 5)
        push dword ptr [esp + 0x2C]  // retaddr (arg 4)
        push dword ptr [esp + 0x20]  // ebx = entity body (arg 3)
        push dword ptr [esp + 0x14]  // edi = distance class (arg 2)
        push dword ptr [esp + 0x1C]  // esi = the AI agent (arg 1)
        call coop_sight_trace
        add esp, 0x1C
        popad
        push ecx                     // re-execute FUN_00195450's 10-byte prologue
        xorps xmm0, xmm0
        comiss xmm0, dword ptr [esp + 8]
        push ebp
        jmp dword ptr [g_st_resume]
    }
}
void install_sight_trace(void)
{
    char e[8] = {0};
    if (!(GetEnvironmentVariableA("COOP_SIGHT_TRACE", e, sizeof e) && e[0] == '1')) return;
    uint32_t site = xbe_va(0x00195450);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[10] = {0x51, 0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0x44, 0x24, 0x08, 0x55};
    if (memcmp(code, kExpect, 10) != 0) { logf("coop: sight trace: 00195450 bytes mismatch - not installed"); return; }
    g_st_resume = site + 10;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_sight_trace - (site + 5));
    memcpy(code + 1, &rel, 4);
    for (int i = 5; i < 10; i++) code[i] = 0x90;
    logf("coop: sight trace installed at FUN_00195450 (COOP_SIGHT_TRACE: every awareness record + caller chain)");
}
// play219 (owner, Naszran Foundry): the JOINER crashed at 0x1af1a3 right as a destructible
// exploded - FUN_001af190 (AI agent update, EDI = agent) reads the agent body's current
// weapon [[[EDI+0x3AC]+0x8C]+0x29C] and its ammo object [+0xF4] without a null check; the
// joiner-side puppet 801e4120 had body+0x29C = 0. Guard: return when either is null (the
// function only refreshes a clip counter). Entry 8B 87 AC 03 00 00 is re-executed.
volatile uint32_t g_wg_resume, g_wg_skip, g_wg_edi, g_wg_hits;
extern "C" void coop_weapon_guard_check(void)
{
    g_wg_skip = 0;
    if (g_coop_teardown) { g_wg_skip = 1; return; }   // the level is being quit: no re-arm
    uint32_t edi = g_wg_edi;
    if (edi < 0x80000000 || edi >= 0x84000000) return;
    uint32_t ag = *(volatile uint32_t *)(uintptr_t)(edi + 0x3AC);
    uint32_t body = (ag >= 0x80000000 && ag < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(ag + 0x8C) : 0;
    uint32_t w = (body >= 0x80000000 && body < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(body + 0x29C) : 0;
    uint32_t am = (w >= 0x80000000 && w < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(w + 0xF4) : 0;
    if ((w < 0x80000000 || w >= 0x84000000) && body >= 0x80000000 && body < 0x84000000) {
        // play 23:04: skipping only this reader was not enough - FUN_00194be0 read the same
        // null weapon in the same AI pass (AV 0x194bfb). Re-arm the puppet HERE, before any
        // other reader runs, then let the function go on.
        for (int k = 0; k < g_pup_narm; k++)
            if (g_pup_arm[k].body == body && g_pup_arm[k].w) {
                *(volatile uint32_t *)(uintptr_t)(body + 0x29C) = g_pup_arm[k].w;
                w = g_pup_arm[k].w;
                am = *(volatile uint32_t *)(uintptr_t)(w + 0xF4);
                static int rl;
                if (rl++ < 10) logf("coop: weapon guard: puppet %08x lost its weapon - re-armed %08x at the AI update", body, w);
                break;
            }
    }
    if (am < 0x80000000 || am >= 0x84000000) {
        g_wg_skip = 1;
        if (g_wg_hits++ < 10) logf("coop: weapon guard: agent %08x body %08x has no weapon/ammo (w %08x ammo %08x) - clip refresh skipped", ag, body, w, am);
    }
}
__declspec(naked) void coop_thunk_weapon_guard()
{
    __asm {
        pushad
        mov dword ptr [g_wg_edi], edi
        call coop_weapon_guard_check
        popad
        cmp dword ptr [g_wg_skip], 0
        jne skipw
        mov eax, dword ptr [edi + 0x3AC]   // displaced: 8B 87 AC 03 00 00
        jmp dword ptr [g_wg_resume]
    skipw:
        ret
    }
}
// EXPLOSION LOG (destructible sync RE): FUN_001e0970 = the game's core explosion (fastcall,
// EAX = kind, [esp+8] = centre vec4*, XMM2 = radius; camera shake, sound slots, then a world
// query whose callback 0x1cda10 -> FUN_001cd7a0 queues a blast on every object in range).
// Logging only - the body runs unchanged. Env COOP_EXPLOG=0 off.
volatile uint32_t g_ex_resume, g_ex_eax, g_ex_ecx, g_ex_edx, g_ex_esp, g_ex_ebp; volatile float g_ex_r;
int g_pr_on = -1;   // prop sync (defined with it below)
bool coop_pj_is_replayed(uint32_t obj);
volatile uint32_t g_ex_skip, g_ex_replaying;
volatile int g_my_gren; uint64_t g_my_gren_ms;   // joiner: our own grenades in flight
g_ex_recent_t g_ex_recent[128]; uint32_t g_ex_rw;
// a recent explosion of this kind: within 2 m / 3 s (the same destructible going off on both copies),
// or at the SAME SPOT (< 0.3 m) within 180 s - play 20261112: level-script set pieces fire on each
// copy when ITS player reaches the trigger (7.5 s and 13 s apart), and the short window let the
// relay play them a second time on the other copy.
int coop_ex_find(uint32_t kind, const float c[3], uint8_t replay)
{
    uint64_t now = GetTickCount64();
    for (int i = 0; i < 128; i++) {
        const auto &e = g_ex_recent[i];
        if (!e.ms || e.replay != replay || e.kind != kind || now - e.ms > 180000) continue;
        float dx = e.c[0] - c[0], dy = e.c[1] - c[1], dz = e.c[2] - c[2], d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < 0.09f || (d2 < 4.0f && now - e.ms <= 3000)) return i;
    }
    return -1;
}
void coop_ex_note(uint32_t kind, const float c[3], uint8_t replay)
{
    auto &e = g_ex_recent[g_ex_rw++ & 127];
    e.kind = kind; e.c[0] = c[0]; e.c[1] = c[1]; e.c[2] = c[2]; e.ms = GetTickCount64(); e.replay = replay;
}
extern "C" void coop_on_explosion(void)
{
    static uint32_t n;
    g_ex_skip = 0;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_ex_esp;   // [0] ret, [1] p3 owner, [2] centre*, [3] dir*, [4..9] p6..p11
    uint32_t cp = a[2];
    float c[4] = {0, 0, 0, 0};
    if (cp >= 0x10000) coop_safe_copy(c, cp, 16);
    n++;
    { float *ea = g_ex_all[g_ex_all_n++ & 63]; ea[0] = c[0]; ea[1] = c[1]; ea[2] = c[2]; }
    if (n <= 600) logf("coop: EXPLOSION #%u kind %u at %.1f %.1f %.1f radius %.2f%s | ret %08x ecx %08x edx %08x p3 %08x p5 %08x p6 %08x p7 %08x",
                      n, g_ex_eax, c[0], c[1], c[2], g_ex_r, g_ex_replaying ? " (REPLAY from the peer)" : "",
                      a[0], g_ex_ecx, g_ex_edx, a[1], a[3], a[4], a[5]);
    if (n <= 600) {   // stack arg 7 = the object that exploded (props / flying pieces pass themselves, grenades 0)
        uint32_t so = a[7], vt = 0, k = 0, ty = 0; float q[3] = {0, 0, 0};
        if (so >= 0x80000000 && so < 0x84000000 && coop_safe_copy(&vt, so, 4)) {
            coop_safe_copy(&k, so + 0xC4, 4); coop_safe_copy(&ty, so + 0x118, 4); coop_safe_copy(q, so + 0xA0, 12);
            logf("coop: EXPLOSION #%u source %s %08x (vt %08x kind %u type %08x) at %.1f %.1f %.1f", n,
                 (k == 4 && vt == 0x0028ED98) ? "PROP" : (k == 3 ? "FLYING PIECE" : "object"), so, vt, k, ty, q[0], q[1], q[2]);
        } else logf("coop: EXPLOSION #%u source: no world object (a grenade, projectile or chained blast; arg %08x)", n, so);
    }
    if (g_ex_eax == 2 || g_ex_eax == 3) g_last_rocket_ms = GetTickCount64();   // rockets and grenades (local and replayed) - see coop_xd_capture
    // PROP EXPLOSIONS (pr2 joiner crash 0x1766e2): a destructible's own explosion (ret 0x1e41e4) after its
    // break. With prop sync both copies break the prop through the same damage, so each runs its own blast:
    // never relayed, never deduped (skipping it left the prop's debris queue with a null piece). Damage:
    // the joiner takes it here; the host does not CLXD-relay the clone's hit from it (same window as rockets).
    // (pr4: NOT 0x1e5b19 - that blast comes from a destructible of ANOTHER class (not vt 0028ED98, so not in
    // prop sync); its neighbours only break on the joiner through the relayed blast. Kept on the relay.)
    // pr6/pr7: with the player-attacker fix the joiner's prop now breaks from the replayed damage itself, so the
    // prop's own blast (ret 0x1e5b19) is local on both copies too (it went through the risky dedupe skip)
    if ((a[0] == 0x001E41E4 || a[0] == 0x001E5B19) && g_pr_on == 1) { g_last_rocket_ms = GetTickCount64(); return; }
    if (g_ex_replaying || !g_cfg.coop_role) return;
    // a ROCKET we only replayed for the eyes (projectile sync): its real explosion comes from the shooter's
    // copy through this relay -> no local blast (no double damage, no second fireball)
    if ((a[0] == 0x001E35B6 || a[0] == 0x001E3763) && coop_pj_is_replayed(g_ex_ebp)) {
        g_ex_skip = 1; g_ex_stats[3]++;
        static int pl;
        if (pl++ < 40) logf("coop: projectile sync: replayed %s %08x went off at %.1f %.1f %.1f - local blast skipped (the shooter's blast is relayed)", a[0] == 0x001E3763 ? "grenade" : "rocket", g_ex_ebp, c[0], c[1], c[2]);
        return;
    }
    // kind 13 (0xD) = a local effect only: FUN_001e0970 / FUN_001cd7a0 skip all damage for it. The
    // joiner makes one ~0.8 s after each host-ordered kill shot (co-op prop test: relayed to the host
    // as a blast the host never had) -> never relayed, never deduped.
    if (g_ex_eax == 0xD) return;
    // JOINER GRENADES: the explosion call carries no thrower (the grenade object 0x120 B has none
    // we could identify). The joiner's local enemy COPIES can throw grenades the host's enemies never
    // threw -> on the joiner a grenade explosion (FUN_001e3680, ret 0x1e3763) is real only when OUR
    // grenade count (player +0x286, md1: 3 -> 2 on a throw) dropped recently; the rest are skipped
    // (the host's real enemy grenades arrive through this relay).
    if (g_cfg.coop_role == 2 && a[0] == 0x001E3763) {
        if (g_my_gren > 0) g_my_gren--;
        else {
            g_ex_skip = 1; g_ex_stats[3]++;
            static int gl;
            if (gl++ < 10) logf("coop: explosion relay: grenade at %.1f %.1f %.1f not thrown by our player (a local enemy copy) - skipped", c[0], c[1], c[2]);
            return;
        }
    }
    // a local explosion the peer already sent us (the same destructible broke on both copies) -> skip ours
    if (coop_ex_find(g_ex_eax, c, 1) >= 0) {
        g_ex_skip = 1; g_ex_stats[3]++;
        logf("coop: explosion relay: local kind %u at %.1f %.1f %.1f duplicates a replayed one - skipped", g_ex_eax, c[0], c[1], c[2]);
        return;
    }
    coop_ex_note(g_ex_eax, c, 0);
    if (g_ex_out_n >= 4) return;
    ExMsg &m = g_ex_out[g_ex_out_n++];
    memset(&m, 0, sizeof m);
    m.kind = g_ex_eax; m.ecx = g_ex_ecx; m.edx = g_ex_edx; m.radius = g_ex_r;
    for (int k = 0; k < 4; k++) m.centre[k] = c[k];
    m.dir_ok = (a[3] >= 0x10000 && coop_safe_copy(m.dir, a[3], 16)) ? 1u : 0u;
    for (int k = 0; k < 9; k++) m.raw[k] = a[1 + k];
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    m.owner_kind = (a[1] && a[1] == me) ? 1u : ((a[1] && a[1] == g_p10_gdst) ? 2u : 0u);
}
// replay call: FUN_001e0970 with the sender's registers and 9 stack args (callee cleans 0x24)
volatile uint32_t g_exr_fn, g_exr_eax, g_exr_ecx, g_exr_edx, g_exr_esp; volatile float g_exr_r;
volatile uint32_t g_exr_args[9];
__declspec(naked) void coop_thunk_ex_replay()
{
    __asm {
        pushad
        mov dword ptr [g_exr_esp], esp
        push dword ptr [g_exr_args + 32]
        push dword ptr [g_exr_args + 28]
        push dword ptr [g_exr_args + 24]
        push dword ptr [g_exr_args + 20]
        push dword ptr [g_exr_args + 16]
        push dword ptr [g_exr_args + 12]
        push dword ptr [g_exr_args + 8]
        push dword ptr [g_exr_args + 4]
        push dword ptr [g_exr_args]
        movss xmm2, dword ptr [g_exr_r]
        mov eax, dword ptr [g_exr_eax]
        mov ecx, dword ptr [g_exr_ecx]
        mov edx, dword ptr [g_exr_edx]
        call dword ptr [g_exr_fn]
        mov esp, dword ptr [g_exr_esp]
        popad
        ret
    }
}
void coop_ex_apply(uint32_t pobj)
{
    if (pobj >= 0x80000000 && pobj < 0x84000000) {   // our grenade count (player +0x286): a drop = our throw
        static int lastc = -1;
        int c = *(volatile uint8_t *)(uintptr_t)(pobj + 0x286);
        uint64_t now = GetTickCount64();
        if (lastc >= 0 && c < lastc && lastc - c <= 3) { g_my_gren += lastc - c; g_my_gren_ms = now; }
        lastc = c;
        if (g_my_gren && now - g_my_gren_ms > 10000) g_my_gren = 0;
        {   // COOP_TEST_GRENADES=<n> (test, 20261209 mission 1 fence: the playtest's joiner blew the fuel prop with a grenade, a fresh
            // mission has none): our grenade count is topped up to n in a mission (a throw still counts as ours: the count drops first)
            static int tg = -2;
            if (tg == -2) { char e[8] = {0}; tg = GetEnvironmentVariableA("COOP_TEST_GRENADES", e, sizeof e) ? atoi(e) : 0; if (tg > 0) logf("coop: test: grenades topped up to %d (COOP_TEST_GRENADES)", tg); }
            if (tg > 0 && c < tg && coop_in_mission()) { static uint64_t tl; if (now - tl > 1500) { tl = now; *(volatile uint8_t *)(uintptr_t)(pobj + 0x286) = (uint8_t)tg; lastc = tg; } }
        }
    }
    if (!g_ex_in_n) return;
    if (pobj < 0x80000000 || pobj >= 0x84000000) { g_ex_in_n = 0; return; }
    if (!g_exr_fn) g_exr_fn = xbe_va(0x001E0970);
    for (int i = 0; i < g_ex_in_n; i++) {
        const ExMsg &m = g_ex_in[i];
        if (coop_ex_find(m.kind, m.centre, 0) >= 0) {   // it already went off here (the same destructible)
            g_ex_stats[3]++;
            logf("coop: explosion relay: peer kind %u at %.1f %.1f %.1f already happened here - dropped", m.kind, m.centre[0], m.centre[1], m.centre[2]);
            continue;
        }
        // ex1 replay crash (AV 0xcc22a): stack arg 1 is NOT an owner - FUN_001e0970 reads its +0xD0
        // (camera position, shake distance) and runs the world query on [arg+0x4960]: it is the
        // global world/camera object (801fd180 in both copies), passed through unchanged.
        uint32_t own = m.raw[0];
        uint32_t probe = 0;
        if (own < 0x80000000 || own >= 0x84000000 || !coop_safe_copy(&probe, own + 0x4960, 4)) {
            g_ex_stats[3]++; logf("coop: explosion relay: peer kind %u - world object %08x not readable here, dropped", m.kind, own); continue;
        }
        __declspec(align(16)) static float cen[4], dir[4];
        for (int k = 0; k < 4; k++) { cen[k] = m.centre[k]; dir[k] = m.dir[k]; }
        g_exr_args[0] = own;
        g_exr_args[1] = (uint32_t)(uintptr_t)cen;
        g_exr_args[2] = m.dir_ok ? (uint32_t)(uintptr_t)dir : m.raw[2];
        for (int k = 3; k < 9; k++) g_exr_args[k] = m.raw[k];
        // id4 (joiner AV 0x169a4c inside a replay): stack arg 7 = the exploding object. Props pass a
        // world object (same address on both copies), but chained blasts pass a pointer into the
        // SENDER's own process memory (03b425c0) - never dereference that here. Not a readable world
        // object on this copy -> 0, which is what grenades pass.
        {
            uint32_t so = g_exr_args[6], vt = 0;
            if (so && (so < 0x80000000 || so >= 0x84000000 || !coop_safe_copy(&vt, so, 4) || vt < 0x10000 || vt >= 0x00400000)) g_exr_args[6] = 0;
        }
        g_exr_eax = m.kind; g_exr_ecx = m.ecx; g_exr_edx = m.edx; g_exr_r = m.radius;
        // damage authority: the host relays its blast on our clone to the joiner (CLXD); the joiner
        // hurt itself locally with its own blast -> the replay must not queue a blast on the
        // victim whose damage already comes another way (joiner: our player; host: the clone)
        volatile uint8_t *pf = (volatile uint8_t *)(uintptr_t)(pobj + 0x201);   // player blast record +0x1E0, pending flag +0x21
        volatile uint8_t *cf = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? (volatile uint8_t *)(uintptr_t)(g_p10_gdst + 0x101) : nullptr;   // pawn record +0xE0
        uint8_t pf0 = *pf, cf0 = cf ? *cf : 1;
        coop_ex_note(m.kind, m.centre, 1);
        g_ex_replaying = 1;
        coop_thunk_ex_replay();
        g_ex_replaying = 0;
        g_ex_stats[2]++;
        const char *cleared = "";
        // play 20261113_202414 ("the joiner couldn't be hurt by enemy rocket explosions"): rockets now fly on
        // both copies and the replayed one has no local blast, so THIS replay is the joiner's only rocket
        // blast; the host never relayed one (6 rocket blasts cleared, 1 CLXD all session). A rocket (kind 2)
        // replay keeps the blast it queued on our player; the host does not relay rocket hits on the clone.
        if (g_cfg.coop_role == 2 && !pf0 && *pf && m.kind != 2 && m.kind != 3) { *pf = 0; cleared = " (our player's queued blast cleared: the host relays it)"; }
        else if (g_cfg.coop_role == 2 && !pf0 && *pf) cleared = m.kind == 2 ? " (ROCKET: our player takes this blast here)" : " (GRENADE: our player takes this blast here)";
        if (g_cfg.coop_role == 1 && cf && !cf0 && *cf) { *cf = 0; cleared = " (the clone's queued blast cleared: the joiner took it locally)"; }
        static int al;
        if (al++ < 300) logf("coop: explosion relay: replayed peer kind %u at %.1f %.1f %.1f radius %.2f owner %08x (kind %u)%s",
                            m.kind, m.centre[0], m.centre[1], m.centre[2], m.radius, own, m.owner_kind, cleared);
    }
    g_ex_in_n = 0;
    static uint32_t sl;
    if ((sl++ % 600) == 0) logf("coop: explosion relay: sent %u received %u replayed %u duplicates %u", g_ex_stats[0], g_ex_stats[1], g_ex_stats[2], g_ex_stats[3]);
}
__declspec(naked) void coop_thunk_explosion()
{
    __asm {
        pushad
        mov dword ptr [g_ex_eax], eax
        mov dword ptr [g_ex_ecx], ecx
        mov dword ptr [g_ex_edx], edx
        mov dword ptr [g_ex_ebp], ebp
        movss dword ptr [g_ex_r], xmm2
        lea eax, [esp + 0x20]
        mov dword ptr [g_ex_esp], eax
        sub esp, 16
        movups [esp], xmm2
        call coop_on_explosion
        movups xmm2, [esp]
        add esp, 16
        popad
        cmp dword ptr [g_ex_skip], 0
        jne skipex
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_ex_resume]
    skipex:
        ret 0x24
    }
}
// PROJECTILE SYNC (play 20261113_191753: "rockets / missiles are not synced"). Weapon fire type 3 ->
// FUN_001e8540 -> FUN_001e35f0 (thiscall ECX = the projectile pool: 16 slots, used flags +0x3720,
// kind +0x3680 + i*4 = EDI, object 0x120 B at pool + 0x2400 + i*0x120; stack: matrix* (start pose),
// velocity*, two type words; RET 0x10). Calls from FUN_001e8540 return to 0x1e8794 (player, EDI 3) or
// 0x1e8802 (AI, EDI 0/1) with EBX = the weapon context (owner = [[EBX+4]+0xF0]). The rocket flies in
// FUN_001e34c0 and explodes there (FUN_001e0970 kind 2, ret 0x1e35b6, EBP = the projectile).
// The clone fires rays only, so the peer never saw a rocket; the joiner's puppets fired their own.
//  - sender: a rocket of OUR player (both roles) or of a host enemy (host) -> "CLPJ" {matrix, velocity,
//    type words, kind}, sent 2x;
//  - suppressed: on the joiner every rocket whose owner is not our player (puppets: the host's real
//    one arrives); on the host a rocket of the clone;
//  - receiver: FUN_001e35f0 with the same values on our pool -> the same rocket flies here; the slot
//    it took is remembered as REPLAYED and its local explosion is skipped (the real blast arrives
//    through the explosion relay, whose damage rules already hold). Env COOP_PROJ_SYNC=0 = off.
   // fn 0 = rocket (FUN_001e35f0), 1 = grenade (FUN_001dd000: w1 = kind, w2 = flag)
int g_pj_on = -1;
volatile uint32_t g_pj_resume, g_pj_ecx, g_pj_edi, g_pj_ebx, g_pj_esp, g_pj_skip, g_pj_replaying;
volatile uint32_t g_gr_a, g_gr_resume;     // FUN_001e7b60 (grenade throw): EAX at entry = the thrower's anim instance ([EAX] = body)
// GRENADE LAUNCHER (two-PC play 20261117, owner: "the joiner doesn't spawn grenades from his grenade launcher"): the
// launcher fires through FUN_001e3000 (EAX = the weapon, the shooter at [weapon + 0xF0]; its only caller 0x1E896E in
// the weapon fire code), which spawns the grenade with FUN_001dd000 at 0x1E328A - a fourth call site the projectile
// sync did not hook. On the joiner the blast (FUN_001e3680, ret 0x1E3763) then failed the "our hand-grenade count
// dropped" test and was skipped as a local enemy copy's -> the host never got the joiner's launcher grenades. The
// call at 0x1E896E notes the weapon; 0x1E328A goes through the throw thunk; a launch of OUR player counts as ours.
volatile uint32_t g_gl_w, g_gl_fn;
uint32_t g_pj_pool;                                   // the last pool seen in a local call
PjMsg g_pj_out[8]; int g_pj_out_n; PjMsg g_pj_prev[8]; int g_pj_prev_n;
PjMsg g_pj_in[16]; int g_pj_in_n; uint32_t g_pj_seq, g_pj_last_in;
g_pj_rep_t g_pj_rep[16];
uint32_t g_pj_stats[4];                               // sent, suppressed, replayed, local blasts skipped
bool coop_pj_is_replayed(uint32_t obj)
{
    uint64_t now = GetTickCount64();
    for (int i = 0; i < 16; i++) if (g_pj_rep[i].obj == obj && now - g_pj_rep[i].ms < 20000) { g_pj_rep[i].obj = 0; g_pj_stats[3]++; return true; }
    return false;
}
extern "C" void coop_pj_check(void)
{
    g_pj_skip = 0;
    if (g_pj_on != 1 || !g_cfg.coop_role || g_pj_replaying) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_pj_esp;   // [0] ret, [1] matrix*, [2] velocity*, [3] w1, [4] w2
    uint32_t ret = a[0];
    bool gren = ret == 0x001E7BBC;
    // THROWN GRENADES (tt1 trace): FUN_001e32a0 (EBX = the grenade weapon, thrower = [EBX+0xF0]) ->
    // FUN_001dd000(matrix*, velocity*, kind, flag) with EDI = the pool [0x2D1998], RET 0x10; kind 3 = a player
    // (call 0x1e3464), 1 = an ally (0x1e348b), 0 = an enemy (0x1e34a8). Objects: pool + i*0x120, used flags +0x3700 (32).
    bool thrown = ret == 0x001E3469 || ret == 0x001E3490 || ret == 0x001E34AD;
    bool launched = ret == 0x001E328F;   // the grenade launcher (FUN_001e3000)
    if (ret != 0x001E8794 && ret != 0x001E8802 && !gren && !thrown && !launched) return;      // not a weapon rocket / grenade throw
    g_pj_pool = g_pj_ecx;
    uint32_t wctx = g_pj_ebx, w = 0, owner = 0;
    if (gren) {
        uint32_t ob = 0, vt = 0;
        if (coop_safe_copy(&ob, g_gr_a, 4) && coop_safe_copy(&vt, ob, 4) && (vt == 0x0028C1E8 || vt == 0x0028CFE0)) owner = ob;
        static int gl;
        if (gl++ < 12) logf("coop: projectile sync: GRENADE throw, EAX %08x -> thrower %08x", g_gr_a, owner);
    } else if (thrown) { coop_safe_copy(&owner, wctx + 0xF0, 4); gren = true; }
    else if (launched) { if (g_gl_w) coop_safe_copy(&owner, g_gl_w + 0xF0, 4); gren = true; thrown = true; }
    else { coop_safe_copy(&w, wctx + 4, 4); if (w) coop_safe_copy(&owner, w + 0xF0, 4); }
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    bool ours = owner && owner == me;
    if (launched && ours && g_cfg.coop_role == 2) { g_my_gren++; g_my_gren_ms = GetTickCount64(); }   // its blast is ours (the relay test)
    if (launched) { static int ll; if (ll++ < 20) logf("coop: projectile sync: LAUNCHER grenade of %08x (weapon %08x, %s)", owner, g_gl_w, ours ? "ours" : "not ours"); }
    if (!ours && (g_cfg.coop_role == 2 || owner == g_p10_gdst)) {
        g_pj_skip = 1; g_pj_stats[1]++;
        static int sl;
        if (sl++ < 30) logf("coop: projectile sync: local %s of %08x suppressed (%s)", gren ? "grenade" : "rocket", owner, g_cfg.coop_role == 2 ? "the host's real one is replayed here" : "the clone - the joiner's real one is replayed here");
        return;
    }
    if (g_pj_out_n >= 8) return;
    PjMsg &m = g_pj_out[g_pj_out_n++];
    m.seq = ++g_pj_seq; m.kind = g_pj_edi; m.w1 = a[3]; m.w2 = a[4]; m.fn = thrown ? 1u : 0u;
    if (!coop_safe_copy(m.mat, a[1], 64) || !coop_safe_copy(m.vel, a[2], 16)) { g_pj_out_n--; return; }
    g_pj_stats[0]++;
    static int ol;
    if (ol++ < 40) logf("coop: projectile sync: %s %s of %08x (kind %u) at %.1f %.1f %.1f vel %.1f %.1f %.1f -> peer",
                        ours ? "OUR" : "an enemy", gren ? "grenade" : "rocket", owner, m.kind, m.mat[12], m.mat[13], m.mat[14], m.vel[0], m.vel[1], m.vel[2]);
}
// play 20261113_202414 HOST CRASH 0x1e35f3: an entry hook at FUN_001e35f0 overwrote 0x1e35f3, which is
// the target of the function's own slot loop (jl 0x1e35f3 at 0x1e3605) -> with slot 0 busy the loop jumped
// into our JMP. The two weapon CALL sites (0x1e878f, 0x1e87fd: E8 rel32) now call this thunk instead;
// FUN_001e35f0 itself stays untouched (g_pj_resume = its entry).
__declspec(naked) void coop_thunk_grenade_throw()   // FUN_001e7b60 entry: 55 8B EC 83 E4 F0 re-executed (EAX kept)
{
    __asm {
        mov dword ptr [g_gr_a], eax
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_gr_resume]
    }
}
volatile uint32_t g_pj_resume_gr;
// GRENADE LAUNCHER, take 2 (two-PC play 20261117 -29: still "the joiner's launcher doesn't fire its round" - no
// "LAUNCHER grenade" line, FUN_001e3000 / 0x1E328A was not the launcher). The launcher's round: the weapon state
// machine (0x1EFBA7 / 0x1EFEAA / 0x1EFEC1) -> FUN_001e2b90 (EBX = the weapon context: shooter = [[EBX+4]+0xF0]; side
// 3 player / 1 ally / 0 enemy) -> FUN_001dce60 at 0x1E2D26 (stdcall 3 args, EDI = the pool [0x2D1998], ret 0xC) = the
// round. On the joiner a round of OUR player is counted in g_my_gren so its blast passes the explosion relay (it was
// skipped as "a local enemy copy's grenade" - the host never got it). The call itself runs unchanged.
volatile uint32_t g_glr_ebx, g_glr_fn;
extern "C" void coop_gl_round_check(void)
{
    if (g_cfg.coop_role != 2) return;
    uint32_t w = 0, owner = 0;
    if (!coop_safe_copy(&w, g_glr_ebx + 4, 4) || !coop_safe_copy(&owner, w + 0xF0, 4)) return;
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    bool ours = owner && owner == me;
    if (ours) { g_my_gren++; g_my_gren_ms = GetTickCount64(); }
    static int ll;
    if (ll++ < 20) logf("coop: projectile sync: LAUNCHER round of %08x (%s)", owner, ours ? "ours - its blast goes to the host" : "not ours");
}
__declspec(naked) void coop_thunk_gl_round()
{
    __asm {
        pushad
        mov dword ptr [g_glr_ebx], ebx
        call coop_gl_round_check
        popad
        jmp dword ptr [g_glr_fn]
    }
}
__declspec(naked) void coop_thunk_gl_fire()    // the call at 0x1E896E -> FUN_001e3000: note the weapon (EAX)
{
    __asm {
        mov dword ptr [g_gl_w], eax
        jmp dword ptr [g_gl_fn]
    }
}
__declspec(naked) void coop_thunk_throw()      // the thrown-grenade calls -> FUN_001dd000 (EDI )
{
    __asm {
        pushad
        mov dword ptr [g_pj_ecx], edi
        mov dword ptr [g_pj_edi], 0
        mov dword ptr [g_pj_ebx], ebx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pj_esp], eax
        call coop_pj_check
        popad
        cmp dword ptr [g_pj_skip], 0
        jne skipth
        jmp dword ptr [g_pj_resume_gr]
    skipth:
        ret 0x10
    }
}
__declspec(naked) void coop_thunk_projectile()
{
    __asm {
        pushad
        mov dword ptr [g_pj_ecx], ecx
        mov dword ptr [g_pj_edi], edi
        mov dword ptr [g_pj_ebx], ebx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pj_esp], eax
        call coop_pj_check
        popad
        cmp dword ptr [g_pj_skip], 0
        jne skippj
        jmp dword ptr [g_pj_resume]
    skippj:
        ret 0x10
    }
}
volatile uint32_t g_pjr_fn, g_pjr_ecx, g_pjr_edi, g_pjr_a[4], g_pjr_esp;
__declspec(naked) void coop_thunk_pj_replay()
{
    __asm {
        pushad
        mov dword ptr [g_pjr_esp], esp
        push dword ptr [g_pjr_a + 12]
        push dword ptr [g_pjr_a + 8]
        push dword ptr [g_pjr_a + 4]
        push dword ptr [g_pjr_a]
        mov ecx, dword ptr [g_pjr_ecx]
        mov edi, dword ptr [g_pjr_edi]
        call dword ptr [g_pjr_fn]
        mov esp, dword ptr [g_pjr_esp]
        popad
        ret
    }
}
void coop_pj_recv(const uint8_t *raw, int len)
{
    if (g_pj_on != 1 || len < 12) return;
    uint32_t n = *(const uint32_t *)(raw + 8);
    if (n > 16 || len < (int)(12 + n * sizeof(PjMsg))) return;
    const PjMsg *m = (const PjMsg *)(raw + 12);
    for (uint32_t i = 0; i < n && g_pj_in_n < 16; i++) {
        if (m[i].seq <= g_pj_last_in && g_pj_last_in - m[i].seq < 100000) continue;
        g_pj_last_in = m[i].seq;
        g_pj_in[g_pj_in_n++] = m[i];
    }
}
// PARTNER ROCKET SOUND, take 2 (owner two-PC play on -129: "rocket launcher make no sound"). In play the partner's rocket
// is NOT a ray of the partner's model: the peer's real rocket arrives as CLPJ (kind 3 = a player's) and is replayed here, so
// -129's ray hook never ran. The replay of a peer PLAYER rocket now sounds the partner model's rocket launcher: its weapon
// context [W+0xF4] (the pellet path's ctx: [ctx+4] = W), the emitter set up if empty (coop_partner_shot_sound, cat 3), then
// fired (coop_partner_sniper_sound). COOP_TEST_ROCKET_SND=<sec> (test): once at that time, as if a peer rocket came.
void coop_partner_rocket_replay_sound(void)
{
    uint32_t c = g_p10_gdst, W = 0, ctx = 0, back = 0;
    static uint32_t ln;
    if (c < 0x80000000 || c >= 0x84000000 || !coop_safe_copy(&W, c + 0x278 + 0x28, 4) || W < 0x80000000 || W >= 0x84000000) return;
    if (weapon_type(W) != 6) { if (ln++ < 8) logf("coop: partner rocket sound: a peer rocket, but the partner's model holds weapon type %d", weapon_type(W)); return; }
    if (!coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000 || !coop_safe_copy(&back, ctx + 4, 4) || back != W) {
        if (ln++ < 8) logf("coop: partner rocket sound: no weapon context (W %08x ctx %08x -> %08x)", W, ctx, back); return; }
    coop_partner_shot_sound(ctx, W);
    coop_partner_sniper_sound(ctx, W, c, GetTickCount64());
}
void coop_pj_step(void)   // every frame: send ours, replay the peer's
{
    {   static float ts = -2.0f; static bool done;
        if (ts < -1.0f) { char e[16] = {0}; ts = GetEnvironmentVariableA("COOP_TEST_ROCKET_SND", e, sizeof e) ? (float)atof(e) : -1.0f; }
        if (ts > 0.0f && !done && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) / 1000.0f >= ts) { done = true; logf("coop: partner rocket sound: TEST call"); coop_partner_rocket_replay_sound(); } }
    if (g_pj_on != 1 || !g_cfg.coop_role) return;
    if (g_pj_out_n || g_pj_prev_n) {
        struct { uint32_t magic, seq, n; PjMsg m[16]; } pk;
        pk.magic = 0x4A504C43; pk.seq = g_pj_seq; pk.n = 0;
        for (int i = 0; i < g_pj_prev_n; i++) pk.m[pk.n++] = g_pj_prev[i];
        for (int i = 0; i < g_pj_out_n; i++) pk.m[pk.n++] = g_pj_out[i];
        sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(PjMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        memcpy(g_pj_prev, g_pj_out, g_pj_out_n * sizeof(PjMsg)); g_pj_prev_n = g_pj_out_n; g_pj_out_n = 0;
    }
    if (!g_pj_in_n) return;
    uint32_t pool = g_pj_pool;
    if (!pool) pool = *(volatile uint32_t *)(uintptr_t)0x002D1998;   // not seen yet: the global projectile pool (FUN_001e8540 passes [0x2D1998])
    uint8_t used0[16] = {0};
    for (int i = 0; i < g_pj_in_n; i++) {
        const PjMsg &m = g_pj_in[i];
        bool gr = m.fn == 1;
        uint8_t g0[32] = {0};
        if (!coop_safe_copy(used0, pool + 0x3720, 16) || !coop_safe_copy(g0, pool + 0x3700, 32)) { logf("coop: projectile sync: pool %08x not readable - dropped", pool); break; }
        __declspec(align(16)) static float mat[16], vel[4];
        memcpy(mat, m.mat, 64); memcpy(vel, m.vel, 16);
        g_pjr_fn = xbe_va(gr ? 0x001DD000 : 0x001E35F0); g_pjr_ecx = pool; g_pjr_edi = gr ? pool : m.kind;
        g_pjr_a[0] = (uint32_t)(uintptr_t)mat; g_pjr_a[1] = (uint32_t)(uintptr_t)vel; g_pjr_a[2] = m.w1; g_pjr_a[3] = m.w2;
        g_pj_replaying = 1;
        coop_thunk_pj_replay();
        g_pj_replaying = 0;
        uint8_t used1[16] = {0}, g1[32] = {0}; coop_safe_copy(used1, pool + 0x3720, 16); coop_safe_copy(g1, pool + 0x3700, 32);
        uint32_t obj = 0;
        if (gr) { for (int k = 0; k < 32; k++) if (!g0[k] && g1[k]) { obj = pool + k * 0x120; break; } }
        else for (int k = 0; k < 16; k++) if (!used0[k] && used1[k]) { obj = pool + 0x2400 + k * 0x120; break; }
        if (obj) {
            int slot = 0; uint64_t oldest = ~0ull;
            for (int k = 0; k < 16; k++) { if (!g_pj_rep[k].obj) { slot = k; break; } if (g_pj_rep[k].ms < oldest) { oldest = g_pj_rep[k].ms; slot = k; } }
            g_pj_rep[slot].obj = obj; g_pj_rep[slot].ms = GetTickCount64();
        }
        g_pj_stats[2]++;
        if (!gr && m.kind == 3) coop_partner_rocket_replay_sound();   // the peer PLAYER's rocket: its launch sound at the partner's model
        static int rl;
        if (rl++ < 40) logf("coop: projectile sync: replayed the peer's %s (kind %u) at %.1f %.1f %.1f -> %s %08x",
                            gr ? "grenade" : "rocket", gr ? m.w1 : m.kind, m.mat[12], m.mat[13], m.mat[14], obj ? "flying as" : "NO free slot", obj);
    }
    g_pj_in_n = 0;
    static uint32_t fl;
    if ((fl++ % 1800) == 0 && (g_pj_stats[0] | g_pj_stats[2]))
        logf("coop: projectile sync: sent %u suppressed %u replayed %u local blasts skipped %u", g_pj_stats[0], g_pj_stats[1], g_pj_stats[2], g_pj_stats[3]);
}
void install_projectile_sync(void)
{
    char e[8] = {0};
    g_pj_on = (GetEnvironmentVariableA("COOP_PROJ_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_pj_on) { logf("coop: projectile sync: OFF (COOP_PROJ_SYNC=0)"); return; }
    uint32_t fn = xbe_va(0x001E35F0);
    uint32_t calls[6] = {xbe_va(0x001E878F), xbe_va(0x001E87FD), xbe_va(0x001E7BB7),            // rockets (player, AI), FUN_001e7b60
                         xbe_va(0x001E3464), xbe_va(0x001E348B), xbe_va(0x001E34A8)};           // thrown grenades (player, ally, enemy)
    uint32_t want[6] = {fn, fn, fn, xbe_va(0x001DD000), xbe_va(0x001DD000), xbe_va(0x001DD000)};
    for (int i = 0; i < 6; i++) {
        auto *c = (uint8_t *)(uintptr_t)calls[i];
        int32_t cur = 0; memcpy(&cur, c + 1, 4);
        if (c[0] != 0xE8 || calls[i] + 5 + cur != want[i]) { logf("coop: projectile sync: call site %08x is not a call to FUN_001e35f0 - not installed", calls[i]); g_pj_on = 0; return; }
    }
    {
        uint32_t g = xbe_va(0x001E7B60);
        auto *gc = (uint8_t *)(uintptr_t)g;
        static const uint8_t kG[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
        if (memcmp(gc, kG, 6) != 0) { logf("coop: projectile sync: 001e7b60 bytes mismatch - not installed"); g_pj_on = 0; return; }
        g_gr_resume = g + 6;
        gc[0] = 0xE9;
        int32_t grel = (int32_t)((uintptr_t)coop_thunk_grenade_throw - (g + 5));
        memcpy(gc + 1, &grel, 4);
        gc[5] = 0x90;
    }
    g_pj_resume = fn; g_pj_resume_gr = xbe_va(0x001DD000);
    {   // the grenade launcher round: 0x1E2D26 -> FUN_001dce60 (see coop_gl_round_check)
        uint32_t c = xbe_va(0x001E2D26);
        auto *pc = (uint8_t *)(uintptr_t)c;
        int32_t r = 0; memcpy(&r, pc + 1, 4);
        if (pc[0] == 0xE8 && c + 5 + r == xbe_va(0x001DCE60)) {
            g_glr_fn = xbe_va(0x001DCE60);
            int32_t n = (int32_t)((uintptr_t)coop_thunk_gl_round - (c + 5)); memcpy(pc + 1, &n, 4);
            logf("coop: projectile sync: grenade launcher round hooked (0x1e2d26 -> FUN_001dce60)");
        } else logf("coop: projectile sync: grenade launcher call site does not match - not hooked");
    }
    for (int i = 0; i < 6; i++) {
        auto *c = (uint8_t *)(uintptr_t)calls[i];
        int32_t rel = (int32_t)((uintptr_t)(i < 3 ? (void *)coop_thunk_projectile : (void *)coop_thunk_throw) - (calls[i] + 5));
        memcpy(c + 1, &rel, 4);
    }
    logf("coop: projectile sync installed at the weapon calls 0x1e878f / 0x1e87fd and the grenade throw 0x1e7bb7 (rockets and grenades fly on both copies; the thrower's blast is the real one)");
}
// COLLISION AXES GUARD (owner 20261205: a joiner on 0.9.9 crashed in mission 1, "UNHANDLED ACCESS_VIOLATION at 00069955",
// read of 036c0000 = the end of the game thread's stack). The game's shape-vs-shape test FUN_00071cc0 asks FUN_00071770 for
// the candidate separating directions (both shapes' own axes and their cross products, then the centre-to-centre line) and
// counts them as (end - buf) / 16. When every candidate is shorter than the game's epsilon - two shapes on the very same spot
// with parallel axes, or a shape at a broken (NaN) position - FUN_00071770 returns NULL: the count becomes -(buf / 16)
// (edi ffc9409f in the crash) and the projection loop FUN_00069930 walks up the stack until it faults. A count of 0 is no
// way out either: FUN_00071cc0 then reads its best axis through a NULL pointer. The original game never puts two shapes in
// one spot; in co-op something does (unknown yet). This hook is the LOGGED BACKSTOP and the probe: on NULL it hands the
// test one direction, straight up (the two shapes separate vertically), and logs both shapes and the characters standing
// at them, so the next report names the cause. COOP_SAT_GUARD=0 = off (the game's own behaviour).
static uint32_t g_sat_fn;          // FUN_00071770
static uint32_t g_sat_hits;
typedef uint32_t (__cdecl *SatAxesFn)(uint32_t out, uint32_t a, uint32_t b);
static void coop_sat_who(char *buf, size_t n, const float c[4])
{
    size_t bo = 0; buf[0] = 0;
    uint32_t list[24]; const char *tag[24]; int nl = 0;
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    for (uint32_t i = 0; i < ns && nl < 20; i++) { list[nl] = s[i]; tag[nl++] = "npc"; }
    if (g_p10_gdst) { list[nl] = g_p10_gdst; tag[nl++] = "PARTNER CLONE"; }
    if (g_coop_self_body) { list[nl] = g_coop_self_body; tag[nl++] = "self model"; }
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
    if (R >= 0x80000000 && R < 0x84000000 && coop_safe_copy(&me, R + 0x22980, 4) && me >= 0x80000000 && me < 0x84000000) { list[nl] = me; tag[nl++] = "OUR PLAYER"; }
    for (int i = 0; i < nl && bo + 120 < n; i++) {
        float p[3] = {0, 0, 0}; uint32_t vt = 0, team = 0, life = 0; float hp = 0;
        if (!coop_safe_copy(p, list[i] + 0xA0, 12)) continue;
        float dx = p[0] - c[0], dz = p[2] - c[2], dy = c[1] - p[1];
        if (!(dx * dx + dz * dz < 1.5f * 1.5f && dy > -1.0f && dy < 3.0f)) continue;
        coop_safe_copy(&vt, list[i], 4); coop_safe_copy(&team, list[i] + 0x39C, 4); coop_safe_copy(&life, list[i] + 0x384, 4); coop_safe_copy(&hp, list[i] + 0x2F0, 4);
        bo += snprintf(buf + bo, n - bo, " [%s %08x vt %08x team %u life %u hp %.2f at %.2f %.2f %.2f]", tag[i], list[i], vt, team, life, hp, p[0], p[1], p[2]);
    }
    if (!bo) snprintf(buf, n, " (no character within 1.5 m)");
}
extern "C" uint32_t __cdecl coop_sat_axes(uint32_t out, uint32_t a, uint32_t b)
{
    uint32_t end = ((SatAxesFn)(uintptr_t)g_sat_fn)(out, a, b);
    if (end) return end;
    g_sat_hits++;
    static int nl;
    if (nl < 40 || (g_sat_hits % 100) == 0) {
        nl++;
        float ca[4] = {0}, cb[4] = {0}; uint32_t ta = 0, tb = 0, ka = 0, kb = 0;
        coop_safe_copy(ca, a, 16); coop_safe_copy(cb, b, 16);
        coop_safe_copy(&ta, a + 0x88, 4); coop_safe_copy(&tb, b + 0x88, 4);
        coop_safe_copy(&ka, a + 0x8C, 4); coop_safe_copy(&kb, b + 0x8C, 4);
        char wa[700], wb[700]; coop_sat_who(wa, sizeof wa, ca); coop_sat_who(wb, sizeof wb, cb);
        logf("coop: COLLISION GUARD #%u: the game's shape test found no direction between shape %08x (type %u, %u axes, at %.3f %.3f %.3f) "
             "and shape %08x (type %u, %u axes, at %.3f %.3f %.3f) - the game would crash here; tested straight up instead | at A:%s | at B:%s",
             g_sat_hits, a, ta, ka, ca[0], ca[1], ca[2], b, tb, kb, cb[0], cb[1], cb[2], wa, wb);
        const uint32_t *sp = (const uint32_t *)_AddressOfReturnAddress();
        char rb[200]; int ro = 0, cnt = 0;
        for (int i = 0; i < 0x300 && cnt < 10 && ro < 160; i++) {
            uint32_t v = 0;
            if (!coop_safe_copy(&v, (uint32_t)(uintptr_t)(sp + i), 4)) break;
            if (v >= 0x00011000 && v < 0x00230000) { ro += snprintf(rb + ro, sizeof rb - ro, " %06x", v); cnt++; }
        }
        logf("coop: COLLISION GUARD #%u: game returns:%s", g_sat_hits, rb);
    }
    float *o = (float *)(uintptr_t)out;
    o[0] = 0.0f; o[1] = 1.0f; o[2] = 0.0f; o[3] = 0.0f;
    return out + 16;
}
// BROADPHASE GUARD (logged backstop; two-PC play 20261207, joiner AV 0x7c409 37 s after a pause-menu RESTART when the scripted
// barrel blast went off: FUN_0007c390 = the physics broadphase's per-object bounds update (thiscall ECX = the broadphase,
// args proxy, index; from FUN_0007c920's dirty-bit loop) read the proxy's shape [proxy+0x58] = 0 -> movaps [0+0x20]). The
// cause addressed is the stale prop / piece sync across the restart (coop_sync_flush); should a proxy without a shape still
// come here, it is logged and dropped the way the function drops an object with no bounds (its bit at +0x90 cleared,
// return 0). Entry hook, 55 8B EC 83 E4 F0 re-executed. COOP_BP_GUARD=0 = off.
volatile uint32_t g_bp_resume, g_bp_hits;
extern "C" void __cdecl coop_bp_null(uint32_t bp, uint32_t proxy, uint32_t idx)
{
    g_bp_hits++;
    uint32_t w = 0;
    if (coop_safe_copy(&w, bp + 0x90, 4) && w >= 0x80000000 && w < 0x84000000)
        *(volatile uint32_t *)(uintptr_t)(w + (idx >> 5) * 4) &= ~(1u << (idx & 31));
    if (g_bp_hits <= 20) logf("coop: broadphase guard: proxy %08x (index %u) has no shape (+0x58 = 0) - dropped from the update, no crash (%u so far)", proxy, idx, g_bp_hits);
}
__declspec(naked) void coop_thunk_bp_update()
{
    __asm {
        mov eax, dword ptr [esp + 4]
        test eax, eax
        jz shape_ok
        cmp dword ptr [eax + 0x58], 0
        je no_shape
    shape_ok:
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_bp_resume]
    no_shape:
        pushad
        push dword ptr [esp + 0x28]
        push eax
        push ecx
        call coop_bp_null
        add esp, 12
        popad
        xor eax, eax
        ret 8
    }
}
void install_bp_guard(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_BP_GUARD", e, sizeof e) && e[0] == '0') { logf("coop: broadphase guard OFF (COOP_BP_GUARD=0)"); return; }
    uint32_t site = xbe_va(0x0007C390);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: broadphase guard: 0007c390 bytes mismatch - not installed"); return; }
    g_bp_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_bp_update - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: broadphase guard installed at FUN_0007c390 (a physics proxy with no shape is logged and skipped)");
}
void install_sat_guard(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_SAT_GUARD", e, sizeof e) && e[0] == '0') { logf("coop: collision guard OFF (COOP_SAT_GUARD=0)"); return; }
    uint32_t c = xbe_va(0x00071CDF), fn = xbe_va(0x00071770);
    auto *pc = (uint8_t *)(uintptr_t)c;
    int32_t r = 0; memcpy(&r, pc + 1, 4);
    if (pc[0] != 0xE8 || c + 5 + r != fn) { logf("coop: collision guard: call site %08x is not a call to FUN_00071770 - not installed", c); return; }
    g_sat_fn = fn;
    int32_t n = (int32_t)((uintptr_t)coop_sat_axes - (c + 5)); memcpy(pc + 1, &n, 4);
    logf("coop: collision guard installed at 0x71cdf (FUN_00071cc0's direction list: an empty list is logged and tested straight up instead of crashing)");
}
// THROWABLE TRACE (grenade sync RE): FUN_001dce60 / FUN_001dd000 put a 0x120-byte object into the list at
// EDI (+0x3700 used flags x32, +0x3600 + i*4 = arg 3); grenades explode from that list (FUN_001e3680, EBP =
// the object). Log-only entry hooks (55 8B EC 83 E4 F0 re-executed; their loops jump back to +0x10).
volatile uint32_t g_tt_resume[2], g_tt_edi, g_tt_esp, g_tt_which;
extern "C" void coop_throw_trace(void)
{
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_tt_esp;   // [0] ret, [1] m*, [2] v*, [3] kind, [4]
    static int n;
    if (n++ < 60) {
        float m[16] = {0}, v[4] = {0};
        coop_safe_copy(m, a[1], 64); coop_safe_copy(v, a[2], 16);
        logf("coop: throw trace: %s ret %08x pool %08x kind %u a4 %u | at %.1f %.1f %.1f vel %.1f %.1f %.1f",
             g_tt_which ? "FUN_001dd000" : "FUN_001dce60", a[0], g_tt_edi, a[3], a[4], m[12], m[13], m[14], v[0], v[1], v[2]);
    }
}
#define COOP_TT_THUNK(NAME, IDX) __declspec(naked) void NAME() {     __asm pushad     __asm mov dword ptr [g_tt_edi], edi     __asm lea eax, [esp + 0x20]     __asm mov dword ptr [g_tt_esp], eax     __asm mov dword ptr [g_tt_which], IDX     __asm call coop_throw_trace     __asm popad     __asm push ebp     __asm mov ebp, esp     __asm and esp, 0xFFFFFFF0     __asm jmp dword ptr [g_tt_resume + IDX * 4] }
COOP_TT_THUNK(coop_thunk_tt0, 0)
COOP_TT_THUNK(coop_thunk_tt1, 1)
void install_throw_trace(void)
{
    char e[8] = {0};
    if (!(GetEnvironmentVariableA("COOP_THROW_TRACE", e, sizeof e) && e[0] == '1')) return;
    uint32_t va[2] = {0x001DCE60, 0x001DD000}; void *th[2] = {(void *)coop_thunk_tt0, (void *)coop_thunk_tt1};
    static const uint8_t k[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    for (int i = 0; i < 2; i++) {
        uint32_t s2 = xbe_va(va[i]); auto *c = (uint8_t *)(uintptr_t)s2;
        if (memcmp(c, k, 6) != 0) { logf("coop: throw trace: %08x mismatch", va[i]); continue; }
        g_tt_resume[i] = s2 + 6; c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)th[i] - (s2 + 5)); memcpy(c + 1, &rel, 4); c[5] = 0x90;
    }
    logf("coop: throw trace installed (COOP_THROW_TRACE=1)");
}
void install_explosion_log(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_EXPLOG", e, sizeof e) && e[0] == '0') return;
    uint32_t site = xbe_va(0x001E0970);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: explosion log: 001e0970 bytes mismatch - not installed"); return; }
    g_ex_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_explosion - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: explosion log installed at FUN_001e0970");
}
// vb1 (Veblensk, two copies, first run with the joiner's enemy sync alive there): JOINER AV at
// 0x5bb17 = FUN_0005bb10 entry (thiscall, RET 0x28) reading [ECX+4] with ECX = 0. Caller chain
// FUN_001aed40 (agent's 3 target slots) -> FUN_0019fcd0(registry object) -> here: a target-registry
// entry (*0x2D1988 +0xFB0 + idx*0xC, type 0) whose object pointer is NULL on the joiner (the
// registries of the two copies differ once trigger-spawned enemies diverge). The function's own
// invalid-input exit is "xor eax,eax; ret 0x28" - the guard takes it for a null this.
// Displaced: 83 EC 3C (sub esp,0x3C) 53 (push ebx) 57 (push edi) = 5 bytes, re-executed.
volatile uint32_t g_ng_resume, g_ng_hits;
void coop_melee_step(void)
{
    if (!g_cfg.coop_role) return;
    {   // COOP_MELEE_TEST=<sec> (joiner, test only): at that time hit the nearest puppet through its vt+0x48 with
        // OUR player as the attacker - what a real melee strike does (dmg 100)
        static int ms = -2;
        if (ms == -2) { char e[16] = {0}; ms = GetEnvironmentVariableA("COOP_MELEE_TEST", e, sizeof e) ? atoi(e) : -1; }
        uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
        if (ms > 0 && g_cfg.coop_role == 2 && me && g_coop_t0 && GetTickCount64() - g_coop_t0 > (uint64_t)ms * 1000) {
            uint32_t best = 0; float bd = 1e30f;
            for (int i = 0; i < g_pl_n; i++) {
                uint32_t b = g_pl[i].body; float hp = 0;
                if (!b || !g_pl[i].link || !coop_safe_copy(&hp, b + 0x2F0, 4) || !(hp > 0.0f)) continue;
                const volatile float *f = (const volatile float *)(uintptr_t)(b + 0xA0), *mf = (const volatile float *)(uintptr_t)(me + 0xA0);
                float d = (f[0] - mf[0]) * (f[0] - mf[0]) + (f[2] - mf[2]) * (f[2] - mf[2]);
                if (d < bd) { bd = d; best = b; }
            }
            if (best) {
                ms = -1;
                __declspec(align(16)) static float hv[4], dir[4];
                const volatile float *f = (const volatile float *)(uintptr_t)(best + 0xA0);
                hv[0] = f[0]; hv[1] = f[1] + 1.2f; hv[2] = f[2]; hv[3] = 1.0f;
                // from BEHIND: along the victim's facing (+0xF0) - FUN_001dfa90 deals 100 when dir . facing >= 0, else 50
                const volatile float *fw = (const volatile float *)(uintptr_t)(best + 0xF0);
                dir[0] = fw[0]; dir[1] = fw[1]; dir[2] = fw[2]; dir[3] = 0;
                float dmg = 100.0f;
                uint32_t vt = *(volatile uint32_t *)(uintptr_t)best;
                g_bk_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_bk_this = best;
                g_bk_a[0] = (uint32_t)(uintptr_t)hv; g_bk_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_bk_a[2], &dmg, 4); g_bk_a[3] = me;
                g_bk_a[4] = g_bk_a[5] = g_bk_a[6] = 0;
                logf("coop: melee test: our player hits puppet %08x (%.1f m) through vt+0x48", best, sqrtf(bd));
                coop_thunk_blast_kill();
            }
        }
    }
    if (g_cfg.coop_role == 2 && g_ml_out_n) {
        struct { uint32_t magic, seq, n; MeleeMsg m[4]; } mp;
        mp.magic = 0x4C4D4C43; mp.seq = 0; mp.n = (uint32_t)g_ml_out_n;
        memcpy(mp.m, g_ml_out, g_ml_out_n * sizeof(MeleeMsg));
        sendto(g_coop_sock, (const char *)&mp, 12 + mp.n * (int)sizeof(MeleeMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        g_ml_out_n = 0;
    }
    if (g_cfg.coop_role == 1 && g_ml_in_n) {
        for (int i = 0; i < g_ml_in_n; i++) {
            const MeleeMsg &m = g_ml_in[i];
            uint32_t b = m.host_body, vt = 0; float hp = 0;
            if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8 || !coop_safe_copy(&hp, b + 0x2F0, 4) || !(hp > 0.0f) || !g_p10_gdst) { g_ml_stats[2]++; continue; }
            __declspec(align(16)) static float hv[4], dir[4];
            memcpy(hv, m.hv, 16); memcpy(dir, m.dir, 16);
            g_bk_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_bk_this = b;
            g_bk_a[0] = (uint32_t)(uintptr_t)hv; g_bk_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_bk_a[2], &m.dmg, 4); g_bk_a[3] = g_p10_gdst;
            g_bk_a[4] = g_bk_a[5] = g_bk_a[6] = 0;
            coop_thunk_blast_kill();   // (vt+0x48)(4 args): the thunk restores ESP, so its 3 extra pushes are harmless
            g_ml_stats[1]++;
            static int al;
            if (al++ < 30) logf("coop: melee sync: applied the JOINER's melee on %08x dmg %.1f -> hp %.1f -> %.1f", b, m.dmg, hp, *(volatile float *)(uintptr_t)(b + 0x2F0));
        }
        g_ml_in_n = 0;
    }
}
// DESTRUCTIBLE SYNC (owner: "sync destructibles"). Destructible props (vt 0028ED98, kind 4; world objects at
// the SAME address on both copies) are split in parts (+0x1A0 = 12-byte part records starting with health,
// +0x1F5 = part count). They break only through their damage slots: vt+0x20 FUN_001e5710 (bullet, 7 args,
// RET 0x1C), vt+0x24 FUN_001e4dd0 (debris / physics impact, 4 args, RET 0x10), vt+0x2C FUN_001e5410 (blast,
// 7 args, RET 0x1C). Until now only explosions travelled; each copy broke props from its own local hits.
// HOST: every damage call on a prop runs and is sent ("CLRP"): slot + the args, each classified - a vector
// pointer goes as a 16-byte COPY (never a host address), a prop pointer raw (same address), a pawn pointer
// as "a pawn" (the joiner passes the host's clone there), other values raw.
// JOINER: its own damage calls on props are dropped (the joiner's shots reach the host as rays and break
// there); the host's are replayed on the same prop with the game's own call -> the same break, debris,
// sound. Env COOP_PROP_SYNC=0 = off.
   // pos: the prop's world position (identity check)   // kinds: 2 bits per arg (0 raw, 1 vec, 2 AI pawn, 3 player)
volatile uint32_t g_pr_resume[3], g_pr_ecx, g_pr_esp, g_pr_which, g_pr_skip, g_pr_replay;
PropMsg g_pr_out[16]; int g_pr_out_n;
PropMsg g_pr_in[32]; int g_pr_in_n;
uint32_t g_pr_stats[4];   // host sent, joiner dropped, joiner replayed, host overflow
__declspec(naked) void coop_thunk_player_damage()
{
    __asm {
        pushad
        mov dword ptr [g_pd_esp], esp
        push dword ptr [g_pd_att]
        push dword ptr [g_pd_p6]
        push dword ptr [g_pd_p5]
        push dword ptr [g_pd_dmg]
        push dword ptr [g_pd_part]
        push dword ptr [g_pd_vec]
        mov ecx, dword ptr [g_pd_this]
        call dword ptr [g_pd_fn]           // FUN_001ed990 (thiscall)
        mov esp, dword ptr [g_pd_esp]      // whatever its cleanup convention
        popad
        ret
    }
}
HitMsg g_hit_in[32]; int g_hit_in_n;
void coop_hit_recv(const HitMsg *h, int n)
{
    for (int i = 0; i < n && g_hit_in_n < 32; i++) {
        g_hit_in[g_hit_in_n] = h[i];
        // enemy identity: the host's attacker -> our enemy with the same id; not spawned here = any live
        // local enemy stands in (the damage is the host's decision and must still land)
        // play 20261113_191753 ("team ally still hurt the joiner"): the host's attacker was an ENEMY (801e4c60)
        // with no local pair; the stand-in loop took the first body with an enemy id - and squadmates get ids
        // too (801e39a0, spawn point 81a858a0) -> the joiner was "hit by an ally". Both the pair and the
        // stand-in must be HOSTILE to our player (team != ours: squad roster slot 3 = registry + 0x22980);
        // the stand-in is the nearest hostile soldier.
        uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0, myteam = 0;
        if (coop_safe_copy(&me, R + 0x22980, 4) && me) coop_safe_copy(&myteam, me + 0x39C, 4);
        auto hostile = [&](uint32_t b) -> bool {
            uint32_t t = myteam, vt = 0; float hp = 0;
            return b >= 0x80000000 && b < 0x84000000 && coop_safe_copy(&vt, b, 4) && vt == 0x0028C1E8 && b != g_p10_gdst &&
                   coop_safe_copy(&t, b + 0x39C, 4) && t != myteam && coop_safe_copy(&hp, b + 0x2F0, 4) && hp > 0.0f && hp < 1e30f;
        };
        uint32_t la = coop_host_to_local(h[i].attacker);
        if (la && !hostile(la)) la = 0;
        if (!la) {
            uint32_t s[16]; uint32_t ns = enemy_slots(s); float best = 1e30f;
            for (uint32_t k = 0; k < ns; k++) {
                if (!hostile(s[k])) continue;
                float d = 0.0f;
                if (me) { const volatile float *a2 = (const volatile float *)(uintptr_t)(s[k] + 0xA0), *b2 = (const volatile float *)(uintptr_t)(me + 0xA0);
                          float dx = a2[0] - b2[0], dz = a2[2] - b2[2]; d = dx * dx + dz * dz; }
                if (d < best) { best = d; la = s[k]; }
            }
        }
        g_hit_in[g_hit_in_n].attacker = la;   // 0 = no hostile soldier here: the hit is skipped (never an ally / a raw host address)
        g_hit_in_n++; g_hit_stats[1]++;
    }
    static int rl;
    if (rl++ < 10) logf("coop: hit relay: received %d host hit(s) (first from %08x dmg %.1f)", n, n ? h[0].attacker : 0, n ? h[0].dmg : 0.0f);
}
void coop_hit_apply(uint32_t pobj)
{
    if (g_cfg.coop_role != 2 || pobj < 0x80000000 || pobj >= 0x84000000) { g_hit_in_n = 0; return; }
    if (!g_pd_fn) g_pd_fn = xbe_va(0x001ED990);
    for (int i = 0; i < g_hit_in_n; i++) {
        const HitMsg &h = g_hit_in[i];
        uint32_t att = h.attacker;
        uint32_t al = (att >= 0x80000000 && att < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(att + 0x324) : 0;
        if (att < 0x80000000 || att >= 0x84000000 || *(volatile uint32_t *)(uintptr_t)att != 0x0028C1E8 || al < 0x10000) {
            static int sk;
            if (sk++ < 10) logf("coop: hit relay: SKIP host hit from %08x (vt %08x link %08x)", att,
                                (att >= 0x80000000 && att < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)att : 0, al);
            continue;
        }
        __declspec(align(16)) static float vec[4], pvec[4];   // movaps: 16-byte aligned
        for (int k = 0; k < 4; k++) { vec[k] = h.vec[k]; pvec[k] = h.pvec[k]; }
        uint8_t old4d = *(volatile uint8_t *)(uintptr_t)(al + 0x4D);
        *(volatile uint8_t *)(uintptr_t)(al + 0x4D) = 1;
        float before = *(volatile float *)(uintptr_t)(pobj + 0x2F0);
        // --hit-test-death: pin our hp to this hit's damage ONCE so the hit lands on
        // exactly 0 and trips FUN_001ed990's own death branch (HUD event 4, hp = 0,
        // then the link-vtable death dispatch (link vt+0x10)(5, vec, dmg, attacker)).
        static bool death_pinned = false;
        if (g_cfg.hit_test_death && !death_pinned) {
            death_pinned = true;
            before = h.dmg;
            *(volatile float *)(uintptr_t)(pobj + 0x2F0) = h.dmg;
            logf("coop: hit relay: TEST DEATH armed - hp pinned to %.1f for the incoming hit", h.dmg);
        }
        if (before - h.dmg <= 0.0f) {
            // forensics BEFORE the call: the death dispatch target, so a crash inside
            // it still leaves the addresses in the log
            uint32_t lnk = *(volatile uint32_t *)(uintptr_t)(pobj + 0x324);
            uint32_t lvt = (lnk >= 0x10000 && lnk < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)lnk : 0;
            uint32_t dfn = (lvt >= 0x10000 && lvt < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(lvt + 0x10) : 0;
            logf("coop: hit relay: DEATH predicted (hp %.1f - dmg %.1f); dispatch link %08x vt %08x vt+0x10 -> %08x",
                 before, h.dmg, lnk, lvt, dfn);
        }
        g_pd_this = pobj; g_pd_vec = (uint32_t)(uintptr_t)vec; g_pd_part = (uint32_t)(uintptr_t)pvec; g_pd_dmg = h.dmg;
        g_pd_p5 = h.p5; g_pd_p6 = h.p6; g_pd_att = att;
        coop_thunk_player_damage();
        *(volatile uint8_t *)(uintptr_t)(al + 0x4D) = old4d;
        g_hit_stats[2]++;
        if (*(volatile float *)(uintptr_t)(pobj + 0x2F0) <= 0.0f)
            logf("coop: hit relay: PLAYER DIED via relayed hit (attacker %08x dmg %.1f)", att, h.dmg);
        static uint32_t ln;
        if (ln++ < 30) logf("coop: hit relay: applied host hit from %08x dmg %.1f -> our health %.1f -> %.1f",
                            att, h.dmg, before, *(volatile float *)(uintptr_t)(pobj + 0x2F0));
    }
    g_hit_in_n = 0;
}

// --downed-at: the synthetic "host hit" (see the call site in the enemy-sync tick).
// Attacker = the clone-of-host body (its private aim link is the +0x324 we toggle,
// the same force-may-hurt trick coop_hit_apply uses), part/p5/p6 mirror the real
// relayed hits (0x80202FB0 / 4 / 4). hp is pinned to the dmg first so the downed
// guard sees a killing blow and clamps the call to leave hp = 1 (DOWNED; the
// death branch never runs).
// generic thiscall with 7 stack args; ESP restored after the call, so the callee's own
// cleanup convention (or a decompiler's short arg list) cannot unbalance the stack
volatile uint32_t g_c7_fn, g_c7_this, g_c7_a[7], g_c7_esp;
__declspec(naked) void coop_thunk_call7()
{
    __asm {
        pushad
        mov dword ptr [g_c7_esp], esp
        push dword ptr [g_c7_a + 24]
        push dword ptr [g_c7_a + 20]
        push dword ptr [g_c7_a + 16]
        push dword ptr [g_c7_a + 12]
        push dword ptr [g_c7_a + 8]
        push dword ptr [g_c7_a + 4]
        push dword ptr [g_c7_a + 0]
        mov ecx, dword ptr [g_c7_this]
        call dword ptr [g_c7_fn]
        mov esp, dword ptr [g_c7_esp]
        popad
        ret
    }
}
void coop_downed_test_fire(uint32_t pobj)
{
    uint32_t att = g_p10_gdst;
    if (att < 0x80000000 || att >= 0x84000000) return;
    if (g_cfg.downed_via_explosion) {
        // review test: a lethal hit through the player's EXPLOSION virtual (vt+0x2C =
        // FUN_001ed2b0), which the bullet clamp does not see -> the death backstop must
        // turn it into DOWNED. Disassembly (RET 0x1C = 7 args): [EBP+8] attacker (death
        // dispatch arg), [EBP+0xC] vec*, [EBP+0x10] dmg, [EBP+0x14] vec* (read at entry -
        // rv151 crashed with 0 there). Args (attacker, dir*, dmg, dir*, 0, kind 1, 0).
        static float dir[4] = {0.0f, 0.0f, 1.0f, 0.0f};
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)pobj;
        float before = *(volatile float *)(uintptr_t)(pobj + 0x2F0);
        float big = 100000.0f;
        g_c7_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x2C);
        g_c7_this = pobj;
        g_c7_a[0] = att; g_c7_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_c7_a[2], &big, 4);
        g_c7_a[3] = (uint32_t)(uintptr_t)dir; g_c7_a[4] = 0; g_c7_a[5] = 1; g_c7_a[6] = 0;
        coop_thunk_call7();
        logf("coop: downed test: synthetic EXPLOSION via vt+0x2C %08x (hp %.1f -> %.1f, downed %u)", g_c7_fn, before,
             *(volatile float *)(uintptr_t)(pobj + 0x2F0), g_coop_downed);
        return;
    }
    uint32_t al = *(volatile uint32_t *)(uintptr_t)(att + 0x324);
    if (al < 0x10000 || al >= 0x84000000) {
        logf("coop: downed test: no link on the clone attacker %08x (skip)", att);
        return;
    }
    uint8_t old4d = *(volatile uint8_t *)(uintptr_t)(al + 0x4D);
    *(volatile uint8_t *)(uintptr_t)(al + 0x4D) = 1;
    static float vec[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float before = *(volatile float *)(uintptr_t)(pobj + 0x2F0);
    *(volatile float *)(uintptr_t)(pobj + 0x2F0) = 26.0f;
    g_pd_this = pobj; g_pd_vec = (uint32_t)(uintptr_t)vec; g_pd_part = 0x80202FB0;
    g_pd_dmg = 26.0f; g_pd_p5 = 4; g_pd_p6 = 4; g_pd_att = att;
    coop_thunk_player_damage();
    *(volatile uint8_t *)(uintptr_t)(al + 0x4D) = old4d;
    logf("coop: downed test: synthetic hit from clone %08x (hp %.1f pinned -> %.1f)", att, before,
         *(volatile float *)(uintptr_t)(pobj + 0x2F0));
}
// joiner: replay each relayed explosion / melee hit through OUR player's own damage slot
// (+0x2C FUN_001ed2b0 / +0x48 FUN_001ed5d0): HUD, hit direction, health and - on a
// killing blow - the death dispatch, which the downed backstop turns into DOWNED.
// a body in the pawn manager's slot array (mgr+0x79BC) or one of ours (the clone / the self model / our player)
bool coop_is_live_pawn(uint32_t b, uint32_t pobj)
{
    if (b == g_p10_gdst || b == pobj || coop_is_self(b)) return true;
    if (b < 0x80000000 || b >= 0x84000000) return false;
    if (*(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8) return false;   // pawn vtable
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
    for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++)
        if (*(volatile uint32_t *)(uintptr_t)(arr + 4 * i) == b) return true;
    return false;
}
// the xd relay's SEH reporter: logs the exception code, the faulting address, the accessed address and the
// key registers, then executes the handler (the hit is skipped; see coop_xd_apply).
int coop_xd_seh_report(void *ep, uint32_t slot)
{
    EXCEPTION_POINTERS *p = (EXCEPTION_POINTERS *)ep;
    if (p && p->ExceptionRecord && p->ContextRecord) {
        CONTEXT *c = p->ContextRecord;
        logf("coop: xd relay: FAULT slot +0x%X code %08x at %08x access %08x | eax %08x ebx %08x ecx %08x edx %08x esi %08x edi %08x",
             slot, (uint32_t)p->ExceptionRecord->ExceptionCode, (uint32_t)(uintptr_t)p->ExceptionRecord->ExceptionAddress,
             (uint32_t)p->ExceptionRecord->ExceptionInformation[1],
             (uint32_t)c->Eax, (uint32_t)c->Ebx, (uint32_t)c->Ecx, (uint32_t)c->Edx, (uint32_t)c->Esi, (uint32_t)c->Edi);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
void coop_xd_apply(uint32_t pobj)
{
    if (g_cfg.coop_role != 2 || pobj < 0x80000000 || pobj >= 0x84000000) { g_xd_in_n = 0; return; }
    for (int i = 0; i < g_xd_in_n; i++) {
        const XdMsg &m = g_xd_in[i];
        if (g_coop_downed) continue;                       // a downed player takes no more damage
        if ((m.slot != 0x2C && m.slot != 0x48) || m.nargs > 7) continue;
        // the vector buffers MUST be 16-byte aligned: the melee path reads the dir with MOVAPS
        // (mov edx,[ebp+0xC]; movaps xmm1,[edx] at 0x001ed620) and a misaligned copy faults
        // (play 20261115 #13: joiner crash 0x1ed620 read ffffffff; the xd-test melee relay faulted
        // every time while the explosion slot applied fine). The pitfalls rule was already on the books.
        __declspec(align(16)) static float data[7][8];
        uint32_t args[7] = {0};
        for (uint32_t k = 0; k < m.nargs; k++) {
            uint32_t v = m.raw[k];
            if (m.objmask & (1u << k)) {
                if (v == m.host_clone) v = pobj;                         // the host's clone of us = us
                else if (v == m.host_player) v = g_p10_gdst;             // the host player = our clone of them
                else if (coop_host_to_local(v)) v = coop_host_to_local(v); // a host enemy = our enemy with the same id
                else if (!coop_is_game_object(v)) v = g_p10_gdst;        // unknown here: a valid pawn
                args[k] = v;
            } else if (m.ptrmask & (1u << k)) {
                memcpy(data[k], m.data[k], sizeof data[k]);
                args[k] = (uint32_t)(uintptr_t)data[k];
            } else args[k] = v;
        }
        // the vector slots must be pointers whatever the packet says (FUN_001ed2b0 reads
        // its dir* and vec* at entry; rv151/xd192 crashed on non-pointers there)
        const uint32_t need = m.slot == 0x2C ? 0x0Bu : 0x03u;
        for (int k = 0; k < 7; k++)
            if ((need & (1u << k)) && !(m.ptrmask & (1u << k))) {
                memset(data[k], 0, sizeof data[k]);
                data[k][2] = 1.0f;
                args[k] = (uint32_t)(uintptr_t)data[k];
            }
        // melee: FUN_001dfa90 reads the attacker (arg 4) +0x39c on a kill - never null
        // play 20261115 #13 (joiner crash 0x1ed620, read ffffffff, FUN_001ed5d0+0x50): the relayed melee's
        // ATTACKER is the host's enemy; when the g_hmap pair is missing or stale the raw / dead value went
        // in and the damage path chased garbage. The attacker must be a LIVE local pawn (the pawn manager's
        // slots) or one of ours; anything else = our clone (always valid).
        if (m.slot == 0x48 && !coop_is_live_pawn(args[3], pobj)) {
            static int ba; if (ba++ < 30) logf("coop: xd relay: melee attacker %08x is not a live local pawn - our clone stands in", args[3]);
            args[3] = g_p10_gdst;
        }
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)pobj;
        float before = *(volatile float *)(uintptr_t)(pobj + 0x2F0), dmg;
        memcpy(&dmg, &args[2], 4);
        g_c7_fn = *(volatile uint32_t *)(uintptr_t)(vt + m.slot);
        g_c7_this = pobj;
        for (int k = 0; k < 7; k++) g_c7_a[k] = args[k];
        // the relayed call itself runs under SEH on the joiner (the anim event guard's rule): a fault skips
        // THIS hit - a downed player is acceptable - instead of taking the whole session down. The exception
        // details are logged (the melee slot has faulted since the day-7 build - xd13: even the clean
        // --xd-test melee faulted while the explosion slot applies fine; play #13's joiner crash 0x1ed620
        // was the same fault unhandled).
        if (g_cfg.coop_role == 2) {
            __try { coop_thunk_call7(); }
            __except (coop_xd_seh_report(GetExceptionInformation(), m.slot)) {
                static int xf; if (xf++ < 30) logf("coop: xd relay: the applied %s hit FAULTED - skipped (the session lives)", m.slot == 0x2C ? "explosion" : "melee");
            }
        } else coop_thunk_call7();
        g_xd_stats[2]++;
        static int ln;
        if (ln++ < 30)
            logf("coop: xd relay: applied host %s hit (slot +0x%X fn %08x dmg %.1f) -> our health %.1f -> %.1f%s",
                 m.slot == 0x2C ? "explosion" : "melee", m.slot, g_c7_fn, dmg, before,
                 *(volatile float *)(uintptr_t)(pobj + 0x2F0), g_coop_downed ? " (DOWNED)" : "");
    }
    g_xd_in_n = 0;
}
// --xd-test N (host): N s after launch hit the joiner's clone through its explosion slot,
// 3 s later through its melee slot (attacker = the host player). The clone shield
// captures + skips both, so this exercises capture -> CLXD -> apply end to end.
void coop_xd_test(void)
{
    static int stage;
    if (stage >= 2 || !g_cfg.xd_test || g_cfg.coop_role != 1) return;
    uint32_t c = g_p10_gdst;
    if (c < 0x80000000 || c >= 0x84000000) return;
    int64_t t = (int64_t)(GetTickCount64() - g_coop_t0);
    if (t < (int64_t)g_cfg.xd_test * 1000 + stage * 3000) return;
    static float hv[4] = {0, 0, 0, 1}, dir[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    const float *cp = (const float *)(uintptr_t)(c + 0xA0);
    hv[0] = cp[0]; hv[1] = cp[1] + 1.0f; hv[2] = cp[2];
    uint32_t vt = *(volatile uint32_t *)(uintptr_t)c;
    uint32_t hostp = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    g_c7_this = c;
    for (int k = 0; k < 7; k++) g_c7_a[k] = 0;
    float d = stage == 0 ? 40.0f : 30.0f;
    { char e[24] = {0}; if (stage == 0 && GetEnvironmentVariableA("COOP_XD_DMG", e, sizeof e)) d = (float)atof(e); }   // test: lethal blast
    g_c7_fn = *(volatile uint32_t *)(uintptr_t)(vt + (stage == 0 ? 0x2C : 0x48));
    g_c7_a[0] = (uint32_t)(uintptr_t)hv; g_c7_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_c7_a[2], &d, 4);
    if (stage == 0) { g_c7_a[3] = (uint32_t)(uintptr_t)hv; g_c7_a[5] = 1; }
    else g_c7_a[3] = hostp;
    logf("coop: xd test: %s hit on the joiner's clone %08x via vt+0x%X (%08x)", stage == 0 ? "EXPLOSION" : "MELEE", c,
         stage == 0 ? 0x2C : 0x48, g_c7_fn);
    coop_thunk_call7();
    stage++;
}
// COOP_STEALTH_KILL_AT=<sec> (host test, owner 20261207: "when you melee an enemy unseen, it has a death animation" - the
// source for an OUT player's pose): at that time the nearest live enemy is killed from BEHIND through its own +0x48
// (FUN_001dfa90: a hit along the victim's look = the instakill branch -> FUN_00205c60, the death with styles 3 / 4 offered),
// attacker = our player. Then for 6 s every change of its link +0x324, life, the death controller's chosen style (+0x554,
// candidates +0x558 x [+0x57C]) and its animation clip (anim block +0x10) is logged.
// COOP_KILL_TEST=<s>,<s>,... (test, host; owner 20261208 "test kills" for the hot catch-up): at each time (seconds after
// the co-op start) the nearest live enemy dies through the game's own stealth instakill (vt+0x48 from behind, as
// coop_stealth_test) - a real death the enemy sync sees. Up to 16 times.
extern "C" void coop_kill_test(void)
{
    static float ts[16]; static int tn = -1, ti;
    if (tn < 0) {
        tn = 0; char e[256] = {0};
        if (GetEnvironmentVariableA("COOP_KILL_TEST", e, sizeof e)) for (char *p = e; *p && tn < 16;) { ts[tn++] = (float)atof(p); while (*p && *p != ',') p++; if (*p) p++; }
    }
    if (ti >= tn || g_cfg.coop_role != 1 || !g_coop_t0) return;
    uint64_t now = GetTickCount64();
    if ((float)(now - g_coop_t0) / 1000.0f < ts[ti]) return;
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (me < 0x80000000 || me >= 0x84000000) return;
    const volatile float *o = (const volatile float *)(uintptr_t)(me + 0xA0);
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
    uint32_t best = 0; float bd = 1e30f;
    for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++) {
        uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
        if (b < 0x80000000 || b >= 0x84000000 || b == me || b == g_p10_gdst || b == g_coop_self_body) continue;
        if (*(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8 || !is_enemy(b, me)) continue;
        if (*(volatile uint32_t *)(uintptr_t)(b + 0x384) != 0) continue;
        float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
        if (!(hp > 0.0f) || hp > 1e30f) continue;
        const volatile float *f = (const volatile float *)(uintptr_t)(b + 0xA0);
        float dx = f[0] - o[0], dz = f[2] - o[2], dd = dx * dx + dz * dz;
        if (dd < bd) { bd = dd; best = b; }
    }
    {   // COOP_KILL_FORM=1 (test, 20261211 formation crash): prefer the ONLY member (= leader) of a spawner formation while
        // another live enemy of that spawner (body +0x10 = the spawner, formation +0xA0) is outside it - the multiplier copy left leading
        // after its original went into combat. None yet = wait (checked every frame from that time on).
        static int kf = -1; if (kf < 0) { char e[8] = {0}; kf = GetEnvironmentVariableA("COOP_KILL_FORM", e, sizeof e) && e[0] == '1'; }
        uint32_t R = *(volatile uint32_t *)(uintptr_t)0x2D1988;
        for (int i = 0; kf && R >= 0x80000000 && R < 0x84000000 && i < 16; i++) {
            uint32_t ag = R + 0x2B00 + i * 0x1FE0, F = *(volatile uint32_t *)(uintptr_t)(ag + 0x1EF0);
            if (F < 0x80000000 || F >= 0x84000000) continue;
            uint32_t m = *(volatile uint16_t *)(uintptr_t)(F + 0x20), L = *(volatile uint32_t *)(uintptr_t)(F + 0x10);
            if (!m || (m & (m - 1)) || L != *(volatile uint32_t *)(uintptr_t)(ag + 0x8C)) continue;
            for (int k = 0; arr >= 0x80000000 && arr < 0x84000000 && k < 16; k++) {
                uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * k);
                if (b < 0x80000000 || b >= 0x84000000 || b == L || *(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8) continue;
                if (*(volatile uint32_t *)(uintptr_t)(b + 0x10) + 0xA0 != F || *(volatile uint32_t *)(uintptr_t)(b + 0x384) != 0) continue;   // body +0x10 = its spawner, formation at +0xA0
                float hp = *(volatile float *)(uintptr_t)(L + 0x2F0);
                if (*(volatile uint32_t *)(uintptr_t)(L + 0x384) != 0 || !(hp > 0.0f) || hp > 1e30f) continue;
                logf("coop: kill test: formation %08x - its only member %08x leads while %08x of the same spawner is outside it -> that leader is the target", F, L, b);
                best = L; bd = 0; break;
            }
            if (bd == 0) break;
        }
        if (kf && bd != 0) return;
    }
    {   // COOP_COPY_REUSE_TEST=1 (test, 20261212 same-address respawn): the target is the live ORIGINAL of a planned
        // enemy copy (once the body ring wraps, a copy can land on its dead original's address). None yet = wait.
        if (coop_copy_reuse_test()) {
            uint32_t pick = 0;
            for (int i = 0; i < g_copy_n && !pick; i++) {
                uint32_t b = g_copy[i].last_body;
                if (!g_copy[i].pend || b < 0x80000000 || b >= 0x84000000 || *(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8) continue;
                float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
                if (*(volatile uint32_t *)(uintptr_t)(b + 0x384) == 0 && hp > 0.0f && hp < 1e30f) pick = b;
            }
            if (!pick) return;
            logf("coop: kill test: %08x is the original of a planned copy -> the target", pick);
            best = pick; bd = 0;
        }
    }
    ti++;
    if (!best) { logf("coop: kill test #%d: no live enemy", ti); return; }
    alignas(16) static float hv[4] = {0, 0, 0, 1}, dir[4] = {0, 0, 1, 0};   // 16-aligned (movaps)
    const volatile float *f = (const volatile float *)(uintptr_t)(best + 0xA0), *F = (const volatile float *)(uintptr_t)(best + 0xF0);
    hv[0] = f[0]; hv[1] = f[1] + 1.2f; hv[2] = f[2];
    dir[0] = F[0]; dir[1] = F[1]; dir[2] = F[2];
    float d = 100.0f;
    uint32_t vt = *(volatile uint32_t *)(uintptr_t)best;
    g_c7_this = best;
    for (int k = 0; k < 7; k++) g_c7_a[k] = 0;
    g_c7_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48);
    g_c7_a[0] = (uint32_t)(uintptr_t)hv; g_c7_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_c7_a[2], &d, 4); g_c7_a[3] = me;
    logf("coop: kill test #%d: enemy %08x (id %08x) at %.1f %.1f %.1f, %.1f m away, dies now", ti, best, coop_enid_of(best), f[0], f[1], f[2], sqrtf(bd));
    coop_thunk_call7();
}
extern "C" void coop_stealth_test(void)   // C linkage: declared in coop.cpp's extern "C" block
{
    static int at = -2; static uint32_t victim; static uint64_t t_kill; static uint32_t brought; static uint64_t t_bring;
    if (at == -2) { char e[16] = {0}; at = GetEnvironmentVariableA("COOP_STEALTH_KILL_AT", e, sizeof e) ? atoi(e) : -1; }
    if (at < 0 || g_cfg.coop_role != 1 || !g_coop_t0) return;
    uint64_t now = GetTickCount64();
    if (!victim) {
        if (now - g_coop_t0 < (uint64_t)at * 1000) return;
        uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
        if (me < 0x80000000 || me >= 0x84000000) return;
        const volatile float *o = (const volatile float *)(uintptr_t)(me + 0xA0);
        uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
        uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
        uint32_t best = 0; float bd = 1e30f;
        for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++) {
            uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
            if (b < 0x80000000 || b >= 0x84000000 || b == me || b == g_p10_gdst || b == g_coop_self_body) continue;
            if (*(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8 || *(volatile uint32_t *)(uintptr_t)(b + 0x39C) == 0) continue;
            if (*(volatile uint32_t *)(uintptr_t)(b + 0x384) != 0) continue;
            float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
            if (!(hp > 0.0f) || hp > 1e30f) continue;
            const volatile float *f = (const volatile float *)(uintptr_t)(b + 0xA0);
            float dx = f[0] - o[0], dz = f[2] - o[2], dd = dx * dx + dz * dz;
            if (dd < bd) { bd = dd; best = b; }
        }
        if (!best) { static int nl; if (nl++ < 3) logf("coop: stealth test: no live enemy in the pawn list yet"); return; }
        {   // COOP_STEALTH_KILL_BRING=1: first move it 4 m in front of us, facing away (the death in the host's view), kill 1 s later
            static int bring = -1; if (bring < 0) { char e[8] = {0}; bring = GetEnvironmentVariableA("COOP_STEALTH_KILL_BRING", e, sizeof e) && e[0] == '1'; }
            if (bring && !brought) {
                const volatile float *mf = (const volatile float *)(uintptr_t)(me + 0x90);
                float fx = mf[0], fz = mf[2], fl = sqrtf(fx * fx + fz * fz);
                if (fl > 0.1f) { fx /= fl; fz /= fl; }
                volatile float *ft = (volatile float *)(uintptr_t)(best + 0xA0), *sn = (volatile float *)(uintptr_t)(best + 0x190);
                float to[3] = {o[0] + 4.0f * fx, o[1], o[2] + 4.0f * fz};
                for (int k = 0; k < 3; k++) { float d = to[k] - ft[k]; ft[k] += d; sn[k] += d; }
                brought = best; t_bring = now;
                logf("coop: stealth test: enemy %08x brought to %.1f %.1f %.1f (4 m in front of us)", best, to[0], to[1], to[2]);
                return;
            }
            if (bring && (best != brought || now - t_bring < 1000)) return;
        }
        alignas(16) static float hv[4] = {0, 0, 0, 1}, dir[4] = {0, 0, 1, 0};   // 16-aligned: the game loads them with movaps (sk1 crashed at 0x1dfaaf)
        const volatile float *f = (const volatile float *)(uintptr_t)(best + 0xA0), *F = (const volatile float *)(uintptr_t)(best + 0xF0);
        hv[0] = f[0]; hv[1] = f[1] + 1.2f; hv[2] = f[2];
        dir[0] = F[0]; dir[1] = F[1]; dir[2] = F[2];   // along its own look: from behind
        float d = 100.0f;
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)best;
        g_c7_this = best;
        for (int k = 0; k < 7; k++) g_c7_a[k] = 0;
        g_c7_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48);
        g_c7_a[0] = (uint32_t)(uintptr_t)hv; g_c7_a[1] = (uint32_t)(uintptr_t)dir; memcpy((void *)&g_c7_a[2], &d, 4); g_c7_a[3] = me;
        logf("coop: stealth test: killing enemy %08x from behind (%.1f m away, hp %.1f, class +394 %u) via vt+0x48 (%08x)", best, sqrtf(bd),
             *(volatile float *)(uintptr_t)(best + 0x2F0), *(volatile uint32_t *)(uintptr_t)(best + 0x394), g_c7_fn);
        coop_thunk_call7();
        victim = best; t_kill = now;
    }
    if (now - t_kill > 6000) return;
    uint32_t link = 0, life = 0, st = 0xFFFFFFFF, n = 0, cand[8] = {}, clip = 0; float hp = 0, ct = 0;
    coop_safe_copy(&link, victim + 0x324, 4); coop_safe_copy(&life, victim + 0x384, 4); coop_safe_copy(&hp, victim + 0x2F0, 4);
    if (link >= 0x80000000 && link < 0x84000000) {
        coop_safe_copy(&st, link + 0x554, 4); coop_safe_copy(&n, link + 0x57C, 4); if (n > 8) n = 8; coop_safe_copy(cand, link + 0x558, 32);
    }
    uint32_t blk = coop_anim_blk(victim);
    if (blk) { coop_safe_copy(&clip, blk + 0x10, 4); coop_safe_copy(&ct, blk + 0x14, 4); }
    static uint32_t l_link, l_life, l_st, l_clip; static int lines;
    if ((link != l_link || life != l_life || st != l_st || clip != l_clip) && lines++ < 80)
        logf("coop: stealth test: +%.2f s victim %08x link %08x life %u hp %.1f | death style %d of [%u: %u %u %u %u %u %u] | clip %08x t %.2f",
             (now - t_kill) / 1000.0f, victim, link, life, hp, (int)st, n, cand[0], cand[1], cand[2], cand[3], cand[4], cand[5], clip, ct);
    l_link = link; l_life = life; l_st = st; l_clip = clip;
}
void install_damage_hook(void)
{
    uint32_t site = xbe_va(0x001E74B0);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: 001e74b0 bytes mismatch; no hit relay"); return; }
    g_dmg_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_pawn_damage - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: hit relay: pawn damage hook installed at FUN_001e74b0");
}

// ---- DOWNED guard: entry hook on FUN_001ed990 (the player damage fn, 55 8B EC
// 83 E4 F0, resume +6). Killing blows on OUR player are clamped in the call's own
// damage argument so hp lands on exactly 1: the death branch (hp <= 0 -> the
// frozen death screen) never runs and the game keeps ticking. g_coop_downed is
// the spectator trigger. See the DOWNED block above coop_on_player_update.
volatile uint32_t g_pdh_victim, g_pdh_args;
volatile void *g_pdh_resume;
// THE CO-OP DIFFICULTY (owner 20261118, the lobby redesign: "Coop: the regular difficulties plus changes for co-op. For now a
// damage multiplier for the players, they receive more damage: Normal 1.5x, Hard 2.0x, Black Ops 2.5x"; Easy stays 1x).
// With the host's DIFFICULTY = CO-OP (g_coop_diffmode_on, synced to the joiner) the damage OUR player takes is scaled by
// the mission's difficulty (game +0x2014C: 0 easy, 1 normal, 2 hard, 3 black ops) - bullets in the downed hook
// (FUN_001ed990, arg 3, before the killing-blow clamp) and explosions / generic damage in a hook on FUN_001ed2b0 (the
// player's +0x2C: hitvec*, dir*, dmg, ...). Each copy scales its own player, so it counts once.
float coop_diff_damage_mul(void)
{
    if (!g_cfg.coop_role || !g_coop_diffmode_on) return 1.0f;
    uint32_t game = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
    if (game < 0x80000000 || game >= 0x84000000) return 1.0f;
    int d = *(volatile int *)(uintptr_t)(game + 0x2014C);
    static const float mul[4] = {1.0f, 1.5f, 2.0f, 2.5f};
    return d >= 0 && d < 4 ? mul[d] : 1.0f;
}
void coop_diff_scale(uint32_t victim, volatile uint32_t *dmg_slot, const char *what)
{
    float m = coop_diff_damage_mul();
    if (m == 1.0f || victim < 0x80000000 || victim >= 0x84000000) return;
    uint32_t po = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (!po || victim != po) return;
    float d = *(volatile float *)dmg_slot;
    if (!(d > 0.0f) || d > 1.0e6f) return;
    *(volatile float *)dmg_slot = d * m;
    static int n; if (n++ < 20) logf("coop: co-op difficulty: %s damage on our player %.1f x %.1f = %.1f", what, d, m, d * m);
}
volatile uint32_t g_xdm_victim, g_xdm_args, g_xdm_resume;
extern "C" void coop_on_player_blast(void)
{
    volatile uint32_t *a = (volatile uint32_t *)(uintptr_t)g_xdm_args;   // [0] ret, [1] hitvec*, [2] dir*, [3] dmg
    coop_diff_scale(g_xdm_victim, &a[3], "blast");
}
__declspec(naked) void coop_thunk_player_blast()
{
    __asm {
        pushad
        mov dword ptr [g_xdm_victim], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_xdm_args], eax
        call coop_on_player_blast
        popad
        push ebp                           // displaced: 55
        mov ebp, esp                       // displaced: 8B EC
        and esp, 0xFFFFFFF8                // displaced: 83 E4 F8
        jmp dword ptr [g_xdm_resume]
    }
}
// THE SPECIAL WEAPONS SWITCH (owner 20261118: "the game unlocks silver and gold weapons after clearing a level on certain
// difficulties; the host can choose to turn that on or off"). The level start (FUN_001ede.., world state 0xE) sets world
// +0x5CB0 (SILVER: the last mission finished at this difficulty or a harder one, or playing Black Ops) and +0x5CB1 (GOLD:
// Black Ops finished, or playing Black Ops) from the player's own profile, then reads +0x5CB0 at 0x1EE201. With the host's
// SPECIAL WEAPONS = OFF (g_coop_special_on = 0) both flags are cleared right there on both copies; ON keeps the game's
// rule (each player's own unlocks). Displaced at 0x1EE1FF: 33 C9 (xor ecx, ecx) 8A AD B0 5C 00 00 (mov ch, [ebp+0x5cb0]).
volatile uint32_t g_spw_resume, g_spw_clear;
extern "C" void coop_special_check(void)
{
    g_spw_clear = (g_cfg.coop_role && !g_coop_special_on) ? 1 : 0;
    static int n; if (g_spw_clear && n++ < 20) logf("coop: special weapons OFF (the host's lobby option) - this level's silver / gold flags cleared");
}
__declspec(naked) void coop_thunk_special()
{
    __asm {
        pushad
        call coop_special_check
        popad
        cmp dword ptr [g_spw_clear], 0
        je keep
        mov byte ptr [ebp + 0x5CB0], 0
        mov byte ptr [ebp + 0x5CB1], 0
    keep:
        xor ecx, ecx
        mov ch, byte ptr [ebp + 0x5CB0]
        jmp dword ptr [g_spw_resume]
    }
}
// REACTION A/B (owner 20261119: "Yes, run the A/B" / "Keep hunting"): COOP_REACT_SCALE=<x> (test only, every role) points
// the IN-COMBAT 1.0 s waits at our own copy divided by x - the shared 1.0 constant (0x295C74) is untouched: 0x1AA7DB and
// 0x1AA8E5 addss (FUN_001AA7A0, the attack behaviour update: the re-attack cooldown "now + 1.0" after each attack stop)
// and 0x19C084 movss (FUN_0019BFB0: node 0x23's hold, entry [0] = 1.0 / [1] = now + 1.0). The spawn-entry run (stack
// 22/16/17/C until the post) is level scripting and stays. (Round 1 sites 0x1AA236 / 0x1894DF / 0x1A3524 had no effect.)
// CO-OP DIFFICULTY (owner 20261119: "Try it in a playtest"): the redirect is always installed and reads 1.0 (= the game's
// own value) until the session's DIFFICULTY is CO-OP; then coop_react_tick sets 1 / 1.5 (COOP_REACT_SCALE=<x> overrides
// the 1.5 and applies in any mode; COOP_REACT=0 = not installed).
float g_rs_one = 1.0f;
float g_rs_force;
// LIVE BODY IN THE FREE POOL (two-PC play 20261120, owner: "one enemy disappeared on the host", "vanished mid-fight"):
// three times a copy spawn took the BODY of a live enemy (801e71e0 alive at 91.2 s -> the copy at 91.85 s, 801e5f20 at
// 210.15, 801e62e0 at 212.17; different brains, different spawners): the factory takes the first entry of the FREE body
// pool (mgr +0x79A0: [+4] count, [+0xC] array) - a live body was still listed there (freed twice: a corpse-cleanup race
// the copies' churn brings out). Every frame (both roles): a free-pool entry that is also in the ACTIVE pawn list (mgr
// +0x79B0, array +0x79BC) is cleared, so no spawn can take a live body. COOP_POOL_GUARD=0 = off.
void coop_free_pool_guard(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_POOL_GUARD", e, sizeof e) && e[0] == '0'); }
    if (!on) return;
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    if (mgr < 0x80000000 || mgr >= 0x84000000) return;
    uint32_t fcnt = 0, farr = 0, acnt = 0, aarr = 0;
    if (!coop_safe_copy(&fcnt, mgr + 0x79A4, 4) || !coop_safe_copy(&farr, mgr + 0x79AC, 4) ||
        !coop_safe_copy(&acnt, mgr + 0x79B4, 4) || !coop_safe_copy(&aarr, mgr + 0x79BC, 4)) return;
    if (fcnt == 0 || fcnt > 64 || acnt == 0 || acnt > 64 || farr < 0x80000000 || farr >= 0x84000000 || aarr < 0x80000000 || aarr >= 0x84000000) return;
    uint32_t act[64]; if (!coop_safe_copy(act, aarr, acnt * 4)) return;
    uint32_t fr[64]; if (!coop_safe_copy(fr, farr, fcnt * 4)) return;
    for (uint32_t i = 0; i < fcnt; i++) {
        uint32_t b = fr[i];
        if (b < 0x80000000 || b >= 0x84000000) continue;
        bool live = false;
        for (uint32_t k = 0; k < acnt; k++) if (act[k] == b) { live = true; break; }
        if (!live) continue;
        float hp = 0.0f; uint32_t life = 9;
        coop_safe_copy(&hp, b + 0x2F0, 4); coop_safe_copy(&life, b + 0x384, 4);
        if (!(hp > 0.0f) || life > 1) continue;   // a corpse may sit in both lists while it is cleaned up - only LIVE bodies
        *(volatile uint32_t *)(uintptr_t)(farr + 4 * i) = 0;
        static int ln;
        if (ln++ < 60) logf("coop: free pool guard: live body %08x (hp %.0f, life %u) was still in the FREE body pool (entry %u / %u) - removed so no spawn takes it",
                            b, hp, life, i, fcnt);
    }
}
void coop_noise_dump(void)   // once per level: the weapon noise classes (0xB ) and our weapon's type
{
    static uint64_t done_part = 1;
    if (done_part == g_part_ms) return;
    uint32_t tbl = *(volatile uint32_t *)(uintptr_t)0x2D680C;
    if (tbl < 0x10000 || tbl >= 0x84000000) return;
    done_part = g_part_ms;
    char b[420]; int o = 0;
    for (int k = 0; k < 40 && o < 400; k++) { uint32_t v = 0; coop_safe_copy(&v, tbl + k * 4, 4); o += snprintf(b + o, sizeof b - o, " %d:%x", k, v); }
    uint32_t po = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0, W = 0;
    if (po >= 0x80000000 && po < 0x84000000) W = *(volatile uint32_t *)(uintptr_t)(po + 0x278 + 0x28);
    int ty = (W >= 0x80000000 && W < 0x84000000) ? (int)*(volatile int8_t *)(uintptr_t)W : -1;
    logf("coop: perception: weapon noise classes (table %08x; 0xB = silent):%s | our weapon type %d", tbl, b, ty);
}
void coop_react_tick(void)
{
    coop_free_pool_guard();   // no spawn may take a live body
    coop_noise_dump();
    float x = g_rs_force > 0.0f ? g_rs_force : (g_cfg.coop_role && g_coop_diffmode_on ? 1.5f : 1.0f);
    float v = 1.0f / x;
    if (v != g_rs_one) { g_rs_one = v; logf("coop: react scale: the in-combat waits are now %.3f s (x%.2f)", v, x); }
}
void install_react_scale(void)
{
    char e[16] = {0};
    if (GetEnvironmentVariableA("COOP_REACT", e, sizeof e) && e[0] == '0') { logf("coop: react scale: off (COOP_REACT=0)"); return; }
    float x = 1.0f;
    if (GetEnvironmentVariableA("COOP_REACT_SCALE", e, sizeof e)) { x = (float)atof(e); if (x > 0.1f && x < 10.0f) g_rs_force = x; else x = 1.0f; }
    static const uint32_t site[3] = {0x001AA7DB, 0x001AA8E5, 0x0019C084};
    static const uint8_t op[3][4] = {{0xF3, 0x0F, 0x58, 0x05}, {0xF3, 0x0F, 0x58, 0x05}, {0xF3, 0x0F, 0x10, 0x05}};
    g_rs_one = 1.0f / x;
    for (int k = 0; k < 3; k++) {
        uint8_t *c = (uint8_t *)(uintptr_t)xbe_va(site[k]);
        uint32_t cur; memcpy(&cur, c + 4, 4);
        if (memcmp(c, op[k], 4) != 0 || cur != xbe_va(0x00295C74)) { logf("coop: react scale: site %08x mismatch - skipped", site[k]); continue; }
        uint32_t na = (uint32_t)(uintptr_t)&g_rs_one;
        memcpy(c + 4, &na, 4);
        logf("coop: react scale: %08x now reads our in-combat wait (%.3f s now; 0.667 s in CO-OP difficulty)", site[k], g_rs_one);
    }
}
extern "C" void coop_on_player_damage(void)
{
    if (g_pdh_args >= 0x10000) coop_diff_scale(g_pdh_victim, &((volatile uint32_t *)(uintptr_t)g_pdh_args)[3], "bullet");   // the CO-OP difficulty (first)
    {   // hit-rate counter: an enemy bullet on the host's own player
        uint32_t po0 = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
        if (po0 && g_pdh_victim == po0 && g_pdh_args >= 0x10000) coop_hr_hit(0, ((const volatile uint32_t *)(uintptr_t)g_pdh_args)[6], po0);
    }
    if (!g_cfg.coop_downed) return;
    uint32_t victim = g_pdh_victim;
    if (victim < 0x80000000 || victim >= 0x84000000) return;
    uint32_t po = 0;
    if (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        po = *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C);
    if (!po || victim != po) return;    // not our player (enemies/pawns take real damage)
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_pdh_args;
    // a[0] = return, a[1] = p2, a[2] = p3, a[3] = dmg, a[4] = p5, a[5] = p6, a[6] = p7
    float dmg = *(const volatile float *)&a[3];
    float hp = *(volatile float *)(uintptr_t)(victim + 0x2F0);
    if (hp <= 0.0f || hp - dmg >= 1.0f) return;   // not a killing blow
    if (!g_coop_downed)
        logf("coop: DOWNED - killing blow %.1f on hp %.1f clamped to 1; spectator cam on", dmg, hp);
    g_coop_downed = 1;
    *(volatile float *)&a[3] = hp - 1.0f;
}
__declspec(naked) void coop_thunk_player_guard()
{
    __asm {
        pushad
        mov dword ptr [g_pdh_victim], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pdh_args], eax
        call coop_on_player_damage
        popad
        push ebp                           // displaced: 55
        mov ebp, esp                       // displaced: 8B EC
        and esp, 0xFFFFFFF0                // displaced: 83 E4 F0
        jmp dword ptr [g_pdh_resume]
    }
}
// DEATH BACKSTOP (review fix): the clamp above only covers BULLETS. The player object's
// vtable (rv150: 0028cfe0) routes +0x20 bullets -> FUN_001ed990, but +0x2C generic/
// explosions -> FUN_001ed2b0 and +0x48 directional/melee/stealth -> FUN_001ed5d0
// (which runs FUN_001dfa90, where stealth classes are instakills that ignore the damage
// argument). Every player death ends in the controller's death virtual FUN_001d54c0
// (thiscall ECX = controller = the player's link, arg1 = event, 5 = death, RET 0x10;
// first instruction CMP dword [ESP+4],5 = 83 7C 24 04 05). In co-op a death event for
// OUR controller is swallowed: hp back to 1, downed - the same state as the clamp.
volatile uint32_t g_dd_this, g_dd_args, g_dd_skip, g_dd_resume;
extern "C" void coop_on_death_dispatch(void)
{
    g_dd_skip = 0;
    if (!g_cfg.coop_downed) return;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_dd_args;   // [0] ret, [1] event
    uint32_t ctrl = g_coop_last_ctrl;
    if (a[1] != 5 || !ctrl || g_dd_this != ctrl) return;
    uint32_t po = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
    if (po < 0x80000000 || po >= 0x84000000) return;
    float hp = *(volatile float *)(uintptr_t)(po + 0x2F0);
    if (hp < 1.0f) *(volatile float *)(uintptr_t)(po + 0x2F0) = 1.0f;
    if (!g_coop_downed)
        logf("coop: DOWNED - death event caught at the controller (hp %.1f -> 1, caller %08x); spectator cam on", hp, a[0]);
    g_coop_downed = 1;
    g_dd_skip = 1;
}
__declspec(naked) void coop_thunk_death_dispatch()
{
    __asm {
        pushad
        mov dword ptr [g_dd_this], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_dd_args], eax
        call coop_on_death_dispatch
        popad
        cmp dword ptr [g_dd_skip], 0
        jne skipdeath
        cmp dword ptr [esp + 4], 5         // displaced: 83 7C 24 04 05 (flags feed the JNZ at +8)
        jmp dword ptr [g_dd_resume]        // 0x1d54c5
    skipdeath:
        ret 0x10
    }
}
void install_death_backstop(void)
{
    uint32_t site = xbe_va(0x001D54C0);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[5] = {0x83, 0x7C, 0x24, 0x04, 0x05};
    if (memcmp(code, kExpect, 5) != 0) { logf("coop: 001d54c0 bytes mismatch; no death backstop"); return; }
    g_dd_resume = site + 5;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_death_dispatch - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: death backstop installed at FUN_001d54c0 (any player death -> downed)");
}

// ---- GAME UI (Flash/ActionScript front end). FUN_00101790(const char *path, const char
// *value) = "set variable" (cdecl, both strings; FUN_001208e0 hides/shows a HUD clip with
// "<clip>._visible" = "0"/"1"). --as-log records every distinct path the game sets, to
// find the HUD clip names (hide the HUD while downed; downed text in the game's font).
// Prologue 51 53 56 8B 35 10 43 2F 00 (push ecx/ebx/esi, mov esi,[0x2F4310]) re-run in
// the thunk, resume +9.
volatile uint32_t g_as_args, g_as_resume, g_as_fn;
