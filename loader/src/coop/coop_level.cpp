// The level: health / respawn, objectives, triggers, pickups, drops, level parts, checkpoints,
// squad donors, props.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
#include "checkpoints.h"
#include <vector>
extern "C" void coop_kill_test(void);   // coop_combat.cpp (test)
// HOT CATCH-UP (owner 20261208, hot joining step 3: "before the level load, every co-op element gets synced - objectives,
// destructibles, part switch and triggers"). A hot joiner loads the HOST's latest checkpoint (or the mission's start):
// its world is the one the game rebuilds there. What the host did since is replayed to it once its first state packet
// is in (coop_catchup_begin, from coop_partner_back) through the live sync's own packets and receive paths:
// - OBJECTIVES: every objective node action of this load (g_jr_ob) after the kept checkpoint's mark (coop_journal_mark,
//   from checkpoints.cpp) - those before it are in the checkpoint's own table. The 16-entry resend ring is emptied at the
//   join and paused while the catch-up streams (it held actions from before the checkpoint).
// - DESTRUCTIBLES: every prop / piece hit the host sent since this load (g_jr_hit, a piece's repeats merged), whatever
//   the checkpoint - the game's continue rebuilds them whole. Only the hits made in the host's CURRENT world part are
//   replayed (the joiner's other parts are not loaded / the receive's own address + position checks), and only once the
//   joiner reports that part (CLPA; 30 s at most - the part sync moves a late joiner forward).
// - PART SWITCHES / TRIGGERS: the existing sync already does it (CLPA + the part teleport; the trigger counts of the
//   current part are replayed by count, and a checkpoint section starts the host's counts again).
// Streamed one CLOB / CLPR / CLPH packet (<= 16 each) every 150 ms. Emptied at every load and at a restart. COOP_CATCHUP=0 = off.
struct JrHit { PropMsg m; uint8_t piece, rep; int16_t part; };
static std::vector<JrHit> g_jr_hit;
static std::vector<ObAct> g_jr_ob;
static size_t g_jr_ob_mark;
static uint32_t g_jr_seq = 0xFFFFFFFF;
static int g_cu_on;                  // 1 = waiting for the joiner's part, 2 = streaming
static size_t g_cu_ob, g_cu_hit;
static uint64_t g_cu_t0, g_cu_last;
static uint32_t g_cu_sent[3];
static void coop_jr_fresh(void)
{
    if (g_jr_seq == g_load_seq) return;
    if (!g_jr_hit.empty() || !g_jr_ob.empty()) logf("coop: hot catch-up: a new load - the journal (%u hits, %u objective actions) starts again", (unsigned)g_jr_hit.size(), (unsigned)g_jr_ob.size());
    g_jr_seq = g_load_seq; g_jr_hit.clear(); g_jr_ob.clear(); g_jr_ob_mark = 0; g_cu_on = 0;
}
void coop_journal_clear(const char *why)
{
    logf("coop: hot catch-up: %s - the journal (%u hits, %u objective actions) is emptied", why, (unsigned)g_jr_hit.size(), (unsigned)g_jr_ob.size());
    g_jr_hit.clear(); g_jr_ob.clear(); g_jr_ob_mark = 0; g_cu_on = 0; g_jr_seq = g_load_seq;
}
void coop_journal_mark()
{
    if (g_cfg.coop_role != 1) return;
    coop_jr_fresh();
    g_jr_ob_mark = g_jr_ob.size();
    logf("coop: hot catch-up: a checkpoint was kept - a hot joiner gets the objective actions after #%u", (unsigned)g_jr_ob_mark);
    coop_hot_go("we reached a checkpoint");
}
static void coop_jr_hit(const PropMsg &m, bool piece, uint8_t reps)
{
    if (g_cfg.coop_role != 1) return;
    coop_jr_fresh();
    int16_t part = (int16_t)coop_world_part();
    {   // fire damage hits the same piece every frame, a body against a prop the same prop (hj9: 10,000 prop hits in 30 s filled
        // the journal): one entry per (object, slot) among the recent ones, its repeats added up (a prop's replayed 8 times at most)
        size_t from = g_jr_hit.size() > 256 ? g_jr_hit.size() - 256 : 0;
        for (size_t i = g_jr_hit.size(); i-- > from;) {
            JrHit &h = g_jr_hit[i];
            if (h.piece == (piece ? 1 : 0) && h.m.prop == m.prop && (h.m.slot & 0xFFFF) == (m.slot & 0xFFFF) && h.part == part) {
                uint32_t sent = h.m.slot & 0x80000000u;
                h.m = m; h.m.slot = (h.m.slot & 0x7FFFFFFFu) | sent; h.rep = (uint8_t)((h.rep + reps) > 255 ? 255 : h.rep + reps);
                return;
            }
        }
    }
    if (g_jr_hit.size() >= 4096) { static int fl; if (fl++ < 3) logf("coop: hot catch-up: the hit journal is full (4096) - later hits are not kept"); return; }
    JrHit h; h.m = m; h.piece = piece ? 1 : 0; h.rep = reps; h.part = part;
    g_jr_hit.push_back(h);
}
static void coop_jr_ob(const ObAct &a)
{
    if (g_cfg.coop_role != 1) return;
    coop_jr_fresh();
    if (g_jr_ob.size() < 4096) g_jr_ob.push_back(a);
}
void coop_catchup_begin(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_CATCHUP", e, sizeof e) && e[0] == '0'); }
    coop_jr_fresh();
    memset(g_ob_hist, 0, sizeof g_ob_hist); g_ob_hist_w = 0;   // the resend ring held actions from before the checkpoint
    if (!on) { logf("coop: hot catch-up: OFF (COOP_CATCHUP=0)"); return; }
    g_cu_on = 1; g_cu_ob = g_jr_ob_mark; g_cu_hit = 0; g_cu_t0 = GetTickCount64(); g_cu_last = 0;
    g_cu_sent[0] = g_cu_sent[1] = g_cu_sent[2] = 0;
    logf("coop: hot catch-up: the joiner is in - %u objective action(s) after the checkpoint and %u prop / piece hit(s) of this load to replay (our part %d)",
         (unsigned)(g_jr_ob.size() - g_jr_ob_mark), (unsigned)g_jr_hit.size(), coop_world_part());
}
static void coop_catchup_step(void)
{
    if (!g_cu_on || g_cfg.coop_role != 1 || g_partner_gone || g_coop_sock == INVALID_SOCKET) return;
    uint64_t now = GetTickCount64();
    int32_t part = coop_world_part();
    if (g_cu_on == 1) {   // the joiner's world must hold our part first (its CLPA)
        if (g_cp_peer_part != part && now - g_cu_t0 < 30000) return;
        g_cu_on = 2;
        logf("coop: hot catch-up: the joiner is in our part %d (%s) - streaming", part, g_cp_peer_part == part ? "its CLPA" : "30 s passed");
    }
    if (now - g_cu_last < 150) return;
    g_cu_last = now;
    if (g_cu_ob < g_jr_ob.size()) {
        struct { uint32_t magic, n; ObAct a[16]; } pk;
        pk.magic = 0x424F4C43; pk.n = 0;
        while (g_cu_ob < g_jr_ob.size() && pk.n < 16) pk.a[pk.n++] = g_jr_ob[g_cu_ob++];
        sendto(g_coop_sock, (const char *)&pk, 8 + pk.n * 8, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        g_cu_sent[0] += pk.n;
    }
    for (int kind = 0; kind < 2; kind++) {   // props, then pieces: one packet each
        struct { uint32_t magic, seq, n; PropMsg m[16]; } pk;
        pk.magic = kind ? 0x4B504C43 : 0x50524C43; pk.seq = 0; pk.n = 0;
        for (size_t i = g_cu_hit; i < g_jr_hit.size() && pk.n < 16; i++) {
            const JrHit &h = g_jr_hit[i];
            if (h.piece != kind || h.part != part || (h.m.slot >> 31)) continue;
            PropMsg m = h.m;
            if (kind) { m.slot = (m.slot & 0xFFFF) | ((uint32_t)h.rep << 16); pk.m[pk.n++] = m; }
            else for (int c = 0; c < (h.rep < 8 ? h.rep : 8) && pk.n < 16; c++) pk.m[pk.n++] = m;   // a prop's repeats as copies
            g_jr_hit[i].m.slot |= 0x80000000u;   // sent (only in the journal - the live queues never see this)
        }
        if (pk.n) {
            sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(PropMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_cu_sent[1 + kind] += pk.n;
        }
    }
    while (g_cu_hit < g_jr_hit.size() && (g_jr_hit[g_cu_hit].m.slot >> 31 || g_jr_hit[g_cu_hit].part != part)) g_cu_hit++;
    bool hits_left = false;
    for (size_t i = g_cu_hit; i < g_jr_hit.size() && !hits_left; i++) if (!(g_jr_hit[i].m.slot >> 31) && g_jr_hit[i].part == part) hits_left = true;
    if (g_cu_ob >= g_jr_ob.size() && !hits_left) {
        g_cu_on = 0;
        for (JrHit &h : g_jr_hit) h.m.slot &= 0x7FFFFFFFu;   // a later joiner gets them again
        logf("coop: hot catch-up: DONE in %.1f s - %u objective action(s), %u prop hit(s), %u piece hit(s) replayed to the joiner",
             (now - g_cu_t0) / 1000.0, g_cu_sent[0], g_cu_sent[1], g_cu_sent[2]);
    }
}
void coop_track_max_hp(uint32_t po)
{
    if (po < 0x80000000 || po >= 0x84000000) return;
    if (po != g_player_max_obj) {
        g_player_max_obj = po; g_player_max_hp = 0.0f;
        // review step: which functions handle damage on the PLAYER object? (the downed guard
        // only covers FUN_001ed990; pawns use +0x20 bullets, +0x2C generic, +0x48 directional)
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)po;
        if (vt >= 0x10000 && vt < 0x00400000)
            logf("coop: player %08x vtable %08x: +0x20 %08x +0x2C %08x +0x48 %08x +0x58 %08x", po, vt,
                 *(volatile uint32_t *)(uintptr_t)(vt + 0x20), *(volatile uint32_t *)(uintptr_t)(vt + 0x2C),
                 *(volatile uint32_t *)(uintptr_t)(vt + 0x48), *(volatile uint32_t *)(uintptr_t)(vt + 0x58));
    }
    float hp = *(volatile float *)(uintptr_t)(po + 0x2F0);
    if (hp > g_player_max_hp && hp < 1.0e6f) g_player_max_hp = hp;
}

// respawn our downed player at the survivor's feet (their "CLRS" packet), full
// health, oriented like them. The clone drive's 1 m min separation re-parks the
// survivor's model beside us on our screen after the teleport.
void coop_respawn_at(const float *feet, float yaw, bool refill , float back )
{
    uint32_t ctrl = g_coop_last_ctrl;
    if (ctrl < 0x80000000 || ctrl >= 0x84000000) return;
    uint32_t po = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
    if (po < 0x80000000 || po >= 0x84000000) return;
    volatile float *f = (volatile float *)(uintptr_t)(po + 0xA0);    // feet
    volatile float *snap = (volatile float *)(uintptr_t)(po + 0x190); // tick-start snapshot
    // play 20261114_083833 (host crash 0x69955 in the frame of its respawn): the survivor's clone stands on
    // exactly these feet here - two bodies on one point is the m2c crash (degenerate collision test). Land
    // 0.8 m behind the survivor (along their yaw) instead; the clone drive's 1 m separation does the rest.
    float yr = yaw * 0.0174532925f;
    float tgt[3] = {feet[0] - back * sinf(yr), feet[1], feet[2] - back * cosf(yr)};
    feet = tgt;
    { float fr[3] = {f[0], f[1], f[2]}; coop_tl_teleport(fr, tgt, refill ? "respawn / move" : "move"); }
    float dx = feet[0] - f[0], dy = feet[1] - f[1], dz = feet[2] - f[2];
    f[0] += dx; f[1] += dy; f[2] += dz;
    snap[0] += dx; snap[1] += dy; snap[2] += dz;   // speed-spike fix: the game's speed = (+0xA0 - +0x190)/dt
    float full = (po == g_player_max_obj && g_player_max_hp > 1.0f) ? g_player_max_hp : 1200.0f;
    if (!refill) full = *(volatile float *)(uintptr_t)(po + 0x2F0);   // a checkpoint move of a player who is up: health stays
    *(volatile float *)(uintptr_t)(po + 0x2F0) = full;   // full health as learned from this player object
    *(volatile float *)(uintptr_t)(ctrl + 0x18) = yaw;      // look = the survivor's yaw
    g_coop_downed = 0;
    // THE AREA ADOPT (20261116 #28): after a teleport both copies stand in the same spot - adopt the partner's
    // CURRENT AREA id (world+0x5CA8/+0x5CAC, carried in CLPA) so the area-driven logic (the zone state, the
    // spawner gating) matches what the partner sees. Only when fresh (< 2 s). The zone FLAGS are not touched -
    // the toggles were the #17/#28 undraw; walking across the boundary self-heals those.
    if (g_peer_area_ms && GetTickCount64() - g_peer_area_ms < 2000 &&
        g_peer_area[0] >= 0x80000000 && g_peer_area[0] < 0x84000000 &&
        g_peer_area[1] >= 0x80000000 && g_peer_area[1] < 0x84000000) {
        uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        if (W >= 0x80000000 && W < 0x84000000) {
            *(volatile uint32_t *)(uintptr_t)(W + 0x5CA8) = g_peer_area[0];
            *(volatile uint32_t *)(uintptr_t)(W + 0x5CAC) = g_peer_area[1];
            static int aa; if (aa++ < 20) logf("coop: RESPAWN: the partner's area id adopted (%08x %08x)", g_peer_area[0], g_peer_area[1]);
        }
    }
    // THE AREA RE-ARM (20261115 #17) is REMOVED (20261116 #28): the area-trigger activations are TOGGLES -
    // re-arming them after a teleport re-fired the zone switches and FLIPPED zones off (the owner: "a
    // part-switch repeated one more time that undrew a stair, a player stuck in the void" - the stair undrew
    // right after a teleport pull). The stale-zones-after-teleport case self-heals: walking back across the
    // boundary re-fires the area trigger naturally (arm/disarm per entry).
    logf("coop: RESPAWNED at survivor feet %.1f %.1f %.1f yaw %.1f (health %.0f)", feet[0], feet[1], feet[2], yaw, full);
}

// MAIN OBJECTIVE RESPAWN (host): the objective list at world+0x930 = {records*, count}, records of 12 B {def*,
// progress, state 0..3 (3 = done)}; def +0x15 = flags (0x02/0x04/0x08 = target-count types, 0x10/0x20 other;
// FUN_001ba5c0 tallies them) - a MAIN objective has none of 0x3E (the game also checks "_PMO_" in its name).
// When one turns to state 3: a downed host respawns at the joiner's feet; a downed joiner gets "CLRS" with ours.
void coop_main_obj_poll(uint32_t pobj)
{
    if (g_cfg.coop_role != 1) return;
    static uint8_t prev[64]; static uint32_t prev_arr;
    uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4, arr = 0, n = 0;
    if (W < 0x80000000 || W >= 0x84000000 || !coop_safe_copy(&arr, W + 0x930, 4) || !coop_safe_copy(&n, W + 0x934, 4) || n > 64 || !arr) return;
    if (arr != prev_arr) { prev_arr = arr; for (uint32_t i = 0; i < n; i++) { uint32_t st = 0; coop_safe_copy(&st, arr + i * 12 + 8, 4); prev[i] = (uint8_t)st; } return; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t def = 0, st = 0; uint8_t fl = 0xFF;
        coop_safe_copy(&def, arr + i * 12, 4); coop_safe_copy(&st, arr + i * 12 + 8, 4);
        if (def) coop_safe_copy(&fl, def + 0x15, 1);
        if ((uint8_t)st == prev[i]) continue;
        logf("coop: objective %u (def %08x flags %02x) state %u -> %u%s", i, def, fl, prev[i], st, (st == 3 && !(fl & 0x3E)) ? " = MAIN OBJECTIVE COMPLETE" : "");
        prev[i] = (uint8_t)st;
        if (st == 3) coop_hot_go("an objective is complete");   // the hot join spectator joins (any objective)
        static int any = -1;   // COOP_MAIN_OBJ_ANY=1 (tests): any completed objective counts as a main one
        if (any < 0) { char e[8] = {0}; any = GetEnvironmentVariableA("COOP_MAIN_OBJ_ANY", e, sizeof e) && e[0] == '1'; }
        if (st != 3 || ((fl & 0x3E) && !any)) continue;
        if (g_coop_downed && g_coop_host_pawn_ok) {
            float feet[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
            logf("coop: main objective done -> our downed player respawns at the joiner's feet");
            coop_respawn_at(feet, g_coop_host_yaw);
        }
        if (g_coop_peer_downed && pobj >= 0x80000000 && pobj < 0x84000000) {
            struct { uint32_t magic, seq; float feet[3]; float yaw; } rp;
            rp.magic = 0x53524C43; rp.seq = ++g_coop_calls;
            const volatile float *f = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            rp.feet[0] = f[0]; rp.feet[1] = f[1]; rp.feet[2] = f[2];
            rp.yaw = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile float *)(uintptr_t)(g_coop_last_ctrl + 0x18) : 0.0f;
            for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&rp, (int)sizeof rp, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            logf("coop: main objective done -> respawn sent to the downed joiner (our feet %.1f %.1f %.1f)", rp.feet[0], rp.feet[1], rp.feet[2]);
        }
    }
}
// ROUTE RECORD / REPLAY (owner: "learn the game layout so you can progress in any level to test").
// A route = text lines "x,y,z,yaw" (feet, world; '#' = comment), one file per level section.
//  COOP_ROUTE_REC=<file>  append our feet + look yaw every 250 ms while we move (play_coop.ps1 sets
//                         it, so every owner session teaches the route it walked).
//  COOP_ROUTE=<file>      GHOST RUN: from COOP_ROUTE_AT seconds after launch (default 75) the player
//                         is carried along the route at COOP_ROUTE_SPEED m/s (default 6) with the
//                         respawn teleport (feet +0xA0 and the tick snapshot +0x190 move together),
//                         looking along the recorded yaw, health held at full (a test pilot cannot
//                         fight). COOP_ROUTE_STOP=<m> stops that many metres before the end. The
//                         joiner trails the same route 2.5 m behind. Scripted input still works
//                         (fire, grenades) while riding.
// PROP PARTS (kind 4, vt 0028ed98; FUN_001d0e40): part count = byte +0x1F5; part i's matrix =
// [+0x19C] + idx * 0x40 with idx = int [+0x1A4][i] (idx < 0 -> the object's own +0x70 block);
// world position at matrix +0x30. Each part is its own explosion source.
int coop_prop_parts(uint32_t o, float out[][3], int maxn)
{
    uint8_t np = 0; uint32_t mats = 0, ix = 0;
    if (!coop_safe_copy(&np, o + 0x1F5, 1)) return 0;
    coop_safe_copy(&mats, o + 0x19C, 4); coop_safe_copy(&ix, o + 0x1A4, 4);
    int n = 0;
    for (int i = 0; i < np && n < maxn; i++) {
        int32_t id = -1;
        if (ix >= 0x80000000 && ix < 0x84000000) coop_safe_copy(&id, ix + 4 * i, 4);
        uint32_t m = (id < 0 || mats < 0x80000000 || mats >= 0x84000000) ? o + 0x70 : mats + (uint32_t)id * 0x40;
        if (!coop_safe_copy(out[n], m + 0x30, 12)) continue;
        n++;
    }
    return n;
}
// LEVEL LOGIC TABLE (trigger sync RE, day 10). T = *0x2D45D0; FUN_001e7ff0 (every frame, ESI = T,
// args (dt?, &world+0xD0)) walks its class lists: a ushort COUNT at T + 2*k and the pointer array at
// T + 0x48 + 4*k. Lists 0, 1, 18, 19: TRIGGERS - armed byte +0x11C, skipped when int +0x120 == 3,
// test = vt+0x48(arg2, &playerptr) with playerptr = *0x2D45D4 + 0x30; true -> disarmed. Lists 14, 15:
// the same with the armed byte at +0x130. Lists 12, 13: SPAWNERS (FUN_001b3070: enabled +0x28,
// remaining count +0x2C, current body +0x24, timer +0x30). The other lists are ticked through vt+0
// / vt+0x10 while their byte +0x18 / +0x1C is set.

static const LogicList kTrigLists[6] = {{0, 0x11C, "trigA"}, {1, 0x11C, "trigB"}, {14, 0x130, "trigC"}, {15, 0x130, "trigD"}, {18, 0x11C, "trigE"}, {19, 0x11C, "trigF"}};
int coop_logic_list(int k, uint32_t *arr)       // count (and the array pointer) of class list k
{
    uint32_t T = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
    if (T < 0x80000000 || T >= 0x84000000) return 0;
    uint16_t n = 0; uint32_t a = 0;
    if (!coop_safe_copy(&n, T + 2 * k, 2) || !coop_safe_copy(&a, T + 0x48 + 4 * k, 4)) return 0;
    if (a < 0x80000000 || a >= 0x84000000 || n > 2048) return 0;
    *arr = a;
    return n;
}
// COOP_LOGIC_CENSUS=1 (RE, objectives/destructibles): once per level table, every class list k (0..35):
// count + the distinct vtables of its objects
void coop_logic_census(void)
{
    static int on = -1; static uint32_t lastT;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_LOGIC_CENSUS", e, sizeof e) && e[0] == '1'; }
    if (!on || !g_coop_t0 || GetTickCount64() - g_coop_t0 < 60000) return;
    uint32_t T = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
    if (T == lastT) return;
    lastT = T;
    for (int k = 0; k < 36; k++) {
        uint32_t arr = 0; int n = coop_logic_list(k, &arr);
        if (!n) continue;
        uint32_t vts[6] = {0}; int nv = 0, cnt[6] = {0};
        for (int i = 0; i < n; i++) {
            uint32_t o = 0, vt = 0; coop_safe_copy(&o, arr + 4 * i, 4); if (!o || !coop_safe_copy(&vt, o, 4)) continue;
            int f = -1; for (int q = 0; q < nv; q++) if (vts[q] == vt) f = q;
            if (f < 0 && nv < 6) { f = nv++; vts[f] = vt; }
            if (f >= 0) cnt[f]++;
        }
        char b[200]; int bp = 0; b[0] = 0;
        for (int q = 0; q < nv; q++) bp += snprintf(b + bp, sizeof b - bp, " vt %08x x%d", vts[q], cnt[q]);
        uint32_t o0 = 0; coop_safe_copy(&o0, arr, 4);
        logf("coop: logic census: list %2d: %4d objects (first %08x):%s", k, n, o0, b);
    }
}
// COOP_TRIG_LOG=1: list every trigger once the level runs, then log each disarm (= fired) with our position
void coop_trig_trace(uint32_t obj)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_TRIG_LOG", e, sizeof e) && e[0] == '1'; }
    if (!on || obj < 0x80000000 || obj >= 0x84000000) return;
    static uint8_t prev[6][512], prevc[2][64]; static uint32_t seenT; static int listed;
    uint32_t T = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
    if (T != seenT) { seenT = T; listed = 0; memset(prev, 0xFF, sizeof prev); }
    const volatile float *pf = (const volatile float *)(uintptr_t)(obj + 0xA0);
    for (int li = 0; li < 6; li++) {
        uint32_t arr = 0; int n = coop_logic_list(kTrigLists[li].k, &arr);
        for (int i = 0; i < n && i < 512; i++) {
            uint32_t o = 0, vt = 0, fn = 0, ty = 0; uint8_t armed = 0; float q[3] = {0, 0, 0};
            if (!coop_safe_copy(&o, arr + 4 * i, 4) || o < 0x80000000 || o >= 0x84000000) continue;
            coop_safe_copy(&armed, o + kTrigLists[li].armed_off, 1);
            if (!listed || prev[li][i] != armed) {
                coop_safe_copy(&vt, o, 4); coop_safe_copy(&ty, o + 0x120, 4); coop_safe_copy(q, o + 0xA0, 12);
                if (vt >= 0x10000 && vt < 0x00400000) coop_safe_copy(&fn, vt + 0x48, 4);
                if (!listed) logf("coop: trig list %s[%d] %08x vt %08x test %08x armed %u type %u at %.1f %.1f %.1f", kTrigLists[li].name, i, o, vt, fn, armed, ty, q[0], q[1], q[2]);
                if (!listed) {   // its TARGETS (FUN_001B48A0: obj +0x10 = array, count byte +0x14; each target->vt+8 runs)
                    uint32_t ta = 0; uint8_t tn = 0; char tb[400]; int to = 0; tb[0] = 0;
                    coop_safe_copy(&ta, o + 0x10, 4); coop_safe_copy(&tn, o + 0x14, 1);
                    for (int k = 0; k < tn && k < 8 && ta >= 0x80000000 && ta < 0x84000000; k++) {
                        uint32_t tg = 0, tv = 0, tf = 0;
                        coop_safe_copy(&tg, ta + 4 * k, 4);
                        if (tg >= 0x80000000 && tg < 0x84000000) { coop_safe_copy(&tv, tg, 4); if (tv >= 0x10000 && tv < 0x400000) coop_safe_copy(&tf, tv + 8, 4); }
                        to += snprintf(tb + to, sizeof tb - to, " %08x(vt %08x act %08x)", tg, tv, tf);
                    }
                    if (tn) logf("coop: trig list   targets %u:%s", tn, tb);
                }
                else logf("coop: TRIGGER %s[%d] %08x (test %08x, type %u, at %.1f %.1f %.1f) armed %u -> %u | player at %.1f %.1f %.1f", kTrigLists[li].name, i, o, fn, ty, q[0], q[1], q[2], prev[li][i], armed, pf[0], pf[1], pf[2]);
                prev[li][i] = armed;
            }
        }
    }
    for (int k = 14; k <= 15; k++) {   // class C: inside flag +0x131 (enter / leave)
        uint32_t arr = 0; int n = coop_logic_list(k, &arr);
        for (int i = 0; i < n && i < 64; i++) {
            uint32_t o = 0; uint8_t in = 0; float q[3] = {0, 0, 0};
            if (!coop_safe_copy(&o, arr + 4 * i, 4) || o < 0x80000000) continue;
            coop_safe_copy(&in, o + 0x131, 1);
            if (listed && prevc[k - 14][i] != in) {
                coop_safe_copy(q, o + 0xA0, 12);
                logf("coop: TRIG C L%d[%d] %08x inside %u -> %u (at %.1f %.1f %.1f) | player %.1f %.1f %.1f", k, i, o, prevc[k - 14][i], in, q[0], q[1], q[2], pf[0], pf[1], pf[2]);
            }
            prevc[k - 14][i] = in;
        }
    }
    if (!listed) {
        int tot = 0; uint32_t a2 = 0;
        for (int li = 0; li < 6; li++) tot += coop_logic_list(kTrigLists[li].k, &a2);
        if (tot) { listed = 1; logf("coop: trig list: table %08x, %d triggers; spawner lists %d + %d", T, tot, coop_logic_list(12, &a2), coop_logic_list(13, &a2)); }
    }
}
// TRIGGER SYNC v1 (day 10; owner: "sync all triggers between players ... the joiner sends a signal to
// the host so the host triggers events for all"). HOST-AUTHORITATIVE ACTIVATION of the one-shot
// triggers: classes A (vt 0028ef88, lists 0/1) and E (vt 0028ed40, lists 18/19) with type +0x120 == 0.
//  - Every trigger's action is its vt+4 = FUN_001bf670 (-> FUN_001b48a0, the generic "activate";
//    thiscall, 1 arg = &world+0x30, RET 4), called by the test (vt+0x48, thiscall (feet vec*, &world+0x30),
//    RET 8) when it passes, or by another object's action.
//  - HOST: the entry hook on FUN_001bf670 counts every activation of such a trigger; the counts ride
//    "CLTG". Each frame the host also runs the GAME'S OWN test of every armed class-A trigger with the
//    JOINER's feet (the clone's +0xA0; the swept test reads the previous feet from world+0x1C0, swapped
//    in for the call) - the joiner's position stream is its "signal".
//  - JOINER: its own activations of these triggers are suppressed in the hook (the local test may
//    still disarm the trigger); it performs exactly the host's activations (count catch-up).
// Env COOP_TRIG_SYNC=0 = off (each copy fires its own triggers, as before).
uint16_t g_trig_cnt[512], g_trig_host_cnt[512];   // activations: ours (host: counted, joiner: replayed) / the host's last report
// (owner day 15: "is there a cap for trigger sync? raise it to the maximum": the counts were 1 byte - a trigger stopped
// being replayed after 255 activations - two-PC play 20261114: mission 1 trigger #36 (enter/leave, type 3) reached 255 at
// 117 s and from then on the joiner never replayed it again. Now 2 bytes that WRAP (no cap); the joiner replays while
// (uint16)(host - ours) is 1..32767, i.e. any number of activations as long as it is less than 32767 behind)
uint32_t g_trig_obj[512]; int g_trig_n; uint32_t g_trig_T; int g_trig_host_n;
int g_trig_n_kept;   // the list size at the last index (g_trig_n is cleared on a drop)
// GAP BUFFER (owner 20261115: "apply the fix" for the enemies missing after a teleport): the host's trigger list is
// empty for ~0.3-1 s around a part switch (dropped, then indexed from the new part) and a player teleported INTO the new
// part sets its triggers off at once - those activations had no index, the host never counted them and the joiner never
// replayed them (route runs: an enemy from a scripted spawn existed on the host only). The host records them by OBJECT
// here and credits them to their new index right after the re-index.
uint32_t g_trig_gap[64]; int g_trig_gap_n;
// JOINER GAP DEBT (two-PC play 20261117 -21, trig_compare: one-shots 81d7f820 (part 2) / 81d7fd40 (part 6) fired on the
// JOINER ONLY): the joiner's own activations in the rebuild gap ran locally and were credited to the new index - the
// host never heard of them, so whatever they start (a new part's first spawns) happened on the joiner only. The
// credited one-shots are owed to the host: once the host's counts for the same list arrive, each one the host has not
// fired yet is requested (every 0.4 s, 10 tries); the host fires it, both counts read 1, nothing is replayed twice.
uint16_t g_gap_owed[64]; uint8_t g_gap_owed_tries[64]; int g_gap_owed_n;
bool g_trig_gap_arm;   // armed at a PART-SWITCH drop only (gap1: at the level start trigger #36 - enter/leave, every
                              // frame - filled the buffer before the first index; that gap was never synced and stays so)
uint32_t g_trig_replay_this; uint32_t g_trig_stats[4];   // host-fired-for-joiner, counted, suppressed, replayed
int g_trig_sync = -1;
// PART-LOAD SWEEP (owner 20261203 on -155: "one scripted encounter with a shotgunner only triggered when the host triggered
// it"). Two-PC log, mission 1: the joiner entered part 4 first (host clock 1082.4 s); a new section's triggers exist only once
// the section is built - both copies indexed its 67 triggers 6.5 s later (1089.0 s), when the joiner had walked ~45 m on, past
// one-shot 81d7fbc0 (spawner #40) right at the part entrance. No test ever saw the joiner inside it; the host set it off itself
// 125 s later, when it stepped off its arrival point. The host now keeps both players' recent paths (15 s, a new path after a
// jump of 10 m or more: teleports, respawns, restarts) and, when a part switch indexes NEW triggers, runs the game's own swept
// test of each new armed class-A one-shot along them: our path fires as the host's own, the joiner's as "for the JOINER" (with
// the joiner's position as the player row, as for its requests). COOP_TRIG_SWEEP=0 = off.
bool coop_trig_env_only(uint32_t o);   // below: fog / light triggers stay local
struct PathPt { float p[4]; uint64_t ms; };
static PathPt g_path[2][1024]; static int g_path_n[2], g_path_w[2];   // -156 play: 256 points (0.3 m) held ~10 s at a run - too short
static uint16_t g_sweep_idx[512]; static int g_sweep_n;
static int coop_sweep_on(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_TRIG_SWEEP", e, sizeof e) && e[0] == '0'); logf("coop: trigger sync: part-load sweep %s", on ? "ON" : "OFF (COOP_TRIG_SWEEP=0)"); }
    return on;
}
static void coop_path_add(int who, const float *f)
{
    uint64_t now = GetTickCount64();
    if (g_path_n[who]) {
        const PathPt &l = g_path[who][(g_path_w[who] + 1023) % 1024];
        float dx = f[0] - l.p[0], dy = f[1] - l.p[1], dz = f[2] - l.p[2], d2 = dx * dx + dy * dy + dz * dz;
        if (d2 >= 10.0f * 10.0f) { g_path_n[who] = 0; g_path_w[who] = 0; }   // a teleport / respawn: a new path
        else if (d2 < 0.5f * 0.5f && now - l.ms < 500) return;
    }
    PathPt &q = g_path[who][g_path_w[who]];
    q.p[0] = f[0]; q.p[1] = f[1]; q.p[2] = f[2]; q.p[3] = 1.0f; q.ms = now;
    g_path_w[who] = (g_path_w[who] + 1) % 1024;
    if (g_path_n[who] < 1024) g_path_n[who]++;
}
static void coop_path_rec(void)   // host, every frame - also while the trigger list is dropped
{
    if (g_cfg.coop_role != 1 || !coop_sweep_on()) return;
    static uint32_t seq = 0xFFFFFFFF;
    if (seq != g_load_seq) { seq = g_load_seq; g_path_n[0] = g_path_n[1] = 0; g_path_w[0] = g_path_w[1] = 0; g_sweep_n = 0; }
    float f[3];
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
    if (R >= 0x80000000 && R < 0x84000000 && coop_safe_copy(&me, R + 0x22980, 4) && me >= 0x80000000 && me < 0x84000000 && coop_safe_copy(f, me + 0xA0, 12)) coop_path_add(0, f);
    uint32_t c = g_p10_gdst;
    if (c >= 0x80000000 && c < 0x84000000 && g_coop_host_ms && GetTickCount64() - g_coop_host_ms < 400 && !coop_peer_spectating() &&   // not the parked spectator
        coop_safe_copy(f, c + 0xA0, 12)) coop_path_add(1, f);
}
void coop_trig_table(void)
{
    uint32_t T = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
    if (T == g_trig_T && g_trig_n) return;
    if (!g_trig_T && g_part_ms && GetTickCount64() - g_part_ms < 300) return;   // a level part is being set up: index it after
    static uint32_t old_obj[512]; static uint16_t old_cnt[512]; static int old_n; static int32_t idx_part = -9;
    int32_t wp = coop_world_part();
    old_n = (wp == idx_part) ? g_trig_n_kept : 0;   // the same part: keep the counts of the objects still listed
    if (old_n) { memcpy(old_obj, g_trig_obj, old_n * 4); memcpy(old_cnt, g_trig_cnt, old_n * 2); }
    memset(g_trig_cnt, 0, sizeof g_trig_cnt); memset(g_trig_host_cnt, 0, sizeof g_trig_host_cnt); g_trig_host_n = 0;
    g_gap_owed_n = 0;
    idx_part = wp;
    g_trig_T = T; g_trig_n = 0;
    static const int ks[4] = {0, 1, 18, 19};
    for (int li = 0; li < 4; li++) {
        uint32_t arr = 0; int n = coop_logic_list(ks[li], &arr);
        for (int i = 0; i < n && g_trig_n < 512; i++) {
            uint32_t o = 0;
            coop_safe_copy(&o, arr + 4 * i, 4);
            g_trig_obj[g_trig_n++] = (o >= 0x80000000 && o < 0x84000000) ? o : 0;
        }
    }
    int kept = 0;
    for (int i = 0; i < g_trig_n; i++) for (int j = 0; j < old_n; j++) if (old_obj[j] && old_obj[j] == g_trig_obj[i]) { g_trig_cnt[i] = old_cnt[j]; kept++; break; }
    g_trig_n_kept = g_trig_n;
    if (g_trig_n) logf("coop: trigger sync: table %08x, %d class A/E triggers indexed (world part %d, %d counts kept)", T, g_trig_n, wp, kept);
    if (g_trig_n && g_cfg.coop_role == 2) {   // TRIGGER LIST MAP (below): a new list - the host's must come again
        coop_trig_map_reset();
        if (g_trig_req_n) { logf("coop: trigger sync: %d request(s) of the old list dropped at the re-index", g_trig_req_n); g_trig_req_n = 0; }
    }
    if (g_trig_n) {   // the environment triggers (local) and the part-load sweep's candidates (host: NEW objects after a part switch)
        int env = 0; g_sweep_n = 0;
        for (int i = 0; i < g_trig_n; i++) {
            if (!g_trig_obj[i]) continue;
            if (coop_trig_env_only(g_trig_obj[i])) { env++; continue; }
            if (g_cfg.coop_role == 1 && g_trig_gap_arm && coop_sweep_on()) {
                bool old = false;
                for (int j = 0; j < old_n; j++) if (old_obj[j] == g_trig_obj[i]) { old = true; break; }
                if (!old && g_sweep_n < 512) g_sweep_idx[g_sweep_n++] = (uint16_t)i;
            }
        }
        if (env) logf("coop: trigger sync: %d environment (fog / light) trigger(s) in this list - local to each player", env);
    }
    if (g_trig_n && g_trig_gap_n) {   // the host's activations from the rebuild gap, credited to their new index
        int credited = 0;
        for (int k = 0; k < g_trig_gap_n; k++)
            for (int i = 0; i < g_trig_n; i++)
                if (g_trig_obj[i] == g_trig_gap[k]) {
                    g_trig_cnt[i]++; credited++;
                    logf("coop: trigger sync: %s trigger #%d %08x activated in the rebuild gap - counted (count %u)", g_cfg.coop_role == 1 ? "HOST" : "JOINER", i, g_trig_gap[k], g_trig_cnt[i]);
                    uint32_t gty = 1; coop_safe_copy(&gty, g_trig_gap[k] + 0x120, 4);
                    if (g_cfg.coop_role == 2 && gty == 0 && g_gap_owed_n < 64) { g_gap_owed_tries[g_gap_owed_n] = 0; g_gap_owed[g_gap_owed_n++] = (uint16_t)i; }
                    break;
                }
        if (credited < g_trig_gap_n) logf("coop: trigger sync: %d gap activation(s) not in the new list - dropped", g_trig_gap_n - credited);
        g_trig_gap_n = 0;
    }
    if (g_trig_n) g_trig_gap_arm = false;
}
int coop_trig_index(uint32_t o)
{
    for (int i = 0; i < g_trig_n; i++) if (g_trig_obj[i] == o) return i;
    return -1;
}
// TRIGGER LIST MAP (owner two-PC play 20261220, mission 4, hot join after the host's checkpoint 2: "some enemies took time
// to spawn and some enemy spawners on later parts of the level were triggered too soon"). CLTG (the host's counts) and CLTQ
// (the joiner's requests) named a trigger by its INDEX in each copy's list (logic lists 0 / 1 / 18 / 19 in memory order),
// checked only by part + list size. The hot joiner's world was built another way (checkpoint load, the part catch-up) and
// its part-3 list held the same 61 objects in ANOTHER ORDER: part 4's three new triggers came first (81d7f770 = its #0)
// where the host had them last - every joiner index was the host's + 3. The joiner's request for its #4 (81afba10, the
// host's #1) made the host fire ITS #4 (81afc0a0: seven spawners at once, ahead of both players); the host's #0 came back
// as the joiner's #0 (a part-4 trigger, fired on the joiner as the host walked into part 3's first room) - and the
// triggers really crossed fired late or never. The trigger objects sit at the SAME ADDRESSES on both copies (the spawn
// ledger and the TRIGSUM ledger are keyed by them): the HOST now also sends its list's objects ("CLTO", every 0.5 s and
// at once after each index), and the JOINER maps the host's index <-> its own through them - counts are taken and
// requests sent only through that map (held while it is not built). Lists whose objects match by position are mapped
// one to one, as before.
static uint32_t g_tho_obj[512]; static int g_tho_n = -1; static uint32_t g_tho_tag; static uint32_t g_tho_got;   // the host's list
static int16_t g_trig_h2j[512], g_trig_j2h[512]; static bool g_trig_map_ok; static uint32_t g_trig_map_T; static int g_trig_map_n;
void coop_trig_map_reset(void) { g_trig_map_ok = false; g_tho_got = 0; }
static void coop_trig_map_build(void)
{
    if (g_cfg.coop_role != 2 || !g_trig_n || g_tho_n != g_trig_n) return;
    uint32_t tag = coop_sync_tag(g_trig_n);
    int chunks = (g_tho_n + 255) / 256;
    if (g_tho_tag != tag || g_tho_got != (1u << chunks) - 1) return;
    if (g_trig_map_ok && g_trig_map_T == g_trig_T && g_trig_map_n == g_trig_n) return;
    for (int i = 0; i < 512; i++) { g_trig_h2j[i] = -1; g_trig_j2h[i] = -1; }
    int same = 0, moved = 0, missing = 0;
    for (int h = 0; h < g_tho_n; h++) {
        int j = g_tho_obj[h] ? coop_trig_index(g_tho_obj[h]) : -1;
        if (j < 0) { missing++; continue; }
        g_trig_h2j[h] = (int16_t)j; g_trig_j2h[j] = (int16_t)h;
        if (j == h) same++; else moved++;
    }
    if (same + moved < g_trig_n / 2) {
        // backstop: the objects are not at the same addresses here (not seen so far) - the old one-to-one rule
        logf("coop: trigger sync: only %d of the host's %d trigger objects are in our list - mapped BY POSITION (the old rule)", same + moved, g_tho_n);
        for (int i = 0; i < g_trig_n; i++) { g_trig_h2j[i] = (int16_t)i; g_trig_j2h[i] = (int16_t)i; }
    } else if (moved || missing) {
        char b[300]; int bo = 0; b[0] = 0; int shown = 0;
        for (int h = 0; h < g_tho_n && shown < 6 && bo < 240; h++)
            if (g_trig_h2j[h] >= 0 && g_trig_h2j[h] != h) { bo += snprintf(b + bo, sizeof b - bo, " host #%d = our #%d (%08x)", h, g_trig_h2j[h], g_tho_obj[h]); shown++; }
        logf("coop: trigger sync: the host's list is in ANOTHER ORDER - %d same place, %d moved, %d not ours (mapped by object):%s", same, moved, missing, b);
    } else {
        static uint32_t ol;
        if (ol++ < 20) logf("coop: trigger sync: the host's list matches ours (%d triggers, same order)", same);
    }
    g_trig_map_ok = true; g_trig_map_T = g_trig_T; g_trig_map_n = g_trig_n;
}
// JOINER: "CLTO" {magic, n | tag << 16, first | count << 16, obj[count]}
void coop_trig_hobj_recv(const uint8_t *raw, int len)
{
    if (g_cfg.coop_role != 2 || len < 12) return;
    uint32_t tn = *(const uint32_t *)(raw + 4), fc = *(const uint32_t *)(raw + 8);
    uint32_t tag = tn >> 16, n = tn & 0xFFFF, first = fc & 0xFFFF, cnt = fc >> 16;
    if (n > 512 || first + cnt > n || (first & 255) || len < (int)(12 + cnt * 4)) return;
    if (tag != g_tho_tag || (int)n != g_tho_n) { g_tho_tag = tag; g_tho_n = (int)n; g_tho_got = 0; g_trig_map_ok = false; }
    memcpy(g_tho_obj + first, raw + 12, cnt * 4);
    g_tho_got |= 1u << (first / 256);
    coop_trig_map_build();
}
// JOINER: the host's counts (CLTG), host order -> ours
void coop_trig_host_counts(const uint8_t *cnt, uint32_t tn, uint32_t tag)
{
    if (g_cfg.coop_role != 2 || tag != coop_sync_tag(g_trig_n) || tn > 512) return;
    coop_trig_map_build();
    if (!g_trig_map_ok) {
        static uint64_t wl;
        if (GetTickCount64() - wl > 5000) { wl = GetTickCount64(); logf("coop: trigger sync: the host's counts wait for its trigger list (CLTO) - not used yet"); }
        return;
    }
    uint16_t m[512]; memset(m, 0, sizeof m);
    for (uint32_t h = 0; h < tn; h++) { int j = g_trig_h2j[h]; if (j >= 0 && j < g_trig_n) memcpy(&m[j], cnt + 2 * h, 2); }
    memcpy(g_trig_host_cnt, m, sizeof m);
    g_trig_host_n = g_trig_n;
}
// JOINER: our pending requests in the HOST's indices (CLTQ) - 0 while the map is not built (the requests wait)
int coop_trig_req_pack(uint16_t *out, uint32_t *tag)
{
    coop_trig_map_build();
    if (!g_trig_map_ok || !g_trig_n) {
        static uint64_t wl;
        if (g_trig_req_n && GetTickCount64() - wl > 5000) { wl = GetTickCount64(); logf("coop: trigger sync: %d request(s) wait for the host's trigger list (CLTO)", g_trig_req_n); }
        return 0;
    }
    int k = 0;
    for (int q = 0; q < g_trig_req_n; q++) {
        int j = g_trig_req[q], h = (j >= 0 && j < g_trig_n) ? g_trig_j2h[j] : -1;
        if (h < 0) { static int ul; if (ul++ < 40) logf("coop: trigger sync: our trigger #%d %08x is not in the host's list - request dropped", j, j < g_trig_n ? g_trig_obj[j] : 0); continue; }
        out[k++] = (uint16_t)h;
    }
    *tag = g_tho_tag;
    g_trig_req_n = 0;
    return k;
}
// HOST: our list's objects (CLTO) - at once (every 6th frame for 2 s) after each index, then every 30th frame
void coop_trig_hobj_send(void)
{
    if (g_cfg.coop_role != 1 || g_trig_sync != 1 || !g_trig_n || g_coop_sock == INVALID_SOCKET) return;
    static uint32_t seenT, f; static int seenN; static uint64_t idx_ms;
    uint64_t now = GetTickCount64();
    if (seenT != g_trig_T || seenN != g_trig_n) { seenT = g_trig_T; seenN = g_trig_n; idx_ms = now; f = 0; }
    uint32_t every = now - idx_ms < 2000 ? 6 : 30;
    if ((f++ % every) != 0) return;
    struct { uint32_t magic, tn, fc, obj[256]; } p;
    p.magic = 0x4F544C43;   // "CLTO"
    p.tn = (uint32_t)g_trig_n | (coop_sync_tag(g_trig_n) << 16);
    for (int first = 0; first < g_trig_n; first += 256) {
        int c = g_trig_n - first < 256 ? g_trig_n - first : 256;
        p.fc = (uint32_t)first | ((uint32_t)c << 16);
        memcpy(p.obj, g_trig_obj + first, c * 4);
        sendto(g_coop_sock, (const char *)&p, 12 + c * 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    }
}
bool coop_trig_synced(uint32_t o)            // class A / E, ANY type (one-shot, area, enter/leave)
{
    uint32_t vt = 0;
    return o >= 0x80000000 && o < 0x84000000 && coop_safe_copy(&vt, o, 4) && (vt == 0x0028EF88 || vt == 0x0028ED40);
}
// ENVIRONMENT TRIGGERS (owner 20261203 on -155: "the environment fogs change for both players when one activates a trigger
// that changes it"). The fog and light blends are trigger TARGETS: class vt 0028F0E0 (vt+8 FUN_001c2370: world +0x5C90 = the
// fog id, then FUN_001b7b10 blends the fog object *0x2D19C0 +0x70..+0xA8 towards the new values) and vt 0028F0A4 (FUN_001c22e0:
// world +0x5C98, the light colour, object +0xD0..+0x120). Mission 1 has 9 triggers with them, all ENVIRONMENT-ONLY: their other
// targets toggle the paired trigger (vt 0028EF88, vt+8 FUN_001b3fd0: armed = !armed - the indoor / outdoor pair re-arm each
// other). Synced, one player's step through a doorway changed the fog on the other's screen too. They are LOCAL now, like the
// area triggers: each copy runs its own player's (never counted, requested, replayed or tested at the partner's feet).
// A trigger with any other target (a spawn, a gate, an objective, a sound...) stays a shared event. COOP_ENV_LOCAL=0 = off.
static bool coop_trig_env_r(uint32_t o, int depth)
{
    uint8_t cnt = 0; uint32_t arr = 0;
    if (!coop_safe_copy(&cnt, o + 0x14, 1) || !coop_safe_copy(&arr, o + 0x10, 4) || !cnt || !arr) return false;
    int env = 0;
    for (int i = 0; i < cnt; i++) {
        uint32_t t = 0, tvt = 0, act = 0;
        if (!coop_safe_copy(&t, arr + 4 * i, 4) || !t) continue;
        if (!coop_safe_copy(&tvt, t, 4)) return false;
        if (tvt == 0x0028F0E0 || tvt == 0x0028F0A4) { env++; continue; }
        if (tvt == 0x0028EF88 && coop_safe_copy(&act, tvt + 8, 4) && act == 0x001B3FD0) {   // toggles another class-A trigger
            if (depth >= 2 || t == o) continue;   // the pair re-arming each other: checked one level down
            if (!coop_trig_env_r(t, depth + 1)) return false;
            continue;
        }
        return false;
    }
    return env > 0;
}
bool coop_trig_env_only(uint32_t o)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_ENV_LOCAL", e, sizeof e) && e[0] == '0'); logf("coop: trigger sync: environment (fog / light) triggers %s", on ? "LOCAL to each player" : "synced (COOP_ENV_LOCAL=0)"); }
    uint32_t vt = 0;
    if (!on || o < 0x80000000 || o >= 0x84000000 || !coop_safe_copy(&vt, o, 4) || (vt != 0x0028EF88 && vt != 0x0028ED40)) return false;
    return coop_trig_env_r(o, 0);
}
// SUPPRESSED ONE-SHOTS AT A PART BOUNDARY (two-PC play 20261117 -24): the joiner walked into one-shot 81abf5d0 (part 4)
// at 266.2 s - suppressed, requested; the host fired it (262.5 host clock) and its targets started the part-5 timers
// (relays 81ac0630 / 81ac0810 fired exactly 2.0 s / 10.0 s later on the host). 0.4 s after the request the joiner's
// world switched to part 5, the list was rebuilt WITHOUT the part-4 trigger, the host's count was never replayed - the
// joiner never ran it nor anything it starts. A one-shot the joiner held back is remembered here; the host's replay
// clears it; at a list drop the ones still waiting (< 3 s old) are fired HERE (the host already has).

SuppPend g_supp_pend[16]; int g_supp_pend_n;
void coop_supp_flush(const char *why);
uint16_t g_trig_req[256]; int g_trig_req_n;        // joiner: activations to ask the host for (this frame)
uint16_t g_trig_req_in[512]; int g_trig_req_in_n; // host: requests received
bool coop_trig_oneshot(uint32_t o)
{
    uint32_t vt = 0, ty = 1;
    if (o < 0x80000000 || o >= 0x84000000 || !coop_safe_copy(&vt, o, 4) || (vt != 0x0028EF88 && vt != 0x0028ED40)) return false;
    coop_safe_copy(&ty, o + 0x120, 4);
    return ty == 0;
}
// TRIGGER LEDGER (owner 20261117: "log every trigger each copy fires, list the ones the other copy never sees").
// Every trigger fire that GOES THROUGH on this copy (FUN_001BF670 entry, not suppressed) is counted per (load, world
// part, object) - the trigger objects sit at the same addresses on both copies. Suppressed = the joiner's own entries
// sent to the host instead. Each copy logs the whole table ("coop: TRIGSUM ...") at a part change, every 60 s, at a
// level change and when the window closes; local\trig_compare.py compares the host and joiner logs (the last table of
// each load) and lists the triggers that fired on one copy only or a different number of times, with the teleports
// ("coop: TRIGSUM teleport ...") that may have carried a player past them. Log only: nothing in play changes.
// COOP_TRIG_LEDGER=0 = off.

TrigLed g_tl[512]; int g_tl_n; uint32_t g_tl_seq = 0xFFFFFFFF; int g_tl_on = -1;
uint64_t g_tl_dump_ms; int32_t g_tl_part = -9;
void coop_tl_dump(const char *why)
{
    if (g_tl_on != 1 || !g_tl_n) return;
    uint64_t now = GetTickCount64();
    logf("coop: TRIGSUM begin load %u part %d entries %d (%s)", g_tl_seq, coop_world_part(), g_tl_n, why);
    for (int i = 0; i < g_tl_n; i++) {
        const TrigLed &t = g_tl[i];
        logf("coop: TRIGSUM load %u part %d obj %08x vt %08x type %u fired %u supp %u first %.1f last %.1f pos %.1f %.1f %.1f",
             g_tl_seq, (int)t.part, t.obj, t.vt, t.type, t.fired, t.supp,
             -(float)(now - t.first) / 1000.0f, -(float)(now - t.last) / 1000.0f, t.pos[0], t.pos[1], t.pos[2]);
    }
    logf("coop: TRIGSUM end load %u", g_tl_seq);
    g_tl_dump_ms = now;
}
void coop_tl_record(uint32_t o, bool fired)
{
    if (g_tl_on < 0) { char e[8] = {0}; g_tl_on = !(GetEnvironmentVariableA("COOP_TRIG_LEDGER", e, sizeof e) && e[0] == '0'); logf("coop: trigger ledger %s", g_tl_on ? "ON" : "OFF"); }
    if (g_tl_on != 1 || !g_cfg.coop_role || o < 0x80000000 || o >= 0x84000000) return;
    if (g_tl_seq != g_load_seq) { coop_tl_dump("level change"); g_tl_seq = g_load_seq; g_tl_n = 0; g_tl_part = -9; }
    int32_t wp = coop_world_part();
    if (wp != g_tl_part) { if (g_tl_part != -9) coop_tl_dump("part change"); g_tl_part = wp; }
    uint64_t now = GetTickCount64();
    int k = -1;
    for (int i = 0; i < g_tl_n; i++) if (g_tl[i].obj == o && g_tl[i].part == (int8_t)wp) { k = i; break; }
    if (k < 0) {
        if (g_tl_n >= 512) return;
        k = g_tl_n++;
        TrigLed &t = g_tl[k];
        memset(&t, 0, sizeof t);
        t.obj = o; t.part = (int8_t)wp; t.first = now;
        uint32_t ty = 0; coop_safe_copy(&t.vt, o, 4); coop_safe_copy(&ty, o + 0x120, 4); t.type = (uint8_t)ty;
        coop_safe_copy(t.pos, o + 0xA0, 12);
    }
    TrigLed &t = g_tl[k];
    if (fired) { if (t.fired < 65535) t.fired++; } else if (t.supp < 65535) t.supp++;
    t.last = now;
    if (now - g_tl_dump_ms > 60000) coop_tl_dump("60 s");
}
void coop_tl_teleport(const float *from, const float *to, const char *why)
{
    if (g_tl_on != 1 || !g_cfg.coop_role) return;
    logf("coop: TRIGSUM teleport load %u part %d from %.1f %.1f %.1f to %.1f %.1f %.1f (%s)", g_load_seq, coop_world_part(),
         from[0], from[1], from[2], to[0], to[1], to[2], why);
}
volatile uint32_t g_tf_resume, g_tf_this, g_tf_skip;
void coop_on_trigger_fire_inner(void)
{
    g_tf_skip = 0;
    if (g_trig_sync != 1 || !g_cfg.coop_role) return;
    uint32_t o = g_tf_this;
    if (!coop_trig_synced(o)) {   // other classes: census only (COOP_TRIG_LOG=1)
        static int tl = -1;
        if (tl < 0) { char e[8] = {0}; tl = GetEnvironmentVariableA("COOP_TRIG_LOG", e, sizeof e) && e[0] == '1'; }
        uint32_t vt = 0, ty = 0, sub = 0; float q[3] = {0, 0, 0};
        coop_safe_copy(&vt, o, 4); coop_safe_copy(&ty, o + 0x120, 4); coop_safe_copy(&sub, o + 0x124, 4); coop_safe_copy(q, o + 0xA0, 12);
        static int ol;
        if (tl && ol++ < 200) logf("coop: TRIG ACT (not one-shot) %08x vt %08x type %u sub %u at %.1f %.1f %.1f", o, vt, ty, sub, q[0], q[1], q[2]);
        return;
    }
    int id = coop_trig_index(o);
    // HOT JOIN SPECTATOR (owner two-PC play 20261220, mission 4): the spectating joiner's hidden body follows ~2 m off the host
    // and its own test fired the host's triggers here - each became a request (#9 / #11 / #3 / #4 ...) that the host fired at
    // the joiner's PARKED clone (100 m under the level, the player row the spawn points copy). A spectator is not in the level:
    // its own activations are dropped (not run, not requested); the host's own come as replays, as for any trigger.
    if (g_cfg.coop_role == 2 && g_hot_spect && o != g_trig_replay_this) {
        uint32_t ty1 = 0, vt1 = 0; coop_safe_copy(&ty1, o + 0x120, 4); coop_safe_copy(&vt1, o, 4);
        if (!(ty1 == 4 && vt1 == 0x0028EF88) && !coop_trig_env_only(o)) {   // area and environment triggers stay local (below)
            g_tf_skip = 1;
            static int hl;
            if (hl++ < 60) logf("coop: trigger sync: JOINER spectating - its own activation of #%d %08x (type %u) dropped (the host's comes as a replay)", id, o, ty1);
            return;
        }
    }
    if (id < 0) {
        // the JOINER keeps its own gap activations too: they ran locally (no index = no request), so they count as
        // done here - without that the host's count of the same trigger would replay it a second time
        if (g_cfg.coop_role && !g_trig_n && g_trig_gap_arm && g_trig_gap_n < 64) {   // a part-switch rebuild: keep it
            uint32_t ty0 = 0, vt0 = 0; coop_safe_copy(&ty0, o + 0x120, 4); coop_safe_copy(&vt0, o, 4);
            if (!(ty0 == 4 && vt0 == 0x0028EF88) && !coop_trig_env_only(o)) {   // area and environment triggers stay local (see below)
                // play 20261116 #25 (owner: "part-switch events got repeated"): an ENTER/LEAVE trigger AT the
                // part boundary fires EVERY FRAME the player stands in it - the rebuild gap (~0.3 s of dropped
                // tables) captured 12+ activations of trigger #59, the host credited all of them and the joiner
                // REPLAYED the part-switch event a dozen times. One keep per object per gap.
                bool dup = false;
                for (int k = 0; k < g_trig_gap_n; k++) if (g_trig_gap[k] == o) { dup = true; break; }
                if (!dup) {
                    g_trig_gap[g_trig_gap_n++] = o;
                    logf("coop: trigger sync: %s activation of %08x (type %u) while the list is rebuilt - kept for the re-index",
                         g_cfg.coop_role == 1 ? "HOST" : "JOINER", o, ty0);
                }
            }
        }
        return;
    }
    uint32_t ty = 0, tvt = 0; coop_safe_copy(&ty, o + 0x120, 4); coop_safe_copy(&tvt, o, 4);
    if (ty == 4 && tvt == 0x0028EF88) {   // class A area triggers (FUN_001C9370 is class A's test)
        // two-PC play 20261114 (owner: "the host draws trees, a tree trunk and a sign post the joiner doesn't draw - a
        // zone culling effect that should be separate for host and joiner"; then "I went further and they drew"). An
        // AREA trigger (type 4, FUN_001C9370: the player entered area [2]/[3] -> world +0x5CA8/+0x5CAC, objects
        // flagged, then this activation) drives the zone's targets - the visibility of the areas around. Synced, the
        // HOST entering an area ran "hide the old zone" on the joiner too (and the joiner's own entries went through the
        // host). Area activations are LOCAL now: each copy runs its own player's, nothing is requested or replayed.
        static int al;
        if (al++ < 40) logf("coop: trigger sync: AREA trigger #%d %08x (type 4) - local to this player, not synced", id, o);
        return;
    }
    if (coop_trig_env_only(o)) {   // fog / light (see coop_trig_env_only): this player's own
        static uint32_t seen[64]; static int ns;   // once per trigger (one of them fires every frame)
        bool had = false; for (int k = 0; k < ns; k++) if (seen[k] == o) { had = true; break; }
        if (!had && ns < 64) { seen[ns++] = o; logf("coop: trigger sync: ENVIRONMENT trigger #%d %08x (type %u, fog / light) - local to this player, not synced (logged once)", id, o, ty); }
        return;
    }
    if (g_cfg.coop_role == 1) {
        g_trig_cnt[id]++;   // no cap: 16-bit wrap-around, the joiner compares the difference
        g_trig_stats[1]++;
        static int hl;
        if (hl++ < 5000) logf("coop: trigger sync: HOST trigger #%d %08x (type %u) activated (count %u)", id, o, ty, g_trig_cnt[id]);
        // realcp3: enter/leave trigger #36 (thousands of activations) overwrote who set the checkpoint off - only ONE-SHOT
        // activations (the checkpoints are one-shots) count for the checkpoint rule
        if (ty == 0) { g_cp_who = g_exit_by_joiner ? 2 : 1; g_cp_ms = GetTickCount64(); }   // the checkpoint rule: who set it off
        // realcp2: "HOST fired trigger #58 for the JOINER" - its activation came after the joiner block -> taken as the
        // host's own. The trigger the host's test fired at the joiner's feet in the last 1.5 s is the joiner's.
        if (ty == 0 && o == g_fj_obj && g_cp_ms - g_fj_ms < 1500) g_cp_who = 2;
        if (ty == 0) g_cp_tpos_ok = coop_safe_copy(g_cp_tpos, o + 0xA0, 12);
    } else if (o != g_trig_replay_this) {
        // the JOINER's own player set it off: do not fire it here - ask the host, which fires it for both
        // (owner: "have the joiner send a signal to the host so the host triggers events for all")
        g_tf_skip = 1; g_trig_stats[2]++;
        if (g_trig_req_n < 256) g_trig_req[g_trig_req_n++] = (uint16_t)id;
        if (ty == 0) {   // remembered until the host's replay (or 3 s)
            uint64_t nw = GetTickCount64(); int w = 0; bool have = false;
            for (int k = 0; k < g_supp_pend_n; k++) if (nw - g_supp_pend[k].ms <= 3000) { if (g_supp_pend[k].obj == o) have = true; g_supp_pend[w++] = g_supp_pend[k]; }
            g_supp_pend_n = w;
            if (!have && g_supp_pend_n < 16) { g_supp_pend[g_supp_pend_n].obj = o; g_supp_pend[g_supp_pend_n].ms = nw; g_supp_pend_n++; }
        }
        g_cp_req_id[g_cp_req_w & 7] = (uint16_t)id; g_cp_req_ms[g_cp_req_w & 7] = GetTickCount64(); g_cp_req_w++;
        static int sl;
        if (sl++ < 5000) logf("coop: trigger sync: JOINER activation of trigger #%d %08x (type %u) -> request to the host (host count %u, ours %u)", id, o, ty, g_trig_host_cnt[id], g_trig_cnt[id]);
    }
}
// TRIGGER TARGETS (owner 20261118: "find the door trigger event" - mission 8's last part: a door locks the lagging
// player out; the logs place it at one-shot 81af43a0 / 81aec820 / 81aedb80, fired at 580.9-581.5 s as the leader
// crossed x ~ 440). Log only: every ONE-SHOT that fires (classes A / E and the 0x28EE28 relays) lists what it acts on -
// FUN_001b48a0 walks [obj + 0x10] (count byte obj + 0x14) and calls each target's vtable +8 - with each target's
// vtable, its action function (vtable +8: the same code for every door of the game), kind +0xC4 and position, plus both
// players' positions. 300 lines. COOP_TRIG_TARGETS=0 = off.
void coop_trig_targets_log(uint32_t o, bool fired)
{
    static int on = -1, n;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_TRIG_TARGETS", e, sizeof e) && e[0] == '0'); }
    if (!on || !g_cfg.coop_role || !fired || n >= 300) return;
    uint32_t vt = 0, ty = 1; uint8_t cnt = 0; uint32_t arr = 0;
    if (!coop_safe_copy(&vt, o, 4) || (vt != 0x0028EF88 && vt != 0x0028ED40 && vt != 0x0028EE28)) return;
    coop_safe_copy(&ty, o + 0x120, 4);
    if (ty != 0) return;
    coop_safe_copy(&cnt, o + 0x14, 1); coop_safe_copy(&arr, o + 0x10, 4);
    n++;
    char buf[700]; int bo = 0;
    for (int i = 0; i < cnt && i < 8 && bo < 640; i++) {
        uint32_t t = 0, tvt = 0, act = 0, kind = 0; float q[3] = {0, 0, 0};
        if (!coop_safe_copy(&t, arr + 4 * i, 4) || !t) continue;
        coop_safe_copy(&tvt, t, 4); if (tvt) coop_safe_copy(&act, tvt + 8, 4);
        coop_safe_copy(&kind, t + 0xC4, 4); coop_safe_copy(q, t + 0xA0, 12);
        bo += snprintf(buf + bo, sizeof buf - bo, " [%08x vt %08x act %06x kind %u at %.1f %.1f %.1f]", t, tvt, act, kind, q[0], q[1], q[2]);
    }
    buf[bo] = 0;
    uint32_t po = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    float me[3] = {0, 0, 0}, pa[3] = {0, 0, 0};
    if (po) coop_safe_copy(me, po + 0xA0, 12);
    if (g_p10_gdst) coop_safe_copy(pa, g_p10_gdst + 0xA0, 12);
    logf("coop: trigger targets: %08x (class %s, %s, part %d) us %.1f %.1f %.1f partner %.1f %.1f %.1f | %u target(s):%s",
         o, vt == 0x0028EF88 ? "A" : vt == 0x0028ED40 ? "E" : "relay", o == g_trig_replay_this ? "replay of the partner's" : "fired here",
         coop_world_part(), me[0], me[1], me[2], pa[0], pa[1], pa[2], cnt, buf);
}
void coop_door_pull(uint32_t o);
extern "C" void coop_on_trigger_fire(void)
{
    {   // RELAY SOURCE (log only): class vt 0x0028EE28 one-shots fire on the host only (trig_compare, -19 .. -21) - they are
        // fired by other events; log the game's return addresses on the stack so the source can be found (60 lines)
        uint32_t rvt = 0;
        static int rl;
        if (rl < 60 && coop_safe_copy(&rvt, g_tf_this, 4) && rvt == 0x0028EE28) {
            rl++;
            const uint32_t *sp = (const uint32_t *)_AddressOfReturnAddress();
            char buf[400]; int bo = 0, cnt = 0;
            // the scan stops at this thread's stack top (it used to run on until a read faulted there - a caught first-chance
            // access violation per relay fire near the top, at 036e0000 / 03720000 in the fence replays)
            const uint32_t *top = (const uint32_t *)((NT_TIB *)NtCurrentTeb())->StackBase;
            for (int i = 0; i < 0x200 && sp + i < top && cnt < 16 && bo < 360; i++) {
                uint32_t v = 0;
                if (!coop_safe_copy(&v, (uint32_t)(uintptr_t)(sp + i), 4)) break;
                if (v >= 0x00011000 && v < 0x00230000) { bo += snprintf(buf + bo, sizeof buf - bo, " %06x", v); cnt++; }
            }
            logf("coop: relay fire: %08x (class 0028ee28) on the %s, part %d - game returns:%s", g_tf_this, g_cfg.coop_role == 1 ? "HOST" : "JOINER", coop_world_part(), buf);
        }
    }
    coop_on_trigger_fire_inner();
    coop_trig_targets_log(g_tf_this, g_tf_skip == 0);   // what a one-shot acts on (the door hunt)
    if (g_tf_skip == 0) coop_door_pull(g_tf_this);   // mission 8's last door: the player left behind is pulled through
    coop_tl_record(g_tf_this, g_tf_skip == 0);   // the ledger: what really fired here
}
__declspec(naked) void coop_thunk_trigger_fire()     // FUN_001bf670 entry: 83 B9 20 01 00 00 02 (cmp [ecx+0x120], 2) re-executed
{
    __asm {
        pushad
        mov dword ptr [g_tf_this], ecx
        call coop_on_trigger_fire
        popad
        cmp dword ptr [g_tf_skip], 0
        jne skipfire
        cmp dword ptr [ecx + 0x120], 2
        jmp dword ptr [g_tf_resume]
    skipfire:
        ret 4
    }
}
volatile uint32_t g_tc_fn, g_tc_this, g_tc_a1, g_tc_a2, g_tc_esp; volatile uint8_t g_tc_ret;
__declspec(naked) void coop_thunk_trig_test()         // vt+0x48: thiscall (feet*, &playerptr), RET 8
{
    __asm {
        pushad
        mov dword ptr [g_tc_esp], esp
        push dword ptr [g_tc_a2]
        push dword ptr [g_tc_a1]
        mov ecx, dword ptr [g_tc_this]
        call dword ptr [g_tc_fn]
        mov byte ptr [g_tc_ret], al
        mov esp, dword ptr [g_tc_esp]
        popad
        ret
    }
}
__declspec(naked) void coop_thunk_trig_fire()         // vt+4: thiscall (&playerptr), RET 4
{
    __asm {
        pushad
        mov dword ptr [g_tc_esp], esp
        push dword ptr [g_tc_a1]
        mov ecx, dword ptr [g_tc_this]
        call dword ptr [g_tc_fn]
        mov esp, dword ptr [g_tc_esp]
        popad
        ret
    }
}

void coop_supp_flush(const char *why)
{
    if (g_cfg.coop_role != 2 || !g_supp_pend_n) return;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    uint64_t now = GetTickCount64();
    for (int k = 0; k < g_supp_pend_n; k++) {
        uint32_t o = g_supp_pend[k].obj, vt = 0; uint8_t armed = 1;
        if (now - g_supp_pend[k].ms > 3000) continue;
        if (world < 0x80000000 || world >= 0x84000000 || !coop_trig_synced(o) || !coop_safe_copy(&vt, o, 4)) continue;
        coop_safe_copy(&armed, o + 0x11C, 1);
        g_tc_fn = *(volatile uint32_t *)(uintptr_t)(vt + 4); g_tc_this = o; g_tc_a1 = world + 0x30;
        g_trig_replay_this = o;
        coop_thunk_trig_fire();
        g_trig_replay_this = 0;
        *(volatile uint8_t *)(uintptr_t)(o + 0x11C) = 0;
        logf("coop: trigger sync: our held-back one-shot %08x had no replay yet when the list was dropped (%s) - fired here (the host has it)", o, why);
    }
    g_supp_pend_n = 0;
}
void install_trigger_sync(void)
{
    char e[8] = {0};
    g_trig_sync = (GetEnvironmentVariableA("COOP_TRIG_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_trig_sync) { logf("coop: trigger sync: OFF (COOP_TRIG_SYNC=0)"); return; }
    uint32_t site = xbe_va(0x001BF670);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[7] = {0x83, 0xB9, 0x20, 0x01, 0x00, 0x00, 0x02};
    if (memcmp(code, kExpect, 7) != 0) { logf("coop: trigger sync: 001bf670 bytes mismatch - not installed"); g_trig_sync = 0; return; }
    g_tf_resume = site + 7;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_trigger_fire - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90; code[6] = 0x90;
    logf("coop: trigger sync installed at FUN_001bf670 (host counts activations, joiner replays them)");
}
extern "C" void coop_ob_check(void)
{
    g_ob_skip = 0;
    if (g_ob_on != 1 || !g_cfg.coop_role || g_ob_replay) return;
    uint32_t node = g_ob_ecx, def = 0; uint8_t mode = 9;
    coop_safe_copy(&def, node + 0x20, 4); if (def) coop_safe_copy(&mode, def + 0xC, 1);
    if (g_cfg.coop_role == 1) {
        g_ob_hist[g_ob_hist_w & 15].seq = ++g_ob_seq; g_ob_hist[g_ob_hist_w & 15].node = node; g_ob_hist_w++;
        coop_jr_ob(g_ob_hist[(g_ob_hist_w - 1) & 15]);   // the hot catch-up journal
        g_ob_stats[0]++;
        logf("coop: objective sync: HOST objective node %08x (mode %u: %s) -> joiner", node, mode, mode == 0 ? "activate" : mode == 1 ? "progress" : "other");
    } else {
        g_ob_skip = 1; g_ob_stats[1]++;
        logf("coop: objective sync: JOINER local objective node %08x (mode %u) dropped - the host's decides", node, mode);
    }
}
__declspec(naked) void coop_thunk_objective()      // FUN_001c2290 entry: 8B 41 20 0F BE 50 0C re-executed
{
    __asm {
        pushad
        mov dword ptr [g_ob_ecx], ecx
        call coop_ob_check
        popad
        cmp dword ptr [g_ob_skip], 0
        jne skipob
        mov eax, dword ptr [ecx + 0x20]
        movsx edx, byte ptr [eax + 0xC]
        jmp dword ptr [g_ob_resume]
    skipob:
        ret 4
    }
}
volatile uint32_t g_obr_fn, g_obr_ecx, g_obr_esp;
__declspec(naked) void coop_thunk_ob_replay()
{
    __asm {
        pushad
        mov dword ptr [g_obr_esp], esp
        push 0
        mov ecx, dword ptr [g_obr_ecx]
        call dword ptr [g_obr_fn]
        mov esp, dword ptr [g_obr_esp]
        popad
        ret
    }
}
void install_objective_sync(void)
{
    char e[8] = {0};
    g_ob_on = (GetEnvironmentVariableA("COOP_OBJ_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_ob_on) { logf("coop: objective sync: OFF (COOP_OBJ_SYNC=0)"); return; }
    uint32_t site = xbe_va(0x001C2290);
    auto *c = (uint8_t *)(uintptr_t)site;
    static const uint8_t k[7] = {0x8B, 0x41, 0x20, 0x0F, 0xBE, 0x50, 0x0C};
    if (memcmp(c, k, 7) != 0) { logf("coop: objective sync: 001c2290 bytes mismatch - not installed"); g_ob_on = 0; return; }
    g_ob_resume = site + 7;
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_objective - (site + 5)); memcpy(c + 1, &rel, 4); c[5] = 0x90; c[6] = 0x90;
    logf("coop: objective sync installed at FUN_001c2290 (objective nodes: host decides, joiner replays)");
}
// PICKUP SYNC (owner day 14: "pickups next"). FUN_001bed90 marks a pickup item COLLECTED (+0x154 = 1; the
// item tick FUN_001e4580 then removes it). ESI = the item, ECX = the item pool (64 slots x 0x160, slot flag
// at pool +0x5804), stack arg = sound flag, RET 4. Its callers (FUN_001c9dd0 weapon swap, FUN_001eacd0 /
// FUN_001e4530 ...) hand out the ammo / weapon first; this only marks the item. Each copy tells the other
// which item went ("CLPU" {seq, slot, type +0x140, sub +0x148, pos +0xA0}, 3 sends); the other marks ITS
// item collected through the same function (sound flag 0) - nobody gets the partner's ammo.
// Entry F6 86 52 01 00 00 08 (test byte [esi+0x152],8) re-executed last (the next JE reads its flags).
// Env COOP_PICKUP_SYNC=0 = off.
volatile uint32_t g_pu_resume, g_pu_esi, g_pu_ecx, g_pu_snd, g_pu_replay, g_pu_fn;
int g_pu_on;

PickMsg g_pu_out[8]; int g_pu_out_n; int g_pu_out_sends;
PickMsg g_pu_in[16]; int g_pu_in_n; uint8_t g_pu_in_age[16];   // frames waited (dr2: the pickup can beat its mirrored drop)
uint32_t g_pu_seq, g_pu_stats[3];   // sent, applied, unmatched
void pu_item_info(uint32_t it, uint32_t pool, int32_t *slot, uint32_t *type, uint8_t *sub, float pos[3])
{
    *slot = -1; *type = 0; *sub = 0; pos[0] = pos[1] = pos[2] = 0;
    if (pool >= 0x80000000 && pool < 0x84000000 && it >= pool && it < pool + 64 * 0x160 && (it - pool) % 0x160 == 0) *slot = (int32_t)((it - pool) / 0x160);
    coop_safe_copy(type, it + 0x140, 4); coop_safe_copy(sub, it + 0x148, 1); coop_safe_copy(pos, it + 0xA0, 12);
}
extern "C" void coop_pickup_note(void)
{
    if (g_pu_replay) return;
    uint32_t it = g_pu_esi, pool = g_pu_ecx;
    uint8_t done = 0; coop_safe_copy(&done, it + 0x154, 1);
    if (done) return;                                    // already collected
    PickMsg m = {}; m.magic = 0x55504C43; m.seq = ++g_pu_seq ^ (g_cfg.coop_role << 24);
    pu_item_info(it, pool, &m.slot, &m.type, &m.sub, m.pos);
    uint32_t gp = *(volatile uint32_t *)(uintptr_t)0x002D0D64, vt = 0; coop_safe_copy(&vt, it, 4);
    static int n;
    if (n++ < 60) logf("coop: pickup sync: WE collected item %08x (vt %08x, pool %08x%s, slot %d) type %u sub %u at %.1f %.1f %.1f (sound %u) -> peer",
                       it, vt, pool, pool == gp ? " = *0x2D0D64" : "", m.slot, m.type, m.sub, m.pos[0], m.pos[1], m.pos[2], g_pu_snd & 0xFF);
    if (g_pu_out_n < 8) { g_pu_out[g_pu_out_n++] = m; g_pu_out_sends = 3; }
    g_pu_stats[0]++;
}
__declspec(naked) void coop_thunk_pickup()
{
    __asm {
        pushad
        mov dword ptr [g_pu_esi], esi
        mov dword ptr [g_pu_ecx], ecx
        mov eax, dword ptr [esp + 0x24]
        mov dword ptr [g_pu_snd], eax
        call coop_pickup_note
        popad
        test byte ptr [esi + 0x152], 8
        jmp dword ptr [g_pu_resume]
    }
}
__declspec(naked) void coop_call_pickup()   // ECX = pool, ESI = item: FUN_001bed90(0) through the trampoline
{
    __asm {
        pushad
        mov ecx, dword ptr [g_pu_ecx]
        mov esi, dword ptr [g_pu_esi]
        push 0
        call dword ptr [g_pu_fn]
        popad
        ret
    }
}
void install_pickup_sync(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_PICKUP_SYNC", e, sizeof e) && e[0] == '0') { logf("coop: pickup sync: OFF (COOP_PICKUP_SYNC=0)"); return; }
    static const uint8_t k[7] = {0xF6, 0x86, 0x52, 0x01, 0x00, 0x00, 0x08};
    uint32_t a = xbe_va(0x001BED90); auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, k, 7) != 0) { logf("coop: pickup sync: FUN_001bed90 bytes mismatch - not installed"); return; }
    // the replay call must skip our entry jump: a trampoline = the original test + a jump to +7
    static uint8_t *tramp = (uint8_t *)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) { logf("coop: pickup sync: no trampoline memory - not installed"); return; }
    memcpy(tramp, k, 7); tramp[7] = 0xE9; int32_t r2 = (int32_t)((a + 7) - ((uint32_t)(uintptr_t)tramp + 12)); memcpy(tramp + 8, &r2, 4);
    g_pu_fn = (uint32_t)(uintptr_t)tramp; g_pu_resume = a + 7;
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_pickup - (a + 5)); memcpy(c + 1, &rel, 4);
    c[5] = 0x90; c[6] = 0x90;
    g_pu_on = 1;
    logf("coop: pickup sync installed at FUN_001bed90 (a collected item is collected on the other copy too)");
}
// DROP / SWAP MIRROR (owner day 14: "sync the enemy drops too AND weapon swapping"). Every DYNAMIC pickup
// is initialised by FUN_001ddd90 (thiscall ECX = type -> +0x140; stack: item, sub -> +0x148, model, +0x150,
// flags +0x152, +0x153; EAX = the 4x4 matrix -> +0x70..+0xAF). Level items use FUN_001ddef0 instead.
// Step 1 (discovery): log each init with the code addresses on the stack (which spawner / caller).
// Entry 55 8B EC 83 E4 F0 re-executed.
volatile uint32_t g_dr_resume, g_dr_ecx, g_dr_esp, g_dr_replay;
extern volatile uint32_t g_drs_fn;   // FUN_001e10d0 (set at install, used by the mirror spawn)

DropRec g_dr_new[16]; int g_dr_new_n;
extern "C" void coop_drop_note(void)
{
    if (g_dr_replay || g_dr_new_n >= 16) return;
    DropRec &r = g_dr_new[g_dr_new_n++];
    const uint32_t *sp = (const uint32_t *)(uintptr_t)g_dr_esp;
    r.item = sp[1]; r.type = g_dr_ecx; r.sub = sp[2] & 0xFF; r.model = sp[3];
    int k = 0;
    for (int i = 0; i < 0x80 && k < 6; i++) { uint32_t v = 0; if (!coop_safe_copy(&v, g_dr_esp + 4 * i, 4)) break; if (v >= 0x00011000 && v < 0x00230000) r.stk[k++] = v; }
    for (; k < 6; k++) r.stk[k] = 0;
}
__declspec(naked) void coop_thunk_drop()
{
    __asm {
        pushad
        mov dword ptr [g_dr_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_dr_esp], eax
        call coop_drop_note
        popad
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_dr_resume]
    }
}
void install_drop_sync(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_DROP_SYNC", e, sizeof e) && e[0] == '0') { logf("coop: drop sync: OFF (COOP_DROP_SYNC=0)"); return; }
    static const uint8_t k[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    uint32_t a = xbe_va(0x001DDD90); auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, k, 6) != 0) { logf("coop: drop sync: FUN_001ddd90 bytes mismatch - not installed"); return; }
    g_dr_resume = a + 6;
    g_drs_fn = xbe_va(0x001E10D0);
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_drop - (a + 5)); memcpy(c + 1, &rel, 4); c[5] = 0x90;
    logf("coop: drop sync installed at FUN_001ddd90 (dynamic pickup inits)");
}
// Step 2 (dr1 discovery -> rules). Stacks of the inits:
//   level items      1ddf4c (FUN_001ddef0) / 1e14b7 (FUN_001e1380)        -> identical on both copies: local
//   ENEMY DROPS      inside FUN_001ea8a0 (1eaa93 / 1eac9f) or FUN_001e7090 (1e7218 / 1e73b7), from the pawn
//                    tick 1f090e; ammo 0/1, weapon 2/x, 1/3. Each copy's puppet dies elsewhere (dr1: 4-5 m
//                    apart) -> HOST decides: the host mirrors its drops, the joiner removes its own.
//   WEAPON SWAP DROP inside FUN_001e2920 (1e2a4a) <- the player update (1f07aa): the old weapon, ~0.5 s after
//                    the swap's collect -> mirrored by whoever swapped.
//   anything else    local.
// Mirror = "CLDR" {seq, kind, type, sub, matrix 4x4} (3 sends); the peer spawns it with FUN_001e10d0
// (EAX = item pool; stack type, sub, matrix*, velocity*, angular velocity*; RET 0x14) at zero velocity.
volatile uint32_t g_drs_fn, g_drs_pool, g_drs_type, g_drs_sub;
__declspec(align(16)) float g_drs_mat[16], g_drs_vel[4], g_drs_avel[4];
__declspec(naked) void coop_call_spawn_item()
{
    __asm {
        pushad
        mov eax, dword ptr [g_drs_pool]
        push offset g_drs_avel
        push offset g_drs_vel
        push offset g_drs_mat
        push dword ptr [g_drs_sub]
        push dword ptr [g_drs_type]
        call dword ptr [g_drs_fn]
        popad
        ret
    }
}

DropMsg g_drm_out[8]; int g_drm_out_n, g_drm_out_sends;
DropMsg g_drm_in[16]; int g_drm_in_n;
uint32_t g_drm_seq, g_drm_stats[4];   // mirrored out, spawned from the peer, own enemy drops removed, local
int dr_kind(const DropRec &r)
{
    for (int i = 0; i < 6; i++) {
        uint32_t v = r.stk[i];
        if (v == 0x1DDF4C) return 0;                                   // level item
        if ((v >= 0x1EA8A0 && v < 0x1EACD0) || (v >= 0x1E7090 && v < 0x1E74B0)) return 1;   // enemy drop
        if (v >= 0x1E2920 && v < 0x1E2B90) return 2;                   // weapon swap drop
    }
    return 0;
}
void coop_drop_step(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_DROP_SYNC", e, sizeof e) && e[0] == '0'); }
    uint32_t pool = *(volatile uint32_t *)(uintptr_t)0x002D0D64;
    {   // the item model table, once per level (which drops can be mirrored here)
        static uint32_t dumped_for;
        uint32_t lvl = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
        if (pool >= 0x80000000 && pool < 0x84000000 && lvl != dumped_for) {
            dumped_for = lvl;
            uint8_t c[4] = {0, 0, 0, 0}; uint32_t cp = 0, tb = 0, e[24] = {0};
            coop_safe_copy(&cp, pool + 0x5844, 4); if (cp >= 0x80000000 && cp < 0x84000000) coop_safe_copy(c, cp, 4);
            coop_safe_copy(&tb, pool + 0x5800, 4); if (tb >= 0x80000000 && tb < 0x84000000) coop_safe_copy(e, tb, sizeof e);
            char b[400]; int o = 0;
            for (int k = 0; k < 24; k++) o += snprintf(b + o, sizeof b - o, " %d:%08x", k, e[k]);
            logf("coop: drop sync: item models (counts %u %u %u %u):%s", c[0], c[1], c[2], c[3], b);
        }
    }
    for (int i = 0; i < g_dr_new_n; i++) {
        const DropRec &r = g_dr_new[i];
        int kind = dr_kind(r);
        float m[16] = {}; coop_safe_copy(m, r.item + 0x70, 64);
        if (!on || !g_cfg.coop_role || !kind) { g_drm_stats[3]++; continue; }
        if (kind == 1 && g_cfg.coop_role == 2) {          // the joiner's own enemy drop: the host's arrives instead
            g_pu_ecx = pool; g_pu_esi = r.item;
            g_pu_replay = 1; coop_call_pickup(); g_pu_replay = 0;
            g_drm_stats[2]++;
            static int jl; if (jl++ < 40) logf("coop: drop sync: JOINER's own enemy drop %08x (type %u sub %u at %.1f %.1f %.1f) removed - the host's comes", r.item, r.type, r.sub, m[12], m[13], m[14]);
            continue;
        }
        DropMsg d = {}; d.magic = 0x52444C43; d.seq = ++g_drm_seq ^ ((uint32_t)g_cfg.coop_role << 24); d.kind = (uint32_t)kind; d.type = r.type; d.sub = r.sub;
        memcpy(d.mat, m, 64);
        if (g_drm_out_n < 8) { g_drm_out[g_drm_out_n++] = d; g_drm_out_sends = 3; }
        g_drm_stats[0]++;
        static int ol; if (ol++ < 60) logf("coop: drop sync: %s %08x type %u sub %u at %.1f %.1f %.1f -> mirrored to the peer", kind == 1 ? "enemy drop" : "SWAP drop (our old weapon)", r.item, r.type, r.sub, m[12], m[13], m[14]);
    }
    g_dr_new_n = 0;
    if (g_drm_out_n && g_drm_out_sends > 0) {
        for (int i = 0; i < g_drm_out_n; i++) sendto(g_coop_sock, (const char *)&g_drm_out[i], (int)sizeof(DropMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        if (--g_drm_out_sends == 0) g_drm_out_n = 0;
    }
    for (int q = 0; q < g_drm_in_n; q++) {
        const DropMsg &d = g_drm_in[q];
        if (pool < 0x80000000 || pool >= 0x84000000 || d.type > 4) continue;
        {   // play 20261114_171637 (the host crashed, AV 0x1CAA60 reading [0 + 0x48]): the joiner's SWAP drop of a weapon
            // this level has no pickup model for (type 2 sub 0). FUN_001E10D0 takes the item's model from
            // *(pool + 0x5800)[base + sub] (base = the counts *(pool + 0x5844) of the types before: 1 -> c0, 0 -> c0+c1,
            // 3 -> +c2, 4 -> +c3; weapons (2) -> 0) and FUN_001CAA50 reads it unchecked. The swapper's own drop used its
            // held weapon's model. No model here -> the drop is not mirrored.
            uint8_t c[4] = {0, 0, 0, 0}; uint32_t cp = 0, tb = 0, mdl = 0;
            coop_safe_copy(&cp, pool + 0x5844, 4); if (cp >= 0x80000000 && cp < 0x84000000) coop_safe_copy(c, cp, 4);
            int base = d.type == 1 ? c[0] : d.type == 0 ? c[0] + c[1] : d.type == 3 ? c[0] + c[1] + c[2] : d.type == 4 ? c[0] + c[1] + c[2] + c[3] : 0;
            coop_safe_copy(&tb, pool + 0x5800, 4);
            if (tb >= 0x80000000 && tb < 0x84000000) coop_safe_copy(&mdl, tb + (uint32_t)((base + (int)(d.sub & 0xFF)) & 0xFF) * 4, 4);
            if (!mdl) {
                static int nl; if (nl++ < 20) logf("coop: drop sync: the PEER's %s (type %u sub %u) has no item model in this level - not spawned here", d.kind == 1 ? "enemy drop" : "swap drop", d.type, d.sub);
                continue;
            }
        }
        memcpy(g_drs_mat, d.mat, 64);
        memset(g_drs_vel, 0, sizeof g_drs_vel); memset(g_drs_avel, 0, sizeof g_drs_avel);
        g_drs_pool = pool; g_drs_type = d.type; g_drs_sub = d.sub;
        g_dr_replay = 1; coop_call_spawn_item(); g_dr_replay = 0;
        g_drm_stats[1]++;
        static int il; if (il++ < 60) logf("coop: drop sync: the PEER's %s (type %u sub %u at %.1f %.1f %.1f) spawned here", d.kind == 1 ? "enemy drop" : "swap drop", d.type, d.sub, d.mat[12], d.mat[13], d.mat[14]);
    }
    g_drm_in_n = 0;
}
void coop_drop_recv(const uint8_t *raw, int len)
{
    if (len < (int)sizeof(DropMsg)) return;
    const DropMsg &d = *(const DropMsg *)raw;
    static uint32_t seen[32]; static int sw;
    for (int i = 0; i < 32; i++) if (seen[i] == d.seq) return;
    seen[sw++ & 31] = d.seq;
    if (d.kind == 1 && g_cfg.coop_role != 2) return;     // enemy drops: host -> joiner only
    if (g_drm_in_n < 16) g_drm_in[g_drm_in_n++] = d;
}
void coop_pickup_recv(const uint8_t *raw, int len)
{
    if (len < (int)sizeof(PickMsg)) return;
    const PickMsg &m = *(const PickMsg *)raw;
    static uint32_t seen[32]; static int sw;
    for (int i = 0; i < 32; i++) if (seen[i] == m.seq) return;
    seen[sw++ & 31] = m.seq;
    if (g_pu_in_n < 16) { g_pu_in_age[g_pu_in_n] = 0; g_pu_in[g_pu_in_n++] = m; }
}
// ORPHANED ITEMS (local two-copy runs both1old / both1new / both1fix, mission 1 on the recorded two-player routes: the host
// crashed at 256.9 s (AV 0x1B8094, the -246 package too), then both copies at 305 s (AV 0x1B8035) - each time in the same
// millisecond a pickup item was collected). A pickup item's tick FUN_001e4580, once the item is collected (+0x154), fires its
// script events: FUN_001b7ff0(*record, count, player) with record = item +0x158, which lives in its LEVEL PART's memory. A part
// loads into one of two part slots and the next part of that slot reuses the memory (coop_ctx_part), but the game leaves the
// old part's items in the global item pool (*0x2D0D64, 64 x 0x160): alone, a player can never reach them again. In co-op the
// player who went first (host, 252 s) turned the world to part 2 and part 3 streamed into slot 0 over part 1; the joiner, still
// on part 1's ground, picked up part-1 items: the host's replay of it (256.9 s) and the joiner's own pickup on its world, also
// advanced by the partner rules (305 s), both fired a record that was part 3's data now (names 0x2D / -1). Now each copy keeps,
// per pool item, the part its record belonged to once that part was loaded; when that memory holds another part, the item is
// ORPHANED: its record is cleared (its part's scripts are gone) and it is collected the game's way without a sound or a message
// to the partner (FUN_001bed90 through the pickup trampoline) - it disappears as it would have with its part.
static uint32_t g_io_rec[64]; static int32_t g_io_part[64]; static uint32_t g_io_n;
void coop_item_orphans(void)
{
    if (!g_cfg.coop_role) return;
    uint32_t pool = *(volatile uint32_t *)(uintptr_t)0x002D0D64, W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    if (pool < 0x80000000 || pool >= 0x84000000 || W < 0x80000000 || W >= 0x84000000) return;
    for (int i = 0; i < 64; i++) {
        uint32_t it = pool + (uint32_t)i * 0x160, vt = 0, rec = 0; uint8_t used = 0, done = 1;
        if (!coop_safe_copy(&used, pool + 0x5804 + i, 1) || !used || !coop_safe_copy(&vt, it, 4) || vt < 0x10000 || vt >= 0x00400000 ||
            !coop_safe_copy(&done, it + 0x154, 1) || done || !coop_safe_copy(&rec, it + 0x158, 4) || rec < 0x80000000 || rec >= 0x84000000) {
            g_io_rec[i] = 0; continue;   // free, collected, or no script record (a dynamic drop)
        }
        int p = coop_ctx_part(rec);
        if (g_io_rec[i] != rec) {   // a new item in this pool slot: learn its part once that part is loaded
            g_io_rec[i] = 0;
            if (p < 0) continue;   // the level's own memory, not a part's
            bool loading = false;
            for (int k = 0; k < 2; k++) if (*(volatile int32_t *)(uintptr_t)(W + 0x49D0 + k * 0x880 + 8) == p && coop_slot_loading(W, k)) loading = true;
            if (loading) continue;
            g_io_rec[i] = rec; g_io_part[i] = p;
            continue;
        }
        if (p < 0 || p == g_io_part[i]) continue;
        float pos[3] = {0, 0, 0}; uint32_t ty = 0; coop_safe_copy(pos, it + 0xA0, 12); coop_safe_copy(&ty, it + 0x140, 4);
        *(volatile uint32_t *)(uintptr_t)(it + 0x158) = 0;   // FUN_001e4580 fires nothing for a cleared record
        if (g_pu_on && g_pu_fn) { g_pu_ecx = pool; g_pu_esi = it; g_pu_replay = 1; coop_call_pickup(); g_pu_replay = 0; }
        g_io_rec[i] = 0;
        if (g_io_n++ < 60)
            logf("coop: pickup items: item %08x (slot %d type %u at %.1f %.1f %.1f) belonged to part %d, whose memory now holds part %d - orphaned: its script record cleared, %s",
                 it, i, ty, pos[0], pos[1], pos[2], g_io_part[i], p, g_pu_on && g_pu_fn ? "removed (collected without a sound or a message)" : "left in place (pickup sync off)");
    }
}
void coop_pickup_step(void)
{
    coop_item_orphans();   // first: a peer's pickup must never match an orphaned item
    if (!g_pu_on || !g_cfg.coop_role) return;
    if (g_pu_out_n && g_pu_out_sends > 0) {
        for (int i = 0; i < g_pu_out_n; i++) sendto(g_coop_sock, (const char *)&g_pu_out[i], (int)sizeof(PickMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        if (--g_pu_out_sends == 0) g_pu_out_n = 0;
    }
    uint32_t pool = *(volatile uint32_t *)(uintptr_t)0x002D0D64;
    PickMsg keep[16]; uint8_t keep_age[16]; int nkeep = 0;
    for (int q = 0; q < g_pu_in_n; q++) {
        const PickMsg &m = g_pu_in[q];
        // pu1: level items match their slot at 0 m; enemy DROPS (type 1 sub 3, dynamic slots) lie where each
        // copy's own physics put them (0.1-2 m apart, some more) -> nearest of the type within 5 m
        uint32_t best = 0; float bd = 25.0f, nearest = 1e30f;
        auto live = [&](uint32_t it) -> bool {   // in use (pool +0x5804 + slot; the collect clears it) and not collected
            uint8_t done = 1, used = 0; uint32_t vt = 0;
            if (it < pool || (it - pool) % 0x160 || (it - pool) / 0x160 >= 64) return false;
            coop_safe_copy(&used, pool + 0x5804 + (it - pool) / 0x160, 1);
            return used && coop_safe_copy(&vt, it, 4) && vt >= 0x10000 && vt < 0x00400000 && coop_safe_copy(&done, it + 0x154, 1) && !done;
        };
        auto score = [&](uint32_t it) {
            int32_t sl; uint32_t ty; uint8_t sb; float pp[3];
            pu_item_info(it, pool, &sl, &ty, &sb, pp);
            if (ty != m.type || sb != m.sub || !live(it)) return;
            float dx = pp[0] - m.pos[0], dy = pp[1] - m.pos[1], dz = pp[2] - m.pos[2], d = dx * dx + dy * dy + dz * dz;
            if (d < nearest) nearest = d;
            if (d < bd) { bd = d; best = it; }
        };
        if (pool >= 0x80000000 && pool < 0x84000000) {
            if (m.slot >= 0 && m.slot < 64) score(pool + (uint32_t)m.slot * 0x160);
            if (!best) for (uint32_t i = 0; i < 64; i++) score(pool + i * 0x160);
        }
        if (!best && ++g_pu_in_age[q] < 60) { keep[nkeep] = m; keep_age[nkeep++] = g_pu_in_age[q]; continue; }   // retry next frame (1 s)
        if (!best) {
            g_pu_stats[2]++;
            static int un; if (un++ < 30) logf("coop: pickup sync: the peer's item (slot %d type %u sub %u at %.1f %.1f %.1f) has no live match within 5 m here (nearest of that type %.1f m)", m.slot, m.type, m.sub, m.pos[0], m.pos[1], m.pos[2], nearest < 1e29f ? sqrtf(nearest) : -1.0f);
            continue;
        }
        g_pu_ecx = pool; g_pu_esi = best;
        g_pu_replay = 1; coop_call_pickup(); g_pu_replay = 0;
        g_pu_stats[1]++;
        static int ap; if (ap++ < 60) logf("coop: pickup sync: the PEER collected item %08x (slot %d type %u sub %u, %.2f m off%s) -> collected here too", best, m.slot, m.type, m.sub, sqrtf(bd), g_pu_in_age[q] ? ", after a wait" : "");
    }
    for (int i = 0; i < nkeep; i++) { g_pu_in[i] = keep[i]; g_pu_in_age[i] = keep_age[i]; }
    g_pu_in_n = nkeep;
}
void coop_ob_step(void)
{
    if (g_ob_on != 1 || !g_cfg.coop_role) return;
    if (g_cfg.coop_role == 1 && g_ob_hist_w && !g_cu_on) {   // the last 16 actions, every 10th frame (UDP; the joiner dedupes by seq) - not while the hot catch-up streams
        static uint32_t f;
        if ((f++ % 10) == 0) {
            struct { uint32_t magic, n; ObAct a[16]; } pk;
            pk.magic = 0x424F4C43; pk.n = g_ob_hist_w < 16 ? g_ob_hist_w : 16;
            for (uint32_t i = 0; i < pk.n; i++) pk.a[i] = g_ob_hist[(g_ob_hist_w - pk.n + i) & 15];
            sendto(g_coop_sock, (const char *)&pk, 8 + pk.n * 8, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        }
    }
}
void coop_ob_recv(const uint8_t *raw, int len)
{
    if (g_ob_on != 1 || g_cfg.coop_role != 2 || len < 8) return;
    uint32_t n = *(const uint32_t *)(raw + 4);
    if (n > 16 || len < (int)(8 + n * 8)) return;
    const uint32_t *a = (const uint32_t *)(raw + 8);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t seq = a[2 * i], node = a[2 * i + 1], vt = 0;
        if (seq <= g_ob_last_in) continue;
        g_ob_last_in = seq;
        if (!coop_safe_copy(&vt, node, 4) || vt != 0x0028EB2C) { logf("coop: objective sync: host node %08x is not an objective node here (vt %08x) - skipped", node, vt); continue; }
        {   // backstop (the cause is fixed at the mission start, coop.cpp): FUN_001c2290 reads [[node+0x20]+0xC]
            uint32_t d = 0; uint8_t mode = 0;
            if (!coop_safe_copy(&d, node + 0x20, 4) || d < 0x80000000 || d >= 0x84000000 || !coop_safe_copy(&mode, d + 0xC, 1)) {
                static int bl; if (bl++ < 20) logf("coop: objective sync: host node %08x (seq %u) is not set up here (+0x20 = %08x) - skipped", node, seq, d);
                continue;
            }
        }
        g_obr_fn = *(volatile uint32_t *)(uintptr_t)(vt + 8); g_obr_ecx = node;
        g_ob_replay = 1; coop_thunk_ob_replay(); g_ob_replay = 0;
        g_ob_stats[2]++;
        logf("coop: objective sync: JOINER replayed the host's objective node %08x (seq %u)", node, seq);
    }
}
void coop_melee_step(void);
void coop_state_scan(void);
void coop_mission_fail_step(uint32_t obj);
void coop_mf_apply(void);
void coop_restart_reset(void);
// the part-load sweep (see coop_path_rec): host, once after a part switch indexed new triggers
static void coop_trig_sweep(uint32_t world)
{
    if (!g_sweep_n || g_cfg.coop_role != 1) return;
    int n = g_sweep_n; g_sweep_n = 0;
    uint64_t now = GetTickCount64();
    int fired = 0, tested = 0;
    char tl[640]; int tl_n = 0; tl[0] = 0;
    for (int k = 0; k < n; k++) {
        int i = g_sweep_idx[k];
        if (i >= g_trig_n) continue;
        uint32_t o = g_trig_obj[i], vt = 0, ty = 1, sub = 1; uint8_t armed = 0;
        if (!o || !coop_safe_copy(&vt, o, 4) || vt != 0x0028EF88) continue;                  // class A: the swept volume test
        coop_safe_copy(&ty, o + 0x120, 4); coop_safe_copy(&sub, o + 0x124, 4); coop_safe_copy(&armed, o + 0x11C, 1);
        if (ty != 0 || sub != 0 || !armed || coop_trig_env_only(o)) continue;              // armed one-shots (sub 1 / 2 = part requests)
        tested++;
        if (tl_n < 600) tl_n += snprintf(tl + tl_n, sizeof tl - tl_n, " #%d %08x", i, o);
        for (int who = 0; who < 2 && armed; who++) {
            int cnt = g_path_n[who], w = g_path_w[who];
            for (int s = 1; s < cnt; s++) {
                const PathPt &a = g_path[who][(w - cnt + s - 1 + 2048) % 1024], &b = g_path[who][(w - cnt + s + 2048) % 1024];
                if (now - a.ms > 30000) continue;
                __declspec(align(16)) static float prev[4], cur[4], keep[4], jrow[4], orow[4];
                memcpy(prev, a.p, 16); memcpy(cur, b.p, 16);
                memcpy(keep, (const void *)(uintptr_t)(world + 0x1C0), 16);
                memcpy((void *)(uintptr_t)(world + 0x1C0), prev, 16);
                bool row = false;
                if (who == 1 && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) {   // the joiner's: its position as the player row
                    coop_safe_copy(orow, world + 0x40, 16); coop_safe_copy(jrow, g_p10_gdst + 0xA0, 12); jrow[3] = orow[3];
                    memcpy((void *)(uintptr_t)(world + 0x40), jrow, 16); row = true;
                }
                g_tc_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_tc_this = o;
                g_tc_a1 = (uint32_t)(uintptr_t)cur; g_tc_a2 = world + 0x30; g_tc_ret = 0;
                coop_thunk_trig_test();
                if (row) memcpy((void *)(uintptr_t)(world + 0x40), orow, 16);
                memcpy((void *)(uintptr_t)(world + 0x1C0), keep, 16);
                if (g_tc_ret) {
                    *(volatile uint8_t *)(uintptr_t)(o + 0x11C) = 0;   // as the game's loop does
                    armed = 0; fired++;
                    if (who == 1) { g_trig_stats[0]++; g_fj_obj = o; g_fj_ms = GetTickCount64(); g_cp_who = 2; g_cp_ms = g_fj_ms; }
                    logf("coop: trigger sync: part-load sweep - trigger #%d %08x lay on the %s path (%.1f %.1f %.1f, %.1f s ago) before this part's triggers existed - fired now",
                         i, o, who ? "JOINER's" : "HOST's", b.p[0], b.p[1], b.p[2], (float)(now - b.ms) / 1000.0f);
                    break;
                }
            }
        }
    }
    float back[2] = {0, 0};
    for (int who = 0; who < 2; who++) if (g_path_n[who]) back[who] = (float)(now - g_path[who][(g_path_w[who] - g_path_n[who] + 2048) % 1024].ms) / 1000.0f;
    logf("coop: trigger sync: part-load sweep - %d new one-shot(s) tested along the paths (host %d points / %.1f s, joiner %d points / %.1f s), %d fired:%s",
         tested, g_path_n[0], back[0], g_path_n[1], back[1], fired, tl);
}
// every frame, both roles (after the receive loop)
void coop_trig_step(uint32_t obj)
{
    coop_anim_step(obj);
    coop_pj_step();
    coop_melee_step();
    coop_ob_step();
    coop_drop_step();     // first: a mirrored drop must exist before the peer's pickup of it is matched
    coop_pickup_step();
    coop_prop_step();
    coop_jp_frame(g_cfg.coop_role == 1 ? g_p10_gdst : 0);
    coop_pool_watch();
    coop_logic_census();
    coop_main_obj_poll(obj);
    coop_state_scan();
    coop_mission_fail_step(obj);
    {   // no-pause: how many world frames ran under the pause menu
        extern volatile uint32_t g_np_runs; static uint32_t last; static uint64_t lt;
        if (g_np_runs != last && GetTickCount64() - lt > 3000) { lt = GetTickCount64(); logf("coop: no-pause: the world ran %u frames under the pause menu so far", g_np_runs); last = g_np_runs; }
    }
    coop_reg_dump(obj);
    coop_spawn_track();
    coop_spawn_force();
    coop_copy_step();   // the enemy copies (co-op difficulty, host)
    coop_enemy_spacing();   // no two soldiers on one spot (host)
    coop_form_watch();      // COOP_FORM_TRACE=1 (diagnostic)
    coop_react_tick();  // the in-combat waits (co-op difficulty)
    coop_spawner_dump();
    coop_enemy_dump();    // COOP_ENEMY_DUMP=<s> (diagnostic)
    coop_kill_test();     // COOP_KILL_TEST (host test) - every frame, partner or not
    if (g_trig_sync != 1 || !g_cfg.coop_role || obj < 0x80000000 || obj >= 0x84000000) return;
    coop_path_rec();   // the part-load sweep's paths (host)
    coop_trig_table();
    if (!g_trig_n) return;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    if (world < 0x80000000 || world >= 0x84000000) return;
    if (g_cfg.coop_role == 1) {
        g_exit_by_joiner = 1;   // a level end requested inside this block is the JOINER's (cleared below)
        uint32_t part_req0 = *(volatile uint32_t *)(uintptr_t)(world + 0x5AE8);   // a part switch requested in this block = the joiner's
        // the joiner's requests: fire each for both (a one-shot only if it has not fired yet)
        for (int q = 0; q < g_trig_req_in_n; q++) {
            int i = g_trig_req_in[q];
            if (i >= g_trig_n) continue;
            uint32_t o = g_trig_obj[i], vt = 0, ty = 0; uint8_t armed = 0;
            if (!o || !coop_trig_synced(o) || coop_trig_env_only(o)) continue;   // fog / light stay local (an older joiner's request)
            coop_safe_copy(&vt, o, 4); coop_safe_copy(&ty, o + 0x120, 4); coop_safe_copy(&armed, o + 0x11C, 1);
            if (ty == 0 && (g_trig_cnt[i] > 0 || !armed)) {
                static int dl;
                if (dl++ < 100) logf("coop: trigger sync: joiner request for one-shot #%d %08x - already fired here", i, o);
                continue;
            }
            // THE SPAWN POSITION (20261115 #17/#18 RE): the activation's arg = world+0x30; the trigger's
            // targets include the SPAWN-POINT markers, whose vt+8 copies the position row from [arg+0x10]
            // (= world+0x40, the game's per-frame PLAYER position) into their own +0x10 - and the spawn
            // later builds its request pos from it (FUN_001b3030 passes [spawner+0x1C]; FUN_001b2af0 /
            // FUN_001af880 movaps the record object's +0x10 row). Per-copy state = the LOCAL player's
            // position -> the two copies spawned the same wave at DIFFERENT spawn points (the final-part
            // desync). Write the JOINER'S position row (our clone's feet) into world+0x40 before firing,
            // restore after. (The trigger's own +0x10 is the TARGET-ARRAY pointer - the first attempt
            // crashed there, 0x1b48b9.)
            __declspec(align(16)) static float jrow[4], orow[4];
            bool row_saved = false;
            {
                uint32_t c2 = g_p10_gdst;
                if (c2 >= 0x80000000 && c2 < 0x84000000) {
                    coop_safe_copy(orow, world + 0x40, 16);
                    coop_safe_copy(jrow, c2 + 0xA0, 12); jrow[3] = orow[3];
                    memcpy((void *)(uintptr_t)(world + 0x40), jrow, 16);
                    row_saved = true;
                    static int sw;
                    if (sw++ < 40) logf("coop: trigger sync: request #%d %08x fired at the JOINER's feet %.1f %.1f %.1f (the player row written)", i, o, jrow[0], jrow[1], jrow[2]);
                }
            }
            g_tc_fn = *(volatile uint32_t *)(uintptr_t)(vt + 4); g_tc_this = o; g_tc_a1 = world + 0x30;
            coop_thunk_trig_fire();                                                   // the hook counts it
            if (row_saved) memcpy((void *)(uintptr_t)(world + 0x40), orow, 16);
            if (ty == 0) *(volatile uint8_t *)(uintptr_t)(o + 0x11C) = 0;
            g_trig_stats[0]++;
            logf("coop: trigger sync: HOST fired trigger #%d %08x (type %u) on the JOINER's request", i, o, ty);
        }
        g_trig_req_in_n = 0;
        coop_trig_sweep(world);   // after a part switch: the new one-shots along both players' recent paths
        // the joiner's feet through the game's own test (class A one-shots that are still armed)
        uint32_t c = g_p10_gdst;
        static float prev[4]; static int prev_ok;
        // not while the joiner spectates (a hot join): its clone is parked under the level - it is not in it
        if (c >= 0x80000000 && c < 0x84000000 && g_coop_host_ms && GetTickCount64() - g_coop_host_ms < 400 && !coop_peer_spectating()) {
            __declspec(align(16)) static float cur[4];
            coop_safe_copy(cur, c + 0xA0, 12); cur[3] = 1.0f;
            if (prev_ok) {
                float keep[4];
                memcpy(keep, (const void *)(uintptr_t)(world + 0x1C0), 16);
                memcpy((void *)(uintptr_t)(world + 0x1C0), prev, 16);
                for (int i = 0; i < g_trig_n; i++) {
                    uint32_t o = g_trig_obj[i], vt = 0; uint8_t armed = 0;
                    if (!o || !coop_trig_oneshot(o)) continue;
                    coop_safe_copy(&vt, o, 4);
                    if (vt != 0x0028EF88) continue;                                   // class A (the swept volume test)
                    coop_safe_copy(&armed, o + 0x11C, 1);
                    if (!armed || coop_trig_env_only(o)) continue;                    // fog / light: the joiner's own copy runs it
                    g_tc_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_tc_this = o;
                    g_tc_a1 = (uint32_t)(uintptr_t)cur; g_tc_a2 = world + 0x30; g_tc_ret = 0;
                    coop_thunk_trig_test();
                    if (g_tc_ret) {
                        *(volatile uint8_t *)(uintptr_t)(o + 0x11C) = 0;              // as the game's loop does
                        g_trig_stats[0]++;
                        logf("coop: trigger sync: HOST fired trigger #%d %08x for the JOINER at %.1f %.1f %.1f", i, o, cur[0], cur[1], cur[2]);
                        g_fj_obj = o; g_fj_ms = GetTickCount64(); g_cp_who = 2; g_cp_ms = g_fj_ms;
                    }
                }
                memcpy((void *)(uintptr_t)(world + 0x1C0), keep, 16);
            }
            memcpy(prev, cur, 16); prev_ok = 1;
        } else prev_ok = 0;
        g_exit_by_joiner = 0;
        if (!part_req0 && *(volatile uint32_t *)(uintptr_t)(world + 0x5AE8)) {
            // m1part2: the host's trigger test at the JOINER's position (an area trigger with +0x124 == 1 / 2) asked for the
            // next level part -> the host switched 0.35 s after the joiner and both copies took themselves as the one who
            // got there (nobody moved). Remember it: the host's section that follows is the joiner's checkpoint.
            g_part_by_joiner_ms = GetTickCount64();
            uint32_t c2 = g_p10_gdst;
            if (c2 >= 0x80000000 && c2 < 0x84000000) coop_safe_copy(g_part_by_joiner_at, c2 + 0xA0, 12);
            logf("coop: level part: the switch to the next part was asked for at the JOINER's position (request %u)", *(volatile uint32_t *)(uintptr_t)(world + 0x5AE8));
            // THE JOINER CROSSED FIRST - MOVE THE HOST NOW (two-PC play 20261216, after a checkpoint restart: "he didnt teleport the
            // host to a part switch"; local rp1 at 388.55 s reproduced it). The part-switch teleport came only from the joiner's CLPA
            // (coop_part_step, "the partner is at part N, we had not switched yet"), i.e. only when that packet beat this test of the
            // joiner's feet. When this test is first, our world advances on its own: the switching-state teleport then waits for no
            // slot loading, and meanwhile this same test at the joiner's feet makes the ENTER request (request 2, 3.1 s later) - the
            // host's section starts where it stands and no rule moves it. A request 1 (the ADVANCE) asked for here IS the joiner at
            // the boundary: the move happens now, before our advance, as it does when the CLPA comes first (same gates: not downed,
            // 8 s since the last move, more than 3 m from the partner and not already standing on the next part's ground).
            uint32_t ctrl = g_coop_last_ctrl, po = 0;
            uint64_t nowm = GetTickCount64();
            int32_t curp = *(volatile int32_t *)(uintptr_t)(world + 0x5AF0);
            if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
            if (*(volatile uint32_t *)(uintptr_t)(world + 0x5AE8) == 1 && !g_coop_downed && g_coop_host_pawn_ok && nowm - g_cp_moved_ms > 8000 &&
                po >= 0x80000000 && po < 0x84000000) {
                const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
                float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
                float dx = f[0] - pf[0], dy = f[1] - pf[1], dz = f[2] - pf[2];
                if (dx * dx + dy * dy + dz * dz >= 9.0f && !coop_same_part(po, curp + 1, "joiner's switch")) {
                    logf("coop: level part: the JOINER reached the switch to part %d (ours %d) first - teleported to the partner", curp + 1, curp);
                    coop_respawn_at(pf, g_coop_host_yaw, false);
                    g_cp_moved_ms = nowm;
                    strncpy(g_coop_info_msg, "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
                    g_coop_info_msg_until = nowm + 4000;
                }
            }
        }
    } else {
        static uint64_t owed_ms;
        uint64_t nowo = GetTickCount64();
        if (g_gap_owed_n && g_trig_host_n && nowo - owed_ms >= 400) {
            owed_ms = nowo;
            int w = 0;
            for (int k = 0; k < g_gap_owed_n; k++) {
                int i = g_gap_owed[k];
                if (i >= g_trig_n || i >= g_trig_host_n) continue;
                if ((uint16_t)(g_trig_host_cnt[i] - g_trig_cnt[i]) < 32768u) {   // the host has it (as many as we do)
                    logf("coop: trigger sync: gap one-shot #%d %08x - the host has fired it too (host %u, ours %u)", i, g_trig_obj[i], g_trig_host_cnt[i], g_trig_cnt[i]);
                    continue;
                }
                if (g_gap_owed_tries[k] >= 10) { logf("coop: trigger sync: gap one-shot #%d %08x - the host never fired it (10 requests) - given up", i, g_trig_obj[i]); continue; }
                g_gap_owed_tries[k]++;
                if (g_trig_req_n < 256) g_trig_req[g_trig_req_n++] = (uint16_t)i;
                logf("coop: trigger sync: gap one-shot #%d %08x ran only here - requested from the host (try %u)", i, g_trig_obj[i], g_gap_owed_tries[k]);
                g_gap_owed[w] = g_gap_owed[k]; g_gap_owed_tries[w] = g_gap_owed_tries[k]; w++;
            }
            g_gap_owed_n = w;
        }
        // perform the host's activations we have not done yet (at most 16 a frame)
        int budget = 16;
        for (int i = 0; i < g_trig_n && i < g_trig_host_n && budget > 0; i++) {
            while ((uint16_t)(g_trig_host_cnt[i] - g_trig_cnt[i]) - 1u < 32767u && budget > 0) {
                uint32_t o = g_trig_obj[i], vt = 0, ty = 0;
                g_trig_cnt[i]++; budget--;
                if (!o || !coop_trig_synced(o)) continue;
                coop_safe_copy(&vt, o, 4); coop_safe_copy(&ty, o + 0x120, 4);
                g_tc_fn = *(volatile uint32_t *)(uintptr_t)(vt + 4); g_tc_this = o; g_tc_a1 = world + 0x30;
                g_trig_replay_this = o;
                coop_thunk_trig_fire();
                g_trig_replay_this = 0;
                for (int k = 0; k < g_supp_pend_n; k++) if (g_supp_pend[k].obj == o) { g_supp_pend[k] = g_supp_pend[--g_supp_pend_n]; break; }
                if (ty == 0) {   // the checkpoint rule (one-shots only): our own request coming back = we set it off; else the host's player did
                    uint64_t nw = GetTickCount64(); bool ours = false;
                    for (int q = 0; q < 8; q++) if (g_cp_req_id[q] == (uint16_t)i && g_cp_req_ms[q] && nw - g_cp_req_ms[q] < 3000) ours = true;
                    g_cp_who = ours ? 2 : 1; g_cp_ms = nw;
                    g_cp_tpos_ok = coop_safe_copy(g_cp_tpos, o + 0xA0, 12);
                }
                if (ty == 0) *(volatile uint8_t *)(uintptr_t)(o + 0x11C) = 0;         // a one-shot has fired: do not test it here any more
                g_trig_stats[3]++;
                logf("coop: trigger sync: JOINER replayed the host's activation of trigger #%d %08x (count %u)", i, o, g_trig_cnt[i]);
            }
        }
    }
    static uint32_t sl;
    if ((sl++ % 1800) == 0) logf("coop: trigger sync: %d triggers | host-fired-for-joiner %u, counted %u, suppressed %u, replayed %u",
                                 g_trig_n, g_trig_stats[0], g_trig_stats[1], g_trig_stats[2], g_trig_stats[3]);
}
// SAME PART (owner 20261116: "make the part-switch not teleport players if they stand in the same part of the level").
// The line test FUN_001DAFF0 tests each loaded part slot's geometry (world + 0x49D0 + k * 0x880, tested when +0x38 is
// set) and writes the PART NUMBER of the slot it hit to out + 0x30 (-1 = no part geometry; 0x1DB045 / 0x1DB104 /
// 0x1DB219). A ray straight down from a player's feet (+0.5 m .. -3 m) = the part he stands in. A lagging player
// standing in the partner's part (or a later one) is not teleported at a part switch: his ground stays loaded.
// -2 = no ground found / no test possible (the old rules apply). COOP_SAME_PART=0 = off (always the old rules).
int coop_floor_part(uint32_t po)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_SAME_PART", e, sizeof e) && e[0] == '0'); logf("coop: same-part rule %s", on ? "ON" : "OFF"); }
    if (!on || po < 0x80000000 || po >= 0x84000000) return -2;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (world < 0x80000000 || world >= 0x84000000) return -2;
    __declspec(align(16)) static float a[4], b[4], res[16];
    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
    a[0] = f[0]; a[1] = f[1] + 0.5f; a[2] = f[2]; a[3] = 1.0f;
    b[0] = f[0]; b[1] = f[1] - 3.0f; b[2] = f[2]; b[3] = 1.0f;
    memset(res, 0, sizeof res); res[8] = 2.0f; ((int32_t *)res)[12] = -1;
    g_rc_world = world; g_rc_mask = 0x21; g_rc_ign = po; g_rc_flag = 1;
    g_rc_start = (uint32_t)(uintptr_t)a; g_rc_end = (uint32_t)(uintptr_t)b; g_rc_out = (uint32_t)(uintptr_t)res;
    g_rc_ret = 0;
    coop_thunk_raycast();
    int32_t part = ((int32_t *)res)[12];
    bool hit = g_rc_ret && res[8] >= 0.0f && res[8] <= 1.0f;
    return hit && part >= 0 && part < 64 ? part : -2;
}
// the partner is a part ahead: do we already stand in their part (or later)?
// play 20261116 #28 (owner: "a part-switch repeated one more time that undrew a stair, a player stuck in the
// void"): the part-7 load recycled part 5's slot - the stair undrew under a player who had walked onto it, and
// the floor test returned NO GROUND (-2) -> the old part-number rules saw "equal parts" and left them there.
// NO GROUND under our feet while the partner has ground = we are in the void: teleport.
bool coop_same_part(uint32_t po, int32_t peer_part, const char *where)
{
    int fp = coop_floor_part(po);
    bool same = fp >= 0 && peer_part >= 0 && fp >= peer_part;
    static uint64_t lt; uint64_t now = GetTickCount64();
    if (now - lt > 3000) { lt = now; logf("coop: level part: %s - we stand on part %d's ground, the partner's part is %d -> %s", where, fp, peer_part, same ? "SAME PART, no teleport" : "teleport rule"); }
    return same;
}
// our player has NO ground under their feet but the partner does = we stand in a recycled part's void
bool coop_in_void(uint32_t po, int32_t peer_part)
{
    if (peer_part < 0) return false;
    int fp = coop_floor_part(po);
    if (fp >= 0) return false;
    static uint64_t lt; uint64_t now = GetTickCount64();
    if (now - lt > 3000) { lt = now; logf("coop: level part: we have NO ground under our feet (the part's geometry was recycled), the partner stands on part %d - the void rule", peer_part); }
    return true;
}

// ---- Stage 2 capture A body: the spawn journal. ----
extern "C" void coop_log_spawn(uint32_t edi, const float *pos, uint32_t args_base)
{
    uint32_t n = ++g_spawn_calls;
    if (n > 40) return;
    if (!g_cfg.coop_log || !(n <= 10 || n % 10 == 0)) return;
    uint32_t args[7];
    for (int i = 0; i < 7; i++) args[i] = *(const uint32_t *)(uintptr_t)(args_base + 4 * i);
    logf("coop: spawn #%u mgr %08x pos %+.4g %+.4g %+.4g | args %08x %08x %08x %08x %08x %08x %08x",
         n, edi, pos[0], pos[1], pos[2], args[0], args[1], args[2], args[3], args[4], args[5], args[6]);
    for (int i = 0; i < 7; i++) {
        if (args[i] >= 0x10000 && args[i] < 0x84000000) {
            uint32_t w[4];
            memcpy(w, (const void *)(uintptr_t)args[i], 16);
            logf("coop:   arg%d %08x: %08x %08x %08x %08x", i, args[i], w[0], w[1], w[2], w[3]);
        }
    }
}

// ---- Stage 2 capture B bodies: the level-load driver + the loop-tail injection (clone). ----
extern "C" void coop_level_prepare(uint32_t obj);
// Pilot 9: the model-spawn chain (verbatim from FUN_001ea0d0). Globals per call.
extern "C" volatile uint32_t g_s2_ret;   // the callee's return value
volatile uint32_t g_s2_ret;
extern "C" volatile float g_puppet_pos[3];
volatile float g_puppet_pos[3] = {0, 0, 0};
extern "C" volatile uint32_t g_puppet_life;
volatile uint32_t g_puppet_life = 0;      // GetTickCount64 of the last fresh position

// __fastcall: ECX = arg1 (the pool). Returns the free slot id.
__declspec(naked) void stage2_slotpick()
{
    __asm {
        pushad
        mov ecx, dword ptr [g_s2_a1]
        call dword ptr [g_s2_fn]
        mov dword ptr [g_s2_ret], eax
        popad
        retn
    }
}

// __thiscall-family: ECX = the level object (this), EAX = the source unit,
// stack (slot, 0, mgrCell) — replicating FUN_001ea0d0's exact call sequence.
__declspec(naked) void stage2_fxspawn()
{
    __asm {
        pushad
        mov eax, dword ptr [g_s2_a3]        // slot
        mov ecx, dword ptr [0x002d45d4]     // *world-cell
        add ecx, 05afch                     // the model-manager cell
        push eax                            // arg3 (pushed first = the slot)
        push 0                              // arg2
        push ecx                            // arg1 = mgrCell
        mov ecx, dword ptr [g_s2_a1]        // this = the level object
        mov eax, dword ptr [g_s2_a2]        // EAX = the source unit
        call dword ptr [g_s2_fn]            // FUN_001e4740 (callee cleans the 3 args)
        mov dword ptr [g_s2_ret], eax
        popad
        retn
    }
}

// Runs once at level tail (game thread, inside FUN_001eb440's own context): the three
// verbatim calls that produce a fresh rendered entity carrying unit0's model.
extern "C" void coop_level_tail_read(uint32_t obj)
{
    if (!g_coop_clone) return;
    static bool done;
    if (done) return;
    if (obj < 0x10000 || obj >= 0x84000000) return;
    uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(obj + 0x30);
    uint32_t arrA = *(volatile uint32_t *)(uintptr_t)(obj + 0x18);
    if (cnt < 2 || arrA < 0x10000 || arrA >= 0x84000000) return;
    done = true;

    // The fresh-construct clone = the last slot (unit0's raw copy, appended by
    // coop_level_prepare before the loop). The tick (FUN_001e4050) requires:
    //   clone+0x114 -> model block with +0x40 == 0x1342cfb1 && +0x44 == 0x5b408352,
    //   and clone+0xB4 != 0. Diff the clone's model fields against unit0's, and
    //   apply the one-line fix (share unit0's model pointer) where they differ.
    uint32_t real0 = arrA;
    uint32_t clone = arrA + (cnt - 1) * 0x1D0;
    if (clone >= 0x84000000) return;

    logf("coop: diff: unit0 %08x clone(tail) %08x (cnt %u)", real0, clone, cnt);
    uint32_t mr = *(volatile uint32_t *)(uintptr_t)(real0 + 0x114);
    uint32_t mc = *(volatile uint32_t *)(uintptr_t)(clone + 0x114);
    uint32_t b4r = *(volatile uint32_t *)(uintptr_t)(real0 + 0xB4);
    uint32_t b4c = *(volatile uint32_t *)(uintptr_t)(clone + 0xB4);
    logf("coop: diff: unit0 +0x114 %08x +0xB4 %08x | clone +0x114 %08x +0xB4 %08x", mr, b4r, mc, b4c);

    if (mr >= 0x10000 && mr < 0x84000000) {
        uint32_t h1r = *(volatile uint32_t *)(uintptr_t)(mr + 0x40);
        uint32_t h2r = *(volatile uint32_t *)(uintptr_t)(mr + 0x44);
        logf("coop: diff: unit0 model hashes %08x %08x", h1r, h2r);
        if (mc >= 0x10000 && mc < 0x84000000) {
            uint32_t h1c = *(volatile uint32_t *)(uintptr_t)(mc + 0x40);
            uint32_t h2c = *(volatile uint32_t *)(uintptr_t)(mc + 0x44);
            logf("coop: diff: clone model hashes %08x %08x", h1c, h2c);
            if (h1c != h1r || h2c != h2r) {
                logf("coop: diff: clone model hash differs -> ensuring the raw load contract");
                // The fresh-construct loop already gave the clone its own pointer; the
                // definitive fields for the tick are carried through +0x110 and +0x114
                // (the game's own clone pattern): mirror unit0's chain explicitly.
                *(volatile uint32_t *)(uintptr_t)(clone + 0x110) = *(volatile uint32_t *)(uintptr_t)(real0 + 0x110);
                *(volatile uint32_t *)(uintptr_t)(clone + 0x114) = mr;
                *(volatile uint32_t *)(uintptr_t)(clone + 0x118) = *(volatile uint32_t *)(uintptr_t)(real0 + 0x118);
                logf("coop: diff: fix applied: clone model ptrs <- unit0");
            } else {
                logf("coop: diff: clone model hashes already match (no fix needed)");
            }
        } else {
            logf("coop: diff: clone model block invalid (%08x) -> fix applied", mc);
            *(volatile uint32_t *)(uintptr_t)(clone + 0x110) = *(volatile uint32_t *)(uintptr_t)(real0 + 0x110);
            *(volatile uint32_t *)(uintptr_t)(clone + 0x114) = mr;
            *(volatile uint32_t *)(uintptr_t)(clone + 0x118) = *(volatile uint32_t *)(uintptr_t)(real0 + 0x118);
        }
        if (b4c == 0 && b4r != 0) {
            *(volatile uint32_t *)(uintptr_t)(clone + 0xB4) = b4r;
            logf("coop: diff: clone +0xB4 was 0 -> mirrored unit0's %08x", b4r);
        }
        // The visible flag: the WORD at +0x13C = 0x0100 (the game's own pattern — set at
        // load by 0x001d931a on every real unit, re-kept per frame by FUN_001be850).
        // The fresh-construct clone copies 0 here, hence invisible; hence this write:
        *(volatile uint16_t *)(uintptr_t)(clone + 0x13C) = 0x0100;
        logf("coop: diff: visibility fix applied: clone +0x13C word = 0x0100");

        // PILOT 10 v3: the clone moved to a lazily-gated per-frame attempt
        // (coop_pilot10_try): at the level tail the external group slot array was
        // measured all-null this run, so the enemy bodies spawn later, mid-play.
        // Mildly throttled wait logs prove liveness; the first non-null live slot
        // triggers the one-shot clone + registration.
        coop_pilot10_try();

        // Re-offset the position AFTER construction (the ctor rewrote the raw +0x20):
        // step the clone 2.5 m along x and z inside unit0's own grid cell (the earlier
        // 8 m cross-cell write was the crash; in-cell offsets stay safe).
        float ux = *(volatile float *)(uintptr_t)(real0 + 0x20);
        float cy = *(volatile float *)(uintptr_t)(real0 + 0x24);
        float uz = *(volatile float *)(uintptr_t)(real0 + 0x28);
        // The +0x70..0xAC block = a column-major 4x4 whose translation column (floats
        // 12..14 = +0xA0!) equals the +0xA0 smoothed position. Copy unit0's rotation
        // intact, write only the translation, plus the record's +0x20 trio.
        memcpy((void *)(uintptr_t)(clone + 0x70), (const void *)(uintptr_t)(real0 + 0x70), 0x30);
        *(volatile float *)(uintptr_t)(clone + 0xA0) = ux + 2.5f;
        *(volatile float *)(uintptr_t)(clone + 0xA4) = cy;
        *(volatile float *)(uintptr_t)(clone + 0xA8) = uz + 2.5f;
        *(volatile float *)(uintptr_t)(clone + 0x20) = ux + 2.5f;
        *(volatile float *)(uintptr_t)(clone + 0x24) = cy;
        *(volatile float *)(uintptr_t)(clone + 0x28) = uz + 2.5f;
        logf("coop: diff: clone position re-offset to %.2f %.2f %.2f", ux + 2.5f, cy, uz + 2.5f);
    }
    g_coop_clone_pos[0] = (float)(clone + 0x20 ?
        *(volatile float *)(uintptr_t)(clone + 0x20) : 0);
    g_coop_clone_pos[1] = *(volatile float *)(uintptr_t)(clone + 0x24);
    g_coop_clone_pos[2] = *(volatile float *)(uintptr_t)(clone + 0x28);
    g_coop_clone_on = 1;
    logf("coop: diff: clone pos tracked at %.2f %.2f %.2f", g_coop_clone_pos[0],
         g_coop_clone_pos[1], g_coop_clone_pos[2]);
    g_clone_rec = clone;
    g_real_rec = real0;
}
// the level-part objects the level-load driver was given (newest last): each holds the part's DEBRIS PIECES (vt 0028ECA8)
// as a native array at +0x18 (stride 0x1D0) with the count at +0x30 - found 20261130: one hit piece's array start is
// pointed to from "level part obj" +0x18 on both copies, 215 pieces each (mission 1). The piece host search uses them.
volatile uint32_t g_lvl_objs[8]; volatile int g_lvl_objs_n;   // the last 8 level parts (was 4: two-PC play 20261130, misses in an older part)
extern "C" void coop_log_level_arg(uint32_t obj)
{
    if (obj >= 0x80000000 && obj < 0x84000000) {
        bool have = false; for (int i = 0; i < g_lvl_objs_n; i++) if (g_lvl_objs[i] == obj) have = true;
        if (!have) { if (g_lvl_objs_n == 8) { for (int i = 1; i < 8; i++) g_lvl_objs[i - 1] = g_lvl_objs[i]; g_lvl_objs_n = 7; } g_lvl_objs[g_lvl_objs_n++] = obj; }
    }
    if (!g_cfg.coop_log) return;
    g_level_obj = obj;
    g_level_frame = g_frame_count.load();
    uint32_t w[16] = {};
    if (obj >= 0x10000 && obj < 0x84000000) memcpy(w, (const void *)(uintptr_t)obj, 64);
    logf("coop: level part obj %08x: p0 %x p1 %08x p2 %08x p3 %08x p4 %08x p5 %08x p6 %08x p7 %08x",
         obj, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    logf("coop:   p8 %08x p9 %08x p10 %08x p11 %08x | unit count p12 %d p13 %d p14 %d p15 %d",
         w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
}

// Pilot 6: grows array A by one BEFORE the loader's original body runs (called from
// level_thunk) and appends a RAW clone of unit[0]. The game's own loop then constructs,
// ids, queues and registers it with its own fresh child nodes and full register
// context — no synthetic finisher needed.
// a new level: forget the previous level's clone (its body, private link and first-look state are
// stale addresses there); the chained factory builds a fresh one at this level's spawn #4
void coop_clone_state_reset(void)
{
    g_own_brains_n = 0;   // a new level: our own spawn pops new brains
    g_p10_done = 0; g_p10_gdst = 0; g_p10_tries = 0;
    g_coop_self_body = 0; g_self_link = 0; g_self_link_src = 0;
    coop_out_pose_forget();   // the OUT pose: a new level (the clip lock let go; no writes to the old bodies)
    coop_sync_flush("a new level / restart");
    g_aim_link = 0; g_aim_link_src = 0; g_aim_shared_checked = 0; g_aim_shared_with = 0;
    memset(g_freed_src, 0, sizeof g_freed_src);
    g_coop_clone_on = 0;
    memset(g_clone_w, 0, sizeof g_clone_w);
}
// SQUAD DONOR (lobby step 4, part 3): the squad soldier is character slot 6 (the character manager *0x2D12C8, slots at
// +0xF8, 0x60 each; slot +0xC = the loaded character, 0 = not in this level). Its data comes with the level's
// Stg_0001\StLevel.bin, which levels 01 / 08 (LevelSelect slots 1 / 7) do not carry. A level without it gets a DONOR
// level's StLevel.bin: read into contiguous memory we own, relocated by the game's own FUN_000B6030 (EBX = the
// buffer; what the StLevel load callback LAB_001D3830 runs), then registered the way a streamed unit is:
// FUN_001C4C30(*0x2D1980, buffer +0xC, 0) - the ADDITIVE mode: the level package stays, only characters the level
// lacks fill their slots (FUN_0017BD00). The level's FUN_00144FC0 (speech / AI names of the MAIN package) is not run.
// Env COOP_SQUAD_DONOR=<level folder> (default 0 = Veblensk; -1 = off); only with COOP_CLONE_SLOT=6. Once per level load.
// COOP_SQUAD_DONOR_FORCE=1 (test): load it even where the level has slot 6.
// the clone's one look: the masked squad operative = squad type index 0x1E (Veblensk's male operative; owner, day 15).
// Env COOP_SQUAD_TYPE_INDEX=<n> picks another. Levels carry other squad types (Naszran town: only 0x1F) -> the
// donor supplies 0x1E where the level lacks it.
int coop_squad_want()
{
    static int want = -2;
    if (want == -2) { char e[8] = {0}; want = GetEnvironmentVariableA("COOP_SQUAD_TYPE_INDEX", e, sizeof e) ? (int)strtoul(e, nullptr, 0) : 0x1E; }
    return want;
}
bool g_donor_tried;
uint8_t *g_donor_buf;
uint32_t g_donor_cap;
bool g_donor_used;   // this level registered the donor (the clone's type record may point into it)
uint32_t g_donor_pkg;   // the donor's relocated package (buffer +0xC) and the level load it was registered in
uint32_t g_donor_seq = 0xFFFFFFFF;
uint32_t coop_char_slot(int i)
{
    uint32_t cm = *(volatile uint32_t *)(uintptr_t)0x002D12C8;
    if (cm < 0x80000000 || cm >= 0x84000000) return 0;
    return cm + 0xF8 + i * 0x60;
}
void coop_call_reloc(uint32_t buf)
{
    __asm {
        pushad
        mov ebx, buf
        mov eax, 0x000B6030
        call eax
        popad
    }
}
// sd3 (owner 20261122 "dig in": mission 4 -> mission 3 left the partner a common soldier - the donor's registration
// filled no slot 6). The additive registration FUN_001c4c30 -> FUN_0017bd00 takes a package character only when its
// name (slot 6 = the squad operative, hash 195c1000 bcc9b81d in the slot table 0x289908) is NOT found by the
// dictionary lookup FUN_00017fc0 (thiscall ECX = dictionary, name lo / hi, ret 8). After mission 0 that name is gone;
// after mission 4 a left-over entry still answers, so the donor's squad character was never registered. While OUR
// donor registration runs, the lookup does not see that one name.
volatile uint32_t g_dict_hide_on, g_dict_hide_lo, g_dict_hide_hi, g_dict_resume, g_dict_hidden;
__declspec(naked) void coop_thunk_dictfind()   // FUN_00017fc0 entry: 8B 51 08 53 55 (mov edx, [ecx+8]; push ebx; push ebp) re-executed
{
    __asm {
        cmp dword ptr [g_dict_hide_on], 0
        je plain
        push eax
        mov eax, dword ptr [esp + 8]            // lo (after our push: ret at +4)
        cmp eax, dword ptr [g_dict_hide_lo]
        jne plainpop
        mov eax, dword ptr [esp + 12]           // hi
        cmp eax, dword ptr [g_dict_hide_hi]
        jne plainpop
        pop eax
        lock inc dword ptr [g_dict_hidden]
        xor eax, eax
        ret 8
    plainpop:
        pop eax
    plain:
        mov edx, dword ptr [ecx + 8]
        push ebx
        push ebp
        jmp dword ptr [g_dict_resume]
    }
}
bool coop_dict_hook_ready()
{
    static int state = 0;   // 0 untried, 1 installed, -1 failed
    if (state) return state > 0;
    static const uint8_t k[5] = {0x8B, 0x51, 0x08, 0x53, 0x55};
    uint32_t a = xbe_va(0x00017FC0);
    auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, k, 5) != 0) { logf("coop: squad donor: 0x17fc0 is not the dictionary lookup entry - name hiding not installed"); state = -1; return false; }
    g_dict_resume = a + 5;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_dictfind - (a + 5));
    c[0] = 0xE9; memcpy(c + 1, &rel, 4);
    state = 1;
    logf("coop: squad donor: name hiding installed at 0x17fc0 (used only during the donor's registration)");
    return true;
}
void coop_call_register(uint32_t mgr, uint32_t pkg)
{
    __asm {
        pushad
        mov esi, esp
        push 0
        push pkg
        push mgr
        mov eax, 0x001C4C30
        call eax
        mov esp, esi
        popad
    }
}
void coop_squad_donor_step()
{
    if (g_donor_tried) return;
    uint32_t sl = coop_char_slot(6);
    uint32_t lm = *(volatile uint32_t *)(uintptr_t)0x002D1980;
    if (!sl || lm < 0x80000000 || lm >= 0x84000000) return;
    uint32_t pkg = *(volatile uint32_t *)(uintptr_t)(lm + 0x8528);
    if (pkg < 0x80000000) return;   // the level package is not registered yet
    g_donor_tried = true;
    static int donor = -2;
    if (donor == -2) {
        char e[8] = {0};
        donor = GetEnvironmentVariableA("COOP_SQUAD_DONOR", e, sizeof e) ? atoi(e) : 0;
        char c[8] = {0};   // prototype: only with the squad look asked for (COOP_CLONE_SLOT=6) - normal play is untouched
        if (!coop_own_spawn_on() && !(GetEnvironmentVariableA("COOP_CLONE_SLOT", c, sizeof c) && atoi(c) == 6)) donor = -1;
    }
    uint32_t have = *(volatile uint32_t *)(uintptr_t)(sl + 0xC);
    static int force = -1;   // test: load the donor even here (its type resources then serve the clone - mission 1's case)
    if (force < 0) { char e[8] = {0}; force = GetEnvironmentVariableA("COOP_SQUAD_DONOR_FORCE", e, sizeof e) && e[0] == '1'; }
    uint32_t want = (uint32_t)coop_squad_want(), tw0 = 0;
    if (want < 0x2C) tw0 = *(volatile uint32_t *)(uintptr_t)(lm + 0x7A20 + want * 0x40);
    // STALE SQUAD (two-PC play 20261115 #2, "launching another mission doesn't draw clones"): mission 0 has the squad
    // natively; the game leaves its slot-6 character and its type-1E record in place when the next level lacks them.
    // Mission 0 -> mission 1: both looked present, the donor was skipped, and the type record's resource pointed into
    // the freed mission-0 memory (block fd36942a len 182859657) -> own spawn waited for ever, no clone on either copy.
    // A type whose resource block is unreadable is left over from an earlier mission: flush slot 6 and the type entry
    // so the donor's registration fills them again (as on a first mission-1 load, where both were empty).
    if (have && tw0 && !force) {
        uint32_t blk = 0, len = 0, probe = 0;
        bool live = tw0 >= 0x80000000 && tw0 < 0x84000000 && coop_safe_copy(&blk, tw0 + 0x38, 4) && coop_safe_copy(&len, tw0 + 0x3C, 4) &&
                    len < 0x10000 && (len == 0 || (blk >= 0x80000000 && blk < 0x84000000 && coop_safe_copy(&probe, blk, 4)));
        if (!live) {
            logf("coop: squad donor: slot 6 (%08x) and type %02x (resource %08x block %08x len %u) are LEFT OVER from an earlier mission - flushing them, loading the donor",
                 have, want, tw0, blk, len);
            *(volatile uint32_t *)(uintptr_t)(sl + 0xC) = 0;
            for (uint32_t i = 0; i < 0x2C; i++) {   // every squad (slot 6) type with a dead resource (0x1D too)
                uint32_t t = lm + 0x7A20 + i * 0x40, r = *(volatile uint32_t *)(uintptr_t)t, b2 = 0, l2 = 0, p2 = 0;
                if (!r || *(volatile uint32_t *)(uintptr_t)(t + 8) != 6) continue;
                bool ok2 = r >= 0x80000000 && r < 0x84000000 && coop_safe_copy(&b2, r + 0x38, 4) && coop_safe_copy(&l2, r + 0x3C, 4) &&
                           l2 < 0x10000 && (l2 == 0 || (b2 >= 0x80000000 && b2 < 0x84000000 && coop_safe_copy(&p2, b2, 4)));
                // sd4 (owner two-PC play 20261122 on 0.9.6-fix: both copies crashed at 0x1c5c70, a level-part switch
                // ~5 min into mission 3): sd2 flushed EVERY slot-6 type, but a live one is this level's OWN (mission 3
                // registers squad type 1f; its body +0x320 record then held resource 0). Only a dead one is left over;
                // sd3 now gets the squad character registered, so the live types find it in slot 6.
                if (ok2) { logf("coop: squad donor: type %02x kept (this level's own)", i); continue; }
                *(volatile uint32_t *)(uintptr_t)t = 0;
                logf("coop: squad donor: type %02x flushed", i);
            }
            have = 0; tw0 = 0;
        }
    }
    // OWN SQUAD TYPE (owner 20261214: "on Tivliz Asylum, Vratska Dockyard and Graznei Bridge the self model doesn't pick the
    // right model from Veblensk City Street"). A type index is only a slot of the game's fixed type-name table
    // (FUN_001c4c30, names at 0x288a10); the soldier behind it (record word 0 = resource, word 14 = def) comes from each
    // level's own package. LevelSelect 4 / 5 / 6 (level folders 04 / 06 / 07) carry their OWN squad type 1e - another
    // operative than Veblensk's - and the partner took it. Outside the donor level the donor is loaded here too; its
    // additive registration leaves the level's 1e alone (the level's own allies keep it) and coop_squad_type builds the
    // partner a private record of the DONOR's 1e (coop_donor_squad_record). Once per level load: a section's prepare
    // re-runs this step, and the partner's record points into the donor buffer.
    bool own_squad = false;
    if (have && tw0 && !force) {
        uint32_t lvl = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        int folder = (lvl >= 0x80000000 && lvl < 0x84000000) ? *(volatile char *)(uintptr_t)(lvl + 0x5AEC) : -1;
        if (donor < 0 || folder < 0 || folder == donor) { logf("coop: squad donor: this level has the squad character (slot 6 = %08x) and type %02x - nothing to load", have, want); return; }
        if (g_donor_pkg && g_donor_seq == g_load_seq) {
            g_donor_used = true;
            logf("coop: squad donor: slot 6 (%08x) and type %02x are here; the donor is already loaded for this level load (package %08x)", have, want, g_donor_pkg);
            return;
        }
        uint32_t own_res = tw0, b0 = (uint32_t)(uintptr_t)g_donor_buf;
        if (g_donor_buf && own_res >= b0 && own_res < b0 + g_donor_cap) {
            logf("coop: squad donor: type %02x (resource %08x) is the donor's from an earlier load - loading the donor again", want, own_res);
        } else {
            own_squad = true;
            logf("coop: squad donor: level folder %02d has its OWN squad type %02x (resource %08x) - another soldier than the donor's; loading level_%02d for the partner's record",
                 folder, want, own_res, donor);
        }
    }
    if (have && !tw0) logf("coop: squad donor: slot 6 is here (%08x) but squad type %02x is not - loading it from the donor", have, want);
    if (donor < 0) { logf("coop: squad donor: slot 6 empty, donor off (COOP_SQUAD_DONOR=-1)"); return; }
    wchar_t path[600];
    swprintf(path, 600, L"%s\\levels\\level_%02d\\stg_0001\\StLevel.bin", g_cfg.game_dir.c_str(), donor);
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { logf("coop: squad donor: cannot open level_%02d StLevel.bin (%lu)", donor, GetLastError()); return; }
    DWORD sz = GetFileSize(f, nullptr);
    if (sz > g_donor_cap) {
        if (g_donor_buf) xk::MmFreeContiguousMemory(g_donor_buf);
        uint32_t want = (sz + 0xFFF) & ~0xFFFu;
        g_donor_buf = (uint8_t *)xk::MmAllocateContiguousMemoryEx(want, 0, 0xFFFFFFFF, 0x1000, PAGE_READWRITE);
        g_donor_cap = g_donor_buf ? want : 0;
    }
    DWORD got = 0;
    bool ok = g_donor_buf && ReadFile(f, g_donor_buf, sz, &got, nullptr) && got == sz;
    CloseHandle(f);
    if (!ok) { logf("coop: squad donor: allocation / read failed (size %lu, buffer %p)", sz, g_donor_buf); return; }
    uint32_t b = (uint32_t)(uintptr_t)g_donor_buf;
    logf("coop: squad donor: level_%02d StLevel.bin (%lu B) read at %08x - relocating", donor, sz, b);
    auto dump_dicts = [](const char *when) {
        uint32_t g = *(volatile uint32_t *)(uintptr_t)0x002D45D8, t[22] = {0};
        if (g >= 0x80000000 && g < 0x84000000) { coop_safe_copy(t, g + 0xC64, 44); coop_safe_copy(t + 11, g + 0xC90, 44); }
        logf("coop: squad donor: dictionaries %s: C64 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x | C90 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
             when, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15], t[16], t[17], t[18], t[19], t[20], t[21]);
    };
    dump_dicts("before");
    // TEXTURES: the relocation binds each donor material to its texture BY NAME (FUN_001FBCE0 over the dictionary
    // table *0x2D45D8 +0xC64, 11 entries) - but a dictionary is only searched when its address lies in the current
    // memory region (the region table at 0x2D12F4, 9 dwords per region; current = DAT_002D1654) or in region 1, or
    // when the current region is 0xD / 0xE. Our buffer is in no region -> its textures were never found and the
    // squad drew with other textures (stripes, mission 1). During the relocation: region 0xD (search everything)
    // and the table holds only the region-1 (global) dictionaries, so the donor's own textures win; afterwards the
    // level's table comes back with the donor's dictionaries appended.
    uint32_t gd = *(volatile uint32_t *)(uintptr_t)0x002D45D8;
    volatile uint32_t *tab = (volatile uint32_t *)(uintptr_t)(gd + 0xC64);
    uint32_t saved[11], r1lo = *(volatile uint32_t *)(uintptr_t)(0x002D12F4 + 0x24), r1hi = *(volatile uint32_t *)(uintptr_t)(0x002D12F8 + 0x24);
    for (int i = 0; i < 11; i++) { saved[i] = tab[i]; tab[i] = (saved[i] >= r1lo && saved[i] < r1hi) ? saved[i] : 0; }
    uint32_t region = *(volatile uint32_t *)(uintptr_t)0x002D1654;
    *(volatile uint32_t *)(uintptr_t)0x002D1654 = 0xD;
    coop_call_reloc(b);
    *(volatile uint32_t *)(uintptr_t)0x002D1654 = region;
    uint32_t added[11]; int na = 0;
    for (int i = 0; i < 11; i++) {
        uint32_t v = tab[i];
        bool old = false;
        for (int k = 0; k < 11; k++) if (saved[k] && saved[k] == v) old = true;
        if (v && !old) added[na++] = v;
    }
    for (int i = 0; i < 11; i++) tab[i] = saved[i];
    for (int k = 0; k < na; k++) {
        int i = 0; while (i < 11 && tab[i]) i++;
        if (i < 11) tab[i] = added[k]; else logf("coop: squad donor: the dictionary table is full - donor dictionary %08x left out", added[k]);
    }
    logf("coop: squad donor: textures bound with region 0xD (was %u; region 1 = %08x..%08x); %d donor dictionaries appended", region, r1lo, r1hi, na);
    dump_dicts("after");
    uint32_t dpkg = *(volatile uint32_t *)(uintptr_t)(b + 0xC);
    logf("coop: squad donor: relocated, package %08x - registering it (additive, the unit path)", dpkg);
    bool hide = !own_squad && coop_dict_hook_ready();   // a level with its own squad keeps its slot-6 character
    if (hide) {
        const volatile uint32_t *st = (const volatile uint32_t *)(uintptr_t)xbe_va(0x00289908);
        g_dict_hide_lo = st[12]; g_dict_hide_hi = st[13]; g_dict_hidden = 0; g_dict_hide_on = 1;
    }
    coop_call_register(lm, dpkg);
    if (hide) {
        g_dict_hide_on = 0;
        logf("coop: squad donor: the squad character's name (%08x %08x) was hidden from %u lookup(s) during the registration", g_dict_hide_lo, g_dict_hide_hi, g_dict_hidden);
    }
    g_donor_used = true;
    g_donor_pkg = dpkg; g_donor_seq = g_load_seq;
    uint32_t now = *(volatile uint32_t *)(uintptr_t)(sl + 0xC);
    logf("coop: squad donor: slot 6 -> %08x%s (level package still %08x)", now, now ? " - the squad character is loaded" : " - STILL EMPTY",
         *(volatile uint32_t *)(uintptr_t)(lm + 0x8528));
}

// COOP_CLONE_SLOT=<0..6>: the clone (and the self model) is built with that CHARACTER SLOT (the type record word +8 the
// constructor passes to FUN_0017E420) - a private copy of the request's type record (def[0]). 6 = the squad. Only
// when that slot is loaded (+0xC), else the request's own type.
void coop_clone_type_override(uint32_t dc)
{
    static int want = -2;
    if (want == -2) { char e[8] = {0}; want = GetEnvironmentVariableA("COOP_CLONE_SLOT", e, sizeof e) ? atoi(e) : -1; }
    if (want < 0 || want > 6) return;
    uint32_t ty = *(volatile uint32_t *)(uintptr_t)dc, sl = coop_char_slot(want);
    if (ty < 0x80000000 || ty >= 0x84000000 || !sl || !*(volatile uint32_t *)(uintptr_t)(sl + 0xC)) {
        logf("coop: clone slot: slot %d not loaded (or type %08x bad) - the request's own type", want, ty);
        return;
    }
    uint32_t cp = (uint32_t)(uintptr_t)_aligned_malloc(0x100, 16);
    if (!cp) return;
    memset((void *)(uintptr_t)cp, 0, 0x100);
    // a live soldier of that slot (the squad in a squad level): its WHOLE type record (word 0 = a per-type resource;
    // the slot alone gave the squad body without the squad's helmet)
    uint32_t src_ty = 0;
    {
        uint32_t s16[16]; uint32_t ns = enemy_slots(s16);
        for (uint32_t k = 0; k < ns && !src_ty; k++) {
            uint32_t tk = 0, w2 = 0xFFFFFFFF;
            if (!coop_safe_copy(&tk, s16[k] + 0x320, 4) || tk < 0x80000000 || tk >= 0x84000000) continue;
            if (coop_safe_copy(&w2, tk + 8, 4) && w2 == (uint32_t)want) src_ty = tk;
        }
    }
    uint32_t lvl = *(volatile uint32_t *)(uintptr_t)0x002D45D4, stbuf = 0;
    if (lvl >= 0x80000000 && lvl < 0x84000000) coop_safe_copy(&stbuf, lvl + 0x5B30, 4);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t t = pass ? src_ty : ty, w[16] = {0};
        if (!t) continue;
        coop_safe_copy(w, t, 0x40);
        logf("coop: clone slot: %s type %08x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x | word0 - StLevel buffer %08x = %08x",
             pass ? "squad" : "request", t, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15],
             stbuf, w[0] - stbuf);
    }
    coop_safe_copy((void *)(uintptr_t)cp, src_ty ? src_ty : ty, 0x40);
    if (!src_ty && g_donor_buf && g_donor_used) {
        // no squad soldier here: words 0 and 14 of the squad type record point into level_00's StLevel.bin (mission 0
        // run: +0xD8800 / +0x78E00 of the level's buffer) -> the same offsets in the donor's copy of that file.
        // Env COOP_SQUAD_TYPE_OFF=<w0 hex>,<w14 hex> for another donor.
        static uint32_t o0 = 0xFFFFFFFF, o14 = 0;
        if (o0 == 0xFFFFFFFF) {
            o0 = 0xD8800; o14 = 0x78E00;
            char e[32] = {0};
            if (GetEnvironmentVariableA("COOP_SQUAD_TYPE_OFF", e, sizeof e)) sscanf(e, "%x,%x", &o0, &o14);
        }
        uint32_t b = (uint32_t)(uintptr_t)g_donor_buf;
        *(volatile uint32_t *)(uintptr_t)cp = b + o0;
        *(volatile uint32_t *)(uintptr_t)(cp + 0x38) = b + o14;
        logf("coop: clone slot: no squad soldier here - type words 0 / 14 = donor %08x + %x / + %x", b, o0, o14);
    }
    uint32_t old = *(volatile uint32_t *)(uintptr_t)(cp + 8);
    *(volatile uint32_t *)(uintptr_t)(cp + 8) = (uint32_t)want;
    *(volatile uint32_t *)(uintptr_t)dc = cp;
    // the request's word 0xF is the TEAM (constructor -> body +0x39C); team 1 makes the factory take the enemy's
    // appearance record (def[0x12]: +2C0 / +2C4 = the enemy head). A squad request is team 0 -> the default look
    // (+2C0 -1, +2C4 0x020204). The friendly chain already builds the clone on team 0.
    uint32_t team = *(volatile uint32_t *)(uintptr_t)(dc + 0x3C);
    *(volatile uint32_t *)(uintptr_t)(dc + 0x3C) = 0;
    logf("coop: clone slot: type %08x (slot %u) -> private copy %08x with slot %d; request team %u -> 0", ty, old, cp, want, team);
}

// OWN SPAWN (owner, day 15: "drop the 4th soldier spawn logic and spawn the clone with his own entity with the squad
// model"; mission 1 never reached a 4th spawn). The natural spawner FUN_001AF880 only needs things we can make:
//   - the BRAIN (the factory's arg 1, body +0x324) = popped off the free list *(*0x2D1988 + 0x22CDC), next at +0x1F00;
//   - the TYPE RECORD = *0x2D1980 + 0x7A20 + index * 0x40 (filled by FUN_001C4C30 from the level / donor package:
//     word 1 = index, word 2 = character slot). The squad = the entries with slot 6 (0x1D / 0x1E in Veblensk);
//   - the REQUEST (0x60 B): [0] type, [4..7] position + yaw, [8..9] the soldier's name hash (body +8 / +0xC),
//     [10..11] weapon id, [12] group (-1), byte [13] group slot (0xFF), [14] spawn counter, [15] TEAM (0 = ours),
//     [16] type index (+0x40, FUN_001D21F0), [17] +0xCAC, [18] appearance record (team 1 only), [20..21] patrol (0 =
//     none);
//   - after the call: body +0x10 / +0x14 (0 here), +0x31C the spawn point (none), +0x2F0 health.
// Both copies build it at the same moment: the first natural spawn's entry, or the first play tick when the level
// has spawned nobody yet. The squad's type comes from the level or the squad donor (level_00's StLevel.bin).
// Env COOP_OWN_SPAWN=0 = the old chain at spawn #4.
bool coop_own_spawn_on()
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_OWN_SPAWN", e, sizeof e) && e[0] == '0'); }
    return on && g_coop_clone && g_p13_on;
}
uint32_t coop_pop_brain()
{
    uint32_t pool = *(volatile uint32_t *)(uintptr_t)0x002D1988;
    if (pool < 0x80000000 || pool >= 0x84000000) return 0;
    uint32_t o = *(volatile uint32_t *)(uintptr_t)(pool + 0x22CDC);
    if (o < 0x80000000 || o >= 0x84000000) return 0;
    *(volatile uint32_t *)(uintptr_t)(pool + 0x22CDC) = *(volatile uint32_t *)(uintptr_t)(o + 0x1F00);
    return o;
}
// The donor's squad type <idx> as a private type record, built the way FUN_001c4c30 fills a table entry (asm
// 0x1c4c60-0x1c4cf8): def = lookup(package +0x24, the type's fixed name 0x288a10[idx]); word 0 = lookup(package +0x20,
// def[0..1]) = the soldier's resource; word 1 = idx; FUN_001bde80 (EDI = record, EAX = resource) fills words 3..13;
// word 2 = the character slot whose id (0x289908) is def[2..3]; word 14 = def. Lookups: FUN_00017fc0 (thiscall ECX =
// dictionary, name lo / hi, ret 8). Once per level load; the record lives as long as the donor buffer.
static uint32_t coop_call_dictfind(uint32_t dict, uint32_t lo, uint32_t hi)
{
    uint32_t r = 0;
    __asm {
        pushad
        mov esi, esp
        mov ecx, dict
        push hi
        push lo
        mov eax, 0x00017FC0
        call eax
        mov esp, esi
        mov r, eax
        popad
    }
    return r;
}
static void coop_call_type_fill(uint32_t rec, uint32_t res)
{
    __asm {
        pushad
        mov esi, esp
        mov edi, rec
        mov eax, res
        mov ecx, 0x001BDE80
        call ecx
        mov esp, esi
        popad
    }
}
uint32_t coop_donor_squad_record(uint32_t idx)
{
    static __declspec(align(16)) uint32_t rec[16];
    static uint32_t built_seq = 0xFFFFFFFF, built_pkg, built_idx;
    if (!g_donor_pkg || g_donor_seq != g_load_seq || idx >= 0x2C) return 0;
    if (built_seq == g_load_seq && built_pkg == g_donor_pkg && built_idx == idx) return (uint32_t)(uintptr_t)rec;
    const volatile uint32_t *names = (const volatile uint32_t *)(uintptr_t)xbe_va(0x00288A10);
    const volatile uint32_t *ids = (const volatile uint32_t *)(uintptr_t)xbe_va(0x00289908);
    uint32_t d24 = 0, d20 = 0;
    coop_safe_copy(&d24, g_donor_pkg + 0x24, 4); coop_safe_copy(&d20, g_donor_pkg + 0x20, 4);
    if (d24 < 0x80000000 || d24 >= 0x84000000 || d20 < 0x80000000 || d20 >= 0x84000000) { logf("coop: partner type: donor package %08x has no type dictionaries (%08x %08x)", g_donor_pkg, d24, d20); return 0; }
    uint32_t def = coop_call_dictfind(d24, names[idx * 2], names[idx * 2 + 1]);
    uint32_t dw[4] = {0};
    if (def < 0x80000000 || def >= 0x84000000 || !coop_safe_copy(dw, def, 16)) { logf("coop: partner type: the donor has no type %02x (def %08x)", idx, def); return 0; }
    uint32_t res = coop_call_dictfind(d20, dw[0], dw[1]);
    if (res < 0x80000000 || res >= 0x84000000) { logf("coop: partner type: donor type %02x's resource %08x %08x not found (%08x)", idx, dw[0], dw[1], res); return 0; }
    memset(rec, 0, sizeof rec);
    rec[0] = res; rec[1] = idx;
    coop_call_type_fill((uint32_t)(uintptr_t)rec, res);
    uint32_t slot = 0;
    for (uint32_t k = 0; k < 7; k++) if (ids[k * 2] == dw[2] && ids[k * 2 + 1] == dw[3]) { slot = k; break; }
    rec[2] = slot; rec[14] = def;
    built_seq = g_load_seq; built_pkg = g_donor_pkg; built_idx = idx;
    logf("coop: partner type: the donor's type %02x as a private record %08x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
         idx, (uint32_t)(uintptr_t)rec, rec[0], rec[1], rec[2], rec[3], rec[4], rec[5], rec[6], rec[7], rec[8], rec[9], rec[10], rec[11], rec[12], rec[13], rec[14], rec[15]);
    return (uint32_t)(uintptr_t)rec;
}
uint32_t coop_squad_type(uint32_t *idx_out)
{
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x002D1980;
    if (mgr < 0x80000000 || mgr >= 0x84000000) return 0;
    // Veblensk has TWO squad types (slot 6): index 0x1D = the female operative, 0x1E = the male one (owner: the clone
    // came out female with the first match). Prefer 0x1E; env COOP_SQUAD_TYPE_INDEX=<n> picks another.
    int want = coop_squad_want();
    uint32_t fallback = 0, fidx = 0, squad = 0, sidx = 0;
    char list[160]; int lo = 0; list[0] = 0;
    for (uint32_t i = 0; i < 0x2C; i++) {
        uint32_t t = mgr + 0x7A20 + i * 0x40;
        uint32_t w0 = *(volatile uint32_t *)(uintptr_t)t, w2 = *(volatile uint32_t *)(uintptr_t)(t + 8);
        if (!w0) continue;
        if (w2 == 6) {
            if (lo < 140) lo += snprintf(list + lo, sizeof list - lo, " %02x", i);
            if (!squad || (int)i == want) { squad = t; sidx = i; }
        }
        if (!fallback && w2 == 0) { fallback = t; fidx = i; }
    }
    if (squad) {   // sd2: a squad type is only usable while the squad CHARACTER (slot 6) is loaded - else the common soldier
        uint32_t sl6 = coop_char_slot(6);
        uint32_t ch6 = (sl6 >= 0x80000000 && sl6 < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(sl6 + 0xC) : 0;
        if (!ch6) { logf("coop: own spawn: squad types (slot 6):%s but the squad character is NOT loaded - the clone uses the common soldier (index %02x)", list, fidx); squad = 0; }
    }
    if (squad && (int)sidx == want) {   // the level's own soldier at that index (not the donor's): the donor's record instead
        uint32_t res = *(volatile uint32_t *)(uintptr_t)squad, b0 = (uint32_t)(uintptr_t)g_donor_buf;
        bool from_donor = g_donor_buf && res >= b0 && res < b0 + g_donor_cap;
        uint32_t own = from_donor ? 0 : coop_donor_squad_record(sidx);
        if (own) {
            logf("coop: own spawn: squad types (slot 6):%s -> index %02x is this level's own soldier (resource %08x) - the partner takes the donor's (record %08x, resource %08x)",
                 list, sidx, res, own, *(volatile uint32_t *)(uintptr_t)own);
            *idx_out = sidx; return own;
        }
    }
    if (squad) { logf("coop: own spawn: squad types (slot 6):%s -> index %02x (wanted %02x)", list, sidx, want); *idx_out = sidx; return squad; }
    *idx_out = fidx;
    return fallback;   // no squad type at all: the level's common soldier
}
uint32_t g_build_ovr[24], g_build_ovr_mask;   // build-missing: def words taken from the host enemy's own spawn
uint32_t g_build_brain;   // build-missing: the brain coop_pop_brain_any found (0 = pop the list head as before)
uint32_t coop_build_one(uint32_t type, uint32_t tidx, const float pos[3], float yawdeg, uint32_t tag)
{
    uint32_t brain = g_build_brain ? g_build_brain : coop_pop_brain();
    g_build_brain = 0;
    if (brain && g_own_brains_n < 4) g_own_brains[g_own_brains_n++] = brain;
    if (!brain) { logf("coop: own spawn: no free brain"); return 0; }
    uint32_t d = (uint32_t)(uintptr_t)_aligned_malloc(0x400, 16);
    if (!d) return 0;
    memset((void *)(uintptr_t)d, 0, 0x400);
    volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)d;
    volatile float *f = (volatile float *)(uintptr_t)d;
    w[0] = type;
    f[4] = pos[0]; f[5] = pos[1]; f[6] = pos[2]; f[7] = yawdeg;
    w[8] = 0x504F4F43; w[9] = tag;               // "COOP" + tag: a name no script knows
    w[10] = 0x97C60000; w[11] = 0x54461272;       // the common soldier's rifle (every surveyed level spawns it)
    for (int k = 0; k < 24; k++) if (g_build_ovr_mask & (1u << k)) w[k] = g_build_ovr[k];   // build-missing: the host enemy's team / name / look
    w[12] = 0xFFFFFFFF; w[13] = 0xFF;            // no group
    w[14] = 0; w[15] = 0; w[16] = tidx;
    g_fact_mgr = *(volatile uint32_t *)(uintptr_t)0x002D1980;
    g_fact_a1 = brain; g_fact_def = d; g_fact_ctx = 0; g_fact_out = 0;
    coop_thunk_factory();
    uint32_t b = g_fact_out;
    if (b < 0x80100000 || b >= 0x84000000) { logf("coop: own spawn: factory returned %08x (brain %08x)", b, brain); return 0; }
    *(volatile uint32_t *)(uintptr_t)(b + 0x10) = 0;
    *(volatile uint8_t *)(uintptr_t)(b + 0x14) = 0;
    *(volatile uint32_t *)(uintptr_t)(b + 0x31C) = 0;
    *(volatile uint32_t *)(uintptr_t)(b + 0x2F0) = *(volatile uint32_t *)(uintptr_t)0x295CEC;
    *(volatile uint8_t *)(uintptr_t)(b + 0x3A7) = 1;   // no fall physics: we drive its position
    uint32_t wp = 0, wpp = *(volatile uint32_t *)(uintptr_t)(b + 0x298);
    if (wpp >= 0x80000000 && wpp < 0x84000000) wp = *(volatile uint32_t *)(uintptr_t)wpp;
    logf("coop: own spawn: built %08x (brain %08x, type %08x index %u, team %u, weapon %08x)", b, brain, type, tidx,
         *(volatile uint32_t *)(uintptr_t)(b + 0x39C), wp);
    {   // level survey 20261114: missions 4 and 5 crashed on BOTH copies right after this build (AV 0x1A0086: FUN_001A01A0
        // -> FUN_001A0050(brain + 0x1EC0) read [[brain + 0x1ED0] + 0xC4] with +0x1ED0 = 0). FUN_001A01A0 takes that path
        // when the body's TEAM manager (*0x2D1988 + 0x22C40 + team * 4) is active (+0x20) and the brain has a GROUP
        // (+0x1EF0, the formation FUN_0018FC10 fills together with +0x1ED0). Mission 4 / 5 run a team-0 (squad)
        // formation; our hand-built brain carried a group without its +0x1ED0 link. A brain of ours is no formation
        // member: +0x1EF0 = 0 when +0x1ED0 is 0 (the path the game takes for an ungrouped soldier).
        uint32_t w[16] = {};
        coop_safe_copy(w, brain + 0x1EC0, 64);
        uint32_t tm = 0, tm20 = 0, team = *(volatile uint32_t *)(uintptr_t)(b + 0x39C);
        uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988;
        if (team < 8) coop_safe_copy(&tm, R + 0x22C40 + team * 4, 4);
        if (tm >= 0x80000000 && tm < 0x84000000) coop_safe_copy(&tm20, tm + 0x20, 4);
        logf("coop: own spawn: brain %08x +1EC0: %08x %08x %08x %08x | +1ED0 %08x +1EF0 %08x +1F00 %08x | team %u manager %08x +20 %08x",
             brain, w[0], w[1], w[2], w[3], w[4], w[12], *(volatile uint32_t *)(uintptr_t)(brain + 0x1F00), team, tm, tm20);
        {
            uint32_t m8c = 0, n8c = 0, nb = 0x8014F220; coop_safe_copy(&m8c, brain + 0x8C, 4); coop_safe_copy(&n8c, nb + 0x8C, 4);
            uint32_t sq[8] = {}; coop_safe_copy(sq, R + 0x22B40, 32);
            logf("coop: own spawn: brain %08x +8C %08x (body %08x) +CA8 %x +1F04 %u | brain %08x +8C %08x | squad formation +10 %08x +14 %u +20 %04x",
                 brain, m8c, b, *(volatile uint32_t *)(uintptr_t)(brain + 0xCA8), *(volatile uint32_t *)(uintptr_t)(brain + 0x1F04), nb, n8c, sq[4], sq[5], sq[0x20 / 4] & 0xFFFF);
        }
        {   // FUN_001A1820 (formation join): a brain of a SQUAD type (+0xCA8 0x1D / 0x1E / 0x1F) joins the SQUAD formation
            // (*0x2D1988 + 0x22B40), which in missions 4 / 5 follows the player (+0x10 = the player, kind 2): our two
            // extra members left a rank without a body to follow -> a null +0x1ED0 -> the crash. Our brains take a
            // non-squad type here (after the factory: the look is already built), so they join their team's own
            // formation (the manager's +0x30), led by our own clone. TRIED: still crashed (the team formation left the same gap) -
            // the FORMATION GUARD (FUN_001A01A0) is the fix; this stays as a test switch: COOP_BRAIN_TYPE=<hex> (default: keep).
            // NON-SQUAD TEST (two-PC play 20261117, Level_07: a door that should explode never did on either copy; the owner
            // suspects a squad-ally script): our clone / self model brains carry the SQUAD type (+CA8 0x1E) and sit in the
            // player's squad formation - a script order to "the squad" may land on them (their think step is skipped).
            // -31 test: COOP_BRAIN_TYPE=auto = the level's common soldier type index (the first type record with slot 0).
            // RESULT (two-PC play, -31): "squad formation members 2 -> 2" - the factory joins the squad formation
            // before this runs, so the type change does not take our bodies out of it; and the Level_07 door was the
            // PLAYERS' job (owner), not a squad script. Default back to KEEP; =<hex> = that index, =auto = the test.
            static int bt = -2;
            if (bt == -2) { char e[16] = {0}; bt = GetEnvironmentVariableA("COOP_BRAIN_TYPE", e, sizeof e) ? (strcmp(e, "keep") == 0 ? -1 : strcmp(e, "auto") == 0 ? -3 : (int)strtol(e, nullptr, 16)) : -1; }
            int want = bt;
            if (want == -3) {   // auto: the common soldier
                want = -1;
                uint32_t lm = *(volatile uint32_t *)(uintptr_t)0x002D1980;
                for (uint32_t i = 0; lm >= 0x80000000 && lm < 0x84000000 && i < 0x2C && want < 0; i++) {
                    uint32_t t0 = 0, t2 = 0;
                    coop_safe_copy(&t0, lm + 0x7A20 + i * 0x40, 4); coop_safe_copy(&t2, lm + 0x7A20 + i * 0x40 + 8, 4);
                    if (t0 && t2 == 0) want = (int)i;
                }
            }
            uint32_t ty = *(volatile uint32_t *)(uintptr_t)(brain + 0xCA8);
            if (want >= 0 && (ty == 0x1D || ty == 0x1E || ty == 0x1F)) {
                uint32_t sqn0 = 0; coop_safe_copy(&sqn0, R + 0x22B40 + 0x14, 4);
                *(volatile uint32_t *)(uintptr_t)(brain + 0xCA8) = (uint32_t)want;
                uint32_t sqn1 = 0; coop_safe_copy(&sqn1, R + 0x22B40 + 0x14, 4);
                logf("coop: own spawn: brain %08x type %x -> %x (%s; no squad type for our bodies) | squad formation members %u -> %u",
                     brain, ty, want, bt == -3 ? "auto: the common soldier" : "COOP_BRAIN_TYPE", sqn0, sqn1);
            } else if ((ty == 0x1D || ty == 0x1E || ty == 0x1F) && bt == -3) logf("coop: own spawn: brain %08x keeps the squad type %x (no common soldier type found)", brain, ty);
        }
        if (w[4] == 0 && w[12] != 0) {
            *(volatile uint32_t *)(uintptr_t)(brain + 0x1EF0) = 0;
            logf("coop: own spawn: brain %08x had a group (%08x) without its link - left out of the formation", brain, w[12]);
        }
    }
    return b;
}
bool g_own_busy;   // our own factory calls re-enter the spawn hook (coop_log_pawn_def): no second build
bool coop_spawn_own(const float *at, const char *where)
{
    if (g_own_busy || g_p10_done || !coop_own_spawn_on()) return false;
    struct Busy { Busy() { g_own_busy = true; } ~Busy() { g_own_busy = false; } } busy;
    static uint32_t fails;
    coop_squad_donor_step();   // a squad-less level gets the squad from the donor first
    uint32_t tidx = 0, type = coop_squad_type(&tidx);
    if (!type) { if (fails++ < 3) logf("coop: own spawn (%s): no type record yet", where); return false; }
    {   // two-PC play 20261115 (both copies crashed at 0x1C5C84, the 3rd level load of the session, the clone the level's
        // FIRST spawn): the body constructor (FUN_001DA4F0 -> FUN_001C5C60) copies [[type] + 0x3C] bytes from
        // [[type] + 0x38] - that pointer was garbage (fd36942a): the squad type record still held a previous level's
        // resource. Build only once the record's resource and its block are readable; until then wait (next tick).
        uint32_t res = 0, blk = 0, len = 0, probe = 0;
        bool ok = coop_safe_copy(&res, type, 4) && res >= 0x80000000 && res < 0x84000000 &&
                  coop_safe_copy(&blk, res + 0x38, 4) && coop_safe_copy(&len, res + 0x3C, 4) &&
                  len < 0x10000 && (len == 0 || (blk >= 0x80000000 && blk < 0x84000000 && coop_safe_copy(&probe, blk, 4) &&
                                                  coop_safe_copy(&probe, blk + len - 1 - ((len - 1) & 3), 4)));
        if (!ok) {
            static uint64_t lt; uint64_t nw = GetTickCount64();
            if (nw - lt > 2000) { lt = nw; logf("coop: own spawn (%s): the squad type record %08x is not ready (resource %08x block %08x len %u) - waiting", where, type, res, blk, len); }
            return false;
        }
    }
    float pos[3], yawdeg = 0.0f;
    const float *eye = (const float *)(uintptr_t)(0x801FD1B0 + 0x100), *fwd = (const float *)(uintptr_t)(0x801FD1B0 + 0xF0);
    if (at) { pos[0] = at[0]; pos[1] = at[1]; pos[2] = at[2]; }
    else if (!(eye[0] == 0.0f && eye[2] == 0.0f)) { pos[0] = eye[0] + 4.0f * fwd[0]; pos[1] = eye[1] - 1.5f; pos[2] = eye[2] + 4.0f * fwd[2]; }
    else { if (fails++ < 3) logf("coop: own spawn (%s): no position yet", where); return false; }
    if (fwd[0] * fwd[0] + fwd[2] * fwd[2] > 1e-6f) yawdeg = 57.2957795f * (float)atan2(fwd[0], fwd[2]);
    logf("coop: own spawn (%s): type %08x index %u slot %u at %.1f %.1f %.1f", where, type, tidx,
         *(volatile uint32_t *)(uintptr_t)(type + 8), pos[0], pos[1], pos[2]);
    uint32_t b = coop_build_one(type, tidx, pos, yawdeg, 0x454E4F31 + (uint32_t)g_cfg.coop_role);
    if (!b) return false;
    g_p10_gdst = b;
    g_p10_done = 1;
    g_coop_clone_on = 1;
    g_coop_clone_pos[0] = *(volatile float *)(uintptr_t)(b + 0xA0);
    g_coop_clone_pos[1] = *(volatile float *)(uintptr_t)(b + 0xA4);
    g_coop_clone_pos[2] = *(volatile float *)(uintptr_t)(b + 0xA8);
    logf("coop: own spawn: the CLONE is %08x at %.1f %.1f %.1f", b, g_coop_clone_pos[0], g_coop_clone_pos[1], g_coop_clone_pos[2]);
    static int self_on = -1;
    if (self_on < 0) { char e[8] = {0}; self_on = g_cfg.coop_downed && !(GetEnvironmentVariableA("COOP_SELF_MODEL", e, sizeof e) && e[0] == '0'); }
    if (self_on) {
        float pk[3] = {pos[0], pos[1] - 100.0f, pos[2]};
        uint32_t sb = coop_build_one(type, tidx, pk, yawdeg, 0x464C4553);   // "SELF"
        if (sb && sb != b) {
            *(volatile float *)(uintptr_t)(sb + 0x2F0) = 3.4028235e38f;
            g_coop_self_body = sb; g_self_link = 0; g_self_link_src = 0;
            g_self_park[0] = pk[0]; g_self_park[1] = pk[1]; g_self_park[2] = pk[2];
            logf("coop: self model: built %08x (own spawn, parked at %.1f %.1f %.1f)", sb, pk[0], pk[1], pk[2]);
        } else logf("coop: self model: own spawn failed - no self model this level");
    }
    return true;
}

// CHECKPOINTS (two-PC play 20261114, owner: "the checkpoint popup didn't sync: one player went ahead and triggered the
// checkpoint but the popup didn't trigger for the other"; then "when a player reaches a checkpoint, teleport the other
// player near him; if the other player is downed, respawn him"). A checkpoint = a trigger (mission 1: #37, no targets)
// whose level part sets up the next SECTION through coop_level_prepare a frame later - on both copies at once (trigger
// sync). The game's "checkpoint reached" popup shows only on the copy whose own player stands there. Here: when the
// section comes within 2 s of a trigger the PARTNER set off, our player moves 0.8 m behind the partner (only when more
// than 10 m away; a downed player is respawned there with full health) and gets a green note.
char g_coop_info_msg[96];
volatile unsigned long long g_coop_info_msg_until;
char g_coop_warn_msg[96];                    // fe/coop_menu.cpp sets it (the joiner's save warning); d3d/device.cpp draws it
volatile unsigned long long g_coop_warn_msg_until;
uint64_t g_cp_moved_ms;              // when the checkpoint rule last moved our player
// THE DOOR PULL (owner 20261118: "have the lagging player teleport in front of the player ahead when that trigger").
// Mission 8's last room: crossing its threshold (x ~ 440) fires three class-A one-shots (81af43a0 / 81aedb80 /
// 81aec820 in the -36 logs) and the door behind closes - the player still outside was locked out until the exit
// countdown. When one of them fires here (our own or the partner's replay), a player who is up and more than 8 m
// from the partner is moved ~1 m in front of the partner (along the partner's facing), once per load. Matched by the
// trigger's raw +0xA0 position (as the ledger logs it), 1.5 m tolerance. COOP_DOOR_PULL=0 = off.
// Mission 4 (Naszran Foundry) last part (owner 20261118, -43 play: "another door event in the mission I played"): going
// down the stairs at (-382 -3.6 -12) the leader fires 81d80080 then 81d7fee0 (class A); both act on a door-type object
// (vt 0x28E99C, action FUN_001b9590, +0xA0 = (0 0 -1) / (0 0 +1)); the player behind (12 m back, up at -379 7 -8) stayed
// out until the end. The pull rides the later one, 81d7fee0 (raw +0xA0 -0.6 2.6 -383.0, a rotated row - stable).
void coop_door_pull(uint32_t o)
{
    static int on = -1; static uint32_t done_seq[2] = {0xFFFFFFFF, 0xFFFFFFFF};
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_DOOR_PULL", e, sizeof e) && e[0] == '0'); }
    if (!on || !g_cfg.coop_role) return;
    uint32_t vt = 0;
    if (!coop_safe_copy(&vt, o, 4) || (vt != 0x0028EF88 && vt != 0x0028ED40)) return;
    float q[3] = {0, 0, 0};
    if (!coop_safe_copy(q, o + 0xA0, 12)) return;
    static const float door[4][3] = {{-442.3f, 69.3f, 124.3f}, {-123.5f, -69.3f, 438.8f}, {-124.2f, -69.3f, 443.5f},   // mission 8
                                     {-0.6f, 2.6f, -383.0f}};                                                            // mission 4
    static const int group[4] = {0, 0, 0, 1};
    // -47 play (owner: "the door pull teleported the host to the joiner but it was the host who triggered the door"): the
    // host set off 81d7fee0 AT the door and was 11.8 m from the joiner still above -> the host was moved back up. Only the
    // player FARTHER from the door (its world point, from the logs) is ever moved: the leader is the one at the door.
    static const float door_at[2][3] = {{442.3f, -69.3f, -124.3f},    // mission 8: the final room's threshold
                                        {-382.5f, -3.6f, -12.3f}};    // mission 4: the bottom of the stairs
    int k = -1;
    for (int i = 0; i < 4 && k < 0; i++) {
        float dx = q[0] - door[i][0], dy = q[1] - door[i][1], dz = q[2] - door[i][2];
        if (dx * dx + dy * dy + dz * dz < 1.5f * 1.5f) k = i;
    }
    if (k < 0 || done_seq[group[k]] == g_load_seq) return;
    done_seq[group[k]] = g_load_seq;   // one trigger per door and load decides (mission 8's three are one threshold)
    uint32_t po = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (po < 0x80000000 || po >= 0x84000000) { logf("coop: door pull: trigger %08x fired - no player object", o); return; }
    if (!g_coop_host_pawn_ok) { logf("coop: door pull: trigger %08x fired - no partner position", o); return; }
    float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
    float dx = f[0] - pf[0], dy = f[1] - pf[1], dz = f[2] - pf[2];
    float d = sqrtf(dx * dx + dy * dy + dz * dz);
    {
        const float *da = door_at[group[k]];
        float ux = f[0] - da[0], uy = f[1] - da[1], uz = f[2] - da[2], px = pf[0] - da[0], py = pf[1] - da[1], pz = pf[2] - da[2];
        float du = sqrtf(ux * ux + uy * uy + uz * uz), dp = sqrtf(px * px + py * py + pz * pz);
        if (du <= dp + 2.0f) {
            logf("coop: door pull: trigger %08x fired - we are at the door (%.1f m from it, the partner %.1f m), no pull", o, du, dp);
            return;
        }
    }
    if (g_coop_downed || d <= 8.0f) {
        logf("coop: door pull: trigger %08x fired - we are %.1f m from the partner%s, no pull", o, d, g_coop_downed ? " (downed)" : "");
        return;
    }
    // coop_respawn_at lands 0.8 m BEHIND its feet along the yaw: aim 1.8 m ahead of the partner = ~1 m in front
    float yaw = g_coop_host_yaw, yr = yaw * 0.0174532925f;
    float tgt[3] = {pf[0] + 1.8f * sinf(yr), pf[1], pf[2] + 1.8f * cosf(yr)};
    logf("coop: door pull: trigger %08x fired (door %d) - we are %.1f m behind (%.1f %.1f %.1f), moved in front of the partner (%.1f %.1f %.1f yaw %.0f)",
         o, k, d, f[0], f[1], f[2], pf[0], pf[1], pf[2], yaw);
    coop_respawn_at(tgt, yaw, false);
    uint64_t now = GetTickCount64();
    g_cp_moved_ms = now;
    strncpy(g_coop_info_msg, "DOOR AHEAD - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
    g_coop_info_msg_until = now + 4000;
}
void coop_cp_move(const float feet[3], float yaw, const char *why)
{
    uint32_t ctrl = g_coop_last_ctrl, po = 0;
    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
    float d = 1e9f;
    if (po >= 0x80000000 && po < 0x84000000) {
        const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
        float dx = f[0] - feet[0], dy = f[1] - feet[1], dz = f[2] - feet[2];
        d = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    bool downed = g_coop_downed != 0;
    static float lim = -1.0f;   // COOP_CP_MOVE_DIST=<m>: the distance from which the left-behind player is moved (10)
    if (lim < 0.0f) { char e[16] = {0}; lim = GetEnvironmentVariableA("COOP_CP_MOVE_DIST", e, sizeof e) ? (float)atof(e) : 5.0f; }   // 5 m (was 10: a 9.9-m case stayed put)
    if (downed || d > lim) {
        logf("coop: checkpoint: the PARTNER reached it (%s; %.1f m away%s) - %s next to them", why, d, downed ? ", we are downed" : "", downed ? "respawning" : "moving");
        coop_respawn_at(feet, yaw, downed);
        g_cp_moved_ms = GetTickCount64();
        strncpy(g_coop_info_msg, "CHECKPOINT REACHED - MOVED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
    } else {
        logf("coop: checkpoint: the PARTNER reached it (%s; %.1f m away) - close enough, no move", why, d);
        strncpy(g_coop_info_msg, "CHECKPOINT REACHED", sizeof g_coop_info_msg - 1);
    }
    g_coop_info_msg_until = GetTickCount64() + 4000;
}
// Two-PC play 20261115 #5 (owner: "revert teleportation back to the part-streamer trigger: not all checkpoints are
// close to a part streamer, so a lagging player was stuck in a void when the other player triggered a part streamer.
// Remove teleportation from the checkpoints, give it to the part-streamer trigger with a message"): a real checkpoint
// only shows a note on the partner's copy (the game's own popup shows on the reacher's) - and (owner: "checkpoints can
// revive a downed player") a DOWNED player respawns next to the partner who reached it, with full health.
void coop_cp_note(const float feet[3], float yaw, const char *why)
{
    if (g_coop_downed) {
        logf("coop: checkpoint: the PARTNER reached it (%s) - we are downed: respawning next to them", why);
        coop_respawn_at(feet, yaw, true);
        g_cp_moved_ms = GetTickCount64();
        strncpy(g_coop_info_msg, "CHECKPOINT REACHED - BACK IN THE FIGHT", sizeof g_coop_info_msg - 1);
    } else {
        logf("coop: checkpoint: the PARTNER reached it (%s) - a note only (the moves happen at level-part switches)", why);
        strncpy(g_coop_info_msg, "YOUR PARTNER REACHED A CHECKPOINT", sizeof g_coop_info_msg - 1);
    }
    g_coop_info_msg_until = GetTickCount64() + 4000;
}
void coop_cp_send(const char *why)
{
    uint32_t ctrl = g_coop_last_ctrl, po = 0;
    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
    if (po < 0x80000000 || po >= 0x84000000 || g_coop_sock == INVALID_SOCKET) { logf("coop: checkpoint: no player object - CLCP not sent"); return; }
    struct { uint32_t magic; float feet[3]; float yaw; uint32_t sec; } m;
    m.magic = 0x50434C43;
    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
    m.feet[0] = f[0]; m.feet[1] = f[1]; m.feet[2] = f[2];
    m.yaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
    m.sec = g_cp_sec;
    for (int r = 0; r < 5; r++) sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    logf("coop: level part: section %u here (%s) - told the partner (CLCP)", g_cp_sec, why);
}
void coop_cp_recv(const uint8_t *raw, int len)
{
    if (!g_cfg.coop_role || len < 24) return;
    uint32_t sec; memcpy(&sec, raw + 20, 4);
    if (!sec || sec <= g_cp_peer_sec) return;   // the 5 copies count once
    g_cp_peer_sec = sec;
    float feet[3]; memcpy(feet, raw + 4, 12);
    float yaw; memcpy(&yaw, raw + 16, 4);
    (void)feet; (void)yaw;
    // playtest 20261114 #7 (owner: "the teleport rule is applied to some part-streamer event, not to the real
    // checkpoint"): a level-part section no longer moves anyone - only the game's real checkpoint does (coop_real_cp_step).
    logf("coop: level part: the partner is in section %u (ours %u)", sec, g_cp_sec);
}
// playtest 20261114 #3: the 3rd section of mission 1 started with NO synced trigger (each copy's own player started it:
// the joiner 8 s before the host) -> "section without a recent trigger - nothing to do", nobody moved, and the joiner
// fought the section's first enemies alone. Now SECTION NUMBERS: each copy counts its sections since the level load;
// the copy that starts section N first sends CLCP {feet, yaw, N}; the other copy moves next to it (or respawns there
// when downed) and its own section follows once its player stands there.
// LEVEL PARTS (playtest 20261114 #4, owner: "a level loading event isn't synced: the joiner went first into the tunnel,
// enemies spawned but the joiner couldn't hurt them; the host went ahead but nothing loaded for him - geometry and
// enemies missing, an empty void at the end of the tunnel"). Mission 1 streams its level in PARTS (world *0x2D45D4:
// two slots of 0x880 at +0x49D0, current part +0x5AF0, request +0x5AE8). The part switch is NOT a trigger activation:
// the area trigger's own test (FUN_001C9370 / FUN_001C8B40, trigger +0x124 == 1) calls FUN_001C7620, which - once the
// slot holding part (current + 1) is streamed in (slot +8 == current + 1, slot +0x38 == 0) - sets +0x5AE8 = 2; the
// level driver (FUN_001F1080 case 4) then loads it through FUN_001EB440 (our coop_level_prepare). (+0x124 == 2 ->
// FUN_001B73B0: +0x5AE8 = 1, the plain advance.) Area triggers are local per player, the trigger hook never sees the
// switch, and a player moved next to the partner by the checkpoint rule may stand PAST the area -> his copy never
// switched. Now the copy that is behind (the partner reported a higher section) does what FUN_001C7620 does itself,
// half a second after the move, as soon as the next part is streamed in; again for each section it is behind.
// A part slot (world + 0x49D0 + k * 0x880) is LOADING when its state is not 0x1C (loaded) AND it holds a part. Two-PC
// play 20261117 (-21): at the level's LAST part the spare slot sits at state 0x37 with part -1 (nothing left to load) -
// every teleport / enter rule waited for "no slot loading" forever and the host was never pulled (424 s - the end).
// PART OF AN ADDRESS (owner two-PC play 20261220, mission 4 hot join: "lots of enemy desync for the joiner" - unseen shooters
// and frozen enemies all the way through). A level part loads into one of the two part slots (odd parts slot 0, even parts
// slot 1 - the same on both copies) and its objects sit in that slot's memory (+0x0C / +0x10 = its two bases; mission 4: slot 0
// 82b4e000 / 81a52800, slot 1 81c68000 / 81d7e800), REUSED by every later part of that slot. The slot whose base is the closest
// below addr holds it; its +8 = the part it holds now.
int coop_ctx_part(uint32_t addr)
{
    uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    if (W < 0x80000000 || W >= 0x84000000 || addr < 0x80000000 || addr >= 0x84000000) return -1;
    int best = -1; uint32_t bd = 0xFFFFFFFF;
    for (int k = 0; k < 2; k++) {
        uint32_t sl = W + 0x49D0 + k * 0x880;
        for (int f = 0; f < 2; f++) {
            uint32_t b = *(volatile uint32_t *)(uintptr_t)(sl + 0x0C + 4 * f);
            if (b < 0x80000000 || b >= 0x84000000 || b > addr) continue;
            if (addr - b < bd) { bd = addr - b; best = k; }
        }
    }
    if (best < 0 || bd >= 0x01000000) return -1;   // not in a part slot's memory (the level's own objects)
    return *(volatile int32_t *)(uintptr_t)(W + 0x49D0 + best * 0x880 + 8);
}
bool coop_slot_loading(uint32_t W, int k)
{
    uint32_t sl = W + 0x49D0 + k * 0x880;
    return *(volatile uint32_t *)(uintptr_t)sl != 0x1C && *(volatile int32_t *)(uintptr_t)(sl + 8) >= 0;
}
// HOT JOIN PART CATCH-UP (owner 20261219: "when a player joins the host game in which the host already triggered a part
// switch, it doesn't catch up with the joiner meaning the joiner will spawn in the void because he didn't trigger the part
// switch"). A hot joiner loads the host's latest checkpoint (or the mission's start); the host may stand one or more level
// parts further. Three gaps: (1) the host's world part (CLPA) and section (CLCP) went out only when they CHANGED - a joiner
// arriving after the host's last switch never heard them, so no rule knew the host was ahead; (2) the part rules step ONE
// part (the partner at part current + 1) and otherwise teleport the player to the partner - with two parts missing, onto
// geometry this copy never loaded: the void, again every 8 s, and the host's go (CLHG) put the joiner there as well;
// (3) section numbers count from each copy's own load, so the joiner's were behind the host's for good (every later CLCP
// of the host read as "the partner is sections ahead"). Now:
// - HOST: "CLPN" {world part, the part its section started in, section number} every second to the partner;
// - JOINER (from its hot join load until caught up): its world follows the host's, one part at a time, through the same
//   requests the part rules make (the advance / enter of the section rule and the switching-state ENTER), with no teleport
//   and its body held where it loaded; once its section runs in the host's section part, it takes the host's section
//   number, tells it (CLCP), moves its (hidden) body next to the host, and a go that came meanwhile is applied there.
//   Its own CLCP is held while catching up. 150 s at most (then the old rules). COOP_HOT_PARTS=0 = off.
static int g_jcu_on, g_jcu_go;           // JOINER: catching up / the host's go (CLHG) came meanwhile
static uint64_t g_jcu_t0, g_jcu_req_ms, g_jcu_log_ms;
static float g_jcu_hold[3]; static bool g_jcu_hold_ok;
static int32_t g_jcu_sec_part = -9;   // the part a section started in while catching up (ENTERED below)
static int32_t g_hb_part = -1, g_hb_secpart = -1; static uint32_t g_hb_sec; static uint64_t g_hb_ms;   // the host's beacon (CLPN)
bool coop_jcu_active() { return g_jcu_on != 0; }
void coop_jcu_begin(const char *why)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_HOT_PARTS", e, sizeof e) && e[0] == '0'); }
    if (g_cfg.coop_role != 2) return;
    if (!on) { logf("coop: hot join parts: OFF (COOP_HOT_PARTS=0)"); return; }
    g_jcu_on = 1; g_jcu_go = 0; g_jcu_t0 = GetTickCount64(); g_jcu_req_ms = 0; g_jcu_log_ms = 0; g_jcu_hold_ok = false; g_jcu_sec_part = -9;
    logf("coop: hot join parts: %s - our world follows the host's level parts before we join (host beacon %s)", why,
         g_hb_ms ? "seen" : "not yet");
}
void coop_jcu_end(const char *why)
{
    if (!g_jcu_on) return;
    g_jcu_on = 0; g_jcu_go = 0;
    logf("coop: hot join parts: %s - the catch-up ends", why);
}
bool coop_jcu_hold_go(void)   // the host's go (CLHG) while catching up: kept for the end of the catch-up
{
    if (!g_jcu_on) return false;
    if (!g_jcu_go) logf("coop: hot join parts: the host's go (CLHG) is HELD - our world is not on the host's part yet (ours %d, host %d)", g_cp_part, g_hb_secpart);
    g_jcu_go = 1;
    return true;
}
void coop_hb_send(void)   // HOST, every play tick: the beacon once a second
{
    static uint64_t sent;
    uint64_t now = GetTickCount64();
    if (g_cfg.coop_role != 1 || g_coop_sock == INVALID_SOCKET || now - sent < 1000) return;
    if (g_partner_gone && !g_hot_wait_ms) return;
    uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    if (W < 0x80000000 || W >= 0x84000000 || g_cp_part < 0) return;
    sent = now;
    int32_t cpi = *(volatile uint8_t *)(uintptr_t)0x002F3BF8 ? *(volatile int32_t *)(uintptr_t)0x002A7EDC : -1;   // our latest checkpoint (the joiner's weapons at a CONTINUE)
    struct { uint32_t magic; int32_t part, secpart; uint32_t sec; int32_t cp; } m = {0x4E504C43, *(volatile int32_t *)(uintptr_t)(W + 0x5AF0), g_cp_part, g_cp_sec, cpi};
    sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_hb_recv(const uint8_t *raw, int len)   // JOINER: "CLPN"
{
    if (g_cfg.coop_role != 2 || len < 16) return;
    int32_t part, secpart; uint32_t sec;
    memcpy(&part, raw + 4, 4); memcpy(&secpart, raw + 8, 4); memcpy(&sec, raw + 12, 4);
    if (part < 0 || part > 64 || secpart < 0 || secpart > 64) return;
    if (!g_hb_ms || part != g_hb_part || secpart != g_hb_secpart) logf("coop: hot join parts: the host's world is at part %d (its section %u started in part %d)", part, sec, secpart);
    g_hb_part = part; g_hb_secpart = secpart; g_hb_sec = sec; g_hb_ms = GetTickCount64();
    if (part > g_cp_peer_part) g_cp_peer_part = part;   // as CLPA would
    if (len >= 20) {   // the host's latest checkpoint: a new one while we PLAY = we were there (our weapons stay ours at a CONTINUE there)
        static int32_t last_cp = -2;
        int32_t cp; memcpy(&cp, raw + 16, 4);
        if (cp != last_cp) {
            bool playing = !g_hot_spect && !g_jcu_on && !g_partner_gone;
            if (last_cp != -2 && cp >= 0 && playing) checkpoints_coop_present(cp);
            else if (cp >= 0) logf("coop: hot join parts: the host's checkpoint is %d (%s)", cp, last_cp == -2 ? "first seen" : "we were not playing");
            last_cp = cp;
        }
    }
}
// one tick of the catch-up (coop_part_step, both world states); W = the world, cur = its part, switching = cur != g_cp_part
static void coop_jcu_step(uint32_t W, int32_t cur, bool switching, uint64_t now)
{
    uint32_t ctrl = g_coop_last_ctrl, po = 0;
    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
    if (po >= 0x80000000 && po < 0x84000000) {   // the body stays where it loaded (the parts behind it unload)
        volatile float *f = (volatile float *)(uintptr_t)(po + 0xA0), *sn = (volatile float *)(uintptr_t)(po + 0x190);
        if (!g_jcu_hold_ok && std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2])) { g_jcu_hold[0] = f[0]; g_jcu_hold[1] = f[1]; g_jcu_hold[2] = f[2]; g_jcu_hold_ok = true; }
        if (g_jcu_hold_ok && (!std::isfinite(f[1]) || f[1] < g_jcu_hold[1] - 3.0f)) {
            for (int k = 0; k < 3; k++) { float d = g_jcu_hold[k] - f[k]; f[k] += d; sn[k] += d; }
            static uint32_t nh; if (nh++ < 5) logf("coop: hot join parts: our body fell below where it loaded (a part unloaded under it) - held there");
        }
    }
    if (now - g_jcu_t0 > 150000) { coop_jcu_end("150 s without reaching the host's part (the usual part rules take over)"); return; }
    if (!g_hb_ms || now - g_hb_ms > 3000) {
        if (now - g_jcu_log_ms > 3000) { g_jcu_log_ms = now; logf("coop: hot join parts: waiting for the host's beacon (CLPN) - our part %d", cur); }
        return;
    }
    bool loading = false;
    for (int k = 0; k < 2; k++) if (coop_slot_loading(W, k)) loading = true;
    uint32_t state = *(volatile uint32_t *)(uintptr_t)(W + 0x5AE0), flag = *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8);
    // ENTERED (owner 20261220, mission 1 hot join at checkpoint 4: "the part switch didn't trigger, level geometry wasn't
    // loaded"). A checkpoint taken at a part ADVANCE restores the world advanced but not ENTERED: current part 4 (our section
    // part too - nothing counts as switching), part 5 streamed into the other slot with +0x38 = 0 (its geometry off). The
    // game's own enter trigger at the part entrance turns it on; the hot joiner is moved next to the host, past that trigger,
    // and was taken as caught up at once ("section number 0 -> the host's 4"): part 5's ground never came on (the void next to
    // the host) and no later part switch could run. Our section counts as running only once the next part's slot is on (or
    // this is the level's last part); until then the ENTER (request 2) is ours to make.
    int nxs = -1; int32_t nparts = 0;
    for (int k = 0; k < 2; k++) if (*(volatile int32_t *)(uintptr_t)(W + 0x49D0 + k * 0x880 + 8) == cur + 1) nxs = k;
    {
        uint32_t pd = 0; uint8_t cnt = 0;
        if (coop_safe_copy(&pd, W + 0x5AF4, 4) && pd >= 0x80000000 && pd < 0x84000000 && coop_safe_copy(&cnt, pd + 0x11, 1)) nparts = cnt;
    }
    bool last = nparts > 0 && cur >= nparts;   // parts are numbered 1..count (mission 1: 5 parts, parts 1-5)
    bool entered = last || g_jcu_sec_part == cur || (nxs >= 0 && *(volatile uint8_t *)(uintptr_t)(W + 0x49D0 + nxs * 0x880 + 0x38) != 0);
    if (!switching && g_cp_part >= g_hb_secpart && !entered) {
        bool nx_ready = nxs >= 0 && *(volatile uint32_t *)(uintptr_t)(W + 0x49D0 + nxs * 0x880) == 0x1C;
        if (state != 0x1C || flag != 0 || loading || !nx_ready || now - g_jcu_req_ms < 3000) {
            if (now - g_jcu_log_ms > 3000) {
                g_jcu_log_ms = now;
                logf("coop: hot join parts: our part %d is the host's section part but not ENTERED - part %d %s (state %x, request %u%s)", cur, cur + 1,
                     nxs < 0 ? "not in a slot yet" : nx_ready ? "loaded, waiting" : "loading", state, flag, loading ? ", a slot loading" : "");
            }
            return;
        }
        g_cp_forced_enter_ms = now;
        *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = 2;
        g_jcu_req_ms = now;
        logf("coop: hot join parts: our part %d is the host's section part but its next part %d is off (slot %d, +0x38 = 0) - entering (+0x5AE8 = 2)", cur, cur + 1, nxs);
        return;
    }
    if (!switching && g_cp_part >= g_hb_secpart) {   // caught up: our section runs in the host's section part
        g_jcu_on = 0;
        logf("coop: hot join parts: CAUGHT UP in %.1f s - our section runs in part %d as the host's; our section number %u -> the host's %u",
             (now - g_jcu_t0) / 1000.0, g_cp_part, g_cp_sec, g_hb_sec);
        g_cp_sec = g_hb_sec;
        if (g_cp_peer_sec < g_hb_sec) g_cp_peer_sec = g_hb_sec;
        if (g_cp_peer_part < g_hb_part) g_cp_peer_part = g_hb_part;
        coop_cp_send("hot join: the host's section number taken");
        if (g_coop_host_pawn_ok) {
            float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
            coop_respawn_at(pf, g_coop_host_yaw, false);
            g_cp_moved_ms = now;
            logf("coop: hot join parts: our body moved next to the host (%.1f %.1f %.1f)", pf[0], pf[1], pf[2]);
        }
        if (g_jcu_go && g_hot_spect) {
            g_hot_spect = 0;
            strncpy(g_coop_info_msg, "YOU JOINED THE GAME", sizeof g_coop_info_msg - 1);
            g_coop_info_msg_until = now + 5000;
            logf("coop: HOT JOIN: the host's held go - spectating ends, we join next to the host");
        }
        g_jcu_go = 0;
        return;
    }
    if (state != 0x1C || flag != 0 || loading || now - g_jcu_req_ms < 3000) {
        if (now - g_jcu_log_ms > 3000) {
            g_jcu_log_ms = now;
            logf("coop: hot join parts: our part %d (section part %d%s), the host's section part %d - waiting (state %x, request %u%s)", cur, g_cp_part,
                 switching ? ", switching" : "", g_hb_secpart, state, flag, loading ? ", a slot loading" : "");
        }
        return;
    }
    if (!switching) {   // behind: the section rule's request (the next part streamed in a slot)
        int ready = -1;
        for (int k = 0; k < 2; k++) {
            uint32_t sl = W + 0x49D0 + k * 0x880;
            if (*(volatile int32_t *)(uintptr_t)(sl + 8) == cur + 1 && *(volatile uint32_t *)(uintptr_t)sl == 0x1C) ready = k;
        }
        if (ready < 0) {
            if (now - g_jcu_log_ms > 3000) { g_jcu_log_ms = now; logf("coop: hot join parts: our part %d, the host's section part %d - part %d not streamed in yet", cur, g_hb_secpart, cur + 1); }
            return;
        }
        uint32_t req = *(volatile uint8_t *)(uintptr_t)(W + 0x49D0 + ready * 0x880 + 0x38) == 0 ? 2u : 1u;
        if (req == 2) g_cp_forced_enter_ms = now;
        *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = req;
        g_jcu_req_ms = now;
        logf("coop: hot join parts: our part %d, the host's section part %d -> part %d loaded (slot %d) - switching to it (+0x5AE8 = %u)", cur, g_hb_secpart, cur + 1, ready, req);
        return;
    }
    int nx = -1;   // switching: the ENTER of the switching state (the slot holding part current + 1, ready)
    for (int k = 0; k < 2; k++) {
        uint32_t sl = W + 0x49D0 + k * 0x880;
        if (*(volatile int32_t *)(uintptr_t)(sl + 8) == cur + 1 && *(volatile uint32_t *)(uintptr_t)sl == 0x1C && *(volatile uint8_t *)(uintptr_t)(sl + 0x38) == 0) nx = k;
    }
    if (nx < 0) {
        if (now - g_jcu_log_ms > 3000) { g_jcu_log_ms = now; logf("coop: hot join parts: switching to part %d - part %d not ready in a slot yet", cur, cur + 1); }
        return;
    }
    g_cp_forced_enter_ms = now;
    *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = 2;
    g_jcu_req_ms = now;
    logf("coop: hot join parts: part %d here, part %d loaded (slot %d) - entering it (+0x5AE8 = 2)", cur, cur + 1, nx);
}
void coop_part_step()
{
    {   // once per level load: how many level parts this level streams (1 = none: the part rules never act)
        static uint32_t logged = 0xFFFFFFFF;
        uint32_t W0 = *(volatile uint32_t *)(uintptr_t)0x002D45D4, pd = 0;
        if (g_cfg.coop_role && logged != g_load_seq && W0 >= 0x80000000 && W0 < 0x84000000 &&
            coop_safe_copy(&pd, W0 + 0x5AF4, 4) && pd >= 0x80000000 && pd < 0x84000000) {
            uint8_t cnt = 0; coop_safe_copy(&cnt, pd + 0x11, 1);
            logged = g_load_seq;
            logf("coop: level part: this level streams %u part(s) (current %d)", cnt, *(volatile int32_t *)(uintptr_t)(W0 + 0x5AF0));
        }
    }
    if (!g_cfg.coop_role) return;
    uint64_t now = GetTickCount64();
    coop_hb_send();   // HOT JOIN PART CATCH-UP: the host's beacon (CLPN)
    {   // Two-PC play 20261115 #6 (mission 3, joiner AV 0x1C6196 in the area-trigger test): the game's own trigger switched
        // the joiner's part (world part 1 -> 2) and our section start (coop_level_prepare) had not run yet: the spawn sync
        // read the old part's spawner table (garbage "spawned 3eba1c69") and the far-teleport fired into the area being
        // replaced. While the world's part differs from the one our section started with, the game is switching:
        // nothing here acts, and the trigger / spawn tables are dropped now (indexed again after the section start).
        uint32_t W0 = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        if (W0 >= 0x80000000 && W0 < 0x84000000) {
            int32_t cur0 = *(volatile int32_t *)(uintptr_t)(W0 + 0x5AF0);
            if (g_cp_part < 0) g_cp_part = cur0;
            {   // mission 4 (20261115 #7): the joiner's checkpoint (replayed here) advanced the host's part while the host
                // stood 200 m back; the teleport waited for the joiner's SECTION, 21 s later - the host fell through the
                // void meanwhile. Each copy tells the other its world part when it changes ("CLPA"); when ours advances to
                // a part the partner already reported, the partner went first and we lag (g_adv_lag).
                static int32_t last_cur = -1; static uint32_t last_seq = 0xFFFFFFFF, last_gen = 0xFFFFFFFF;
                if (last_seq != g_load_seq || last_gen != g_cp_gen) { last_seq = g_load_seq; last_gen = g_cp_gen; last_cur = -1; }   // a restart too (no load: g_load_seq stays)
                // the CURRENT AREA id rides with CLPA too (20261116 #28: after a teleport the partner's area id is
                // adopted - both copies stand in the same spot). Sent on the part change AND when the area changes.
                static uint32_t last_a0 = 0; static uint32_t last_a1 = 0; static bool area_ok = false;
                uint32_t cur_a0 = 0, cur_a1 = 0;
                if (W0 >= 0x80000000 && W0 < 0x84000000) {
                    coop_safe_copy(&cur_a0, W0 + 0x5CA8, 4); coop_safe_copy(&cur_a1, W0 + 0x5CAC, 4);
                    area_ok = cur_a0 >= 0x80000000 && cur_a0 < 0x84000000 && cur_a1 >= 0x80000000 && cur_a1 < 0x84000000;
                }
                bool area_changed = area_ok && (cur_a0 != last_a0 || cur_a1 != last_a1);
                if (cur0 != last_cur || (area_changed && g_coop_sock != INVALID_SOCKET && now - (g_cp_area_sent_ms | 0) > 500)) {
                    // two-PC play 20261117 (-21): "the partner's: -1" on every advance - last_cur was updated BEFORE the send
                    // test (cur0 != last_cur), so CLPA went out only with a valid area id, i.e. never. The part change is
                    // taken first.
                    bool part_changed = cur0 != last_cur;
                    // WHO WENT FIRST (two-PC play 20261216, host 804.8 s after a checkpoint restart, owner: "he didn't teleport the host
                    // to a part switch"): the host's own test of the part trigger at the JOINER's feet (coop_trig_step, "asked for at
                    // the JOINER's position") advanced our world 83 ms before the joiner's CLPA arrived - its own copy of the trigger
                    // had not fired (it advanced only on our CLPA) - so this read "we went first" and no rule moved the host. The
                    // normal switches only teleported because the CLPA happened to arrive in the same frame. An advance the joiner's
                    // position asked for IS the joiner going first, whatever the packet order.
                    bool by_joiner = g_cfg.coop_role == 1 && g_part_by_joiner_ms && now - g_part_by_joiner_ms < 2000;
                    g_adv_lag = last_cur >= 0 && cur0 > last_cur && (g_cp_peer_part >= cur0 || by_joiner);
                    if (last_cur >= 0 && cur0 > last_cur) g_part_by_joiner_ms = 0;   // used by this advance
                    if (last_cur >= 0 && cur0 != last_cur) logf("coop: level part: our world advanced to part %d (the partner's: %d) - %s", cur0, g_cp_peer_part,
                                            !g_adv_lag ? "we went first" : g_cp_peer_part >= cur0 ? "the partner went first" : "the partner went first (asked for at the JOINER's position)");
                    if (area_changed) { last_a0 = cur_a0; last_a1 = cur_a1; g_cp_area_sent_ms = now; }
                    if (cur0 != last_cur) last_cur = cur0;
                    if (g_coop_sock != INVALID_SOCKET && (area_ok || part_changed)) {
                        struct { uint32_t magic; int32_t part; uint32_t a0, a1; } m = {0x41504C43, cur0, cur_a0, cur_a1};
                        for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
                    }
                }
            }
            if (cur0 != g_cp_part) {
                static int32_t noted = -1; static uint32_t noted_gen = 0xFFFFFFFF;
                static uint64_t switch_ms;   // when this advance was first seen (the ENTER fallback below)
                static uint32_t switch_moves;   // teleports made during this switching state: repeats need real distance
                {   static uint64_t tl; if (now - tl > 2000) { tl = now;
                    logf("coop: level part: switching state: part %d (ours %d), world state %x request %u, slots %x/%d/%u %x/%d/%u", cur0, g_cp_part,
                         *(volatile uint32_t *)(uintptr_t)(W0 + 0x5AE0), *(volatile uint32_t *)(uintptr_t)(W0 + 0x5AE8),
                         *(volatile uint32_t *)(uintptr_t)(W0 + 0x49D0), *(volatile int32_t *)(uintptr_t)(W0 + 0x49D8), *(volatile uint8_t *)(uintptr_t)(W0 + 0x4A08),
                         *(volatile uint32_t *)(uintptr_t)(W0 + 0x5250), *(volatile int32_t *)(uintptr_t)(W0 + 0x5258), *(volatile uint8_t *)(uintptr_t)(W0 + 0x5288)); } }
                // A RESTART replays the same switch (two-PC play 20261216: the host's 2 -> 3 at 752.7 s, then again at 804.8 s after a
                // checkpoint restart): noted stayed 3 from the first run, so the second one kept switch_ms (and switch_moves) of the
                // first - the 10-s ENTER fallback below took it as overdue and made the host's own ENTER request 0.23 s after the
                // advance, 83 ms before the joiner's section arrived, and the "partner a section ahead -> teleport" rule never ran.
                // A restart prepares the level again (g_cp_gen) without a level load, so noted is per prepare too.
                if (noted != cur0 || noted_gen != g_cp_gen) {
                    noted = cur0; noted_gen = g_cp_gen;
                    switch_ms = now;
                    switch_moves = 0;
                    logf("coop: level part: the game switches part %d -> %d here (our section %u) - sync tables dropped until the section starts", g_cp_part, cur0, g_cp_sec);
                }
                {
                    static int32_t dropped_for = -9; static uint32_t dropped_seq = 0xFFFFFFFF, dropped_gen = 0xFFFFFFFF;
                    bool ld = false;
                    for (int k = 0; k < 2; k++) if (coop_slot_loading(W0, k)) ld = true;
                    if (dropped_for != cur0 || dropped_seq != g_load_seq || dropped_gen != g_cp_gen || ld) {   // indexed again once the advance has loaded
                        dropped_for = cur0; dropped_seq = g_load_seq; dropped_gen = g_cp_gen;
                        coop_spawn_gap_snapshot();   // teleport window: keep the pre-drop +0x24 baseline (the re-drops while a slot loads keep the first)
                        coop_supp_flush("part switch");
                        g_trig_T = 0; g_trig_n = 0; g_sp_T = 0; g_sp_n = 0; g_part_ms = now; g_trig_gap_arm = true;
                    }
                }
                if (g_jcu_on) { coop_jcu_step(W0, cur0, true, now); return; }   // HOT JOIN PART CATCH-UP: no teleport, the host's parts
                // parttp5 (mission 1): a part switch is two steps. ADVANCE: the world's part goes up (request 1, or the
                // partner's synced trigger) and the old slot starts streaming the part after it; ENTER: an area trigger
                // inside the new part (FUN_001C7620: the slot holding part current + 1 loaded with +0x38 == 0) sets
                // request 2 and the section starts (coop_level_prepare, request 4). A player teleported past that trigger
                // never enters: the host sat at "part 2 (ours 1)" for 40 s. With the partner a section ahead, once no
                // slot is loading: a far player is moved next to the partner (not when downed), and the ENTER request is
                // made here - for a player near the partner or just moved.
                // the teleport no longer waits for OUR advance: the lagging copy's own advance trigger can be
                // crossed very late (two-PC play 20261115 #10, Naszran Foundry: the host's part 4->5 and 5->6
                // advances came 74 / 73 s after the joiner's, because the joiner crossed them BEFORE the host's
                // table indexed that part's triggers) or not at all while both copies wait for the section.
                // When the partner reported a later part (CLPA) and we are far, teleport at once.
                // #11 (owner, same level): "the host didn't teleport when the joiner hit a part-switch trigger -
                // perhaps because the host was considered too close". Right: the 40-m rule skipped the move at
                // the part 2->3 switch (all other conditions held) - and close-but-behind-the-boundary is
                // exactly the case the switch must move. The distance gate is now 3 m (skip only when we are
                // already at the partner); the switch decides, not the distance.
                if ((g_adv_lag || g_cp_peer_part > cur0) && now - g_cp_moved_ms > 8000 && !g_coop_downed && g_coop_host_pawn_ok) {
                    bool ld = false;
                    for (int k = 0; k < 2; k++) if (coop_slot_loading(W0, k)) ld = true;
                    uint32_t ctrl = g_coop_last_ctrl, po = 0;
                    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
                    if (!ld && po >= 0x80000000 && po < 0x84000000) {
                        const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
                        float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
                        float dx = f[0] - pf[0], dy = f[1] - pf[1], dz = f[2] - pf[2];
                        // the FIRST move of a switch fires from 3 m (the #11 owner case); a REPEAT (8 s later,
                        // play #12: 332.2 / 647.8) needs the old 40 m - the joiner is almost always > 3 m away,
                        // so an unconditional repeat snapped the host twice per switching state.
                        // #28: the void rule overrides the same-part rule - NO ground under our feet (the part's
                        // geometry was recycled) while the partner stands somewhere = the void, teleport.
                        if (dx * dx + dy * dy + dz * dz >= (switch_moves ? 1600.0f : 9.0f) &&
                            (coop_in_void(po, g_cp_peer_part > cur0 ? g_cp_peer_part : cur0) ||
                             !coop_same_part(po, g_cp_peer_part > cur0 ? g_cp_peer_part : cur0, "switching state"))) {
                            logf("coop: level part: the partner is at part %d (ours %d%s) and we are far - teleported to the partner",
                                 g_cp_peer_part, cur0, g_adv_lag ? ", they advanced it first" : "");
                            coop_respawn_at(pf, g_coop_host_yaw, false);
                            g_cp_moved_ms = now;
                            switch_moves++;
                            strncpy(g_coop_info_msg, "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
                            g_coop_info_msg_until = now + 4000;
                        }
                    }
                }
                // DOUBLE DOOR (owner two-PC plays 20261129, mission 6, both PCs: "two doors spawn at the same spot ... a part
                // switch that triggered twice"): in both sessions the player AHEAD made the enter request itself 10 s after its
                // own advance (host 286.2 -> 296.3, 568 -> 578), before its own enter trigger at the doorway had run, and the
                // partner then followed by the same forced request - neither copy entered section 2 through the game's trigger,
                // and the door at that boundary stood twice. The player ahead now waits for the game's own trigger; the request
                // is made for it only after COOP_ENTER_WAIT_MS (45000: the Naszran Foundry deadlock, where neither copy's trigger
                // ever passed). The player BEHIND still follows as soon as the partner's section is ahead.
                static int enter_wait_ms = -1;
                if (enter_wait_ms < 0) { char e[16] = {0}; enter_wait_ms = GetEnvironmentVariableA("COOP_ENTER_WAIT_MS", e, sizeof e) ? atoi(e) : 10000; if (enter_wait_ms < 0) enter_wait_ms = 0; }   // owner's solo test: the double door is in the game itself (not this) -> the playtested 10 s again
                if ((g_cp_peer_sec > g_cp_sec || now - switch_ms > (uint64_t)enter_wait_ms) && now - g_cp_moved_ms > 500) {
                    // The ENTER request no longer needs the partner a SECTION ahead: Naszran Foundry part 3
                    // (20261115 #10) sat BOTH copies in the switching state for ~480 s - the game's own ENTER
                    // area trigger never passed on either copy, the sections stayed equal, the checkpoint /
                    // teleport bookkeeping froze and the finale's spawn waves never armed on either side.
                    // 10 s after the advance we make the request ourselves (the game's own trigger may still
                    // fire later; a made request is consumed by the driver either way).
                    uint32_t st0 = *(volatile uint32_t *)(uintptr_t)(W0 + 0x5AE0), fl0 = *(volatile uint32_t *)(uintptr_t)(W0 + 0x5AE8);
                    int nx = -1; bool loading0 = false;
                    for (int k = 0; k < 2; k++) {
                        uint32_t sl = W0 + 0x49D0 + k * 0x880;
                        if (coop_slot_loading(W0, k)) loading0 = true;
                        if (*(volatile int32_t *)(uintptr_t)(sl + 8) == cur0 + 1 && *(volatile uint32_t *)(uintptr_t)sl == 0x1C &&
                            *(volatile uint8_t *)(uintptr_t)(sl + 0x38) == 0) nx = k;
                    }
                    if (st0 == 0x1C && fl0 == 0 && !loading0 && nx >= 0) {
                        bool is_near0 = false; bool adjacent0 = false;
                        float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
                        uint32_t ctrl = g_coop_last_ctrl, po = 0;
                        if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
                        if (po >= 0x80000000 && po < 0x84000000 && g_coop_host_pawn_ok) {
                            const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
                            float dx = f[0] - pf[0], dy = f[1] - pf[1], dz = f[2] - pf[2];
                            float dd2 = dx * dx + dy * dy + dz * dz;
                            is_near0 = dd2 < 40.0f * 40.0f;
                            adjacent0 = dd2 < 9.0f;   // #16: the switch decides, not the distance - only an
                        }                              // already-ADJACENT player is not pulled (the void rule)
                        // two-PC play 20261118 (mission 8): the host was pulled twice per part - "SAME PART, no teleport" at 284.8, then this
                        // rule teleported it at 286.9 because it compared the ground with cur0 + 1 while the partner's world was
                        // on cur0 (the partner had only started that part's SECTION). The partner's real part when CLPA told us.
                        if (!adjacent0 && coop_same_part(po, g_cp_peer_part >= 0 ? g_cp_peer_part : cur0 + 1, "entering")) { adjacent0 = true; is_near0 = true; }   // standing in the next part already
                        bool moved0 = now - g_cp_moved_ms < 8000;
                        // two-PC play 20261117 (-25, owner: "the joiner kept getting teleported back to the host even though
                        // the joiner was the one triggering part switches and checkpoints"): this block also runs on the
                        // 10-s fallback with EQUAL sections, and moved the player who had gone FIRST back to the one behind
                        // (5 times: the joiner advanced at 806.5, pulled to the host at 816.5). Only a player whose partner
                        // is AHEAD (a section further, or the partner advanced first) is moved; the leader is never pulled
                        // back - it gets the ENTER request in place after 30 s if its own enter trigger has not fired.
                        bool partner_ahead0 = g_cp_peer_sec > g_cp_sec || g_adv_lag;
                        bool leader_wait0 = !partner_ahead0 && now - switch_ms > 30000;   // the playtested rule (restored after the door test)
                        if (!adjacent0 && !moved0 && partner_ahead0 && !g_coop_downed && g_coop_host_pawn_ok) {
                            logf("coop: level part: part %d here (our section %u), the partner is at section %u and we are far - teleported to the partner", cur0, g_cp_sec, g_cp_peer_sec);
                            coop_respawn_at(pf, g_coop_host_yaw, false);
                            g_cp_moved_ms = now;
                            strncpy(g_coop_info_msg, "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
                            g_coop_info_msg_until = now + 4000;
                            moved0 = true;
                        }
                        static uint64_t t_enter;
                        if ((is_near0 || moved0 || leader_wait0 || (g_coop_downed && partner_ahead0)) && now - t_enter > 5000) {   // downed: the world follows (see "DOWNED, THE WORLD STILL FOLLOWS")
                            t_enter = now;
                            extern volatile uint64_t g_cp_forced_enter_ms; g_cp_forced_enter_ms = now;
                            *(volatile uint32_t *)(uintptr_t)(W0 + 0x5AE8) = 2;
                            logf("coop: level part: part %d here, part %d loaded (slot %d) - entering it as the partner did (+0x5AE8 = 2)", cur0, cur0 + 1, nx);
                        }
                    }
                }
                return;
            }
        }
    }
    if (g_jcu_on) {   // HOT JOIN PART CATCH-UP (not switching)
        uint32_t Wj = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        if (Wj >= 0x80000000 && Wj < 0x84000000) coop_jcu_step(Wj, *(volatile int32_t *)(uintptr_t)(Wj + 0x5AF0), false, now);
        return;
    }
    // THE PART-SWITCH TELEPORT, outside the switching state too (two-PC play 20261115 #16: the joiner went
    // ahead and activated the part switch; the lagging copy was NOT in a switching state yet - its own world
    // part had not moved - so the teleport branch inside the block above never ran, and the host stayed at
    // the checkpoint while the joiner ran on; no further part event came, so nothing ever pulled it). The
    // partner reporting a LATER part (CLPA) IS the switch signal: more than 3 m from them -> teleport (once
    // per 8 s; the switch decides, not the distance - #11). The same block is the VOID watchdog: a player
    // deep below the partner is standing (or lying downed) in a dropped part's geometry - pulled out.
    if (g_cfg.coop_role && g_coop_host_pawn_ok) {
        uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        if (W >= 0x80000000 && W < 0x84000000) {
            int32_t cur2 = *(volatile int32_t *)(uintptr_t)(W + 0x5AF0);
            if (cur2 == g_cp_part) {   // the switching state is handled by the block above
                uint32_t ctrl = g_coop_last_ctrl, po = 0;
                if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
                if (po >= 0x80000000 && po < 0x84000000) {
                    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
                    float pf[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
                    float dx = f[0] - pf[0], dy = f[1] - pf[1], dz = f[2] - pf[2];
                    float d2 = dx * dx + dy * dy + dz * dz;
                    bool peer_ahead = g_cp_peer_part > cur2 && d2 >= 9.0f;            // the switch signal, near or far
                    bool deep_void = f[1] < pf[1] - 60.0f;                            // a dropped part's geometry: far below
                    static uint64_t dvoid_ms;                                         // the downed-in-void timer
                    if (g_coop_downed && f[1] < pf[1] - 25.0f) {
                        if (!dvoid_ms) dvoid_ms = now;
                        if (now - dvoid_ms > 8000) {   // unrevivable down there: what a checkpoint would do
                            logf("coop: level part: we are DOWNED deep below the partner (the void) - respawned at their feet");
                            coop_respawn_at(pf, g_coop_host_yaw, true);
                            g_cp_moved_ms = now; dvoid_ms = 0;
                            strncpy(g_coop_info_msg, "CHECKPOINT REACHED - BACK IN THE FIGHT", sizeof g_coop_info_msg - 1);
                            g_coop_info_msg_until = now + 4000;
                        }
                    } else dvoid_ms = 0;
                    bool ld = false;
                    for (int k = 0; k < 2; k++) if (coop_slot_loading(W, k)) ld = true;
                    // DOWNED, THE WORLD STILL FOLLOWS (owner 20261216: "being downed and following the other player, its seems
                    // some triggers stop working"): a downed player is never moved (spectating), but its world part / section
                    // stayed behind with its body - the partner's trigger requests carry the partner's section tag and are
                    // DROPPED while ours differs (coop.cpp "CLTQ"), the spawn ledger and the host's test at the joiner's feet
                    // index the old part's tables: from the partner's next section on, every trigger, spawn and scripted event
                    // over there was lost until the revive. A downed player's world now advances / enters with the partner's
                    // wherever its body lies (the part behind stays loaded one switch longer; a body left in a dropped part is
                    // the void rule above).
                    if (peer_ahead && !deep_void && !ld && g_cp_peer_part == cur2 + 1 && (g_coop_downed || coop_same_part(po, g_cp_peer_part, "not switched yet"))) {
                        // we already stand in the partner's part: our world switches as the game's advance trigger would
                        // (FUN_001B73B0: request 1 when current == target - 1) - the old part unloads behind us
                        static uint64_t t_adv;
                        if (*(volatile uint32_t *)(uintptr_t)(W + 0x5AE0) == 0x1C && *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) == 0 && now - t_adv > 3000) {
                            t_adv = now;
                            *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = 1;
                            logf("coop: level part: the partner is at part %d and we %s - our world advances here (+0x5AE8 = 1), no teleport", g_cp_peer_part,
                                 g_coop_downed ? "are DOWNED (the world follows the partner, the body stays)" : "stand in it");
                        }
                        peer_ahead = false;
                    }
                    if (!g_coop_downed && !ld && now - g_cp_moved_ms > 8000 && (peer_ahead || deep_void)) {
                        logf("coop: level part: the partner is at part %d (ours %d, we had not switched yet)%s - teleported to the partner",
                             g_cp_peer_part, cur2, deep_void ? " - we are deep below them (the void)" : "");
                        coop_respawn_at(pf, g_coop_host_yaw, false);
                        g_cp_moved_ms = now;
                        strncpy(g_coop_info_msg, "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
                        g_coop_info_msg_until = now + 4000;
                    }
                }
            }
        }
    }
    if (g_cp_peer_sec <= g_cp_sec) return;
    if (now - g_cp_moved_ms < 500) return;
    // playtest #7 (owner: "one time the host was in the void"): switching parts drops the oldest part - a player still
    // standing in it floats in the void. Two-PC play 20261115 #5: the partner went ahead into the next part, so ours
    // follows; a player more than 40 m from the partner is first moved next to them (once the part is streamed in
    // here) with "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", the switch half a second later. A downed player is not
    // moved (spectating; back at the next main objective as before).
    bool is_near = false; bool adjacent = false;
    float pfeet[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
    {
        uint32_t ctrl = g_coop_last_ctrl, po = 0;
        if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
        if (po >= 0x80000000 && po < 0x84000000 && g_coop_host_pawn_ok) {
            const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
            float dx = f[0] - pfeet[0], dy = f[1] - pfeet[1], dz = f[2] - pfeet[2];
            float dd2 = dx * dx + dy * dy + dz * dz;
            is_near = dd2 < 40.0f * 40.0f;
            adjacent = dd2 < 9.0f;   // #16: the switch decides, not the distance - only an already-ADJACENT
        }                            // player is not pulled (the void rule)
        uint32_t W1 = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        int32_t cur1 = (W1 >= 0x80000000 && W1 < 0x84000000) ? *(volatile int32_t *)(uintptr_t)(W1 + 0x5AF0) : -1;
        if (!adjacent && po >= 0x80000000 && po < 0x84000000 && cur1 >= 0 && coop_same_part(po, g_cp_peer_part >= 0 ? g_cp_peer_part : cur1 + 1, "section rule")) { adjacent = true; is_near = true; }
    }
    bool moved_recently = now - g_cp_moved_ms < 8000;
    static uint64_t t_req, t_log; static uint32_t req_for;
    if (req_for == g_cp_sec && now - t_req < 5000) return;   // a request is on its way (one per section, retried after 5 s)
    uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    if (W < 0x80000000 || W >= 0x84000000) return;
    int32_t cur = *(volatile int32_t *)(uintptr_t)(W + 0x5AF0);
    uint32_t state = *(volatile uint32_t *)(uintptr_t)(W + 0x5AE0), flag = *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8);
    // mission 3 (20261115 #6): both slots kept +0x38 = 1 for 90 s with part 2 loaded (0x1C) - the old "ready" (+0x38 == 0,
    // FUN_001C7620's condition for request 2) never came and the joiner was never moved. FUN_001B73B0 (the other area
    // trigger kind) advances with request 1 and no slot test (current == target - 1, not the last part). Ready = the
    // next part loaded in a slot and no slot loading (state 3); the request = 2 when its +0x38 is 0, else 1.
    int ready = -1; bool loading = false; uint32_t sd[2][3] = {};
    for (int k = 0; k < 2; k++) {
        uint32_t sl = W + 0x49D0 + k * 0x880;
        sd[k][0] = *(volatile uint32_t *)(uintptr_t)sl; sd[k][1] = *(volatile uint32_t *)(uintptr_t)(sl + 8);
        sd[k][2] = *(volatile uint8_t *)(uintptr_t)(sl + 0x38);
        if (sd[k][0] != 0x1C && (int32_t)sd[k][1] >= 0) loading = true;
        if ((int32_t)sd[k][1] == cur + 1 && sd[k][0] == 0x1C) ready = k;
    }
    uint32_t parts = 0;
    {
        uint32_t pd = 0; uint8_t cnt = 0;
        if (coop_safe_copy(&pd, W + 0x5AF4, 4) && pd >= 0x80000000 && pd < 0x84000000 && coop_safe_copy(&cnt, pd + 0x11, 1)) parts = cnt;
    }
    if (loading || (parts && cur >= (int32_t)parts)) ready = -1;
    uint32_t req = ready >= 0 && sd[ready][2] == 0 ? 2u : 1u;
    if (state == 0x1C && flag == 0 && ready >= 0 && !adjacent && !moved_recently && !g_coop_downed && g_coop_host_pawn_ok) {
        logf("coop: level part: the partner is at section %u, we at %u and far from them - teleported to the partner, switching to part %d (+0x5AE8 = %u)",
             g_cp_peer_sec, g_cp_sec, cur + 1, req);
        if (req == 2) g_cp_forced_enter_ms = GetTickCount64();   // for the "section N here" line: OUR request, not the game's trigger
        coop_respawn_at(pfeet, g_coop_host_yaw, false);
        g_cp_moved_ms = now;
        strncpy(g_coop_info_msg, "GETTING TOO FAR - TELEPORTED TO YOUR PARTNER", sizeof g_coop_info_msg - 1);
        g_coop_info_msg_until = now + 4000;
        *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = req;   // the switch in the same frame (the next part is loaded)
        t_req = now; req_for = g_cp_sec;
        return;
    }
    if (state == 0x1C && flag == 0 && ready >= 0 && (is_near || moved_recently || g_coop_downed)) {   // downed: the world follows (see "DOWNED, THE WORLD STILL FOLLOWS")
        *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = req;
        t_req = now; req_for = g_cp_sec;
        logf("coop: level part: the partner is at section %u, we at %u -> part %d loaded (slot %d) - switching to it here (+0x5AE8 = %u)%s",
             g_cp_peer_sec, g_cp_sec, cur + 1, ready, req, g_coop_downed && !is_near && !moved_recently ? " - we are DOWNED and far: the world follows, the body stays" : "");
        return;
    }
    if (now - t_log > 2000) {
        t_log = now;
        logf("coop: level part: the partner is at section %u, we at %u - waiting (state %x, request %u, part %d, slots %x/%d/%u %x/%d/%u)",
             g_cp_peer_sec, g_cp_sec, state, flag, cur, sd[0][0], (int32_t)sd[0][1], sd[0][2], sd[1][0], (int32_t)sd[1][1], sd[1][2]);
    }
}
// REAL CHECKPOINTS (playtest 20261114 #7): the game shows "CHECKPOINT REACHED" (string C9ABBCB2, coop_loc_lookup) - on
// both copies at once when a synced trigger set it off. The player who reached it = the one closer to that trigger
// (g_cp_tpos, activation / replay within 4 s); with no recent synced trigger the popup came from our own player. That
// copy sends CLCK {feet, yaw}; the other copy moves its player 0.8 m behind (more than COOP_CP_MOVE_DIST m away) or
// respawns him there when downed, and its part follows (coop_part_step: just moved).
// HIT MARKER (owner 20261115: "a hit marker option in the co-op lobby that enables a local hit marker: each time the
// player hits a target the marker appears; each kill shows a red one"). The host owns enemy health, so it sees every
// hit: its own player's (attacker = our player) and the joiner's (attacker = the clone, firing the joiner's rays). A hit
// shows at once; a kill = that enemy's health at 0 within 0.5 s of the hit. The host's own -> its marker; the joiner's ->
// "CLHM" {kill} to the joiner, which shows its own. Drawn by d3d/device.cpp (coop_hitmarker) when g_cfg.coop_hitmarker.
volatile unsigned long long g_coop_hm_ms;
volatile int g_coop_hm_kill;
g_hm_pend_t g_hm_pend[16];
void coop_hm_show(bool kill)
{
    if (!g_cfg.coop_hitmarker) return;
    uint64_t now = GetTickCount64();
    if (!kill && g_coop_hm_kill && now - g_coop_hm_ms < 450) return;   // a kill marker is not cut short by a hit
    g_coop_hm_kill = kill ? 1 : 0;
    g_coop_hm_ms = now;
}
void coop_hm_send(bool kill)
{
    if (g_coop_sock == INVALID_SOCKET) return;
    struct { uint32_t magic, kill; } m = {0x4D484C43, kill ? 1u : 0u};   // "CLHM"
    sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
uint32_t g_hm_dead[32]; uint32_t g_hm_dead_w;   // enemies whose kill marker already showed (this level)
void coop_hm_hit(uint32_t enemy, int who)
{
    // owner (20261115): "have the red hit marker only play once after the enemy dies" - shots into a body that is already
    // dead (health 0, or its kill already shown) show nothing and start no new kill check
    float hp0 = 1.0f;
    if (coop_safe_copy(&hp0, enemy + 0x2F0, 4) && hp0 <= 0.0f) return;
    for (int i = 0; i < 32; i++) if (g_hm_dead[i] == enemy) {
        if (hp0 > 0.0f && hp0 < 1e6f) { g_hm_dead[i] = 0; break; }   // alive again: the game reused the body for a new enemy
        return;
    }
    if (who == 1) coop_hm_show(false); else coop_hm_send(false);
    uint64_t now = GetTickCount64();
    int k = -1;
    for (int i = 0; i < 16; i++) if (g_hm_pend[i].enemy == enemy) k = i;
    if (k < 0) for (int i = 0; i < 16 && k < 0; i++) if (!g_hm_pend[i].enemy || now - g_hm_pend[i].ms > 500) k = i;
    if (k < 0) k = (int)(now % 16);
    g_hm_pend[k].enemy = enemy; g_hm_pend[k].who = who; g_hm_pend[k].ms = now;
}
void coop_hm_step()   // host, play tick: a hit enemy whose health reached 0 -> a kill marker for whoever hit it last
{
    {   // COOP_HM_TEST=1 (test): the marker on, a hit and a kill alternately every 2 s (screenshots)
        // COOP_HM_TEST=2: the HOST sends a CLHM hit / kill every 2 s instead (the joiner's network path)
        static int t = -1;
        if (t < 0) { char e[8] = {0}; t = GetEnvironmentVariableA("COOP_HM_TEST", e, sizeof e) ? atoi(e) : 0; if (t == 1) g_cfg.coop_hitmarker = true; }
        static uint64_t last; static int n;
        if (t && GetTickCount64() - last > 2000) {
            last = GetTickCount64();
            bool k = (n++ & 1) != 0;
            if (t == 1) coop_hm_show(k);
            else if (t == 2 && g_cfg.coop_role == 1) coop_hm_send(k);
        }
    }
    if (g_cfg.coop_role != 1) return;
    uint64_t now = GetTickCount64();
    for (int i = 0; i < 16; i++) {
        uint32_t e = g_hm_pend[i].enemy;
        if (!e) continue;
        float hp = 1.0f;
        if (!coop_safe_copy(&hp, e + 0x2F0, 4) || hp <= 0.0f) {
            static uint32_t kl;
            if (kl++ < 20) logf("coop: hit marker: enemy %08x killed by the %s", e, g_hm_pend[i].who == 1 ? "HOST" : "JOINER");
            if (g_hm_pend[i].who == 1) coop_hm_show(true); else coop_hm_send(true);
            g_hm_dead[g_hm_dead_w++ & 31] = e;   // its kill marker showed: once
            g_hm_pend[i].enemy = 0;
        } else if (now - g_hm_pend[i].ms > 500) g_hm_pend[i].enemy = 0;
    }
}
void coop_hm_recv(const uint8_t *raw, int len)   // joiner: the host saw our hit / kill
{
    if (g_cfg.coop_role != 2 || len < 8) return;
    uint32_t kill; memcpy(&kill, raw + 4, 4);
    coop_hm_show(kill != 0);
}
void coop_real_cp_step()
{
    static uint64_t done;
    if (!g_cfg.coop_role || !g_cp_popup_ms || g_cp_popup_ms == done) return;
    done = g_cp_popup_ms;
    uint32_t ctrl = g_coop_last_ctrl, po = 0;
    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
    if (po < 0x80000000 || po >= 0x84000000) return;
    const volatile float *f = (const volatile float *)(uintptr_t)(po + 0xA0);
    // realcp test: the position of "the last synced trigger" was a stale one (section 1's #37, 110 s old) on both copies
    // -> the host was taken as the reacher and the joiner (at the checkpoint) was moved 137 m back. The HOST knows who set
    // the trigger off: an activation inside its joiner block (the joiner's request, or its trigger test at the joiner's
    // feet) is the joiner's (g_cp_who 2), its own player's otherwise. The host decides; the joiner acts on its own only
    // when no synced trigger came (its own local trigger showed the popup).
    bool recent = g_cp_ms && g_cp_popup_ms >= g_cp_ms && g_cp_popup_ms - g_cp_ms < 4000;
    bool ours;
    if (g_cfg.coop_role == 1) {
        ours = !recent || g_cp_who != 2;
        logf("coop: checkpoint: REAL checkpoint (host decides) - %s", !recent ? "no synced trigger: our own player" : g_cp_who == 2 ? "set off from the JOINER's side" : "set off by our own player");
        if (!ours) {   // the joiner reached it: the host goes there
            if (g_coop_host_pawn_ok) {
                float feet[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
                coop_cp_note(feet, g_coop_host_yaw, "the JOINER reached a REAL checkpoint");
            }
            return;
        }
    } else {
        ours = !recent;
        logf("coop: checkpoint: REAL checkpoint (joiner) - %s", ours ? "no synced trigger: our own player reached it" : "a synced trigger: the host decides");
        if (!ours) return;
    }
    if (g_coop_sock == INVALID_SOCKET) return;
    struct { uint32_t magic; float feet[3]; float yaw; } m;
    m.magic = 0x4B434C43;   // "CLCK"
    m.feet[0] = f[0]; m.feet[1] = f[1]; m.feet[2] = f[2];
    m.yaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
    for (int r = 0; r < 5; r++) sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    logf("coop: checkpoint: our position sent to the partner (CLCK)");
}
void coop_real_cp_recv(const uint8_t *raw, int len)
{
    if (!g_cfg.coop_role || len < 20) return;
    static uint64_t last;
    uint64_t now = GetTickCount64();
    if (now - last < 3000) return;   // the 5 copies count once
    last = now;
    float feet[3]; memcpy(feet, raw + 4, 12);
    float yaw; memcpy(&yaw, raw + 16, 4);
    coop_cp_note(feet, yaw, "the partner reached a REAL checkpoint (CLCK)");
}
void coop_checkpoint_section()
{
    if (!g_cfg.coop_role) return;
    g_cp_sec++;
    // playtest 20261114 #4: a level part loads into the slot of the part before the last one (mission 1: part 3 at
    // part 1's memory, 81A52800) - every trigger / spawner indexed from that part is now part 3's data at the same
    // address (the joiner logged "spawner #4 spawned bf800000" = floats; nothing synced after the tunnel). Index both
    // tables again (300 ms later: the part is being built now); counts start at 0 for the new objects on both copies,
    // and the CLTG / CLSP / CLTQ packets carry the section number, so a copy only uses the partner's counts while both
    // are in the same part.
    coop_spawn_gap_snapshot();   // teleport window: keep the pre-drop +0x24 baseline (credited at the re-index)
    coop_supp_flush("section start");
    g_trig_T = 0; g_trig_n = 0; g_trig_host_n = 0; g_trig_req_n = 0; g_trig_req_in_n = 0; g_trig_gap_arm = true;
    g_sp_T = 0; g_sp_n = 0; g_sp_host_n = 0;
    g_part_ms = GetTickCount64();
    {
        uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
        if (W >= 0x80000000 && W < 0x84000000) g_cp_part = *(volatile int32_t *)(uintptr_t)(W + 0x5AF0);
        if (W >= 0x80000000 && W < 0x84000000)
            logf("coop: level part: section %u here - world part %d, request %u (%s)", g_cp_sec + 0, *(volatile int32_t *)(uintptr_t)(W + 0x5AF0), *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8),
                 g_cp_forced_enter_ms && GetTickCount64() - g_cp_forced_enter_ms < 3000 ? "OUR forced enter request" : "the game's own enter trigger");
    }
    if (coop_jcu_active()) g_jcu_sec_part = g_cp_part;   // ENTERED (coop_jcu_step): a section started in this part
    if (coop_jcu_active()) logf("coop: level part: section %u here - not told to the host (HOT JOIN PART CATCH-UP: we take its number once on its part)", g_cp_sec);
    else coop_cp_send(g_cp_peer_sec >= g_cp_sec ? "the partner is there already" : "first");   // the partner learns our section
}

uint32_t g_prep_load_seq = 0xFFFFFFFF;   // the level load the last prepare belonged to (a section: unchanged)
extern "C" void coop_level_prepare(uint32_t obj)
{
    g_coop_teardown = 0;   // a new level: the quit teardown is over
    if (!g_coop_clone) return;
    g_donor_tried = false;   // every load (and restart): the squad donor check runs again
    coop_exit_reset();
    g_donor_used = false;
    uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(obj + 0x30);
    uint32_t arrA = *(volatile uint32_t *)(uintptr_t)(obj + 0x18);
    if (arrA < 0x10000 || arrA >= 0x84000000 || cnt < 1 || cnt > 0x1000) {
        // playtest 20261114 #5 (joiner crash, a call to 0 in a trigger replay): mission 1's PART 4 has NO unit array
        // (level part obj p6 = 0) -> this returned before the section rules: no section number, no table re-index;
        // the trigger table still held part 3's objects and the joiner's replay of #14 called through a dead one.
        // A part without units is still a section.
        bool sec = g_prep_load_seq == g_load_seq && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000 &&
                   *(volatile uint32_t *)(uintptr_t)g_p10_gdst == 0x0028C1E8;
        if (sec) {
            coop_checkpoint_section();
            logf("coop: level prepare: a new SECTION without units (level part %u) - the section rules ran", *(volatile uint32_t *)(uintptr_t)(obj + 4));
        }
        return;
    }
    // play 20261112_180631 (joiner): a first level (level_06) was loaded, then Veblensk. This prepare
    // ran ONCE per process and the spawn counter kept counting -> in Veblensk no clone slot was added
    // and the chained factory fired at the wrong spawn: the clone was built at 801e39a0 from another
    // soldier's def (a crouched ally rig) and every natural pawn sat one address later than on the
    // host (pairing by address broken). Now EVERY level load prepares again: the spawn counter and
    // the clone state start fresh (a block we already swapped in is skipped).
    static uint32_t last_src, loads;
    if (arrA == last_src) {
        // play 20261114_005119: a mission RESTART reloads the same level - its unit array is still OUR block
        // (the clone slot already in it), so nothing was prepared again: the reload retired the old clone
        // body (life 4, link 0) and, with the spawn counter and the clone state untouched, no new clone was
        // built -> both players invisible to each other. A restart resets the clone state, the spawn counter
        // and the enemy ids, and the chained factory builds a fresh clone at this load's spawn #4.
        loads++;
        logf("coop: level prepare: RESTART of the same level (load #%u) - spawn counter %u -> 0, clone state reset (old clone %08x)",
             loads, (uint32_t)g_pawncap_n, g_p10_gdst);
        coop_clone_state_reset();
        g_pawncap_n = 0;
        coop_enid_reset();
        g_cp_sec = 0; g_cp_peer_sec = 0; g_cp_part = -1; g_cp_peer_part = -1; g_adv_lag = false; g_cp_gen++; g_part_by_joiner_ms = 0;   // checkpoint section numbers start again (g_cp_gen: coop_part_step's own state too)
        // rc1: the trigger / spawn sync tables stayed indexed (same table pointer 0x2D45D0) -> the joiner's
        // level-start triggers (the intro script) and its first spawns were held as requests to the host,
        // which was still in its intro: the intro message came 15 s late and spawn #3/#4 (the clone's chained
        // factory) never ran. Drop the tables: as on a first load the level start runs locally on both copies
        // and the tables are indexed again once play begins.
        g_trig_T = 0; g_trig_n = 0; g_sp_T = 0; g_sp_n = 0; g_gaps_n = 0;   // a reload: the old bodies are gone, no baseline
        g_trig_n_kept = 0; g_sp_n_kept = 0; g_trig_gap_n = 0; g_trig_gap_arm = false;   // no count survives a reload (see below)
        // two-PC play 20261117 (-19, owner: "the level stops syncing after a restart, many things don't spawn for the joiner
        // and host"): this branch returned without noting the load, so the NEXT section start (the same routine, 79 s
        // later, mid-play) failed the section test below (g_load_seq != g_prep_load_seq) and ran as a new LEVEL LOAD on both
        // copies: a second clone + self model (the old pair stayed - 4 of the 16 pool entries), the enemy ids and the sync
        // tables reset -> the pool stayed full ("pool guard ... held" for minutes) and nothing spawned. Note the load here.
        g_prep_load_seq = g_load_seq;
        return;
    }
    loads++;
    // TWO-PC PLAY 20261114 (mission 1; both copies crashed at 0x1A0086 after the 3rd "checkpoint"): mission 1 sets up
    // each new SECTION through this same routine (908 s, 1601 s - no level load in between). Each one reset the clone
    // state: a new clone + self model were built and the old pair stayed in the world with live brains (the crash: the
    // 908-s self model's brain 801353C0 ticking with a gone target, a null read at +0xC4). It also reset the enemy ids
    // while the two copies reach a section at different times (host 908 s, joiner 971 s) -> enemy desync. A prepare
    // with NO level load since the last one = a section: the clone, the self model, the spawn counter and the enemy
    // ids stay (only a real load / a restart resets them).
    bool section = loads > 1 && g_load_seq == g_prep_load_seq && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000 &&
                   *(volatile uint32_t *)(uintptr_t)g_p10_gdst == 0x0028C1E8 && *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) <= 1;
    // two-PC play 20261118 (mission 8, owner: "a lot went wrong while the joiner was downed"): the clone of a DOWNED
    // partner carries life state 1 - OUR marking ("enemies drop it, no damage"; the clone guard keeps the game from
    // ever killing it). The test required 0, so a section start while the joiner was down ran as a LEVEL LOAD
    // ("level load #7" at 915.3): a second clone pair, the enemy ids and the sync tables reset mid-level. 0 or 1 = alive.
    g_prep_load_seq = g_load_seq;
    if (section) {
        coop_checkpoint_section();
        logf("coop: level prepare: a new SECTION of the same level (prepare #%u, load #%u) - the clone %08x, the self model, the spawn counter (%u) and the enemy ids stay",
             loads, g_load_seq, g_p10_gdst, (uint32_t)g_pawncap_n);
    } else {
        // two-PC play 20261115: the 2nd mission of a session quit 6.6 s in with "no partner state for 20 s" - the time of
        // the partner's last packet was from the PREVIOUS mission (the lobby sends none). A new level waits for a new one.
        g_coop_host_ms = 0;
        if (loads > 1) {
            logf("coop: level prepare: level load #%u - spawn counter %u -> 0, clone state reset (old clone %08x, done %u)",
                 loads, (uint32_t)g_pawncap_n, g_p10_gdst, g_p10_done);
            coop_clone_state_reset();
        }
        coop_pawn_list_dump("level prepare, a new level");
        g_pawncap_n = 0;
        coop_enid_reset();          // enemy identity: spawn-point counters and ids start fresh in every level
        g_gaps_n = 0;               // a fresh level: a pending teleport-window baseline is meaningless
        g_cp_sec = 0; g_cp_peer_sec = 0; g_cp_part = -1; g_cp_peer_part = -1; g_adv_lag = false; g_cp_gen++; g_part_by_joiner_ms = 0;   // checkpoint section numbers start again (g_cp_gen: coop_part_step's own state too)
        // two-PC play 20261117 (owner: "we died, the host restarted, after both restarted the enemies no longer synced for
        // the joiner"): the restart came through THIS branch ("level load #3", not the RESTART one above) and the trigger /
        // spawn tables stayed indexed (the same table pointer 0x2D45D0 after the reload) with the first attempt's counts:
        // the joiner's one-shots read "host count 1, ours 1" before anyone touched them, the host refused its one-shot
        // requests as already fired (0 host-fired-for-joiner after the restart) -> the joiner's spawn triggers never ran.
        // The same-part keep (g_trig_n_kept / g_sp_n_kept) would carry them over a drop too. A real load drops it all.
        g_trig_T = 0; g_trig_n = 0; g_trig_n_kept = 0; g_sp_T = 0; g_sp_n = 0; g_sp_n_kept = 0;
        g_trig_gap_n = 0; g_trig_gap_arm = false;
    }

    uint32_t size = (cnt + 1) * 0x1D0;
    // The unit array is read as an aligned matrix table (movaps at slot+0xA0) by other
    // systems, so the block must be 16-byte aligned like the game's own arena blocks.
    uint32_t src = (uint32_t)_aligned_malloc(size, 16);
    if (!src) return;
    memcpy((void *)(uintptr_t)src, (const void *)(uintptr_t)arrA, cnt * 0x1D0);

    // The clone: a byte copy of unit 0 in its raw (pre-construct) state, appended as
    // the last slot. Position: unit0 + 2 m on both axes — the same world-grid cell.
    uint8_t *clone = (uint8_t *)(uintptr_t)(src + cnt * 0x1D0);
    memcpy(clone, (const void *)(uintptr_t)arrA, 0x1D0);
    float *pos = (float *)(uintptr_t)(clone + 0x20);
    pos[0] += 2.0f; pos[2] += 2.0f;
    memcpy(clone + 0xA0, clone + 0x20, 12);
    *(volatile uint32_t *)(uintptr_t)(clone + 0x54) = src;
    *(volatile uint32_t *)(uintptr_t)(clone + 0x9C) = 0;

    *(volatile uint32_t *)(uintptr_t)(obj + 0x18) = src;
    *(volatile uint32_t *)(uintptr_t)(obj + 0x30) = cnt + 1;
    last_src = src;
    g_unit_arr = src; g_unit_cnt = cnt + 1;

    logf("coop: level prepare: clone slot %u appended (unit0 %08x raw, cnt %u->%u, new array %08x)",
         cnt, arrA, cnt, cnt + 1, src);
    g_coop_clone_pos[0] = pos[0]; g_coop_clone_pos[1] = pos[1]; g_coop_clone_pos[2] = pos[2];
    g_coop_clone_on = 1;
}
// RANDOM ROLLS: THE HOST DECIDES (owner, two-PC play 20261210 on -188, mission 1: "i only destroyed one explosive prop and its the one
// near the fence that the explosion is supposed to destroy" - the fence fell on the host only). The game's chance roll FUN_001cd6c0
// (thiscall on the world, its generator at +0x5B18 / +0x5B1C) decides inside the prop blast slot FUN_001e5410 whether each part in
// reach breaks (part def +0x5C = percent) and whether the prop itself goes off, and inside FUN_001e3fa0 whether a part knocked loose
// explodes. Each copy's generator runs its own course (AI, effects use it too), so the joiner's replay of the host's blast rolled its
// own answers: the canister blew on both, the prop next to it (835f3800) went off on the host only (local run gas2: the same; the
// mission 0 flying pieces that blew on the host only were the FUN_001e3fa0 roll). Now the host records every roll made from those two
// sites while the game handles a damage call it sends (the thunks swap the call's return address for coop_thunk_rec_post to know when
// it ends; nested calls stack) and sends the answers with the hit (PropMsg rbits / rn); the joiner's replay of the hit is given the
// host's answers, in order. COOP_ROLL_SYNC=0 = off.
volatile uint32_t g_rng_on, g_rng_esp, g_rng_mode, g_rng_val, g_rng_resume;
volatile uint32_t g_rec_swap, g_rec_pending, g_rec_sp, g_rec_jmp, g_rec_post_addr, g_rec_ret[32], g_rec_msg[32];
static uint32_t g_rng_site[4];   // [lo, hi) of FUN_001e5410 and FUN_001e3fa0
static volatile uint32_t g_rng_force_on, g_rng_force_bits, g_rng_force_n, g_rng_force_pos, g_rng_force_short;
static uint32_t g_rng_stats[5];   // host rolls recorded, joiner rolls answered, joiner rolls short (its own roll), host rolls past 32, joiner replays with rolls left over
static uint32_t g_rng_wld;        // the logs' caps reset per world
static int g_rng_hl, g_rng_jl;
extern "C" void coop_rng_pre(void)
{
    g_rng_mode = 0;
    if (g_rng_on != 1 || !g_cfg.coop_role) return;
    uint32_t ret = *(volatile uint32_t *)(uintptr_t)g_rng_esp;
    if (!((ret >= g_rng_site[0] && ret < g_rng_site[1]) || (ret >= g_rng_site[2] && ret < g_rng_site[3]))) return;
    if (g_cfg.coop_role == 2) {
        if (!g_rng_force_on) return;
        if (g_rng_force_pos < g_rng_force_n && g_rng_force_pos < 32) { g_rng_val = (g_rng_force_bits >> g_rng_force_pos) & 1u; g_rng_force_pos++; g_rng_mode = 1; g_rng_stats[1]++; }
        else { g_rng_force_short++; g_rng_stats[2]++; }
        return;
    }
    if (g_rec_sp > 0 && g_rec_sp <= 32 && g_rec_msg[g_rec_sp - 1]) g_rng_mode = 2;
}
extern "C" void coop_rng_post(void)
{
    PropMsg *m = (PropMsg *)(uintptr_t)g_rec_msg[g_rec_sp - 1];
    uint32_t bit = (g_rng_val & 0xFFu) ? 1u : 0u;
    if (m->rn < 32) m->rbits |= bit << m->rn; else g_rng_stats[3]++;
    m->rn++;
    g_rng_stats[0]++;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (wld != g_rng_wld) { g_rng_wld = wld; g_rng_hl = g_rng_jl = 0; }
    if (g_rng_hl++ < 60) {
        float ch = 0; memcpy(&ch, (const void *)(uintptr_t)(g_rng_esp + 4), 4);
        uint32_t vt = 0; coop_safe_copy(&vt, m->prop, 4);
        logf("coop: rolls: HOST roll #%u for %s %08x vt+0x%X (chance %.2f, from %08x) -> %s - sent with the hit", m->rn, vt == 0x0028ED98 ? "prop" : "piece", m->prop, m->slot & 0xFFFF, ch,
             *(volatile uint32_t *)(uintptr_t)g_rng_esp, bit ? "YES" : "no");
    }
}
static void coop_rng_force_begin(const PropMsg &m)
{
    if (g_rng_on != 1) return;
    g_rng_force_bits = m.rbits; g_rng_force_n = m.rn; g_rng_force_pos = 0; g_rng_force_short = 0; g_rng_force_on = 1;
}
static void coop_rng_force_end(const PropMsg &m, uint32_t ours, bool piece)
{
    if (g_rng_on != 1) return;
    g_rng_force_on = 0;
    if (!m.rn && !g_rng_force_short) return;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (wld != g_rng_wld) { g_rng_wld = wld; g_rng_hl = g_rng_jl = 0; }
    bool off = g_rng_force_pos != (m.rn < 32 ? m.rn : 32) || g_rng_force_short;
    if (off) g_rng_stats[4]++;
    if (g_rng_jl++ < 60 || (off && g_rng_jl < 120))
        logf("coop: rolls: JOINER replay on %s %08x (host %08x) vt+0x%X - %u of the host's %u roll(s) given (bits %08x)%s", piece ? "piece" : "prop", ours, m.prop, m.slot & 0xFFFF,
             g_rng_force_pos, m.rn, m.rbits, g_rng_force_short ? " - MORE rolls here than the host's: those were our own" : (off ? " - FEWER rolls here than the host's" : ""));
}
__declspec(naked) void coop_thunk_rng_orig()   // the original FUN_001cd6c0 (its 7 entry bytes re-executed)
{
    __asm {
        _emit 0x51
        _emit 0xF3
        _emit 0x0F
        _emit 0x10
        _emit 0x44
        _emit 0x24
        _emit 0x08
        jmp dword ptr [g_rng_resume]
    }
}
__declspec(naked) void coop_thunk_rng()        // FUN_001cd6c0 entry (thiscall, 1 float arg, RET 4; the answer in AL)
{
    __asm {
        pushad
        lea eax, [esp + 0x20]
        mov dword ptr [g_rng_esp], eax
        call coop_rng_pre
        popad
        cmp dword ptr [g_rng_mode], 1
        je rng_forced
        cmp dword ptr [g_rng_mode], 2
        je rng_record
        _emit 0x51
        _emit 0xF3
        _emit 0x0F
        _emit 0x10
        _emit 0x44
        _emit 0x24
        _emit 0x08
        jmp dword ptr [g_rng_resume]
    rng_forced:
        mov eax, dword ptr [g_rng_val]
        ret 4
    rng_record:
        push dword ptr [esp + 4]
        call coop_thunk_rng_orig
        mov dword ptr [g_rng_val], eax
        pushad
        call coop_rng_post
        popad
        ret 4
    }
}
__declspec(naked) void coop_thunk_rec_post()   // a recorded damage call returns here: pop its entry, back to the game's caller
{
    __asm {
        push eax
        mov eax, dword ptr [g_rec_sp]
        dec eax
        mov dword ptr [g_rec_sp], eax
        mov eax, dword ptr g_rec_ret[eax * 4]
        mov dword ptr [g_rec_jmp], eax
        pop eax
        jmp dword ptr [g_rec_jmp]
    }
}
__declspec(naked) void coop_rec_swap()         // called by the damage thunks right before the original runs: [esp + 4] = the game's return
{
    __asm {
        cmp dword ptr [g_rec_swap], 0
        je rs_done
        mov dword ptr [g_rec_swap], 0
        push eax
        push edx
        mov edx, dword ptr [g_rec_sp]
        cmp edx, 32
        jae rs_full
        mov eax, dword ptr [esp + 12]
        mov dword ptr g_rec_ret[edx * 4], eax
        mov eax, dword ptr [g_rec_pending]
        mov dword ptr g_rec_msg[edx * 4], eax
        inc edx
        mov dword ptr [g_rec_sp], edx
        mov eax, dword ptr [g_rec_post_addr]
        mov dword ptr [esp + 12], eax
    rs_full:
        pop edx
        pop eax
    rs_done:
        ret
    }
}
// BLAST LOG (diagnostic, 20261210 mission 1 fence): COOP_BLAST_LOG=1 logs every object that takes an explosion's DELAYED blast damage -
// FUN_001ce790 (thiscall-less: ESI = the object's pending blast record {pos, args +0x10..+0x1C, delay +0x20, armed +0x21}, arg 1 = the
// object; called from the object ticks FUN_001de040 / FUN_001f08d0), which calls the object's vt+0x2C when the delay runs out.
volatile uint32_t g_bl_esi, g_bl_obj, g_bl_resume;
extern "C" void coop_blast_log(void)
{
    uint8_t armed = 0, delay = 0; coop_safe_copy(&armed, g_bl_esi + 0x21, 1); coop_safe_copy(&delay, g_bl_esi + 0x20, 1);
    if (!armed || delay > 1) return;
    static int n; if (n++ > 400) return;
    uint32_t vt = 0, args[4] = {0, 0, 0, 0}; float p[3] = {0, 0, 0};
    coop_safe_copy(&vt, g_bl_obj, 4); coop_safe_copy(p, g_bl_obj + 0xA0, 12); coop_safe_copy(args, g_bl_esi + 0x10, 16);
    float dmg = 0; memcpy(&dmg, &args[1], 4);
    logf("coop: blast log: object %08x vt %08x at %.1f %.1f %.1f takes the delayed blast (vt+0x2C %08x, args %08x %08x(%.2f) %08x %08x)", g_bl_obj, vt, p[0], p[1], p[2],
         vt ? *(volatile uint32_t *)(uintptr_t)(vt + 0x2C) : 0, args[0], args[1], dmg, args[2], args[3]);
}
__declspec(naked) void coop_thunk_blast_log()   // FUN_001ce790 entry: 55 8B EC 83 E4 F0 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_bl_esi], esi
        mov eax, dword ptr [esp + 0x24]
        mov dword ptr [g_bl_obj], eax
        call coop_blast_log
        popad
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_bl_resume]
    }
}
static void install_blast_log(void)
{
    char e[8] = {0};
    if (!(GetEnvironmentVariableA("COOP_BLAST_LOG", e, sizeof e) && e[0] == '1')) return;
    uint32_t a = xbe_va(0x001CE790); auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, kExpect, 6) != 0) { logf("coop: blast log: FUN_001ce790 bytes mismatch - not installed"); return; }
    g_bl_resume = a + 6;
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_blast_log - (a + 5)); memcpy(c + 1, &rel, 4); c[5] = 0x90;
    logf("coop: blast log installed at FUN_001ce790 (COOP_BLAST_LOG=1, diagnostic)");
}
static void install_roll_sync(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_ROLL_SYNC", e, sizeof e) && e[0] == '0') { logf("coop: roll sync: OFF (COOP_ROLL_SYNC=0) - each copy rolls its own breaks"); return; }
    static const uint8_t k[7] = {0x51, 0xF3, 0x0F, 0x10, 0x44, 0x24, 0x08};
    uint32_t a = xbe_va(0x001CD6C0); auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, k, 7) != 0) { logf("coop: roll sync: FUN_001cd6c0 bytes mismatch - not installed"); return; }
    g_rng_site[0] = xbe_va(0x001E5410); g_rng_site[1] = xbe_va(0x001E5710); g_rng_site[2] = xbe_va(0x001E3FA0); g_rng_site[3] = xbe_va(0x001E404A);
    g_rec_post_addr = (uint32_t)(uintptr_t)coop_thunk_rec_post;
    g_rng_resume = a + 7;
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_rng - (a + 5)); memcpy(c + 1, &rel, 4);
    c[5] = c[6] = 0x90;
    g_rng_on = 1;
    logf("coop: roll sync installed at FUN_001cd6c0 (the chance rolls of prop blasts / loose parts: the host decides, sent with its hits)");
}
// PROP TRACE (diagnostic, 20261210 mission 1 fence): COOP_PROP_TRACE=<prop address hex> dumps that prop's state - flags +0x124 /
// +0x13A / +0x13C / +0xB4 and each part's record (+0x1A0: health, def index, +8), slot (+0x1A4), flags (+0x1A8, 6 B) and +0x1AC (2 B) -
// at every damage call on it (host: before the call; joiner: before / after its replay) and every 250 ms for 3 s after.
static uint32_t g_ptr_prop; static uint64_t g_ptr_until, g_ptr_next; static int g_ptr_n;
static void coop_prop_trace(uint32_t prop, const char *why)
{
    static int init; if (!init) { init = 1; char e[16] = {0}; if (GetEnvironmentVariableA("COOP_PROP_TRACE", e, sizeof e)) g_ptr_prop = strtoul(e, 0, 16); }
    if (!g_ptr_prop || prop != g_ptr_prop || g_ptr_n > 400) return;
    g_ptr_n++;
    uint64_t now = GetTickCount64(); g_ptr_until = now + 3000;
    uint32_t f124 = 0, fb4 = 0, recs = 0, slots = 0, fl = 0, ac = 0; uint8_t f13a = 0, f13c = 0, cnt = 0;
    coop_safe_copy(&f124, prop + 0x124, 4); coop_safe_copy(&f13a, prop + 0x13A, 1); coop_safe_copy(&f13c, prop + 0x13C, 1); coop_safe_copy(&fb4, prop + 0xB4, 4);
    coop_safe_copy(&cnt, prop + 0x1F5, 1); coop_safe_copy(&recs, prop + 0x1A0, 4); coop_safe_copy(&slots, prop + 0x1A4, 4); coop_safe_copy(&fl, prop + 0x1A8, 4); coop_safe_copy(&ac, prop + 0x1AC, 4);
    char buf[1400]; int o = snprintf(buf, sizeof buf, "coop: prop trace %08x %s: +124 %u +13A %u +13C %u +B4 %08x parts %u |", prop, why, f124, f13a, f13c, fb4, cnt);
    for (int i = 0; i < cnt && i < 10 && o < (int)sizeof buf - 120; i++) {
        float hp = 0; int32_t di = 0, r8 = 0, sl = 0; uint8_t f6[6] = {0}, a2[2] = {0};
        coop_safe_copy(&hp, recs + i * 12, 4); coop_safe_copy(&di, recs + i * 12 + 4, 4); coop_safe_copy(&r8, recs + i * 12 + 8, 4);
        coop_safe_copy(&sl, slots + i * 4, 4); coop_safe_copy(f6, fl + i * 6, 6); coop_safe_copy(a2, ac + i * 2, 2);
        o += snprintf(buf + o, sizeof buf - o, " #%d hp %.2f def %d r8 %08x slot %d fl %02x%02x%02x%02x%02x%02x ac %02x%02x |", i, hp, di, (uint32_t)r8, sl, f6[0], f6[1], f6[2], f6[3], f6[4], f6[5], a2[0], a2[1]);
    }
    logf("%s", buf);
}
static void coop_prop_trace_args(uint32_t prop, const char *who, const uint32_t a[7])   // the blast slot's inputs as FUN_001e5410 reads them
{
    if (!g_ptr_prop || prop != g_ptr_prop) return;
    float bp[4] = {0, 0, 0, 0}, pp[3] = {0, 0, 0}, reach = 0, dmg = 0; uint32_t def = 0, tbl = 0, recs = 0; int32_t di = -1; uint8_t ch = 0;
    coop_safe_copy(bp, a[3], 16); coop_safe_copy(pp, prop + 0xA0, 12); coop_safe_copy(&reach, prop + 0xF4, 4); memcpy(&dmg, &a[2], 4);
    coop_safe_copy(&recs, prop + 0x1A0, 4); coop_safe_copy(&di, recs + 4, 4); coop_safe_copy(&def, prop + 0x118, 4); coop_safe_copy(&tbl, def + 0x48, 4);
    if (di >= 0) coop_safe_copy(&ch, tbl + di * 0xD0 + 0x5C, 1);
    float dx = bp[0] - pp[0], dy = bp[1] - pp[1], dz = bp[2] - pp[2];
    logf("coop: prop trace %08x %s args %08x %08x %08x(%.2f) %08x %08x %08x %08x | blast at %.2f %.2f %.2f, part at %.2f %.2f %.2f: %.2f m, reach %.2f m | part def %d chance %u",
         prop, who, a[0], a[1], a[2], dmg, a[3], a[4], a[5], a[6], bp[0], bp[1], bp[2], pp[0], pp[1], pp[2], sqrtf(dx * dx + dy * dy + dz * dz), reach, di, ch);
}
static void coop_prop_trace_tick(void)
{
    if (!g_ptr_prop || !g_ptr_until) return;
    uint64_t now = GetTickCount64();
    if (now > g_ptr_until) { g_ptr_until = 0; return; }
    if (now < g_ptr_next) return;
    g_ptr_next = now + 250;
    uint64_t keep = g_ptr_until; coop_prop_trace(g_ptr_prop, "(after)"); g_ptr_until = keep;
}
// FLOATS PROBED AS POINTERS (owner's log 20261213 on -219: 20 first-chance access violations at 52.9 - 54.0 s, every one a read
// of 41d00000 inside coop_safe_copy, called from coop_pk_check's argument sort; coop_prop_check sorts its arguments the same
// way). The sorts took any value from 0x00100000 to 0x80000000 as a possible pointer, and nearly every positive float lies there
// (26.0 = 0x41d00000): a damage amount or a radius was read through twice (the object test, then the vector test), each read
// faulted and was caught - an exception dispatch per argument (dearer under Wine, the Linux host) and, for the first 20 of a run,
// a stack dump in the log (the 38 ms hitch at 54.08 s). A low value is now read only when it lies in committed, readable memory
// (VirtualQuery; the last readable regions are kept). What is sent does not change: a value that faulted was already sent raw.
// The reads stay guarded (a kept region may have been freed since).
static bool coop_arg_readable(uint32_t v, uint32_t n)
{
    static uint32_t lo[4], hi[4]; static int w;
    for (int i = 0; i < 4; i++) if (hi[i] && v >= lo[i] && v + n <= hi[i]) return true;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((const void *)(uintptr_t)v, &mi, sizeof mi) || mi.State != MEM_COMMIT) return false;
    DWORD p = mi.Protect & 0xFF;
    if ((mi.Protect & PAGE_GUARD) || p == PAGE_NOACCESS || p == PAGE_EXECUTE) return false;
    uint32_t b = (uint32_t)(uintptr_t)mi.BaseAddress, e = b + (uint32_t)mi.RegionSize;
    lo[w] = b; hi[w] = e; w = (w + 1) & 3;
    return v + n <= e || coop_arg_readable(e, v + n - e);   // runs on into the next region: that one must be readable too
}
extern "C" void coop_prop_check(void)
{
    g_pr_skip = 0; g_rec_swap = 0;
    if (g_pr_on != 1 || !g_cfg.coop_role || g_pr_replay) return;
    uint32_t prop = g_pr_ecx, vt = 0;
    if (!coop_safe_copy(&vt, prop, 4) || vt != 0x0028ED98) return;
    static const uint32_t slots[3] = {0x20, 0x24, 0x2C}; static const int nargs[3] = {7, 4, 7};
    int w = (int)g_pr_which;
    { char t[48]; snprintf(t, sizeof t, "%s vt+0x%X (before)", g_cfg.coop_role == 2 ? "JOINER local" : "HOST", w >= 0 && w < 3 ? slots[w] : 0); coop_prop_trace(prop, t);
      if (w == 2) { const volatile uint32_t *ta = (const volatile uint32_t *)(uintptr_t)g_pr_esp; uint32_t aa[7]; for (int i = 0; i < 7; i++) aa[i] = ta[1 + i]; coop_prop_trace_args(prop, g_cfg.coop_role == 2 ? "JOINER local blast" : "HOST blast", aa); } }
    if (g_cfg.coop_role == 2) {
        g_pr_skip = 1; g_pr_stats[1]++;
        static int dl;
        if (dl++ < 20) logf("coop: prop sync: JOINER local damage (vt+0x%X) on prop %08x dropped - the host's arrives", slots[w], prop);
        return;
    }
    {   // pr5: the JOINER's shots arrive here as the CLONE's pellets (an AI-kind pawn) and props did not break
        // from them (40 hits, no break) - the game treats an AI attacker's damage on props differently. The
        // clone's hit counts as a PLAYER's: the host player is put in as the attacker (the clone's kind stays 1).
        volatile uint32_t *wa = (volatile uint32_t *)(uintptr_t)g_pr_esp;
        uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
        coop_safe_copy(&me, R + 0x22980, 4);
        for (int i = 0; i < nargs[w] && me && g_p10_gdst; i++) if (wa[1 + i] == g_p10_gdst) {
            wa[1 + i] = me;
            static int cl;
            if (cl++ < 10) logf("coop: prop sync: the clone's hit on prop %08x counts as a player's (attacker -> %08x)", prop, me);
        }
    }
    // THE IMPACT GATE (owner 20261208, "fix the prop flood"; pf1): a pushed table came to rest against a chair, and the
    // physics reported an impact between the two every frame (vt+0x24, strength 0.006 - 0.17) - ~350 host hits a second,
    // 8,600 in 30 s, the out queue overflowing. Each copy's physics runs these contacts itself; only real knocks matter
    // to the partner. An impact on a prop is sent at most once per 250 ms, unless it is clearly harder than the last one
    // sent (> 2x and > 0.5); the host's own impact still runs. COOP_IMPACT_GATE=0 = off.
    if (w == 1) {
        static int gate = -1;
        if (gate < 0) { char e[8] = {0}; gate = !(GetEnvironmentVariableA("COOP_IMPACT_GATE", e, sizeof e) && e[0] == '0'); }
        if (gate) {
            const volatile uint32_t *ga = (const volatile uint32_t *)(uintptr_t)g_pr_esp;
            float mag = 0.0f; uint32_t mb = ga[3]; memcpy(&mag, &mb, 4);
            if (!(mag == mag) || mag < 0.0f) mag = 0.0f;
            static struct { uint32_t prop; uint64_t ms; float mag; } recent[32]; static int rw_;
            static uint32_t gated, passed; static uint64_t glog;
            uint64_t nw = GetTickCount64();
            int k = -1;
            for (int i = 0; i < 32; i++) if (recent[i].prop == prop) { k = i; break; }
            if (k >= 0 && nw - recent[k].ms < 250 && !(mag > 2.0f * recent[k].mag && mag > 0.5f)) {
                gated++;
                if (nw - glog >= 10000) { glog = nw; logf("coop: prop sync: impact gate - %u resting / repeated impacts not sent, %u sent (last 10 s or more)", gated, passed); gated = passed = 0; }
                return;
            }
            if (k < 0) { k = rw_; rw_ = (rw_ + 1) & 31; recent[k].prop = prop; }
            recent[k].ms = nw; recent[k].mag = mag;
            passed++;
        }
    }
    if (g_pr_out_n >= 16) { g_pr_stats[3]++; return; }
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_pr_esp;   // [0] ret, [1..] args
    PropMsg &m = g_pr_out[g_pr_out_n++];
    memset(&m, 0, sizeof m);
    m.prop = prop; m.slot = slots[w]; m.nargs = (uint32_t)nargs[w];
    coop_safe_copy(m.pos, prop + 0xA0, 12);
    for (int i = 0; i < nargs[w]; i++) {
        uint32_t v = a[1 + i], ovt = 0; m.raw[i] = v;
        bool heap = v >= 0x80000000 && v < 0x84000000, lowp = v >= 0x00100000 && v < 0x80000000;
        if (lowp && !coop_arg_readable(v, 16)) {   // not memory (a float, a count): raw, without a faulting read (see coop_arg_readable)
            static int nl; float f; memcpy(&f, &v, 4);
            if (nl++ < 5) logf("coop: prop sync: argument %d of vt+0x%X = %08x (%.3g as a float) is not readable memory - sent raw, not read through", i + 1, slots[w], v, f);
            continue;
        }
        if (heap && coop_safe_copy(&ovt, v, 4) && (ovt == 0x0028C1E8 || ovt == 0x0028CFE0)) {                        // a pawn / player
            uint32_t k = 1; coop_safe_copy(&k, v + 0xC4, 4);
            m.kinds |= (k == 2 ? 3u : 2u) << (2 * i);
        }
        else if (heap && ovt == 0x0028ED98) {}                                                                        // a prop: raw
        else if ((heap || lowp) && coop_safe_copy(m.vec[i], v, 16)) m.kinds |= 1u << (2 * i);                          // a vector: copy
    }
    // slot 0x24 = the debris / physics IMPACT (FUN_001e3f30 piece, FUN_001e4dd0 prop): its 4th argument is the object that hit,
    // and both read only that object's state (+0x124: 2 / 3 = the piece breaks loose). Joiner crash 20261201 (two-PC play on -142,
    // a rocket into level_04's destructibles, AV 0x1e3f3f): the impactor was a host debris piece sent RAW (0x1243e3f0, a host
    // address - pool pieces sit elsewhere on each copy). The host now sends that state value instead (raw = 'SOBJ').
    if ((m.slot & 0xFFFF) == 0x24 && m.nargs >= 4) {
        uint32_t st = 0; coop_safe_copy(&st, a[4] + 0x124, 4);
        m.kinds &= ~(3u << 6); m.raw[3] = 0x4A424F53u; memcpy(&m.vec[3][0], &st, 4);
    }
    g_pr_stats[0]++;
    if (g_rng_on == 1) { g_rec_pending = (uint32_t)(uintptr_t)&m; g_rec_swap = 1; }   // roll sync: this call's chance rolls ride with it
    static int sl;
    if (sl++ < 40) logf("coop: prop sync: HOST damage vt+0x%X on prop %08x (kinds %04x) -> joiner", m.slot, prop, m.kinds);
    {   // PROP FLOOD STATS (20261208, diagnostic): the busiest (prop, slot) of the last 5 s when the host sent > 100 hits
        struct Top { uint32_t prop, slot, n, kinds, raw[7]; float v0[4]; };
        static Top top[8]; static int tn; static uint64_t t0; static uint32_t tot;
        uint64_t nw = GetTickCount64();
        if (!t0) t0 = nw;
        tot++;
        int k = 0;
        for (; k < tn; k++) if (top[k].prop == prop && top[k].slot == m.slot) break;
        if (k == tn && tn < 8) { top[tn] = Top{}; top[tn].prop = prop; top[tn].slot = m.slot; tn++; }
        if (k < tn) { top[k].n++; top[k].kinds = m.kinds; memcpy(top[k].raw, m.raw, sizeof m.raw); memcpy(top[k].v0, m.vec[0], 16); }
        if (nw - t0 >= 5000) {
            static int fl;
            if (tot > 100 && fl++ < 40) {
                uint32_t R2 = *(volatile uint32_t *)(uintptr_t)0x002D1988, me2 = 0; coop_safe_copy(&me2, R2 + 0x22980, 4);
                logf("coop: prop flood: %u host prop hits in 5 s (our player %08x, clone %08x)", tot, me2, g_p10_gdst);
                for (int i = 0; i < tn; i++)
                    logf("coop: prop flood:   prop %08x vt+0x%X x%u kinds %04x args %08x %08x %08x %08x %08x %08x %08x v0 %.2f %.2f %.2f %.2f", top[i].prop, top[i].slot, top[i].n, top[i].kinds,
                         top[i].raw[0], top[i].raw[1], top[i].raw[2], top[i].raw[3], top[i].raw[4], top[i].raw[5], top[i].raw[6], top[i].v0[0], top[i].v0[1], top[i].v0[2], top[i].v0[3]);
            }
            t0 = nw; tot = 0; tn = 0;
        }
    }
}
__declspec(naked) void coop_thunk_prop_bullet()   // FUN_001e5710 entry: 55 8B EC 83 E4 F0 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_pr_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pr_esp], eax
        mov dword ptr [g_pr_which], 0
        call coop_prop_check
        popad
        cmp dword ptr [g_pr_skip], 0
        jne skipb
        call coop_rec_swap
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_pr_resume]
    skipb:
        ret 0x1C
    }
}
__declspec(naked) void coop_thunk_prop_blast()    // FUN_001e5410 entry: 55 8B EC 83 E4 F0 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_pr_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pr_esp], eax
        mov dword ptr [g_pr_which], 2
        call coop_prop_check
        popad
        cmp dword ptr [g_pr_skip], 0
        jne skipx
        call coop_rec_swap
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_pr_resume + 8]
    skipx:
        ret 0x1C
    }
}
__declspec(naked) void coop_thunk_prop_debris()   // FUN_001e4dd0 entry: 8B 44 24 10 8B 80 24 01 00 00 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_pr_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_pr_esp], eax
        mov dword ptr [g_pr_which], 1
        call coop_prop_check
        popad
        cmp dword ptr [g_pr_skip], 0
        jne skipd
        call coop_rec_swap
        mov eax, dword ptr [esp + 0x10]
        mov eax, dword ptr [eax + 0x124]
        jmp dword ptr [g_pr_resume + 4]
    skipd:
        ret 0x10
    }
}
volatile uint32_t g_prr_fn, g_prr_ecx, g_prr_a[7], g_prr_esp;
__declspec(naked) void coop_thunk_prop_replay()   // thiscall, 7 pushes (the callee pops its own; ESP restored)
{
    __asm {
        pushad
        mov dword ptr [g_prr_esp], esp
        push dword ptr [g_prr_a + 24]
        push dword ptr [g_prr_a + 20]
        push dword ptr [g_prr_a + 16]
        push dword ptr [g_prr_a + 12]
        push dword ptr [g_prr_a + 8]
        push dword ptr [g_prr_a + 4]
        push dword ptr [g_prr_a]
        mov ecx, dword ptr [g_prr_ecx]
        call dword ptr [g_prr_fn]
        mov esp, dword ptr [g_prr_esp]
        popad
        ret
    }
}
// SIDE-OBJECTIVE DESTRUCTIBLES (owner day 14: "sync the side objectives destructibles"). play 20261114_090247:
// side objective 10 (flags 02) advanced through node 81a9b390 when its targets blew up - one of them
// (245.4 s, -79.2 0.9 22.5) only on the host: the joiner never saw it break. The targets are DEBRIS-PIECE
// class objects (vt 0028ECA8, kind 3; static level destructibles in native heap memory, not in the world
// list and NOT at the same address on both copies). Their bullet slot vt+0x20 = FUN_001e8f20 reads the
// piece type's flag word (def +0x58): with flag 8 only the attacker kinds the flags allow do damage - the
// objective targets take a PLAYER's (kind 2) only, and +0x124 = 3 records the player's credit. The other
// player's shots arrive on each copy as the CLONE's pellets (kind 1) -> no damage there. FIX (both copies,
// local, like the clone's rays themselves): a piece hit whose attacker is the clone counts as OUR player.
// Entry 51 56 8B F1 8B 86 A4 01 00 00 (push ecx; push esi; mov esi,ecx; mov eax,[esi+0x1a4]) re-executed;
// the attacker is arg 6 = [esp+0x18] at entry. Env COOP_PIECE_SYNC=0 = off.
// PIECES: THE HOST DECIDES (owner 20261130: "only the host decide what is destroyed by both players action"). Props
// (vt 0028ED98) already were (prop sync below). The level's DEBRIS PIECES (vt 0028ECA8: windows, panels, the side-objective
// targets - native heap, not in the world list, NOT at the same address on both copies) were decided on each copy from its
// own hits. Their three damage slots: +0x20 bullet FUN_001e8f20 (7 args, RET 0x1C), +0x24 debris FUN_001e3f30 (4 args, RET
// 0x10), +0x2C blast FUN_001e8d80 (7 args, RET 0x1C). The HOST records every call (pawn args as kinds, vectors copied, the
// piece's position +0xA0) and sends them ("CLPK"); the JOINER drops its own calls - and remembers each piece it saw there
// (its address on this copy, by position): the host's hit goes to the nearest remembered piece within 0.4 m (waiting up to
// 1.5 s for it - the joiner's own replay of the host's ray / blast usually touches it first). COOP_PIECE_HOST=0 = off.
volatile uint32_t g_ph_on = 0, g_ph_skip, g_ph_ecx, g_ph_esp, g_ph_which, g_ph_replay, g_ph_resume[3];
static PropMsg g_ph_out[64]; static int g_ph_out_n; static uint64_t g_ph_out_ms[64]; static uint32_t g_ph_out_rep[64];
static PropMsg g_ph_in[128]; static uint64_t g_ph_in_ms[128]; static int g_ph_in_n;
volatile int g_ph_in_n_pub;   // the hitch log reads the queue length
static uint32_t g_ph_stats[5];   // sent, dropped (joiner), replayed, not found, host overflow
static uint32_t g_ph_by_idx, g_ph_by_idx_far;   // joiner: host pieces found by their index (of them: lying over 0.4 m from the host's position)
struct PieceSeen { uint32_t addr; float pos[3]; uint64_t ms; };
static PieceSeen g_ph_seen[512]; static int g_ph_seen_n, g_ph_seen_w;
static uint32_t g_ph_seen_wld;
// THE SYNC FLUSH AT A RESTART (two-PC play 20261207: the joiner crashed at 0x7c409 - the physics broadphase met an object with
// no shape - 37 s after a pause-menu RESTART, when mission 1's scripted blast broke the start barrel; owner: "maybe the
// prop-sync lines don't get flushed after a restart"). A restart of the same level keeps the world object, so nothing here
// was reset: the queued prop / piece hits of the old run (the host's out queues, the joiner's in queues - piece hits wait
// up to 1.5 s for their piece), the joiner's host->ours piece map (cleared only when the world object changes), its miss
// list and its "dropped here" list all carried over onto the reset level. coop_sync_flush (coop_restart_reset, both roles -
// the pause menu's RESTART, the failed screen's RESTART and its CONTINUE from the checkpoint (owner: "it should also flush
// when continuing a game that loads a checkpoint") - and every level prepare) empties all of them; for 1.5 s after it the joiner drops late prop / piece packets of the old
// run (they were in flight across the reset). Also when a level is left (owner: "does the prop-sync also flush when you
// quit the game and also when you finished a level"): the session end / pause QUIT, RETURN TO LOBBY, the partner leaving
// mid-level and the shared level exit flush too, and while a level is torn down (g_coop_teardown) the joiner drops the
// host's prop / piece hits instead of replaying them. COOP_SYNC_FLUSH=0 = off.
static volatile uint32_t g_ph_gen;              // bumped by the flush: coop_pk_step's own maps follow it
static volatile uint64_t g_sync_quiet_until;    // joiner: prop / piece packets before this are the old run's
static uint32_t g_sync_quiet_drops;
void coop_sync_flush(const char *why)
{
    static int on = -1; if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_SYNC_FLUSH", e, sizeof e) && e[0] == '0'); }
    if (!on || !g_cfg.coop_role) return;
    int a = g_ph_out_n, b = g_ph_in_n, c = g_pr_out_n, d = g_pr_in_n, e2 = g_ph_seen_n;
    g_ph_out_n = 0; g_ph_in_n = 0; g_ph_in_n_pub = 0; g_pr_out_n = 0; g_pr_in_n = 0;
    g_ph_seen_n = 0; g_ph_seen_w = 0;
    g_ph_gen++;
    g_sync_quiet_until = GetTickCount64() + 1500;
    logf("coop: sync flush (%s): piece hits out %d / in %d, prop hits out %d / in %d, %d dropped-here pieces, the piece map - cleared; old-run packets ignored 1.5 s",
         why, a, b, c, d, e2);
}
// PIECE IDENTITY BY INDEX (owner 20261203 on -155: "the joiner triggered an explosion that should destroy a fence, it doesn't
// destroy the fence for the joiner"). Joiner log 456.4 s (host ~524 s): the host's hits on six fence pieces (-28..-30, 6.2,
// 109) were all skipped - "no piece near it here" - the joiner's own copies of that fence stood 2.6 - 4.2 m away (-32.1 7.3
// 110): the host's pieces had already moved (knocked loose - each copy runs its own piece physics), and the joiner looks a
// host piece up by POSITION. 255 host hits were skipped that way over the session. A level part's pieces are one native
// array per part (level part object +0x18, stride 0x1D0); the part objects and the piece order are the same on both copies
// (host 00f2c7e0 / joiner 031508c0, host 00f29e30 / joiner 0314df10, ...: every pair is the same index in a base that differs
// per copy). The host now sends each piece's part number (+4 of the part object) and index; the joiner takes the piece at the
// same index of the same part, wherever it lies now - the position search stays for the world's pooled pieces.
// POOL PIECES BY SLOT (owner two-PC play 20261209 on -185, mission 1: "the joiner destroyed an explosive prop that destroyed a
// fence for the host but not the joiner"). Host 387.2 s: fuel prop 83577080 blew up on both copies, and on the host its blast
// set off two FLYING PIECES (80baaee0, 80baa3a0 - debris thrown from the world's piece pools, type 834f53d0 like the prop) whose
// own blasts (radius 7 m) took the fence down. On the joiner neither went off: it drops its own piece damage and waits for
// the host's, and a pool piece was looked up by the host's POSITION at the hit - the moment the blast threw it - while the
// joiner's copy had flown on for the 100-300 ms the hit took to arrive (each copy runs its own debris physics): nothing within
// 0.4 / 0.75 m, the hit skipped, the fence stood. The pools are the same on both copies (the same pool piece sits at the same
// address there: "replayed ... on piece 80babfc0 (host 80babfc0)", the census shows 80baaee0 / 80baa3a0 on both), so a pool
// piece now goes by its pool and slot, with a 14-bit check of its type (+0x118) in case the pools ever diverge:
// 0x40000000 | type check << 16 | pool << 15 | slot. The joiner takes the same slot of its pool when the class and the type
// check agree, wherever the piece flew; otherwise the position search as before.
static uint32_t coop_pk_type_chk(uint32_t pc) { uint32_t ty = 0; coop_safe_copy(&ty, pc + 0x118, 4); return (ty >> 4) & 0x3FFF; }
// ONLY A LIVE POOL PIECE TAKES THE HOST'S HIT (two-PC play 20261216, joiner AV 0x000E120F: the physics contact pass FUN_000e0aa0
// wrote [[record +0x30] +0xB4] +0x3D with pool piece 80bb61a0's +0xB4 = 0 - a physics record still bound to a piece that had none).
// A pool slot (wld +0x5AFC / +0x5B04, stride 0x1E0) is the game's only while ALLOCATED (+0x1D0, FUN_001e4690 sets it, FUN_001d0310
// clears it when it recycles) and IN THE WORLD (+0x13B, cleared by FUN_001ce270 - which also frees the physics record). The type
// word +0x118 our slot check compared OUTLIVES both: a slot the joiner had freed (or never used, the pools diverge - each copy
// breaks its own debris) still matched, and the host's blast (vt+0x2C FUN_001e8d80 -> FUN_001ddf50) bound a NEW physics record
// to it (+0xB4 == 0 -> FUN_000e0820). The game never releases what it does not own: FUN_001d03e0 / FUN_001ce270 only touch live
// slots, and the next allocation of that slot (the free path: no release) reset +0xB4 to 0 in FUN_001d9210 - the orphaned record
// kept pointing at the piece until the contact pass dereferenced it. So a pool piece that is not live here is no piece at all:
// not a target by its slot, not a search result, not a remembered match.
static bool coop_pk_pool_slot(uint32_t a)
{
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, pl[4] = {0, 0, 0, 0};
    if (wld < 0x80000000 || wld >= 0x84000000 || !coop_safe_copy(pl, wld + 0x5AFC, 16)) return false;
    for (int j = 0; j < 2; j++) if (pl[2 * j] && pl[2 * j + 1] <= 512 && a >= pl[2 * j] && a < pl[2 * j] + pl[2 * j + 1] * 0x1E0) return true;
    return false;
}
static bool coop_pk_live(uint32_t a)   // a piece the game owns here: any level-part piece, a pool piece only while live
{
    uint32_t vt = 0;
    if (!coop_safe_copy(&vt, a, 4) || vt != 0x0028ECA8) return false;
    if (!coop_pk_pool_slot(a)) return true;
    uint8_t alloc = 0, inworld = 0;
    coop_safe_copy(&alloc, a + 0x1D0, 1); coop_safe_copy(&inworld, a + 0x13B, 1);
    return alloc && inworld;
}
static uint32_t coop_pk_pool_index_of(uint32_t pc)
{
    static int on = -1; if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_PIECE_POOL_SLOT", e, sizeof e) && e[0] == '0'); if (!on) logf("coop: piece host: pool pieces by POSITION only (COOP_PIECE_POOL_SLOT=0)"); }
    if (!on) return 0;   // COOP_PIECE_POOL_SLOT=0 = the old position lookup (A/B tests)
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, pl[4] = {0, 0, 0, 0};
    if (wld < 0x80000000 || wld >= 0x84000000 || !coop_safe_copy(pl, wld + 0x5AFC, 16)) return 0;
    for (uint32_t j = 0; j < 2; j++) {
        uint32_t arr = pl[2 * j], cnt = pl[2 * j + 1];
        if (!arr || cnt > 512 || pc < arr || pc >= arr + cnt * 0x1E0 || (pc - arr) % 0x1E0) continue;
        uint32_t id = 0x40000000u | (coop_pk_type_chk(pc) << 16) | (j << 15) | ((pc - arr) / 0x1E0);
        static int nl; if (nl++ < 20) logf("coop: piece host: pool piece %08x = pool %u slot %u (id %08x) -> joiner", pc, j, (pc - arr) / 0x1E0, id);
        return id;
    }
    return 0;
}
static uint32_t coop_pk_pool_by_index(uint32_t pidx)
{
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, pl[4] = {0, 0, 0, 0};
    if (wld < 0x80000000 || wld >= 0x84000000 || !coop_safe_copy(pl, wld + 0x5AFC, 16)) return 0;
    uint32_t j = (pidx >> 15) & 1, k = pidx & 0x7FFF, arr = pl[2 * j], cnt = pl[2 * j + 1], vt = 0;
    if (!arr || cnt > 512 || k >= cnt) return 0;
    uint32_t a = arr + k * 0x1E0;
    if (!coop_safe_copy(&vt, a, 4) || vt != 0x0028ECA8 || coop_pk_type_chk(a) != ((pidx >> 16) & 0x3FFF)) {
        static int nr; if (nr++ < 10) logf("coop: piece host: pool %u slot %u here (%08x) is not the host's piece yet (vt %08x, type check %04x, host's %04x)", j, k, a, vt, coop_pk_type_chk(a), (pidx >> 16) & 0x3FFF);
        return 0;
    }
    if (!coop_pk_live(a)) {   // the same type, but a FREE slot here (see coop_pk_live): no piece to hit
        uint8_t al = 0, iw = 0; coop_safe_copy(&al, a + 0x1D0, 1); coop_safe_copy(&iw, a + 0x13B, 1);
        static int nd; if (nd++ < 20) logf("coop: piece host: pool %u slot %u here (%08x) is not live (allocated %u, in the world %u) - not the host's piece, no hit", j, k, a, al, iw);
        return 0;
    }
    static int nf; if (nf++ < 20) logf("coop: piece host: the host's pool %u slot %u -> ours %08x by its slot", j, k, a);
    return a;
}
static uint32_t coop_pk_index_of(uint32_t pc)
{
    uint32_t best = 0, bestarr = 0;
    for (int i = 0; i < g_lvl_objs_n; i++) {   // the part whose array starts nearest below the piece
        uint32_t o = g_lvl_objs[i], arr = 0, part = 0; int cnt = 0;
        if (!coop_safe_copy(&arr, o + 0x18, 4) || !coop_safe_copy(&part, o + 4, 4) || !arr || part > 0xFF) continue;
        coop_safe_copy(&cnt, o + 0x30, 4);
        if (cnt <= 0 || cnt > 4096) cnt = 4096;
        if (pc < arr || pc >= arr + (uint32_t)cnt * 0x1D0 || (pc - arr) % 0x1D0 || arr <= bestarr) continue;
        bestarr = arr; best = 0x80000000u | (part << 16) | ((pc - arr) / 0x1D0);
    }
    if (!best) best = coop_pk_pool_index_of(pc);
    return best;
}
static uint32_t coop_pk_by_index(uint32_t pidx)
{
    if ((pidx & 0xC0000000u) == 0x40000000u) return coop_pk_pool_by_index(pidx);   // a pool piece (see coop_pk_pool_index_of)
    if (!(pidx & 0x80000000u)) return 0;
    uint32_t part = (pidx >> 16) & 0xFF, idx = pidx & 0xFFFF;
    for (int i = 0; i < g_lvl_objs_n; i++) {
        uint32_t o = g_lvl_objs[i], arr = 0, p = 0xFFFFFFFF, vt = 0;
        if (!coop_safe_copy(&p, o + 4, 4) || p != part || !coop_safe_copy(&arr, o + 0x18, 4) || !arr) continue;
        uint32_t a = arr + idx * 0x1D0;
        if (coop_safe_copy(&vt, a, 4) && vt == 0x0028ECA8) return a;
    }
    return 0;
}
extern "C" void coop_pk_check(void)
{
    g_ph_skip = 0; g_rec_swap = 0;
    if (g_ph_on != 1 || !g_cfg.coop_role || g_ph_replay) return;
    uint32_t pc = g_ph_ecx, vt = 0;
    if (!coop_safe_copy(&vt, pc, 4) || vt != 0x0028ECA8) return;
    static const uint32_t slots[3] = {0x20, 0x24, 0x2C}; static const int nargs[3] = {7, 4, 7};
    int w = (int)g_ph_which;
    if (w < 0 || w > 2) return;
    float pos[3];
    if (!coop_safe_copy(pos, pc + 0xA0, 12)) return;
    uint64_t now = GetTickCount64();
    if (g_cfg.coop_role == 2) {
        uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
        if (wld != g_ph_seen_wld) { g_ph_seen_wld = wld; g_ph_seen_n = 0; g_ph_seen_w = 0; }
        int k = -1;
        for (int i = 0; i < g_ph_seen_n; i++) if (g_ph_seen[i].addr == pc) { k = i; break; }
        if (k < 0) { k = g_ph_seen_w; g_ph_seen_w = (g_ph_seen_w + 1) % 512; if (g_ph_seen_n < 512) g_ph_seen_n++; }
        g_ph_seen[k].addr = pc; memcpy(g_ph_seen[k].pos, pos, 12); g_ph_seen[k].ms = now;
        g_ph_skip = 1; g_ph_stats[1]++;
        static int dl;
        if (dl++ < 20) logf("coop: piece host: JOINER local damage (vt+0x%X) on piece %08x at %.1f %.1f %.1f dropped - the host's arrives", slots[w], pc, pos[0], pos[1], pos[2]);
        return;
    }
    // owner (two-PC play 20261130 on -134, mission 4): "joiner performance took a hit in some spots" - FIRES damage the pieces
    // near them every frame: the host sent ~28,000 piece hits in one minute. The same (piece, slot) within 100 ms is ONE entry
    // now (the latest call's arguments) with a repeat count; the joiner replays it that many times.
    int qi = -1;
    for (int i = 0; i < g_ph_out_n; i++) if (g_ph_out[i].prop == pc && (g_ph_out[i].slot & 0xFFFF) == slots[w]) { qi = i; break; }
    if (qi < 0) {
        if (g_ph_out_n >= 64) { g_ph_stats[4]++; return; }
        qi = g_ph_out_n++; g_ph_out_ms[qi] = now; g_ph_out_rep[qi] = 0;
    }
    if (g_ph_out_rep[qi] < 255) g_ph_out_rep[qi]++;
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_ph_esp;   // [0] ret, [1..] args
    PropMsg &m = g_ph_out[qi];
    uint32_t keep_rb = m.rbits, keep_rn = m.rn; bool again = g_ph_out_rep[qi] > 1;
    memset(&m, 0, sizeof m);
    if (again) { m.rbits = keep_rb; m.rn = keep_rn; }   // a repeat (one entry, replayed n times): its rolls follow the earlier calls'
    m.prop = pc; m.slot = slots[w]; m.nargs = (uint32_t)nargs[w];
    memcpy(m.pos, pos, 12);
    m.pidx = coop_pk_index_of(pc);   // the piece's part + index: found on the joiner even after it moved (see coop_pk_index_of)
    for (int i = 0; i < nargs[w]; i++) {
        uint32_t v = a[1 + i], ovt = 0; m.raw[i] = v;
        bool heap = v >= 0x80000000 && v < 0x84000000, lowp = v >= 0x00100000 && v < 0x80000000;
        if (lowp && !coop_arg_readable(v, 16)) {   // not memory (a float, a count): raw, without a faulting read (see coop_arg_readable)
            static int nl; float f; memcpy(&f, &v, 4);
            if (nl++ < 5) logf("coop: piece host: argument %d of vt+0x%X = %08x (%.3g as a float) is not readable memory - sent raw, not read through", i + 1, slots[w], v, f);
            continue;
        }
        if (heap && coop_safe_copy(&ovt, v, 4) && (ovt == 0x0028C1E8 || ovt == 0x0028CFE0)) {                        // a pawn / player
            uint32_t kk = 1; coop_safe_copy(&kk, v + 0xC4, 4);
            m.kinds |= (kk == 2 ? 3u : 2u) << (2 * i);
        }
        else if ((heap || lowp) && coop_safe_copy(&ovt, v, 4) && (ovt == 0x0028ECA8 || ovt == 0x0028ED98)) {}       // an object: raw
        else if ((heap || lowp) && coop_safe_copy(m.vec[i], v, 16)) m.kinds |= 1u << (2 * i);                          // a vector: copy
    }
    // slot 0x24 = the debris / physics IMPACT (FUN_001e3f30 piece, FUN_001e4dd0 prop): its 4th argument is the object that hit,
    // and both read only that object's state (+0x124: 2 / 3 = the piece breaks loose). Joiner crash 20261201 (two-PC play on -142,
    // a rocket into level_04's destructibles, AV 0x1e3f3f): the impactor was a host debris piece sent RAW (0x1243e3f0, a host
    // address - pool pieces sit elsewhere on each copy). The host now sends that state value instead (raw = 'SOBJ').
    if ((m.slot & 0xFFFF) == 0x24 && m.nargs >= 4) {
        uint32_t st = 0; coop_safe_copy(&st, a[4] + 0x124, 4);
        m.kinds &= ~(3u << 6); m.raw[3] = 0x4A424F53u; memcpy(&m.vec[3][0], &st, 4);
    }
    g_ph_stats[0]++;
    if (g_rng_on == 1) { g_rec_pending = (uint32_t)(uintptr_t)&m; g_rec_swap = 1; }   // roll sync: this call's chance rolls ride with it
    static int sl; static uint32_t sl_gen; if (sl_gen != g_ph_gen) { sl_gen = g_ph_gen; sl = 0; }   // per level / restart (was per session)
    if (sl++ < 60) logf("coop: piece host: HOST damage vt+0x%X on piece %08x at %.1f %.1f %.1f (kinds %04x, id %08x) -> joiner", m.slot, pc, pos[0], pos[1], pos[2], m.kinds, m.pidx);
}
__declspec(naked) void coop_thunk_piece_debris()   // FUN_001e3f30 entry: 8B C1 8B 90 24 01 00 00 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_ph_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_ph_esp], eax
        mov dword ptr [g_ph_which], 1
        call coop_pk_check
        popad
        cmp dword ptr [g_ph_skip], 0
        jne pkd_skip
        call coop_rec_swap
        mov eax, ecx
        mov edx, dword ptr [eax + 0x124]
        jmp dword ptr [g_ph_resume + 4]
    pkd_skip:
        ret 0x10
    }
}
__declspec(naked) void coop_thunk_piece_blast()    // FUN_001e8d80 entry: 55 8B EC 83 E4 F0 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_ph_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_ph_esp], eax
        mov dword ptr [g_ph_which], 2
        call coop_pk_check
        popad
        cmp dword ptr [g_ph_skip], 0
        jne pkx_skip
        call coop_rec_swap
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_ph_resume + 8]
    pkx_skip:
        ret 0x1C
    }
}
// two-PC play 20261130 on -138 (owner: "some environment too"): 85 of 735 host piece hits found nothing within 0.4 m here,
// all on 6 pieces in one spot of level_04. Now: the last 8 level parts are searched (was 4), and when nothing lies within
// 0.4 m the nearest piece within 0.75 m is taken. g_pk_near_d / g_pk_near: the nearest piece of the last search (miss log).
static float g_pk_near_d; static uint32_t g_pk_near;
static uint32_t coop_pk_find(const float pos[3])
{
    uint32_t best = 0; float bd = 0.4f * 0.4f;
    g_pk_near_d = 1e30f; g_pk_near = 0;
    auto try_piece = [&](uint32_t a) {
        uint32_t vt = 0; float q[3];
        if (!coop_safe_copy(&vt, a, 4) || vt != 0x0028ECA8 || !coop_safe_copy(q, a + 0xA0, 12)) return false;
        float dx = q[0] - pos[0], dy = q[1] - pos[1], dz = q[2] - pos[2], d = dx * dx + dy * dy + dz * dz;
        if (d < bd) { bd = d; best = a; }
        if (d < g_pk_near_d) { g_pk_near_d = d; g_pk_near = a; }
        return true;
    };
    // every loaded level part's piece array (+0x18, count +0x30, stride 0x1D0)
    for (int i = 0; i < g_lvl_objs_n; i++) {
        uint32_t arr = 0; int cnt = 0;
        if (!coop_safe_copy(&arr, g_lvl_objs[i] + 0x18, 4) || !coop_safe_copy(&cnt, g_lvl_objs[i] + 0x30, 4) || !arr) continue;
        if (cnt <= 0 || cnt > 4096) cnt = 4096;   // walk while the class holds
        for (int k = 0; k < cnt; k++) if (!try_piece(arr + k * 0x1D0)) { if (k > 0) break; }
    }
    {   // the world's two piece pools (+0x5AFC / +0x5B04 = {array, count}, stride 0x1E0; FUN_001d9150)
        uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, pl[4] = {0, 0, 0, 0};
        if (wld >= 0x80000000 && wld < 0x84000000 && coop_safe_copy(pl, wld + 0x5AFC, 16))
            for (int j = 0; j < 2; j++) for (uint32_t k = 0; pl[2 * j] && k < pl[2 * j + 1] && k < 512; k++) if (coop_pk_live(pl[2 * j] + k * 0x1E0)) try_piece(pl[2 * j] + k * 0x1E0);
    }
    for (int i = 0; i < g_ph_seen_n; i++) {
        const PieceSeen &s = g_ph_seen[i];
        float dx = s.pos[0] - pos[0], dy = s.pos[1] - pos[1], dz = s.pos[2] - pos[2], d = dx * dx + dy * dy + dz * dz;
        if (d >= bd) continue;
        uint32_t vt = 0; float q[3];
        if (!coop_safe_copy(&vt, s.addr, 4) || vt != 0x0028ECA8 || !coop_pk_live(s.addr) || !coop_safe_copy(q, s.addr + 0xA0, 12)) continue;   // freed / reused
        float ex = q[0] - pos[0], ey = q[1] - pos[1], ez = q[2] - pos[2];
        if (ex * ex + ey * ey + ez * ez >= 0.4f * 0.4f) continue;
        bd = d; best = s.addr;
    }
    if (!best && g_pk_near && g_pk_near_d < 0.75f * 0.75f) best = g_pk_near;   // the wider second pass
    return best;
}
void coop_pk_step(void)
{
    if (g_ph_on != 1 || !g_cfg.coop_role) return;
    if (g_cfg.coop_role == 1 && g_ph_out_n) {
        uint64_t nw = GetTickCount64();
        struct { uint32_t magic, seq, n; PropMsg m[16]; } pk;
        pk.magic = 0x4B504C43; pk.seq = 0; pk.n = 0;
        int keep = 0;
        for (int i = 0; i < g_ph_out_n; i++) {
            if (nw - g_ph_out_ms[i] < 100 && g_ph_out_n < 48) {   // still collecting (unless the queue fills up)
                g_ph_out[keep] = g_ph_out[i]; g_ph_out_ms[keep] = g_ph_out_ms[i]; g_ph_out_rep[keep] = g_ph_out_rep[i]; keep++; continue;
            }
            PropMsg m = g_ph_out[i];
            coop_jr_hit(m, true, g_ph_out_rep[i]);                  // the hot catch-up journal
            m.slot = (m.slot & 0xFFFF) | (g_ph_out_rep[i] << 16);   // the repeat count rides in the slot's high half
            pk.m[pk.n++] = m;
            if (pk.n == 16) { sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(PropMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target); pk.n = 0; }
        }
        if (pk.n) sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(PropMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        g_ph_out_n = keep;
    }
    if (g_cfg.coop_role == 2 && g_ph_in_n && g_coop_teardown) {   // the level is being torn down: no replays onto freed pieces
        static int td; if (td++ < 10) logf("coop: piece host: %d host hit(s) dropped - the level is being left", g_ph_in_n);
        g_ph_in_n = 0;
    }
    if (g_cfg.coop_role == 2 && g_ph_in_n) {
        uint64_t now = GetTickCount64();
        int keep = 0, searches = 0;
        static struct { uint32_t host, ours; } hit_map[128]; static int hit_w;
        static struct { uint32_t host; uint64_t until; } miss[64]; static int miss_w;
        static uint64_t next_try[128];
        static uint32_t map_wld, map_gen;
        uint32_t wld0 = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
        if (wld0 != map_wld || map_gen != g_ph_gen) {   // a new world, or a restart of the same one (coop_sync_flush)
            map_wld = wld0; map_gen = g_ph_gen; memset(hit_map, 0, sizeof hit_map); memset(miss, 0, sizeof miss); memset(next_try, 0, sizeof next_try);
        }
        for (int i = 0; i < g_ph_in_n; i++) {
            PropMsg m = g_ph_in[i];
            uint32_t found = coop_pk_by_index(m.pidx);   // a level piece: the same index of the same part (see coop_pk_index_of)
            if (found) {
                float q[3] = {0, 0, 0}; coop_safe_copy(q, found + 0xA0, 12);
                float dx = q[0] - m.pos[0], dy = q[1] - m.pos[1], dz = q[2] - m.pos[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
                static int il; static uint32_t il_gen; if (il_gen != g_ph_gen) { il_gen = g_ph_gen; il = 0; }   // per level / restart (the flush bumps g_ph_gen)
                g_ph_by_idx++; if (d > 0.4f) g_ph_by_idx_far++;
                if (d > 0.4f && il++ < 40) logf("coop: piece host: host piece %08x (part %u #%u) -> ours %08x by its index - the two lie %.2f m apart (host %.1f %.1f %.1f, here %.1f %.1f %.1f)",
                                                 m.prop, (m.pidx >> 16) & 0xFF, m.pidx & 0xFFFF, found, d, m.pos[0], m.pos[1], m.pos[2], q[0], q[1], q[2]);
            }
            for (int h = 0; h < 128 && !found; h++) if (hit_map[h].host == m.prop && hit_map[h].ours) {   // matched before: check it still is
                uint32_t vt = 0; float q[3];
                if (coop_safe_copy(&vt, hit_map[h].ours, 4) && vt == 0x0028ECA8 && coop_pk_live(hit_map[h].ours) && coop_safe_copy(q, hit_map[h].ours + 0xA0, 12) &&
                    (q[0] - m.pos[0]) * (q[0] - m.pos[0]) + (q[1] - m.pos[1]) * (q[1] - m.pos[1]) + (q[2] - m.pos[2]) * (q[2] - m.pos[2]) < 0.16f) found = hit_map[h].ours;
                else hit_map[h].host = 0;
            }
            bool skip_now = false;
            if (!found) for (int h = 0; h < 64; h++) if (miss[h].host == m.prop && now < miss[h].until) skip_now = true;   // not here a moment ago
            if (!found && !skip_now) {
                if (i < 128 && next_try[i] > now) skip_now = true;
                else if (searches >= 6) skip_now = true;
                else { searches++; found = coop_pk_find(m.pos); if (found) { hit_map[hit_w].host = m.prop; hit_map[hit_w].ours = found; hit_w = (hit_w + 1) % 128; } }
            }
            if (!found) {
                if (now - g_ph_in_ms[i] < 1500) {   // not touched here yet: wait (searched again in 250 ms)
                    if (!skip_now && keep < 128) next_try[keep] = now + 250; else if (keep < 128 && i < 128) next_try[keep] = next_try[i];
                    g_ph_in[keep] = g_ph_in[i]; g_ph_in_ms[keep] = g_ph_in_ms[i]; keep++; continue;
                }
                miss[miss_w].host = m.prop; miss[miss_w].until = now + 5000; miss_w = (miss_w + 1) % 64;
                g_ph_stats[3]++;
                // the cap was per SESSION: mission 0 used it up and mission 1's ~270 misses (two-PC play 20261209) left no line - now per
                // level / restart, with the host's identity (0 = none, 8pppiiii = level part p #i, 4...... = pool slot) to tell what failed
                static uint32_t nf, nf_gen; if (nf_gen != g_ph_gen) { nf_gen = g_ph_gen; nf = 0; }
                if (nf++ < 30) {
                    float q[3] = {0, 0, 0}; if (g_pk_near) coop_safe_copy(q, g_pk_near + 0xA0, 12);
                    logf("coop: piece host: host piece %08x at %.1f %.1f %.1f has no piece near it here after 1.5 s - hit skipped (id %08x, vt+0x%X; nearest here %08x at %.1f %.1f %.1f, %.2f m; %d level parts searched)",
                         m.prop, m.pos[0], m.pos[1], m.pos[2], m.pidx, m.slot & 0xFFFF, g_pk_near, q[0], q[1], q[2], g_pk_near ? sqrtf(g_pk_near_d) : -1.0f, g_lvl_objs_n); }
                continue;
            }
            __declspec(align(16)) static float vec[7][4];
            bool bad = false;
            for (int k = 0; k < 7; k++) {
                uint32_t kd = (m.kinds >> (2 * k)) & 3;
                if (k >= (int)m.nargs) { g_prr_a[k] = 0; continue; }
                if (kd == 1) { memcpy(vec[k], m.vec[k], 16); g_prr_a[k] = (uint32_t)(uintptr_t)vec[k]; }
                else if (kd == 2 || kd == 3) {   // a pawn: our player (the pieces' flags take a PLAYER's damage), else the clone
                    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
                    coop_safe_copy(&me, R + 0x22980, 4);
                    g_prr_a[k] = (kd == 3 && me) ? me : (g_p10_gdst ? g_p10_gdst : me);
                    if (!g_prr_a[k]) bad = true;
                }
                else if (k == 3 && (m.slot & 0xFFFF) == 0x24) {   // the impact's object: a local stand-in with the host's state
                    static uint8_t standin[0x200]; uint32_t st = 0;    // (see the host side; an older host's raw address -> state 0)
                    if (m.raw[3] == 0x4A424F53u) memcpy(&st, &m.vec[3][0], 4);
                    memcpy(standin + 0x124, &st, 4); g_prr_a[k] = (uint32_t)(uintptr_t)standin;
                }
                else g_prr_a[k] = m.raw[k];
            }
            if (bad) { static int nb; if (nb++ < 5) logf("coop: piece host: replay skipped - no pawn yet (restart / reload), piece %08x", found); continue; }
            uint32_t slot = m.slot & 0xFFFF, reps = m.slot >> 16;
            if (slot != 0x20 && slot != 0x24 && slot != 0x2C) continue;
            if (reps < 1) reps = 1; if (reps > 32) reps = 32;
            g_prr_fn = *(volatile uint32_t *)(uintptr_t)(0x0028ECA8 + slot); g_prr_ecx = found;
            coop_rng_force_begin(m);   // roll sync: the host's answers to this hit's chance rolls (all its repeats)
            g_ph_replay = 1; g_pr_replay = 1;
            for (uint32_t r = 0; r < reps; r++) { if (!coop_pk_live(found)) break; coop_thunk_prop_replay(); }   // a repeat may have freed it
            g_pr_replay = 0; g_ph_replay = 0;
            coop_rng_force_end(m, found, true);
            g_ph_stats[2]++;
            static int rl; static uint32_t rl_gen; if (rl_gen != g_ph_gen) { rl_gen = g_ph_gen; rl = 0; }   // per level / restart (was per session)
            if (rl++ < 60) { float q[3] = {0, 0, 0}, hp = 0; coop_safe_copy(q, found + 0xA0, 12); coop_safe_copy(&hp, found + 0x1A0, 4);
                logf("coop: piece host: JOINER replayed host damage vt+0x%X x%u on piece %08x at %.1f %.1f %.1f (host %08x, id %08x) - health now %.1f", slot, reps, found, q[0], q[1], q[2], m.prop, m.pidx, hp); }
        }
        g_ph_in_n = keep;
    }
    g_ph_in_n_pub = g_ph_in_n;
    static uint64_t last;
    uint64_t now2 = GetTickCount64();
    if (now2 - last > 30000 && (g_ph_stats[0] | g_ph_stats[1] | g_ph_stats[2])) {
        last = now2;
        logf("coop: piece host: host sent %u | joiner dropped %u replayed %u not found %u | host overflow %u | found by index %u (%u of them moved away)", g_ph_stats[0], g_ph_stats[1], g_ph_stats[2], g_ph_stats[3], g_ph_stats[4], g_ph_by_idx, g_ph_by_idx_far);
    }
}
void coop_pk_recv(const uint8_t *raw, int len)
{
    if (g_ph_on != 1 || g_cfg.coop_role != 2 || len < 12) return;
    uint32_t n = *(const uint32_t *)(raw + 8);
    if (n > 16 || len < (int)(12 + n * sizeof(PropMsg))) return;
    uint64_t now = GetTickCount64();
    if (now < g_sync_quiet_until) { if (g_sync_quiet_drops++ < 20) logf("coop: sync flush: %u piece hit(s) of the old run dropped (in flight across the restart)", n); return; }
    for (uint32_t i = 0; i < n && g_ph_in_n < 128; i++) { g_ph_in[g_ph_in_n] = ((const PropMsg *)(raw + 12))[i]; g_ph_in_ms[g_ph_in_n] = now; g_ph_in_n++; }
}
volatile uint32_t g_pc_resume, g_pc_att, g_pc_new, g_pc_ecx, g_pc_hits;
extern "C" void coop_piece_check(void)
{
    g_pc_new = 0;
    uint32_t a = g_pc_att;
    if (!a || a != g_p10_gdst) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;
    if (!coop_safe_copy(&me, R + 0x22980, 4) || me < 0x80000000 || me >= 0x84000000) return;
    g_pc_new = me;
    g_pc_hits++;
    static int n;
    if (n++ < 40) {
        float q[3] = {0, 0, 0}, hp = 0; uint32_t def = 0, ix = 0xFFFFFFFF; uint16_t fl = 0;
        coop_safe_copy(q, g_pc_ecx + 0xA0, 12); coop_safe_copy(&hp, g_pc_ecx + 0x1A0, 4);
        coop_safe_copy(&ix, g_pc_ecx + 0x1A4, 4); coop_safe_copy(&def, g_pc_ecx + 0x118, 4);
        if (ix != 0xFFFFFFFF && def >= 0x80000000 && def < 0x84000000) { uint32_t tb = 0; coop_safe_copy(&tb, def + 0x48, 4); coop_safe_copy(&fl, tb + ix * 0xD0 + 0x58, 2); }
        logf("coop: piece sync: %s's shot on piece %08x (at %.1f %.1f %.1f, health %.1f, flags %04x) counts as our player %08x (%u so far)",
             g_cfg.coop_role == 1 ? "the JOINER" : "the HOST", g_pc_ecx, q[0], q[1], q[2], hp, fl, me, g_pc_hits);
    }
}
__declspec(naked) void coop_thunk_piece_bullet()
{
    __asm {
        pushad
        mov dword ptr [g_pc_ecx], ecx
        mov eax, dword ptr [esp + 0x20 + 0x18]
        mov dword ptr [g_pc_att], eax
        call coop_piece_check
        popad
        cmp dword ptr [g_pc_new], 0
        je pcgo
        push eax
        mov eax, dword ptr [g_pc_new]
        mov dword ptr [esp + 4 + 0x18], eax
        pop eax
    pcgo:
        pushad                              // PIECES: THE HOST DECIDES (coop_pk_check): the joiner drops its own call
        mov dword ptr [g_ph_ecx], ecx
        lea eax, [esp + 0x20]
        mov dword ptr [g_ph_esp], eax
        mov dword ptr [g_ph_which], 0
        call coop_pk_check
        popad
        cmp dword ptr [g_ph_skip], 0
        jne pkb_skip
        call coop_rec_swap
        push ecx
        push esi
        mov esi, ecx
        mov eax, dword ptr [esi + 0x1A4]
        jmp dword ptr [g_pc_resume]
    pkb_skip:
        ret 0x1C
    }
}
void install_piece_sync(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_PIECE_SYNC", e, sizeof e) && e[0] == '0') { logf("coop: piece sync: OFF (COOP_PIECE_SYNC=0)"); return; }
    static const uint8_t k[10] = {0x51, 0x56, 0x8B, 0xF1, 0x8B, 0x86, 0xA4, 0x01, 0x00, 0x00};
    uint32_t a = xbe_va(0x001E8F20); auto *c = (uint8_t *)(uintptr_t)a;
    if (memcmp(c, k, 10) != 0) { logf("coop: piece sync: FUN_001e8f20 bytes mismatch - not installed"); return; }
    g_pc_resume = a + 10;
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_piece_bullet - (a + 5)); memcpy(c + 1, &rel, 4);
    for (int i = 5; i < 10; i++) c[i] = 0x90;
    logf("coop: piece sync installed at FUN_001e8f20 (debris-piece bullets from the clone count as our player)");
    // PIECES: THE HOST DECIDES - the debris and blast slots too (the bullet slot goes through the thunk above)
    char e2[8] = {0};
    if (GetEnvironmentVariableA("COOP_PIECE_HOST", e2, sizeof e2) && e2[0] == '0') { logf("coop: piece host: OFF (COOP_PIECE_HOST=0) - each copy decides its pieces"); return; }
    static const uint8_t kD[8] = {0x8B, 0xC1, 0x8B, 0x90, 0x24, 0x01, 0x00, 0x00};
    static const uint8_t kB[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    uint32_t ad = xbe_va(0x001E3F30), ab = xbe_va(0x001E8D80);
    if (memcmp((void *)(uintptr_t)ad, kD, 8) != 0 || memcmp((void *)(uintptr_t)ab, kB, 6) != 0) { logf("coop: piece host: FUN_001e3f30 / FUN_001e8d80 bytes mismatch - not installed"); return; }
    struct { uint32_t a; int len; void *th; int idx; } st[2] = {{ad, 8, (void *)coop_thunk_piece_debris, 1}, {ab, 6, (void *)coop_thunk_piece_blast, 2}};
    for (int i = 0; i < 2; i++) {
        auto *c = (uint8_t *)(uintptr_t)st[i].a;
        g_ph_resume[st[i].idx] = st[i].a + st[i].len;
        c[0] = 0xE9; int32_t r2 = (int32_t)((uintptr_t)st[i].th - (st[i].a + 5)); memcpy(c + 1, &r2, 4);
        for (int k = 5; k < st[i].len; k++) c[k] = 0x90;
    }
    g_ph_on = 1;
    logf("coop: piece host installed (piece damage vt+0x20 / +0x24 / +0x2C: the host decides, the joiner replays by position)");
}
void install_prop_sync(void)
{
    char e[8] = {0};
    g_pr_on = (GetEnvironmentVariableA("COOP_PROP_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_pr_on) { logf("coop: prop sync: OFF (COOP_PROP_SYNC=0)"); return; }
    static const uint8_t kP[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    static const uint8_t kD[10] = {0x8B, 0x44, 0x24, 0x10, 0x8B, 0x80, 0x24, 0x01, 0x00, 0x00};
    struct { uint32_t va; const uint8_t *k; int len; void *th; } site[3] = {
        {0x001E5710, kP, 6, (void *)coop_thunk_prop_bullet}, {0x001E4DD0, kD, 10, (void *)coop_thunk_prop_debris}, {0x001E5410, kP, 6, (void *)coop_thunk_prop_blast}};
    for (int i = 0; i < 3; i++) if (memcmp((void *)(uintptr_t)xbe_va(site[i].va), site[i].k, site[i].len) != 0) {
        logf("coop: prop sync: %08x bytes mismatch - not installed", site[i].va); g_pr_on = 0; return;
    }
    for (int i = 0; i < 3; i++) {
        uint32_t a = xbe_va(site[i].va); auto *c = (uint8_t *)(uintptr_t)a;
        g_pr_resume[i] = a + site[i].len;
        c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)site[i].th - (a + 5)); memcpy(c + 1, &rel, 4);
        for (int k = 5; k < site[i].len; k++) c[k] = 0x90;
    }
    logf("coop: prop sync installed (prop damage vt+0x20 / +0x24 / +0x2C: host decides, joiner replays)");
    install_roll_sync();
    install_blast_log();
}
// TWO-PC PLAY 20261114 (owner: "props didn't load in later sections as the joiner - shelves, tree trunks, beam posts"):
// props are matched by ADDRESS (with the vtable as the only check). In mission 1's later sections the two copies'
// heaps had diverged, so the host's damage on prop X landed on a DIFFERENT prop at that address on the joiner - which
// broke there (the missing shelves / trunks / posts), while X itself never broke. Now the host also sends X's world
// position (+0xA0): the joiner takes the prop at that address only when it stands there (0.5 m), else the destructible
// (vt 0028ED98) at that spot from the world list (world *0x2D45D4 +0x5CB4, next +0xB0), else none (skipped).
uint32_t coop_prop_find(uint32_t addr, const float pos[3])
{
    auto near_pos = [&](uint32_t o, float lim) {
        float q[3];
        if (!coop_safe_copy(q, o + 0xA0, 12)) return false;
        float dx = q[0] - pos[0], dy = q[1] - pos[1], dz = q[2] - pos[2];
        return dx * dx + dy * dy + dz * dz < lim * lim;
    };
    uint32_t vt = 0;
    if (coop_safe_copy(&vt, addr, 4) && vt == 0x0028ED98 && near_pos(addr, 0.5f)) return addr;
    uint32_t w = *(volatile uint32_t *)(uintptr_t)0x002D45D4, node = 0, best = 0;
    if (w >= 0x80000000 && w < 0x84000000) coop_safe_copy(&node, w + 0x5CB4, 4);
    float bd = 1e9f;
    for (int step = 0; node >= 0x80000000 && node < 0x84000000 && step < 4096; step++) {
        uint32_t nv = 0, nx = 0;
        coop_safe_copy(&nv, node, 4);
        if (nv == 0x0028ED98) {
            float q[3];
            if (coop_safe_copy(q, node + 0xA0, 12)) {
                float dx = q[0] - pos[0], dy = q[1] - pos[1], dz = q[2] - pos[2], d = dx * dx + dy * dy + dz * dz;
                if (d < bd) { bd = d; best = node; }
            }
        }
        if (!coop_safe_copy(&nx, node + 0xB0, 4) || nx == node) break;
        node = nx;
    }
    return bd < 1.0f ? best : 0;   // within 1 m
}
// DOUBLE-OBJECT WATCH (owner two-PC play 20261129, mission 6: "two doors spawn at the same spot preventing the shotgun to
// smash them but a grenade could ... only in this level ... maybe a part switch that triggered twice and spawned the door
// twice"; seen on both PCs, not every session). Log only: every 3 s the world's object list (world *0x2D45D4 +0x5CB4,
// next +0xB0, position +0xA0) is scanned for two objects of the same class (vtable) within 0.2 m of each other; each new
// pair is logged once with the level part (+0x5AF0) - "coop: double object: ...". COOP_DUP_WATCH=0 = off.
volatile uint64_t g_cp_forced_enter_ms;   // when coop_part_step last made the enter request (+0x5AE8 = 2) itself
volatile uint32_t g_vw_rec, g_vw_sys, g_vw_round, g_vw_emit; volatile uint64_t g_vw_until;
void coop_voice_watch(void)   // see coop_partner_fp_sound: did a voice slot (sys + k*0x70, record +0x60, live +0x68) take it?
{
    static uint32_t round_done, nlog;
    if (!g_vw_until || g_vw_round == round_done || nlog >= 24) return;
    uint64_t now = GetTickCount64();
    uint32_t sys = g_vw_sys;
    for (int k = 0; k < 0x50; k++) {
        uint32_t rec = 0, emit = 0; uint8_t live = 0;
        if (!coop_safe_copy(&rec, sys + k * 0x70 + 0x60, 4)) return;
        coop_safe_copy(&live, sys + k * 0x70 + 0x68, 1);
        coop_safe_copy(&emit, sys + 0x2300 + k * 4, 4);   // the voice's emitter (the queue's +0x2704, copied by the processor)
        if (rec == g_vw_rec && emit == g_vw_emit) {
            logf("coop: partner gun sound: round #%u - voice %d took the sound FROM THEIR MODEL (record %08x, emitter %08x, live %u)", g_vw_round, k, rec, emit, live);
            round_done = g_vw_round; nlog++; return;
        }
    }
    if (now > g_vw_until) { logf("coop: partner gun sound: round #%u - NO voice played the sound from their model in 1.5 s (record %08x, emitter %08x)", g_vw_round, g_vw_rec, g_vw_emit); round_done = g_vw_round; nlog++; }
}
void coop_dup_watch(void)
{
    coop_voice_watch();
    static int on = -1;
    // owner (play on -135): "some fps drops when entering a new level stream" - this diagnostic compared every pair of world
    // objects every 3 s (up to 2048); the door report it served was dropped. Now OFF unless COOP_DUP_WATCH=1.
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_DUP_WATCH", e, sizeof e) && e[0] == '1'; }
    if (!on || !g_cfg.coop_role) return;
    static uint64_t last; static uint32_t seen[64]; static int nseen, nlog;
    uint64_t now = GetTickCount64();
    if (now - last < 3000) return;
    last = now;
    uint32_t w = *(volatile uint32_t *)(uintptr_t)0x002D45D4, node = 0;
    if (w < 0x80000000 || w >= 0x84000000 || !coop_safe_copy(&node, w + 0x5CB4, 4)) return;
    struct O { uint32_t a, vt; float p[3]; };
    static O obj[2048]; int n = 0;
    for (int step = 0; node >= 0x80000000 && node < 0x84000000 && step < 4096 && n < 2048; step++) {
        O o; o.a = node;
        if (coop_safe_copy(&o.vt, node, 4) && coop_safe_copy(o.p, node + 0xA0, 12) && o.vt && fabsf(o.p[0]) < 1e5f) obj[n++] = o;
        uint32_t nx = 0;
        if (!coop_safe_copy(&nx, node + 0xB0, 4) || nx == node) break;
        node = nx;
    }
    int part = -1; coop_safe_copy(&part, w + 0x5AF0, 4);
    int pairs = 0;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) {
        if (obj[i].vt != obj[j].vt) continue;
        float dx = obj[i].p[0] - obj[j].p[0], dy = obj[i].p[1] - obj[j].p[1], dz = obj[i].p[2] - obj[j].p[2];
        if (dx * dx + dy * dy + dz * dz > 0.04f) continue;
        if (obj[i].p[0] == 0.0f && obj[i].p[1] == 0.0f && obj[i].p[2] == 0.0f) continue;   // parked at the origin
        pairs++;
        uint32_t key = obj[i].a ^ (obj[j].a * 2654435761u);
        bool old = false;
        for (int k = 0; k < nseen; k++) if (seen[k] == key) old = true;
        if (old) continue;
        if (nseen < 64) seen[nseen++] = key;
        if (nlog++ < 60)
            logf("coop: double object: %08x and %08x (class %08x) both at %.2f %.2f %.2f (level part %d, %d objects in the world list)",
                 obj[i].a, obj[j].a, obj[i].vt, obj[i].p[0], obj[i].p[1], obj[i].p[2], part, n);
    }
    static int last_pairs = -1;
    if (pairs != last_pairs && nlog < 60) { last_pairs = pairs; logf("coop: double object watch: %d pair(s) now (level part %d, %d objects)", pairs, part, n); nlog++; }
}
void coop_partner_shot_restore(void);
void coop_prop_step(void)
{
    coop_partner_shot_restore();
    coop_catchup_step();   // HOT CATCH-UP (host)
    coop_pk_step();
    coop_dup_watch();
    coop_prop_trace_tick();
    if (g_pr_on != 1 || !g_cfg.coop_role) return;
    if (g_cfg.coop_role == 1 && g_pr_out_n) {
        struct { uint32_t magic, seq, n; PropMsg m[16]; } pk;
        pk.magic = 0x50524C43; pk.seq = 0; pk.n = (uint32_t)g_pr_out_n;
        memcpy(pk.m, g_pr_out, g_pr_out_n * sizeof(PropMsg));
        sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(PropMsg), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        for (int i = 0; i < g_pr_out_n; i++) coop_jr_hit(g_pr_out[i], false, 1);   // the hot catch-up journal
        g_pr_out_n = 0;
    }
    if (g_cfg.coop_role == 2 && g_pr_in_n && g_coop_teardown) {   // the level is being torn down: no replays onto freed props
        static int td; if (td++ < 10) logf("coop: prop sync: %d host hit(s) dropped - the level is being left", g_pr_in_n);
        g_pr_in_n = 0;
    }
    if (g_cfg.coop_role == 2 && g_pr_in_n) {
        for (int i = 0; i < g_pr_in_n; i++) {
            PropMsg m = g_pr_in[i];
            uint32_t vt = 0;
            {
                static int shift = -1;   // COOP_PROP_SHIFT=1 (test): pretend the address differs here (exercises the search)
                if (shift < 0) { char e[8] = {0}; shift = GetEnvironmentVariableA("COOP_PROP_SHIFT", e, sizeof e) && e[0] == '1'; }
                if (shift) m.prop += 0x40;
                uint32_t found = coop_prop_find(m.prop, m.pos);
                static uint32_t ml, mm;
                if (!found) {
                    if (ml++ < 30) logf("coop: prop sync: host prop %08x at %.1f %.1f %.1f is not here (no destructible at that spot) - hit skipped", m.prop, m.pos[0], m.pos[1], m.pos[2]);
                    continue;
                }
                if (found != m.prop && mm++ < 30) logf("coop: prop sync: host prop %08x at %.1f %.1f %.1f is OUR %08x (address differs) - the hit goes there", m.prop, m.pos[0], m.pos[1], m.pos[2], found);
                m.prop = found;
            }
            if (!coop_safe_copy(&vt, m.prop, 4) || vt != 0x0028ED98) continue;
            __declspec(align(16)) static float vec[7][4];
            for (int k = 0; k < 7; k++) {
                uint32_t kd = (m.kinds >> (2 * k)) & 3;
                if (k >= (int)m.nargs) { g_prr_a[k] = 0; continue; }
                if (kd == 1) { memcpy(vec[k], m.vec[k], 16); g_prr_a[k] = (uint32_t)(uintptr_t)vec[k]; }
                else if (kd == 2) g_prr_a[k] = g_p10_gdst;                 // an AI pawn: the host's clone here (a valid pawn)
                else if (kd == 3) {                                            // a PLAYER (pr4: with the clone as the attacker the
                    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0;   // joiner's barrel never broke from 40 hits -
                    coop_safe_copy(&me, R + 0x22980, 4);                        // props take a player's damage differently): our player
                    g_prr_a[k] = me ? me : g_p10_gdst;
                }
                else if (k == 3 && (m.slot & 0xFFFF) == 0x24) {   // the impact's object: a local stand-in with the host's state
                    static uint8_t standin[0x200]; uint32_t st = 0;    // (see the host side; an older host's raw address -> state 0)
                    if (m.raw[3] == 0x4A424F53u) memcpy(&st, &m.vec[3][0], 4);
                    memcpy(standin + 0x124, &st, 4); g_prr_a[k] = (uint32_t)(uintptr_t)standin;
                }
                else g_prr_a[k] = m.raw[k];
            }
            {   // rc1: right after a mission RESTART the clone is not rebuilt yet (g_p10_gdst 0) and our player can be
                // 0 during the reload - a pawn arg of 0 crashed FUN_001e5710 at 0x1e57e2 ([edi+0xC4]). Skip that hit.
                bool bad = false;
                for (int k = 0; k < 7 && k < (int)m.nargs; k++) {
                    uint32_t kd = (m.kinds >> (2 * k)) & 3;
                    if ((kd == 2 || kd == 3) && !g_prr_a[k]) bad = true;
                }
                if (bad) { static int nb; if (nb++ < 5) logf("coop: prop replay skipped - no pawn yet (restart/reload), prop %08x", m.prop); continue; }
            }
            uint32_t slot = m.slot == 0x20 || m.slot == 0x24 || m.slot == 0x2C ? m.slot : 0;
            if (!slot) continue;
            g_prr_fn = *(volatile uint32_t *)(uintptr_t)(vt + slot); g_prr_ecx = m.prop;
            { char t[48]; snprintf(t, sizeof t, "JOINER replay vt+0x%X (before)", slot); coop_prop_trace(m.prop, t); if (slot == 0x2C) { uint32_t aa[7]; for (int i = 0; i < 7; i++) aa[i] = g_prr_a[i]; coop_prop_trace_args(m.prop, "JOINER replay blast", aa); } }
            // THE BLAST'S REACH (owner, two-PC play 20261210 on -188, mission 1: the fence the canister's blast breaks fell on the host only).
            // An explosion leaves a pending-blast record IN each object it reaches (prop +0xE0: position, +0xF0 damage, +0xF4 reach, +0xF8
            // attacker kind, +0x100 delay, +0x101 armed); the object's tick (FUN_001ce790) then calls vt+0x2C with that record as arg 3 and its
            // fields as args 2 / 4 / 5 / 6 - and the prop blast slot FUN_001e5410 reads the REACH from the object (+0xF4), not from its args.
            // The joiner replays the host's blast before its own canister blew (piece hits wait up to 100 ms on the host, prop hits do not), so
            // +0xF4 was still 0 there: the fence (prop 835f3800, 1.40 m from the blast) was out of reach and never broke (local gas6: host reach
            // 7.92 m, joiner replay 0.00 m; it broke only when the replay happened to come after the joiner's own blast had armed the record).
            // The replay now puts the host's reach (arg 4 = record +0x14) into +0xF4 for the call.
            float reach_old = 0, reach = 0; bool reach_set = false;
            if (slot == 0x2C && m.nargs >= 5) {
                memcpy(&reach, &m.raw[4], 4);
                if (reach == reach && reach > 0.0f && reach < 1000.0f && coop_safe_copy(&reach_old, m.prop + 0xF4, 4)) { *(volatile float *)(uintptr_t)(m.prop + 0xF4) = reach; reach_set = true; }
                static int rl2; if (rl2++ < 20) logf("coop: prop sync: host blast on prop %08x - its reach %.2f m %s (ours was %.2f m)", m.prop, reach, reach_set ? "given to the replay" : "NOT usable", reach_old);
            }
            coop_rng_force_begin(m); g_pr_replay = 1; coop_thunk_prop_replay(); g_pr_replay = 0; coop_rng_force_end(m, m.prop, false);   // roll sync
            if (reach_set) { uint32_t vt2 = 0; if (coop_safe_copy(&vt2, m.prop, 4) && vt2 == 0x0028ED98) *(volatile float *)(uintptr_t)(m.prop + 0xF4) = reach_old; }   // our own pending blast keeps its reach
            { char t[48]; snprintf(t, sizeof t, "JOINER replay vt+0x%X (after)", slot); coop_prop_trace(m.prop, t); }
            g_pr_stats[2]++;
            static int rl;
            if (rl++ < 40) logf("coop: prop sync: JOINER replayed host damage vt+0x%X on prop %08x", slot, m.prop);
        }
        g_pr_in_n = 0;
    }
    static uint64_t last;
    uint64_t now = GetTickCount64();
    if (now - last > 30000 && (g_pr_stats[0] | g_pr_stats[1] | g_pr_stats[2])) {
        last = now;
        logf("coop: prop sync: host sent %u | joiner dropped %u replayed %u | host overflow %u", g_pr_stats[0], g_pr_stats[1], g_pr_stats[2], g_pr_stats[3]);
        if (g_rng_on == 1) logf("coop: roll sync: host rolls sent %u (past 32 in one hit: %u) | joiner rolls given the host's %u, own %u, replays off by count %u", g_rng_stats[0], g_rng_stats[3], g_rng_stats[1], g_rng_stats[2], g_rng_stats[4]);
    }
}
void coop_prop_recv(const uint8_t *raw, int len)
{
    if (g_pr_on != 1 || g_cfg.coop_role != 2 || len < 12) return;
    uint32_t n = *(const uint32_t *)(raw + 8);
    if (n > 16 || len < (int)(12 + n * sizeof(PropMsg))) return;
    if (GetTickCount64() < g_sync_quiet_until) { if (g_sync_quiet_drops++ < 20) logf("coop: sync flush: %u prop hit(s) of the old run dropped (in flight across the restart)", n); return; }
    for (uint32_t i = 0; i < n && g_pr_in_n < 32; i++) g_pr_in[g_pr_in_n++] = ((const PropMsg *)(raw + 12))[i];
}
// NO-PAUSE (owner: "going to the pause menu no longer pauses the game for all players"). np2 trace: the in-level
// pause does NOT use the frame's mode 1 (that is the front end at boot). FUN_0020d400 (pause request
// session+0x21088 == 1) sets session(*0x2D45F0)+0x210C8 = 1, blocks game input ([*0x2D45E8]+0xAEC = 1), pauses the
// sound channels and opens the pause menu; the WORLD update FUN_001f1080 (EAX = world) returns at once while
// +0x210C8 is set. Co-op: the PLAY-mode call 0x20f7ff (E8 -> FUN_001f1080) goes through coop_thunk_world, which
// clears +0x210C8 for the world update only and sets it back - the world (AI, physics, our co-op step) keeps
// running while the menu (and the game's own input block) stays. Env COOP_NO_PAUSE=0 = off.
volatile uint32_t g_np_on, g_np_world_fn, g_np_runs;
// PAUSE BANK GATE (owner two-PC play 20261121: "the pause hang is still there"; joiner log 949-971; owner: "keep the
// gun ... and not pause the game while in the pause menu, it could cause desync"). Opening the pause menu pauses the
// sound and lets the weapon's sound bank go (fpguns\bg1_gk1.db + .WDD: the gun's SOUNDS, not its model). In co-op the
// world kept running under the menu and the sound-bank scheduler FUN_00147900 (run each frame by the sound update
// FUN_00150600) asked for that bank again at once; with little room its load was retried every 100 ms for 22 s and the
// menu's own page (PseMenu.bin) waited behind it - a pause menu that never came up. While the pause menu is up the
// scheduler now does nothing (the game's sound is paused then anyway); the world keeps running, and the bank loads as
// soon as the menu closes. Hook at the scheduler's entry (81 EC 18 01 00 00 = sub esp, 0x118, re-executed).
volatile unsigned long long g_pse_open_ms;
volatile uint32_t g_bank_deny, g_bank_resume;
// pb2 (owner two-PC play 20261121 on -83: "the host pause menu still hangs" - host 1128.6: the menu's page came 4.5 s
// late, 1204.5: 14.6 s, the gun bank bg1_gk1.db reopened every ~85 ms all along although the scheduler above was held):
// the bank's job was already in the game's file loader. The loader (0x1fbbb0, run on its own thread) walks its 10 job
// slots (0x13C bytes each) in a fixed order and works only on the FIRST pending one - the bank's slot comes before the
// menu page's, and its open / alloc kept failing and retrying, so the page never got its turn. While the pause menu is
// up, a slot that holds a sound-bank job (callback LAB_00141090 at +0x110, set by FUN_00147900) and is not in the middle
// of a read is passed over; the menu's page loads; the bank job carries on when the menu closes.
volatile uint32_t g_bank_cb, g_ld_cont, g_ld_read, g_ld_next, g_bank_slot_skips;
// MENU-ONLY PAUSE (owner two-PC play 20261122: "the pause button should only bring the menu, it should have zero effect on
// the current game logic and coop mode logic, it shouldn't analyze anything from the game sound and other assets").
// -92: the host's pause menu never came up (496 s until the mission failed): pausing freed the first-person gun and the
// running world asked for it again at once; that job held the loader slot the menu's page needed. And while the host
// was paused its enemy animation stopped (2388 anim calls sent before, none after): parts of the game test the paused
// flag (+0x210C8) outside the world update. The game's pause request (session +0x21088 = 1, run by FUN_0020d400 each
// frame: +0x210C8 = 1, every sound channel / music / stream paused, render flag, player input blocked; = 2 undoes it)
// is now, in a session, reduced to the input block alone: the pause menu opens (the front end does that itself) and
// takes the keys, and nothing of the game is paused, freed or reloaded. Unpause clears the block. The mission failed
// screen (g_coop_mission_failed) keeps the game's own pause. COOP_MENU_PAUSE=0 = off.
volatile uint32_t g_preq_resume;
// the two pieces of the game's pause kept in a session (FUN_0020d400 0x20d531 / 0x20d54f): the input devices' notice and
// the pause menu page; everything else there (paused flag, sound channels, music, streams, render flag) is left out
volatile uint32_t g_pp_fe, g_pp_in, g_pp_flag;

// SOUND ZONE fix (see k_file.cpp awd_merged_size_level): FUN_0013ef10's entry (push ebx; mov ebx,[0x2D0D60] - 7 bytes) jumps
// here first; for a LEVEL layout (ECX not 1 / 2: the sizes come from the level object) the enemy-weapon zone's size (level
// object +0x2FC) is raised to the merged bank's size, so the layout gives it the room and moves the later zones down.
// COOP_SOUND_ZONE=0 = off.
uint32_t awd_merged_size_level(int level, int stage);
void awd_premerge_all(void);
volatile uint32_t g_zone_ecx, g_zone_resume;
extern "C" void coop_zone_fix(void)
{
    if (g_zone_ecx >= 1 && g_zone_ecx <= 2) return;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, lv = 0;
    if (wld < 0x80000000 || wld >= 0x84000000 || !coop_safe_copy(&lv, wld + 0x5B2C, 4) || lv < 0x80000000 || lv >= 0x84000000) return;
    int level = *(volatile char *)(uintptr_t)(wld + 0x5AEC), stage = *(volatile char *)(uintptr_t)(wld + 0x5AED);
    // called every frame: the merged size is looked up once per level object / level / stage
    static uint32_t k_lv; static int k_level = -1, k_stage = -1; static uint32_t want;
    if (lv != k_lv || level != k_level || stage != k_stage) {
        k_lv = lv; k_level = level; k_stage = stage;
        uint32_t ms = awd_merged_size_level(level, stage);
        want = ms ? (ms + 0x7FF) & ~0x7FFu : 0;
        logf("sound zones: level %d stage %d - the enemy-weapon zone %#x, the merged bank %#x%s", level, stage,
             *(volatile uint32_t *)(uintptr_t)(lv + 0x2FC), ms, want > *(volatile uint32_t *)(uintptr_t)(lv + 0x2FC) ? " - raised" : "");
    }
    volatile uint32_t *zs = (volatile uint32_t *)(uintptr_t)(lv + 0x2FC);
    if (want && *zs < want) *zs = want;
}
__declspec(naked) void coop_thunk_zone()
{
    __asm {
        mov dword ptr [g_zone_ecx], ecx
        pushfd
        pushad
        call coop_zone_fix
        popad
        popfd
        push ebx
        mov ebx, dword ptr ds:[0x2D0D60]
        jmp dword ptr [g_zone_resume]
    }
}
void install_sound_zone_fix(void)
{
    static bool done; if (done) return; done = true;
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_SOUND_ZONE", e, sizeof e) && e[0] == '0') return;
    uint32_t a = xbe_va(0x0013EF10);
    uint8_t *c = (uint8_t *)(uintptr_t)a;
    static const uint8_t want[7] = {0x53, 0x8B, 0x1D, 0x60, 0x0D, 0x2D, 0x00};
    if (memcmp(c, want, 7) != 0) { logf("sound zones: FUN_0013ef10 bytes mismatch - zone fix not installed"); return; }
    g_zone_resume = a + 7;
    DWORD old = 0; VirtualProtect(c, 7, PAGE_EXECUTE_READWRITE, &old);
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_zone - (a + 5)); memcpy(c + 1, &rel, 4); c[5] = 0x90; c[6] = 0x90;
    VirtualProtect(c, 7, old, &old);
    logf("sound zones: zone fix installed at FUN_0013ef10 (the enemy-weapon zone follows the merged bank)");
}
