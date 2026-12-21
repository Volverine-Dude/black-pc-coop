// Co-op module (LAN): Stage 1 read bridge + Stage 2 marker demo (+ net hooks).
//
// BLACK is single-player only: no multiplayer session, lobby or netcode exists in the
// binary. LAN co-op is built on top of this loader as an additive module.
//
// Stage 1 (player bridge): FUN_001ec450 per-frame player update, this-call hook.
//   controller in ECX (prologue: push ebp / mov ebp,esp / and esp,-16 / sub esp,0x74 /
//   push ebx / mov ebx,ecx / mov eax,[ebx+0x8C]); +0x18 yaw, +0x1C pitch (deg),
//   +0xA0 pitch rate, +0xA4 yaw rate, +0xB8/+0xBC turn speeds (80/25 deg/s),
//   +0x8C = the player object pointer. Player object: +0xA0 exported position,
//   view matrix at +0xD0..+0x10C (rows +0xD0 left, +0xE0 up, +0xF0 forward, +0x100 eye).
//
// Stage 2 capture A: FUN_001df340, the raw entity spawn primitive (EDI = manager,
//   XMM0 = position, 7 stdcall stack args; ret 0x1C). Journals the game's own spawns.
// Stage 2 capture B: FUN_001eb440, the level-load driver, plus a loop-tail patch hook
//   between its two construction loops (FUN_001eb544). Only active with --coop-clone.
//
// Stage 2 route B (marker demo, --coop-listen N): the guest receives the other copy's
//   "PLAC" packets on UDP N and the port's Swap draws a colored dot at that world
//   position projected through the guest's camera (eye/player rows at +0x100/+0xD0/...);
//   the draw is a ColorFill on the host back buffer, so no game render state is touched.
#include "coop/coop_internal.h"
int coop_fp_bank_index(uint32_t W);   // coop_partner.cpp: our gun's player bank (index + 1) for the packet


extern "C" {

// ---- Module-wide state the naked thunks and the d3d draw path reach. ----
// Stage 1 telemetry socket + the other copy's packets (route B).
SOCKET g_coop_sock;          // the telemetry send socket (host role)
uint64_t g_coop_t0;   // coop-init tick: the epoch for --downed-at (the enemy-sync tick's own first call is ~52 s late)
SOCKET g_coop_listens;       // the marker receive socket (guest role)
sockaddr_in g_coop_target;

// The marker snapshot: position, freshness and the drawn rect (device.cpp).
volatile float g_coop_host_pos[3];
volatile float g_coop_host_yaw;   // the remote yaw (.deg, packet) for the showcase drive
volatile float g_coop_host_pitch; // the remote view pitch (deg) - input for the upper-body aim step
volatile float g_coop_host_pawnmat[15]; // packet v3: the remote pawn's +0x70..0xAC body block
volatile uint32_t g_coop_host_pawn_ok;  // 1 = pawnmat carries valid data this stream
// The world-register capture hook's channels (spawner identity hunt: FUN_001ce1f0).
volatile uint32_t g_regcap_body, g_regcap_ret, g_regcap_world;
volatile void *g_regcap_resume;
// Pilot 12b: the pawn-spawner capture channels (FUN_001df440 = the character/pawn
// factory found by the registration census: it built all 4 mgr g-slot bodies).
volatile uint32_t g_pawncap_mgr, g_pawncap_owner, g_pawncap_def, g_pawncap_ctx, g_pawncap_owner_slot;
// The factory's only caller = FUN_001af880 (call site 0x1af967, ret 0x30). The factory
// does not push EBP, so at our entry hook EBP = the requester's frame. Its post-call
// steps on the returned body (0x1af96c..): +0x10 = [ebp+0x28], +0x14 = (u8)[ebp+0x2c],
// +0x31C = [ebp+0x18], +0x2F0 = float [0x295cec]; plus [edi]++ (its spawn counter).
volatile uint32_t g_pawncap_ebp;
volatile void *g_pawncap_resume;
// Pilot 13c: the pose-redirect state. At the natural spawn #3 entry the pose
// globals (ctor-only sources of the body transform) are rewritten; the body lands
// at our chosen position and the registration hook adopts it as the LAN puppet.
volatile uint32_t g_regc_quiet = 0;   // 1 = the capture loggers skip logf (reads stay)
volatile uint32_t g_regcap_on = 0;    // 0 = do NOT install the register hook (viewmodel gate)
volatile uint32_t g_pawncap_on = 0;   // 1 = install the FUN_001df440 pawn capture hook
volatile uint32_t g_p13_on = 0;       // 1 = arm the spawn-#4 pose redirect
volatile float g_rematch_pos[3];
volatile uint32_t g_rematch_hit = 0;
// Pilot 13: the factory-redirect state. The ctor pose globals (read by FUN_001da4f0:
// 0x2ace70..0x2ace9c = rotation block, 0x2f4390 = the position quad) get written by
// the logger before the real ctor runs, so the natural spawn lands at OUR pose.
// Pilot 13b: the pawn factory call channels (EAX = mgr, stack args = owner + def,
// stdcall RET 8 - the callee cleans both pushes; returns the new body in EAX).
volatile uint32_t g_fact_mgr, g_fact_a1, g_fact_def, g_fact_ctx, g_fact_out;
volatile void *g_fact_fn = (volatile void *)0x001DF440;
volatile uint32_t g_pawncap_n = 0;   // natural pawn spawn counter (the def capture)
volatile uint32_t g_coop_host_seq;
volatile uint32_t g_coop_marker_on; // device.cpp marker gate (coop.h)
uint64_t g_coop_host_ms;
float g_coop_hTan, g_coop_vTan;
uint32_t g_coop_last_ctrl;   // the player controller (updated by the Stage 1 thunk)
// HIT SYNC queues (see coop_on_pellet)

uint64_t g_shot_in_ms[64];   // receive time per queued remote ray
ShotRay g_shot_out[64]; int g_shot_out_n;                // this player's rays -> network
ShotRay g_shot_in[64];  int g_shot_in_r, g_shot_in_w;    // remote rays -> clone
uint32_t g_shot_stats[5];   // sent, received, used by clone pellets, dropped stale, extra replays
void coop_shot_recv(const ShotRay *rays, int n);
void coop_shot_catchup(uint32_t body);
// DOWNED HEAD PITCH (owner 20261119: "the downed self made model aim too low breaking his rig"): the downed pose hung
// the head at 70 deg (the anim input "aim_pitch" + our spine bend, whose cap for a non-aiming pose is 35) - the rig
// folded. Now 30 (COOP_DOWNED_PITCH=<deg>): the clone, the self model and the pitch we send while downed.
float coop_downed_pitch(void)
{
    static float p = -1000.0f;
    if (p < -999.0f) { char e[16] = {0}; p = GetEnvironmentVariableA("COOP_DOWNED_PITCH", e, sizeof e) ? (float)atof(e) : 30.0f; }
    return p;
}
   // sp/tidx/tslot/part/w10/w11: build-missing (the joiner builds a host enemy its own spawner cannot make)   // bear: the host brain's aim bearing (+0x10 - +0x14, deg)   // tgt: 1 = the host player, 2 = the joiner (clone on the host)
// ENEMY IDENTITY (day 10, owner play 20261112_183200: "still having enemies syncing issue").
// Pairing by body ADDRESS only holds while both copies spawn in the same order. In Veblensk the
// enemies come from level triggers that fire when EACH copy's player gets there -> different
// order -> different addresses (pairing misses, a "pair" 79 m apart, 61 wrong kills, a crash).
// Stable identity: every natural spawn carries a spawn-point context pointer (the def capture's
// ctx, level data - the same value on both copies) and the spawned body keeps it at +0x31C. An
// enemy's id = (that ctx, its ordinal among the spawns of that ctx). Both copies build the table
// locally; the host's packets carry ids, and the joiner translates every host body address to ITS
// body with that id when the packet arrives - the rest of the sync keeps using local addresses.
   // part: the world part when it appeared; built: the joiner built it for a host enemy   // ms: when it appeared here   // killing: the joiner forced its hp to 0.01 for a host-ordered kill
EnId g_enid[48]; int g_enid_n;
 CtxWpn g_ctx_wpn[64]; int g_ctx_wpn_n; uint32_t g_ctx_wpn_w;
uint32_t g_class_objs[24]; int g_class_objs_n;   // the class (brain) objects seen as spawn owners
// TABLE SIZES (two-PC play 20261214, mission 3, owner: "a few enemies desync ... duplicates take time to spawn"): the
// spawn point table held 128 entries for the whole level; mission 3 uses more than 158 spawn points, the host passed 128
// near its 4th checkpoint (~1870 s). A spawn point with no entry has no counter -> every enemy from it was named #1, so an
// ENEMY MULTIPLIERS copy got its original's id on both copies: one death killed both bodies on the joiner, and the host
// kept sending the survivor (its id on the dead list) -> the joiner built it, killed it at once, every 2 s (24 builds).
// Now 1024 (COOP_SPAWN_CTX_MAX); the ledger 160 -> 512 (159 enemy spawner entries in that play alone). A full table logs.
g_spawn_ctx_t g_spawn_ctx[COOP_SPAWN_CTX_MAX]; int g_spawn_ctx_n;
g_spawn_pend_t g_spawn_pend[32]; int g_spawn_pend_n;
g_hmap_t g_hmap[48]; int g_hmap_n; uint32_t g_hmap_w;   // joiner: host body -> our body
g_idhost_t g_idhost[48]; uint32_t g_idhost_w;   // joiner: enemy id -> the host's CURRENT body (latest enemy packet)
// THE SPAWN-COUNT LEDGER (two-PC play 20261115 #15): the per-index spawn counts die at every part advance
// (the new part's re-index starts at 0 - the play: the host spawned part 4's enemies 0.1 s BEFORE its
// advance to part 5, and the joiner never learned them), and the CLSP tag (the LIVE world part) blocks
// the counts whenever one copy has advanced while the other's table still lags. The ledger keeps every
// counted spawn by SPAWNER OBJECT + the world part it was counted in; CLSP carries the ledger, and the
// gate / the catch-up look the host's count up by OUR spawner's object + OUR indexed part. The object
// addresses are the same on both copies; the part stamp defeats the slot-reuse aliasing. Cleared at
// every level load / restart (coop_enid_reset).
g_sp_led_t g_sp_led[COOP_SP_LED_MAX]; int g_sp_led_n;
g_sp_host_led_t g_sp_host_led[COOP_SP_LED_MAX]; int g_sp_host_led_n;
int32_t g_sp_idx_part = -9;   // the world part our spawn table was indexed from
// KILL DIRECTION (play 20261113_191753: "enemies' death animation knockback is not synced to the joiner"):
// the joiner's forced kill shot flew from the host's clone to the victim -> the ragdoll / death fell away
// from the clone, not from the real killer. The host remembers every enemy's LAST hit (the damage call's
// arg 1 = hit point, arg 2 = shot direction - kd1) and sends it with the death ("CLKD"); the joiner's kill shot
// then comes along that direction through that point.
   // cause 1 bullet, 2 blast (vt+0x2C args)
LastHit g_lasthit[32]; uint32_t g_lasthit_w;
   // cause 1 bullet, 2 blast, 3 melee
   // "CLML": the joiner's melee hit on a host enemy
MeleeMsg g_ml_out[4]; int g_ml_out_n;
MeleeMsg g_ml_in[8]; int g_ml_in_n;
uint32_t g_ml_stats[3];   // sent, applied, dropped
KillDir g_killdir[16]; uint32_t g_killdir_w;       // host: recent deaths with their last hit; joiner: received
volatile uint32_t g_bk_fn, g_bk_this, g_bk_a[7], g_bk_esp;
__declspec(naked) void coop_thunk_blast_kill()   // (body->vt+0x2C)(7 args), thiscall, RET 0x1C
{
    __asm {
        pushad
        mov dword ptr [g_bk_esp], esp
        push dword ptr [g_bk_a + 24]
        push dword ptr [g_bk_a + 20]
        push dword ptr [g_bk_a + 16]
        push dword ptr [g_bk_a + 12]
        push dword ptr [g_bk_a + 8]
        push dword ptr [g_bk_a + 4]
        push dword ptr [g_bk_a]
        mov ecx, dword ptr [g_bk_this]
        call dword ptr [g_bk_fn]
        mov esp, dword ptr [g_bk_esp]
        popad
        ret
    }
}
uint32_t g_dead_ids[64]; uint32_t g_dead_w;      // host: ids whose enemy is gone (ring, sent with CLEN); joiner: the received copy
uint32_t coop_enid_of(uint32_t body)
{
    for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].body == body) return g_enid[i].id;
    return 0;
}
uint32_t coop_enid_local(uint32_t id)
{
    if (!id) return 0;
    for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].id == id) return g_enid[i].body;
    return 0;
}
uint32_t coop_host_to_local(uint32_t host)      // joiner: a host body address from any packet -> our body (0 )
{
    for (int i = 0; i < g_hmap_n; i++) if (g_hmap[i].host == host) return g_hmap[i].local;
    return 0;
}
// joiner crash 20261201 (two-PC play on -140, level_04 part 6, AV 0x988d6 in the CLAS snapshot fix): the host spawned three
// enemies on REUSED body addresses (801e4c60 / 801e53e0 / 801e62e0, host 859.303) and its animation snapshot reached the
// joiner 40 ms later, before the enemy packet naming them - the map still sent those addresses to the bodies of the enemies
// that had used them before, and the new enemies' clips went to the wrong puppets (a clip outside its set -> the null clip).
// The animation paths take a link only when the LATEST enemy packet named this host body as the enemy our body carries now.
uint32_t coop_host_to_puppet(uint32_t host)
{
    for (int i = 0; i < g_hmap_n; i++) if (g_hmap[i].host == host) {
        if (g_hmap[i].seq != g_en_host_seq || !g_hmap[i].local || !g_hmap[i].id) return 0;
        return coop_enid_of(g_hmap[i].local) == g_hmap[i].id ? g_hmap[i].local : 0;
    }
    return 0;
}
// every private link we put on a puppet body, with the class object it replaced (ar3: a spawner
// re-spawned with the dead body's +0x324 as the new enemy's brain = OUR private copy -> joiner AV
// 0x69955 in the renderer). Released (class put back) whenever that enemy ends.
g_pl_t g_pl[48]; int g_pl_n;
g_pl_all_t g_pl_all[128]; uint32_t g_pl_all_w;   // every private link ever made this level (never removed)
void coop_pup_note(uint32_t body, uint32_t link, uint32_t orig)
{
    if (link && orig) { bool have = false; for (int i = 0; i < 128; i++) if (g_pl_all[i].link == link) { have = true; g_pl_all[i].orig = orig; }
                        if (!have) { g_pl_all[g_pl_all_w & 127].link = link; g_pl_all[g_pl_all_w & 127].orig = orig; g_pl_all_w++; } }
    for (int i = 0; i < g_pl_n; i++) if (g_pl[i].body == body) { g_pl[i].link = link; if (orig) g_pl[i].orig = orig; return; }
    if (g_pl_n < 48) { g_pl[g_pl_n].body = body; g_pl[g_pl_n].link = link; g_pl[g_pl_n].orig = orig; g_pl_n++; }
}
void coop_pup_release(uint32_t body, const char *why)
{
    for (int i = 0; i < g_pl_n; i++) {
        if (g_pl[i].body != body) continue;
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)(body + 0x324);
        if (cur == g_pl[i].link && g_pl[i].orig >= 0x80000000 && g_pl[i].orig < 0x84000000) {
            *(volatile uint32_t *)(uintptr_t)(body + 0x324) = g_pl[i].orig;
            static int rl;
            if (rl++ < 80) logf("coop: enemy sync: %08x class link put back %08x -> %08x (%s)", body, cur, g_pl[i].orig, why);
        }
        g_pl[i] = g_pl[--g_pl_n];
        return;
    }
}
// PUPPETS BACK BEFORE A TEARDOWN (pt183, two-PC play 20261208 on -183, joiner AV 0x1a6c11 in mission 3: the AI ran a brain
// whose action pointed into the level before). Every enemy puppet carries OUR private class link (+0x324) while it lives;
// the level prepare forgot them (coop_enid_reset, g_pl_n = 0) without putting the real class back, so the game tore the
// old level down - a restart or a level change - through our copies, and live puppet bodies stayed in the AI manager's
// active pawn list with no pool entry (+0x344 = 0, "brain guard ... no +0x344 component" every frame; st3: 801e75a0
// 0.5 s after a pause RESTART). When a later spawn took such a body, the AI ran its stale brain. The real classes go back
// on every puppet first: at a restart, the shared level exit, a quit / RETURN TO LOBBY / the session end, and as a backstop
// at the next level prepare. COOP_PUP_RELEASE_ALL=0 = off.
// st4: the release alone was not enough - in the same frame, before the game's restart took effect, the enemy sync made the
// puppets again (new private links). From the release until the next level prepare nobody is made a puppet (g_pup_hold).
volatile int g_pup_hold;
void coop_pup_release_all(const char *why)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_PUP_RELEASE_ALL", e, sizeof e) && e[0] == '0'); }
    if (!on) return;
    g_pup_hold = 1;
    {   // fl2 (two missions back to back): the SELF MODEL's and the CLONE's private links stayed too - both copies then ran
        // the self model's class (801452c0) every frame on a body with no pool entry for the whole next mission
        struct { uint32_t body, link, src; const char *who; } own[2] = {{g_coop_self_body, g_self_link, g_self_link_src, "the self model"},
                                                                       {g_p10_gdst, g_aim_link, g_aim_link_src, "the clone"}};
        for (auto &o : own) {
            uint32_t cur = 0;
            if (o.body < 0x80000000 || o.body >= 0x84000000 || !o.link || o.src < 0x80000000 || o.src >= 0x84000000) continue;
            if (!coop_safe_copy(&cur, o.body + 0x324, 4) || cur != o.link) continue;
            *(volatile uint32_t *)(uintptr_t)(o.body + 0x324) = o.src;
            // fl3: the joiner's self model (the kill shots' shooter) still had its class ATTACHED in the next mission ("brain
            // guard ... 801452c0" every frame) - the game's own detach (agent vt+8 FUN_001cc980, ECX = the agent: what a body
            // that lets its brain go calls) lets the class agent go now
            uint32_t avt = 0, dfn = 0; uint8_t att = 0;
            if (coop_safe_copy(&avt, o.src, 4) && avt == 0x0028BEF0 && coop_safe_copy(&dfn, avt + 8, 4) && dfn == 0x001CC980 &&
                coop_safe_copy(&att, o.src + 0x88, 1) && att) {
                extern volatile uint32_t g_fs2_agent, g_fs2_fn; void coop_thunk_agent_detach();
                g_fs2_agent = o.src; g_fs2_fn = dfn; coop_thunk_agent_detach();
            }
            logf("coop: enemy sync: %s - %s %08x gets its real class %08x back (private link %08x; agent attached %u -> %u)", why, o.who, o.body, o.src, o.link,
                 att, *(volatile uint8_t *)(uintptr_t)(o.src + 0x88));
        }
    }
    if (!g_pl_n) return;
    int n = 0, total = g_pl_n;
    for (int i = 0; i < g_pl_n; i++) {
        uint32_t b = g_pl[i].body;
        if (b < 0x80000000 || b >= 0x84000000) continue;
        uint32_t cur = 0;
        if (!coop_safe_copy(&cur, b + 0x324, 4)) continue;
        if (cur == g_pl[i].link && g_pl[i].orig >= 0x80000000 && g_pl[i].orig < 0x84000000) { *(volatile uint32_t *)(uintptr_t)(b + 0x324) = g_pl[i].orig; n++; }
    }
    g_pl_n = 0;
    g_pup_hold = 1;
    logf("coop: enemy sync: %s - the real class link put back on %d of %d puppet(s) before the level goes; no new puppets until the next level prepare", why, n, total);
}
bool coop_enid_is_killing(uint32_t body)
{
    for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].body == body && g_enid[i].killing) return true;
    return false;
}
void coop_enid_mark_killing(uint32_t body)
{
    for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].body == body) g_enid[i].killing = 1;
    // tg5: the flag was set while hp was still 100 (the kill shot lowers it later) and the liveness test
    // "killing && hp > 1" then read that as "a new enemy took the slot" - the kill was dropped as done
    // and the spawner behind it never spawned again. The hp goes to 0.01 at the ORDER.
    if (body >= 0x80000000 && body < 0x84000000) {
        float hp = *(volatile float *)(uintptr_t)(body + 0x2F0);
        if (hp > 0.01f) *(volatile float *)(uintptr_t)(body + 0x2F0) = 0.01f;
    }
}
void coop_enid_reset(void)
{
    coop_pup_release_all("level prepare (backstop)");
    g_pup_hold = 0;   // the new level's enemies may be made puppets
    g_enid_n = 0; g_spawn_ctx_n = 0; g_spawn_pend_n = 0; g_hmap_n = 0; g_hmap_w = 0; g_class_objs_n = 0; g_pl_n = 0; memset(g_pl_all, 0, sizeof g_pl_all); g_pl_all_w = 0; memset(g_idhost, 0, sizeof g_idhost); g_idhost_w = 0; g_coop_mission_failed = 0;
    g_sp_led_n = 0; g_sp_host_led_n = 0; g_sp_idx_part = -9;   // the spawn-count ledger: a reload recycles the object addresses
    memset(g_dead_ids, 0, sizeof g_dead_ids); g_dead_w = 0;
}
void coop_enid_update(uint32_t pobj);
int coop_logic_list(int k, uint32_t *arr);   // the class list k of the level logic table (count + array)
// coop_in_mission() is declared in coop.h (the action guard's gate uses it)
void coop_enemy_recv(const EnemyRec *e, int n);
void coop_enemy_send(uint32_t pobj, uint32_t seq);
void coop_enemy_tick(uint32_t pobj);
   // tp: the clone's chest on the host when the shooter targets it (tok 1)
// play 20261111_201304: arg 2 ("part") is a POINTER to a vec4 (FUN_001ed990 scales it at
// 0x1edb5f -> FUN_00011a70, movaps [edx]); the host's value 0343faf0 was host-process memory
// and the joiner crashed reading it. It now travels as a 16-byte copy (pvec, pvec_ok).
   // phase 3: host hit on the joiner's clone
void coop_hit_recv(const HitMsg *h, int n);
HitMsg g_hit_out[16]; int g_hit_out_n;
uint32_t g_hit_stats[3];   // sent, received, applied
void coop_hit_apply(uint32_t pobj);
// EXPLOSION / MELEE relay (day 9): non-bullet hits on the joiner's clone (host) -> the
// joiner's player. slot = the damage vtable offset (0x2C generic/explosion, 7 args;
// 0x48 directional/melee, 4 args) - the SAME slot on the player's own vtable takes the
// same arguments. Pointer args travel as 32-byte copies (ptrmask); game OBJECT args
// (objmask) travel as addresses and are remapped on the joiner (host clone -> our
// player, host player -> our clone-of-host, an enemy -> the same-address puppet).

XdMsg g_xd_out[4]; int g_xd_out_n;
// EXPLOSION RELAY "CLEX" (destructible sync, day 9): every explosion (FUN_001e0970 - grenades,
// rockets, destructibles) is captured where it happens and replayed on the other copy. owner_kind:
// 0 = same address there, 1 = the sender's player (-> the receiver's clone), 2 = the sender's clone
// (-> the receiver's player). Pointer args travel by value (centre, dir).

ExMsg g_ex_out[4]; int g_ex_out_n;
ExMsg g_ex_in[8]; int g_ex_in_n;
uint32_t g_ex_stats[4];   // sent, received, replayed, duplicates dropped/skipped
void coop_ex_apply(uint32_t pobj);
float g_ex_all[64][3]; uint32_t g_ex_all_n;   // every explosion centre seen here (local or replayed; any role)
XdMsg g_xd_in[8]; int g_xd_in_n;
uint32_t g_xd_stats[3];   // queued (host) / received / applied (joiner)
void coop_xd_apply(uint32_t pobj);
void coop_xd_test(void);
void coop_stealth_test(void);
void coop_kill_test(void);   // coop_combat.cpp: COOP_KILL_TEST (host test)
void coop_ai_recv(const uint8_t *p, int len);

PupArm g_pup_arm[16]; int g_pup_narm;   // joiner: each puppet's last good weapon (enemy sync fills, weapon guard reads)
bool coop_crosshair_point(uint32_t obj, float out[3], float *dist);
void coop_squad_donor_step();   // squad donor (lobby step 4, part 3)
void coop_load_recv(uint32_t seq);   // the loading barrier (day 15)
void coop_checkpoint_section();      // a checkpoint section began (day 15)
void coop_part_step();
// HEARTBEAT (two-PC play 20261117 -25, mission 6: an in-engine CUTSCENE longer than 20 s - neither copy sends its
// player state while not in play, both quit with "no partner state for 20 s" = CONNECTION LOST). Any packet from the
// partner counts as alive; "CLHB" goes out once a second from the play tick, cutscenes included.
uint64_t g_peer_alive_ms;
void coop_heartbeat_send(void);   // "CLHB" once a second - from the play tick AND the video poll
void coop_tl_teleport(const float *from, const float *to, const char *why);
void coop_tl_dump(const char *why);
void coop_hr_log(const char *why);               // a level part the partner has and we do not (playtest #4)
void coop_hm_hit(uint32_t enemy, int who);   // HIT MARKER (owner 20261115): who 1 = the host player, 2 = the joiner
volatile int g_coop_teardown;        // the session ended inside a level: the level is being quit (until the next load)
uint32_t g_jhit_n; float g_jhit_dmg;   // host: the JOINER clone's hits on enemies / their damage (playtest #6)
uint32_t g_own_brains[4]; int g_own_brains_n;   // the brains our own spawn popped (the clone, the self model)
uint32_t g_cp_sec, g_cp_peer_sec;    // level-part sections started since the level load: ours / the partner's highest
int32_t g_cp_part = -1;              // the world's part (+0x5AF0) when our section last started (-1 = not seen yet)
int32_t g_cp_peer_part = -1;         // the partner's world part ("CLPA"), -1 = none yet this level
uint32_t g_peer_area[2];             // the partner's CURRENT AREA id (world+0x5CA8/+0x5CAC, rides in CLPA)
uint64_t g_peer_area_ms;             // when it arrived (the adopt after a teleport: fresh < 2 s)
uint64_t g_cp_area_sent_ms;          // our last area-id CLPA send (the area-change rate limit)
bool g_adv_lag;                      // our part advanced to one the partner already had: the partner went first
uint32_t g_cp_gen;                   // bumped by every level prepare that restarts the part bookkeeping (a new level AND a restart)
uint64_t g_part_ms;                  // when our last section (level part) was set up
// Two-PC play 20261115 #8 (mission 3, level id 5): the ADVANCE (world part + 1) came 15-22 s before the SECTION start
// there, and the new part's spawners ran in between - with the tables dropped at the advance both copies spawned on
// their own. Now the tables are indexed again as soon as the advance has loaded, the counts of the objects still listed
// are kept on a re-index of the same part, and the packets carry TAG = (world part << 9) | list size instead of the
// section number: the copies use each other's counts only on the same part with the same list.
int32_t coop_world_part()
{
    uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    return (W >= 0x80000000 && W < 0x84000000) ? *(volatile int32_t *)(uintptr_t)(W + 0x5AF0) : -1;
}
uint32_t coop_sync_tag(int n) { return ((uint32_t)(coop_world_part() & 0x7F) << 9) | ((uint32_t)n & 0x1FF); }
float g_cp_tpos[3]; bool g_cp_tpos_ok;
uint32_t g_fj_obj; uint64_t g_fj_ms;   // host: the last trigger its test fired at the JOINER's feet
uint64_t g_part_by_joiner_ms;        // host: when a level-part switch was requested by the JOINER's position (its trigger test pass)
float g_part_by_joiner_at[3];   // where the last synced trigger stands (who reached it: the closer player)
void coop_cp_recv(const uint8_t *raw, int len);
void coop_real_cp_recv(const uint8_t *raw, int len);
void coop_real_cp_step();
void coop_hm_recv(const uint8_t *raw, int len);
void coop_hm_step();
volatile uint64_t g_cp_popup_ms;      // when this copy last showed the checkpoint popup (coop_loc_lookup)
int g_cp_who; uint64_t g_cp_ms;   // who fired the last trigger (1 host, 2 joiner) and when
uint16_t g_cp_req_id[8]; uint64_t g_cp_req_ms[8]; int g_cp_req_w;   // joiner: its recent own requests
void coop_quit_recv();               // the partner left the session (day 15)
void coop_quit_step();
void coop_exit_recv(const uint8_t *raw, int len);   // the shared level exit (day 15)
void coop_exit_step(uint32_t obj);
void coop_exit_reset();
void install_exit_sync();
extern volatile uint32_t g_exit_by_joiner;
void coop_load_keepalive();
uint32_t __stdcall coop_load_gate(uint32_t world);
extern volatile uint32_t g_orig_load;
extern uint32_t g_load_seq;   // level loads started (the loading barrier counts them)
bool coop_spawn_own(const float *at, const char *where);   // the clone as its own entity (step 4, part 4)
bool coop_own_spawn_on();
bool coop_safe_copy(void *dst, uint32_t src, size_t n);
void coop_downed_test_fire(uint32_t pobj);
void coop_update_gates(void);
void coop_downed_lifestate(void);
void coop_aggro_log(void);
void coop_free_class_slot(uint32_t body, uint32_t src, uint32_t priv, const char *who);
uint32_t coop_clone_link_from_snap(uint32_t body);
bool coop_src_freed(uint32_t src);
void coop_retire_step(uint32_t me);
uint32_t g_freed_src[4];   // class agents handed back by coop_free_class_slot (this level)
void coop_clone_gunshot(void);
EnemyRay g_enray_out[64]; int g_enray_out_n;          // host: this frame's enemy pellets
EnemyRay g_enray_in[128]; uint64_t g_enray_ms[128]; int g_enray_r, g_enray_w;   // joiner
uint32_t g_enray_stats[5];   // sent, received, used by puppets, puppet pellets without a ray, rays shifted onto us
bool is_enemy(uint32_t b, uint32_t pobj);
extern volatile uint64_t g_cp_forced_enter_ms;   // coop_part_step: our own enter request (+0x5AE8 = 2)
uint32_t enemy_slots(uint32_t out[16]);
uint32_t g_kill_dbg_victim; int g_kill_dbg_dmg;
ShotRay g_kill_ray; int g_kill_ray_on;   // enemy sync: one forced pellet (see coop_enemy_tick)
uint32_t g_clone_rec = 0;    // the fresh-construct clone record (the tail sets it)
uint32_t g_real_rec = 0;     // unit0, the real soldier (the tail sets it)

// Stage 2 capture/pilot globals (unchanged since the earlier rounds).
volatile float g_spawn_xmm[4];
volatile uint32_t g_spawn_edi;
volatile uint32_t g_spawn_args;
volatile uint32_t g_level_resume;
volatile uint32_t g_loop_resume;
volatile uint32_t g_level_obj;
volatile uint32_t g_level_frame;
volatile uint32_t g_s2_a1, g_s2_a2, g_s2_a3, g_s2_a4;
volatile void *g_s2_fn;
volatile uint32_t g_s2_alloc_size, g_s2_alloc_ret;
// The world-register thunk's channels (pilot 11: FUN_001ce1f0 = stdcall RET 0x4;
// EAX = the body, stack arg = the world value; the callee cleans its arg).
volatile uint32_t g_wreg_body, g_wreg_world;
volatile void *g_wreg_fn = (volatile void *)0x001CE1F0;   // FUN_001ce1f0 (game .text is flat-mapped)
volatile bool g_coop_clone;
// The clone's drawn world position (set when the clone lands; the overlay tracks it).
extern "C" volatile float g_coop_clone_pos[3];
volatile float g_coop_clone_pos[3] = {0, 0, 0};
volatile float g_gunmark[12];
volatile int g_gunmark_on;
volatile float g_gunmodel[30];
volatile float g_clone_mvp[16];
volatile int g_clone_mvp_ok;
extern "C" volatile uint32_t g_coop_clone_on;
volatile uint32_t g_coop_clone_on = 0;
}   // extern "C"
// (end of the former extern "C" block)


constexpr uint32_t kSite = 0x001EC450;      // FUN_001ec450, player update (this-call)
constexpr uint32_t kSpawnSite = 0x001DF340; // FUN_001df340, entity spawn
constexpr uint32_t kLevelSite = 0x001EB440; // FUN_001eb440, level-load driver
constexpr uint32_t kLoopTailSite = 0x001EB544;

const uint8_t kSpawnExpect[12] = {0x8B, 0x87, 0xB4, 0x79, 0x00, 0x00, 0x8B, 0x8F, 0xB8, 0x79, 0x00, 0x00};
const uint8_t kLevelExpect[5] = {0x55, 0x8B, 0x6C, 0x24, 0x08};
const uint8_t kLoopTailExpect[5] = {0x8B, 0x45, 0x34, 0x33, 0xFF};

uint32_t g_coop_resume, g_spawn_resume, g_level_out, g_loop_out, g_interp_out;
uint32_t g_coop_calls, g_coop_log_every = 120;
std::atomic<uint32_t> g_spawn_calls{0};
float cpu_of(uint32_t addr) { return *(float *)(uintptr_t)addr; }

// Naked helpers used from the bodies above (the Stage 2 pilot's queue/register).
void stage2_queue_loop();
void stage2_wreg();


// ---- Pilot 10: lazy group-body clone. The level-load tail is TOO EARLY: the
// external slot array (ptr value at mgr+0x79BC) is still all-null at that point;
// the enemy groups fill during gameplay (their bodies spawn on activation). So
// this runs per frame until the first live slot appears, then clones ONCE.
// v1's crash was a wrong-address write (mgr+0x79CC, an unrelated field); the
// registration here goes into the external array only. ----
void coop_thunk_wreg();    // pilot 11: EAX = body, push world, CALL FUN_001ce1f0
void coop_thunk_regcap();  // pilot 12: FUN_001ce1f0 entry capture (body/ret/world)
void coop_thunk_pawncap(); // pilot 12b: FUN_001df440 pawn-def capture
void coop_thunk_factory(); // pilot 13b: call the pawn factory
uint32_t g_p10_done = 0;   // 0 = waiting, 1 = cloned + registered
uint32_t g_p10_tries = 0;
uint32_t g_p10_gdst = 0;   // the registered clone body (the observer reads it)
// SELF MODEL (owner, play 20261114_005119: "while in spectator mode, the downed player cant see his model
// crouching"): the local player is first-person only - BLACK has no body for it. A second chained factory
// pawn, LOCAL ONLY on each copy, stands for our own player: parked out of sight while we are up, crouched
// head-down at the spot where we went down while we are downed. It is no enemy (no id, no sync, no AI,
// no damage, never recycled/retired). Env COOP_SELF_MODEL=0 = off. Read by the perception thunk too.
extern "C" volatile uint32_t g_coop_self_body;
volatile uint32_t g_coop_self_body = 0;
uint32_t g_self_link, g_self_link_src;
float g_self_park[3];
bool coop_is_self(uint32_t b) { return b && b == g_coop_self_body; }
// Pilot 13e: the factory-replay def cache (the last natural spawn's full def,
// captured by coop_log_pawn_def — the runtime links are refreshed from a live def,
// never stale), plus the replay state.
volatile uint32_t g_defcache[16] = {};

// WEAPON MODEL SYNC (owner: "his weapon model should sync with his player").
// swap97: D-pad RIGHT switches the player's weapon; a weapon object's FIRST BYTE is its
// type (SMG 8, pistol 13). Body weapon array [body+0x298]: [0] primary, [4] secondary;
// the inventory (body+0x278) slot list +0x20 holds the same pointers, count (char)+0x42,
// current +0x28/+0x24, index +0x43. The clone has ONE weapon (SMG), the player two.
//   FUN_001cee10(body, typeIdx, flag) stdcall RET 0x0C, EDI = ECX = *0x2D12D0 (weapon
//     pool mgr; pool entries 0x110) = the weapon FACTORY (ctor 0x1da5e5, secondary
//     0x1deeef) -> returns the new weapon object;
//   FUN_001c2690(ECX = inventory, EDX = weapon) fastcall plain RET = EQUIP.
volatile uint32_t g_wf_body, g_wf_type, g_wf_inv, g_wf_out, g_wf_fn, g_eq_inv, g_eq_w, g_eq_fn;
void coop_thunk_wfactory();
volatile float g_coop_step_ms;   // how long our last player update took (the hitch log)
extern "C" void coop_on_player_update(uint32_t ctrl)
{
    {   // HITCH LOG (owner 20261130: "some fps drops when entering a new level stream"): a gap over 60 ms between two of our
        // player's updates is logged with the world part and how long our own last update took (COOP_HITCH_LOG=0 = off)
        static int hl = -1; if (hl < 0) { char e[8] = {0}; hl = !(GetEnvironmentVariableA("COOP_HITCH_LOG", e, sizeof e) && e[0] == '0'); }
        static LARGE_INTEGER fq, last; static uint32_t nh;
        LARGE_INTEGER t; QueryPerformanceCounter(&t);
        if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
        if (hl && last.QuadPart && g_coop_t0) {
            double ms = (double)(t.QuadPart - last.QuadPart) * 1000.0 / (double)fq.QuadPart;
            // owner (two-PC play 20261201 on -142): "the joiner having hitches again in some area" - no gap over 60 ms was logged;
            // the threshold is 35 ms now (two frames lost at 60 fps), with the joiner position for the area
            if (ms > 35.0 && ms < 30000.0 && nh++ < 400) {
                uint32_t w = *(volatile uint32_t *)(uintptr_t)0x2D45D4; int part = -1;
                if (w >= 0x80000000 && w < 0x84000000) part = *(volatile int *)(uintptr_t)(w + 0x5AF0);
                float pp[3] = {0, 0, 0}; if (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) { uint32_t pb = *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C); if (pb >= 0x80000000 && pb < 0x84000000) coop_safe_copy(pp, pb + 0xA0, 12); }
                logf("coop: hitch: %.0f ms between two player updates (world part %d at %.1f %.1f %.1f; our last update took %.1f ms, piece queue %d)", ms, part, pp[0], pp[1], pp[2], g_coop_step_ms, g_ph_in_n_pub);
            }
        }
        last = t;
    }
    LARGE_INTEGER step_t0; QueryPerformanceCounter(&step_t0);
    struct StepTimer { LARGE_INTEGER t0; ~StepTimer() { LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f); g_coop_step_ms = (float)((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart); } } step_timer{step_t0};
    coop_pause_gate();   // co-op: our pause menu holds our player's update
    uint32_t n = ++g_coop_calls;
    if (ctrl < 0x10000 || ctrl >= 0x84000000) return;
    g_coop_last_ctrl = ctrl;
    coop_update_gates();   // HUD / viewmodel gates (downed, or --hide-test stages)
    coop_downed_lifestate();   // a downed player is "not alive" to the AI (enemies drop it)
    {   // phase 3 diagnostics: the local player's health changes
        uint32_t po = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
        coop_track_max_hp(po);
        static float last_hp = -1.0f;
        if (po >= 0x80000000 && po < 0x84000000) {
            float hp = *(volatile float *)(uintptr_t)(po + 0x2F0);
            if (hp != last_hp) {
                static int hl;
                if (hl++ < 60 && last_hp >= 0.0f) logf("coop: PLAYER %08x health %.1f -> %.1f", po, last_hp, hp);
                last_hp = hp;
            }
        }
    }

    // Route B: consume the guest-side socket's packets each frame (non-blocking).
    // Packet v3 (magic 0x434C4151, 96 bytes): + the sender's PAWN body block
    // (+0x70..+0xAC = rotation cols + translation + the 4th float) so the receiving
    // side's puppet stands at the remote player's ACTUAL maintained pawn spot with
    // the remote's body orientation - no invented floor offsets.
    if (g_coop_listens != INVALID_SOCKET) {
        struct { uint32_t magic, seq, ctrl, obj; float yaw, pitch, pos[3], pawnmat[15]; uint32_t downed; double tms; uint32_t anim, bleed, revive; } pkt;   // tms: the sender's clock (ms, QPC) - interpolation; anim: 1 sprint, 2 reload
        static uint32_t pkts;
        for (;;) {
            sockaddr_in from{};
            int fl = sizeof from;
            static union { uint8_t raw[65536]; uint32_t magic; } buf;   // CLAI packets reach tens of KB
            int r = recvfrom(g_coop_listens, (char *)buf.raw, sizeof buf.raw, 0, (sockaddr *)&from, &fl);
            if (r < 4) break;
            g_peer_alive_ms = GetTickCount64();
            if (buf.magic == 0x42484C43) continue;   // "CLHB" heartbeat
            if (buf.magic == 0x54484C43 && r >= 12) {             // "CLHT" host-decided hits on our player (phase 3)
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 16 && r >= (int)(12 + n * sizeof(HitMsg)))
                    coop_hit_recv((const HitMsg *)(buf.raw + 12), (int)n);
                continue;
            }
            if (buf.magic == 0x49414C43 && r >= 12) {             // "CLAI" host enemy AI-state mirror
                coop_ai_recv(buf.raw, r);
                continue;
            }
            if (buf.magic == 0x44584C43 && r >= 12) {             // "CLXD" host explosion / melee hits on our player
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 4 && r >= (int)(12 + n * sizeof(XdMsg)))
                    for (uint32_t i = 0; i < n && g_xd_in_n < 8; i++) {
                        memcpy(&g_xd_in[g_xd_in_n++], buf.raw + 12 + i * sizeof(XdMsg), sizeof(XdMsg));
                        g_xd_stats[1]++;
                    }
                continue;
            }
            if (buf.magic == 0x51544C43 && r >= 12) {             // "CLTQ" the joiner's trigger requests (each sent 3 times)
                uint32_t qn = *(const uint32_t *)(buf.raw + 4), cnt = *(const uint32_t *)(buf.raw + 8);
                uint32_t qsec = cnt >> 16; cnt &= 0xFFFF;   // the joiner's level-part section: its indices are only ours when equal
                static uint32_t last_seq = 0xFFFFFFFF;
                if (g_cfg.coop_role == 1 && qn != last_seq && qsec == coop_sync_tag(g_trig_n_kept) && cnt <= 256 && r >= (int)(12 + cnt * 2)) {
                    last_seq = qn;
                    for (uint32_t i = 0; i < cnt && g_trig_req_in_n < 512; i++) g_trig_req_in[g_trig_req_in_n++] = ((const uint16_t *)(buf.raw + 12))[i];
                }
                continue;
            }
            if (buf.magic == 0x4A504C43 && r >= 12) { coop_pj_recv(buf.raw, r); continue; }   // "CLPJ" the peer's rockets
            if (buf.magic == 0x55504C43) { coop_pickup_recv(buf.raw, r); continue; }
            if (buf.magic == 0x52444C43) { coop_drop_recv(buf.raw, r); continue; }   // "CLDR" a mirrored drop   // "CLPU" the peer collected an item
            if (buf.magic == 0x424F4C43 && r >= 8) { coop_ob_recv(buf.raw, r); continue; }   // "CLOB" the host's objective node actions
            if (buf.magic == 0x54524C43 && r >= 12) {   // "CLRT" the host restarted (+ its checkpoint for a CONTINUE)
                uint32_t sn = r >= 16 ? *(const uint32_t *)(buf.raw + 12) : 0;
                coop_rt_apply(*(const uint32_t *)(buf.raw + 4), *(const uint32_t *)(buf.raw + 8), sn && 16 + (int)sn <= r ? buf.raw + 16 : nullptr, sn && 16 + (int)sn <= r ? (int)sn : 0);
                continue;
            }
            if (buf.magic == 0x4E504C43 && r >= 16) { coop_hb_recv(buf.raw, r); continue; }   // "CLPN" the host's level part beacon (hot join part catch-up)
            if (buf.magic == 0x464D4C43 && r >= 4) { coop_mf_apply(); continue; }   // "CLMF" mission failed (both downed)
            if (buf.magic == 0x524C4C43 && r >= 8) { coop_load_recv(*(const uint32_t *)(buf.raw + 4)); continue; }
            if (buf.magic == 0x54514C43) { coop_quit_recv(); continue; }   // "CLQT" the partner left the session
            if (buf.magic == 0x53484C43) { coop_hot_spect_recv(); continue; }   // "CLHS" the hot joiner spectates
            if (buf.magic == 0x47484C43 && r >= 20) { coop_hot_go_recv(buf.raw, r); continue; }   // "CLHG" the host: join now
            if (buf.magic == 0x50434C43 && r >= 20) { coop_cp_recv(buf.raw, r); continue; }   // "CLCP" the partner's level-part section
            if (buf.magic == 0x41504C43 && r >= 16) {   // "CLPA" the partner's world part + its CURRENT AREA id
                int32_t pp; memcpy(&pp, buf.raw + 4, 4);
                uint32_t a0 = *(const uint32_t *)(buf.raw + 8), a1 = *(const uint32_t *)(buf.raw + 12);
                if (pp > g_cp_peer_part) { g_cp_peer_part = pp; logf("coop: level part: the partner's world is at part %d", pp); }
                if (a0 >= 0x80000000 && a0 < 0x84000000 && a1 >= 0x80000000 && a1 < 0x84000000) {
                    g_peer_area[0] = a0; g_peer_area[1] = a1; g_peer_area_ms = GetTickCount64();
                }
                continue;
            }
            if (buf.magic == 0x4B434C43 && r >= 20) { coop_real_cp_recv(buf.raw, r); continue; }   // "CLCK" the partner reached a real checkpoint
            if (buf.magic == 0x4D484C43 && r >= 8) { coop_hm_recv(buf.raw, r); continue; }          // "CLHM" the host saw our hit / kill
            if ((buf.magic == 0x54584C43 || buf.magic == 0x45584C43) && r >= 8) { coop_exit_recv(buf.raw, r); continue; }   // "CLXT" / "CLXE" the level exit (timer / end)   // "CLLR" the partner finished a level load
            if (buf.magic == 0x4C524C43) { coop_return_recv(); continue; }   // "CLRL" the partner chose RETURN TO LOBBY
            if (buf.magic == 0x54494C43) { g_coop_peer_intro = 1; g_coop_peer_intro_ms = GetTickCount64(); continue; }   // "CLIT" the partner skipped the intro text
            if (buf.magic == 0x4B534C43 && r >= 4) { if (!g_coop_peer_skip) logf("coop: skip: the partner wants to skip the cinematic"); g_coop_peer_skip = 1; g_coop_peer_skip_ms = GetTickCount64(); continue; }   // "CLSK"
            if (buf.magic == 0x50524C43 && r >= 12) { coop_prop_recv(buf.raw, r); continue; }
            if (buf.magic == 0x4B504C43 && r >= 12) { coop_pk_recv(buf.raw, r); continue; }   // "CLPK" the host's piece damage  // "CLRP" the host's prop damage
            if (buf.magic == 0x4C4D4C43 && r >= 12) {             // "CLML" the joiner's melee hits
                uint32_t mn = *(const uint32_t *)(buf.raw + 8);
                if (g_cfg.coop_role == 1 && mn <= 4 && r >= (int)(12 + mn * sizeof(MeleeMsg)))
                    for (uint32_t i = 0; i < mn && g_ml_in_n < 8; i++) g_ml_in[g_ml_in_n++] = ((const MeleeMsg *)(buf.raw + 12))[i];
                continue;
            }
            if (buf.magic == 0x444B4C43 && r >= (int)(8 + 16 * sizeof(KillDir))) {   // "CLKD" the host's kill directions
                if (g_cfg.coop_role == 2) memcpy(g_killdir, buf.raw + 8, sizeof g_killdir);
                continue;
            }
            if (buf.magic == 0x4E414C43 && r >= 12) {             // "CLAN" the host's enemy animation calls
                uint32_t an = *(const uint32_t *)(buf.raw + 8);
                if (g_cfg.coop_role == 2 && g_an_on == 1 && an <= 128 && r >= (int)(12 + an * sizeof(AnimEv))) {
                    const AnimEv *ev = (const AnimEv *)(buf.raw + 12);
                    for (uint32_t i = 0; i < an; i++) {
                        if (ev[i].seq <= g_an_last_in && g_an_last_in - ev[i].seq < 100000) continue;   // already played
                        g_an_last_in = ev[i].seq;
                        coop_anim_replay(ev[i].body, ev[i].hash, ev[i].which, ev[i].a3, ev[i].a4);
                    }
                }
                continue;
            }
            if (buf.magic == 0x53414C43 && r >= 8) {              // "CLAS" the host's enemy animation snapshot
                uint32_t an = *(const uint32_t *)(buf.raw + 4);
                if (g_cfg.coop_role == 2 && g_an_on == 1 && an <= 16 && r >= (int)(8 + an * 12)) {
                    g_an_stats[5]++;
                    for (uint32_t i = 0; i < an; i++) {
                        const uint32_t *q = (const uint32_t *)(buf.raw + 8 + i * 12);
                        uint32_t b = coop_host_to_puppet(q[0]);
                        if (!b || !coop_anim_puppet_live(b)) continue;
                        {   // the same 1.5 s wait as the event replay (play 20261115 #14: a fresh block's clip tree is not built yet)
                            uint64_t born = 0;
                            for (int z = 0; z < g_enid_n; z++) if (g_enid[z].live && g_enid[z].body == b) born = g_enid[z].ms;
                            if (born && GetTickCount64() - born < 1500) continue;
                        }
                        uint32_t blk = coop_anim_blk(b), cur = 0;
                        if (!blk || !coop_safe_copy(&cur, blk + 0x10, 4) || cur == q[1] || q[1] == 0 || q[1] == 0xFFFFFFFF) continue;
                        g_an_replay = 1;
                        coop_an_now(blk, q[1]);
                        g_an_replay = 0;
                        *(volatile float *)(uintptr_t)(blk + 0x14) = *(const float *)&q[2];
                        g_an_stats[3]++;
                        static int fl;
                        if (fl++ < 30) logf("coop: anim sync: puppet %08x showed %08x, host %08x -> fixed (t %.1f)", b, cur, q[1], *(const float *)&q[2]);
                    }
                }
                continue;
            }
            if (buf.magic == 0x50534C43 && r >= 12) {             // "CLSP" the host's spawn-count LEDGER
                uint32_t ln = *(const uint32_t *)(buf.raw + 8);
                if (g_cfg.coop_role == 2 && ln <= COOP_SP_LED_MAX && r >= (int)(12 + ln * 12)) { memcpy(g_sp_host_led, buf.raw + 12, ln * 12); g_sp_host_led_n = (int)ln; }
                continue;
            }
            if (buf.magic == 0x47544C43 && r >= 12) {             // "CLTG" the host's trigger activation counts
                uint32_t tn = *(const uint32_t *)(buf.raw + 8), tsec = tn >> 16; tn &= 0xFFFF;
                // TRIGGER LIST MAP (coop_level.cpp): the host's order -> ours, through its objects (CLTO)
                if (g_cfg.coop_role == 2 && tn <= 512 && r >= (int)(12 + tn * 2)) coop_trig_host_counts(buf.raw + 12, tn, tsec);
                continue;
            }
            if (buf.magic == 0x4F544C43 && r >= 12) { coop_trig_hobj_recv(buf.raw, r); continue; }   // "CLTO" the host's trigger list objects
            if (buf.magic == 0x58454C43 && r >= 12) {             // "CLEX" the peer's explosions
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 4 && r >= (int)(12 + n * sizeof(ExMsg)))
                    for (uint32_t i = 0; i < n && g_ex_in_n < 8; i++) {
                        memcpy(&g_ex_in[g_ex_in_n++], buf.raw + 12 + i * sizeof(ExMsg), sizeof(ExMsg));
                        g_ex_stats[1]++;
                    }
                continue;
            }
            if (buf.magic == 0x52454C43 && r >= 12) {             // "CLER" host enemy bullet rays (phase 3)
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 32 && r >= (int)(12 + n * sizeof(EnemyRay))) {
                    const EnemyRay *e = (const EnemyRay *)(buf.raw + 12);
                    uint64_t now = GetTickCount64();
                    for (uint32_t i = 0; i < n; i++) {
                        if (g_enray_w - g_enray_r >= 128) g_enray_r++;
                        g_enray_in[g_enray_w & 127] = e[i]; g_enray_ms[g_enray_w & 127] = now;
                        g_enray_in[g_enray_w & 127].body = coop_host_to_local(e[i].body);   // enemy identity: the host's shooter -> ours (0 = not here: the ray is dropped)
                        g_enray_w++;
                        g_enray_stats[1]++;
                    }
                }
                continue;
            }
            if (buf.magic == 0x4E454C43 && r >= 12) {             // "CLEN" host enemy state (enemy sync)
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 16 && r >= (int)(12 + n * sizeof(EnemyRec))) {
                    if (r >= (int)(12 + n * sizeof(EnemyRec) + sizeof g_dead_ids))
                        memcpy(g_dead_ids, buf.raw + 12 + n * sizeof(EnemyRec), sizeof g_dead_ids);
                    coop_enemy_recv((const EnemyRec *)(buf.raw + 12), (int)n);
                }
                continue;
            }
            if (buf.magic == 0x48534C43 && r >= 12) {             // "CLSH" shot rays (hit sync)
                uint32_t n = *(const uint32_t *)(buf.raw + 8);
                if (n <= 16 && r >= (int)(12 + n * sizeof(ShotRay)))
                    coop_shot_recv((const ShotRay *)(buf.raw + 12), (int)n);
                continue;
            }
            if (buf.magic == 0x53524C43 && r >= 24) {             // "CLRS" the survivor pressed X: respawn us at their feet
                const float *rf = (const float *)(buf.raw + 8);
                float ryaw = *(const float *)(buf.raw + 20);
                g_coop_peer_downed = 0;
                bool rv = r >= 28 && *(const uint32_t *)(buf.raw + 24) == 1;   // kind 1: the partner revived us at our downed spot
                if (g_coop_downed && rv) logf("coop: revive: the partner revived us");
                if (g_coop_downed) {
                    coop_respawn_at(rf, ryaw, true, rv ? 0.0f : 0.8f);
                    // owner 20261119: "a revived player should have 75% of his overall health" (an objective respawn stays full)
                    uint32_t rc = g_coop_last_ctrl, rpo = (rc >= 0x80000000 && rc < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(rc + 0x8C) : 0;
                    if (rv && rpo >= 0x80000000 && rpo < 0x84000000) {
                        float full = (rpo == g_player_max_obj && g_player_max_hp > 1.0f) ? g_player_max_hp : 1200.0f;
                        *(volatile float *)(uintptr_t)(rpo + 0x2F0) = 0.75f * full;
                        logf("coop: revive: revived with 75 %% health (%.0f / %.0f)", 0.75f * full, full);
                    }
                }
                continue;
            }
            if (r < (int)sizeof pkt) continue;
            memcpy(&pkt, buf.raw, sizeof pkt);
            if (pkt.magic != 0x434C4152) continue;   // v4 (feet + fwd), see the sender
            memcpy((void *)g_coop_host_pos, pkt.pos, 12);
            memcpy((void *)g_coop_host_pawnmat, pkt.pawnmat, 60);
            if (pkt.pawnmat[4] > 0.5f) g_coop_trig_latch = 1;   // a tap that lives in ONE packet must not be lost when two packets arrive in a frame
            g_coop_host_yaw = pkt.yaw;
            g_coop_host_pitch = pkt.pitch;
            g_coop_host_pawn_ok = 1;
            if (pkt.pawnmat[3] == 1.0f) coop_snap_push(pkt.tms, &pkt.pawnmat[12], pkt.yaw, pkt.pitch);
            g_coop_host_seq = ++pkts;
            g_coop_host_ms = GetTickCount64();
            g_coop_peer_downed = pkt.downed;   // the peer's downed flag (1 down, 2 out - bled out)
            g_coop_peer_bleed_ms = pkt.bleed; g_coop_peer_revive = pkt.revive;   // the revive: their countdown, their revive of us
            g_coop_peer_anim = pkt.anim; g_coop_peer_anim_ms = GetTickCount64();   // sprint / reload bits (the partner-model clips)
            if (g_cfg.coop_log && (g_coop_host_seq <= 3 || g_coop_host_seq % 180 == 0))
                logf("coop: recv #%u host pos %.2f %.2f %.2f pawn %.2f %.2f %.2f (seq track ok)",
                     g_coop_host_seq, pkt.pos[0], pkt.pos[1], pkt.pos[2],
                     pkt.pawnmat[12], pkt.pawnmat[13], pkt.pawnmat[14]);
        }
    }

    // DOWNED SPECTATOR (day 7 rework, owner: "a spectator cam on the remaining player"):
    // a CHASE CAM - our pawn (= the camera; its HUD + viewmodel are gated off while
    // downed, see coop_update_gates) floats 2.6 m behind and 0.6 m above the survivor,
    // facing their way and pitched down at their chest, so their model fills the
    // centre of the view. Live input is muted. Our stream keeps the spot where we went
    // DOWN (g_downed_pos), so the survivor sees our body there, not under the camera.
    coop_revive_step(ctrl);   // the revive: the bleed-out countdown / the proximity revive
    if (!g_coop_downed) g_downed_pos_ok = 0;
    else if (!g_downed_pos_ok) {
        uint32_t mo0 = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
        if (mo0 >= 0x80000000 && mo0 < 0x84000000) {
            for (int k = 0; k < 3; k++) g_downed_pos[k] = *(volatile float *)(uintptr_t)(mo0 + 0xA0 + 4 * k);
            g_downed_yaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
            g_downed_pos_ok = 1;
        }
    }
    if ((g_coop_downed || g_hot_spect) && g_coop_host_pawn_ok && g_coop_host_ms != 0 &&   // + the hot join spectator
        GetTickCount64() - g_coop_host_ms <= 400) {
        uint32_t mo = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
        if (mo >= 0x80000000 && mo < 0x84000000 && !coop_watch_enemy_cam(ctrl, mo)) {
            float hf[3] = {g_coop_host_pawnmat[0], g_coop_host_pawnmat[1], g_coop_host_pawnmat[2]}; // survivor view fwd
            float hl = sqrtf(hf[0] * hf[0] + hf[2] * hf[2]);
            if (hl > 1e-3f) {
                float Fh[3] = {hf[0] / hl, 0.0f, hf[2] / hl};
                // COOP_CHASE_BACK=<m> (test): the camera's distance behind the survivor (negative = IN FRONT, looking back
                // at them - the clip surveys need the front of the clone); COOP_CHASE_SIDE=<m> moves it to their right
                static float cb = -999.0f, cs = 0.0f;
                if (cb < -900.0f) { char e[16] = {0}; cb = GetEnvironmentVariableA("COOP_CHASE_BACK", e, sizeof e) ? (float)atof(e) : 2.6f;
                                    char e2[16] = {0}; cs = GetEnvironmentVariableA("COOP_CHASE_SIDE", e2, sizeof e2) ? (float)atof(e2) : 0.0f; }
                const float BACK = cb, UP = 0.6f;
                float tx = g_coop_host_pawnmat[12] - BACK * Fh[0] + cs * Fh[2];
                float ty = g_coop_host_pawnmat[13] + UP;
                float tz = g_coop_host_pawnmat[14] - BACK * Fh[2] - cs * Fh[0];
                // our eye height above our feet (measured, before the move)
                float eyeh = *(volatile float *)(uintptr_t)(mo + 0x104) - *(volatile float *)(uintptr_t)(mo + 0xA4);
                if (!(eyeh > 0.5f && eyeh < 2.5f)) eyeh = 1.5f;
                // pitch (+ = down) from our eye to the survivor's chest (feet + 1.2)
                float drop = (ty + eyeh) - (g_coop_host_pawnmat[13] + 1.2f);
                float cam_pitch = 57.2957795f * atan2f(drop, fabsf(BACK) > 0.3f ? fabsf(BACK) : 0.3f);
                volatile float *f = (volatile float *)(uintptr_t)(mo + 0xA0);
                volatile float *snap = (volatile float *)(uintptr_t)(mo + 0x190);
                float dx = tx - f[0], dy = ty - f[1], dz = tz - f[2];
                f[0] += dx; f[1] += dy; f[2] += dz;
                snap[0] += dx; snap[1] += dy; snap[2] += dz;
                *(volatile float *)(uintptr_t)(ctrl + 0x18) = g_coop_host_yaw + (BACK < 0.0f ? 180.0f : 0.0f) - (cs != 0.0f ? 57.2957795f * atan2f(cs, fabsf(BACK)) * (BACK < 0.0f ? -1.0f : 1.0f) : 0.0f);    // face the survivor's way (in front: face them)
                *(volatile float *)(uintptr_t)(ctrl + 0x1C) = cam_pitch;          // looking down at them
                static int dl;
                if (dl++ < 3) logf("coop: downed spectator: chase cam at %.1f %.1f %.1f (2.6 m behind, 0.6 m up), yaw %.1f pitch %.1f; our body stays at %.1f %.1f %.1f",
                                   tx, ty, tz, g_coop_host_yaw, cam_pitch, g_downed_pos[0], g_downed_pos[1], g_downed_pos[2]);
            }
        }
    }

    // Pilot 10: the per-frame attempt runs before the tracker (gated internally:
    // it clones once on the first live enemy group slot, then returns instantly).
    coop_pilot10_try();
    coop_clone_disarm_early();
    coop_self_model_step(ctrl);

    // Pilot 11: the LAN drive. The guest's clone body = the remote player's PAWN
    // body block streamed in packet v3: copy the pawn's +0x70 rotation columns
    // and write its translation (+12..14 = the pawn's grounded feet position the
    // game itself maintains - always on the same plane the pawn stands on, and
    // facing where the remote body faces). No synthetic eye offsets anymore.
    // Milestone 2 (packet v4): the adopted factory body stands at the REMOTE
    // player's feet. (v3 memcpy'd a non-body block into +0x70 - removed.)
    bool spect = coop_peer_spectating();
    if (g_partner_gone || spect) coop_partner_park();   // playing on alone / the hot joiner spectates: its clone stays out of the level
    if (g_p10_done && g_p10_gdst >= 0x80100000 && g_p10_gdst < 0x84000000 && !g_partner_gone && !spect &&
        g_coop_listens != INVALID_SOCKET && g_coop_host_ms != 0 &&
        GetTickCount64() - g_coop_host_ms <= 400 && g_coop_host_pawn_ok &&
        g_coop_host_pawnmat[3] == 1.0f) {
        float rx = g_coop_host_pawnmat[12], ry = g_coop_host_pawnmat[13], rz = g_coop_host_pawnmat[14];
        float ryaw = g_coop_host_yaw, rpitch = g_coop_host_pitch;
        float ist[5], ivel[2];
        bool interp = coop_interp_remote(ist, ivel);   // smooth: the partner 80 ms in the past, between two packets
        if (interp) { rx = ist[0]; ry = ist[1]; rz = ist[2]; ryaw = ist[3]; rpitch = ist[4]; }
        float rf[3] = {g_coop_host_pawnmat[0], g_coop_host_pawnmat[1], g_coop_host_pawnmat[2]};
        (void)rf;   // body facing comes from movement now (coop_loco_body), not the view
        // m2c: both copies CRASHED on the first drive frame (AV 0x69955, read off the
        // stack top in the engine world/sector code) - the clone was placed EXACTLY on
        // the local player's feet (both spawn on one point). Minimum separation 1 m:
        // push out along local->remote (or the local player's left when coincident).
        // Locomotion still uses the true remote feet (rx, rz) below.
        float px = rx, pz = rz;
        {
            uint32_t mo = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
            if (mo >= 0x80000000 && mo < 0x84000000) {
                const volatile float *mf = (const volatile float *)(uintptr_t)(mo + 0xA0);
                const volatile float *ml = (const volatile float *)(uintptr_t)(mo + 0xD0);
                float ddx = rx - mf[0], ddz = rz - mf[2];
                float d = sqrtf(ddx * ddx + ddz * ddz);
                const float MIN_SEP = 1.0f;
                if (fabsf(ry - mf[1]) < 1.5f && d < MIN_SEP) {
                    if (d > 0.05f) { ddx /= d; ddz /= d; }
                    else {
                        float lx = ml[0], lz = ml[2], ll = sqrtf(lx * lx + lz * lz);
                        if (ll > 1e-3f) { ddx = lx / ll; ddz = lz / ll; } else { ddx = 1.0f; ddz = 0.0f; }
                    }
                    px = mf[0] + MIN_SEP * ddx; pz = mf[2] + MIN_SEP * ddz;
                    static int seplog;
                    if (seplog++ < 3)
                        logf("coop: m2 separation: remote feet %.2f m from mine -> clone pushed to %.1f %.1f", d, px, pz);
                }
            }
        }
        coop_partner_driven();
        uint32_t donor = coop_place_body(g_p10_gdst, px, ry, pz, nullptr);
        {   // smoothness probe: the clone's per-frame step while the partner moves (mean, frames standing, the largest step)
            static float lx, lz; static int have; static double sum, sum2; static uint32_t nf, nzero; static float mx; static uint64_t t0;
            if (have) {
                float st = sqrtf((px - lx) * (px - lx) + (pz - lz) * (pz - lz));
                if (st < 2.0f) {
                    sum += st; sum2 += (double)st * st; nf++;
                    if (st < 0.001f) nzero++;
                    if (st > mx) mx = st;
                }
            }
            lx = px; lz = pz; have = 1;
            uint64_t now = GetTickCount64();
            if (!t0) t0 = now;
            if (now - t0 >= 3000 && nf) {
                double mean = sum / nf, sd = sqrt((std::max)(0.0, sum2 / nf - mean * mean));
                if (mean > 0.01) logf("coop: clone motion: %u frames, step mean %.3f m sd %.3f, standing %u, largest %.3f (interp %d)", nf, mean, sd, nzero, mx, interp ? 1 : 0);
                sum = sum2 = 0; nf = nzero = 0; mx = 0; t0 = now;
            }
        }
        coop_aim_body(g_p10_gdst, ryaw, rpitch);                         // upper-body aim = remote view (interpolated)
        static VelTrack rv;                                              // remote player's velocity
        vel_update(rv, rx, rz);
        if (interp) { rv.vx = ivel[0]; rv.vz = ivel[1]; }                // the snapshot pair's velocity: no per-frame noise
        coop_loco_body(g_p10_gdst, rv.vx, rv.vz);                        // idle / walk / run = remote speed
        // FIRE (fire96: link+0x41 = trigger -> the clone's own weapon pipeline fires,
        // muzzle flash + sound from its equipped weapon): drive the private link's
        // trigger from the remote; keep the clone's clip at the remote's count (>= 1)
        // so it never dry-fires early and never out-shoots the real player.
        coop_clone_weapon(g_p10_gdst, (int)g_coop_host_pawnmat[5]);      // weapon MODEL = the remote's
        coop_clone_team(g_p10_gdst, *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C));   // ally, not enemy
        coop_ex_apply(*(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C));   // the peer's explosions + our grenade count (both roles; no link needed)
        if (g_aim_link) {
            uint8_t trig = (g_coop_host_pawnmat[4] > 0.5f || g_coop_trig_latch) ? 1 : 0;
            g_coop_trig_latch = 0;
            // owner screenshot 18:04: the host window had closed with its trigger held -> the joiner's
            // clone fired forever (looping muzzle flash). No fresh state packet for 0.5 s = trigger released.
            if (!g_coop_host_ms || GetTickCount64() - g_coop_host_ms > 500) trig = 0;
            // owner: "the joiner sees the host clone playing muzzle flash occasionally" (idea: the idle
            // animation). Checked: the trigger flag never rises without a press (0 events in 215 s of
            // scripted runs), but 12 presses of play 20261112_165417 came with the remote clip at 0 -
            // a DRY pull. The clone's clip is held >= 1, so it fired a real shot + flash the player
            // never fired. An empty remote clip = no clone shot.
            if ((int)g_coop_host_pawnmat[6] == 0) trig = 0;
            // ONE FIRE PATH (owner, 3rd report: "muzzle flash still plays from the host clone on the
            // joiner side"; that session: 2 host shotgun shots = 18 rays -> 4 extra replay shots). A real
            // shot reached the clone twice: the trigger made the clone fire its OWN shot, and the catch-up
            // fired the peer's real rays when that own shot was > 60 ms late (always, for the shotgun) ->
            // 2-3 blasts per shot, plus trigger shots with no real bullet at all. Now the clone's weapon
            // fires ONLY from the peer's received rays (coop_shot_catchup, no delay): one blast per real
            // shot. The trigger still feeds the AI alert below. Env COOP_CLONE_TRIGGER=1 = the old dual path.
            static int old_trig = -1;
            if (old_trig < 0) { char e[8] = {0}; old_trig = GetEnvironmentVariableA("COOP_CLONE_TRIGGER", e, sizeof e) && e[0] == '1'; g_shot_rays_only = !old_trig; }
            *(volatile uint8_t *)(uintptr_t)(g_aim_link + 0x41) = old_trig ? trig : 0;
            // tg4-tg6 (0 of 388 host-ordered kills landed): both damage functions gate on the ATTACKER's
            // link byte +0x4D ("may hurt now"). The game set it on the clone while its trigger was down;
            // with the trigger path off it kept whatever the donor had at clone time (random per run), so
            // the clone's bullets - the peer's real shots AND the kill shots - did no damage. Every bullet
            // the clone fires is real: always 1.
            *(volatile uint8_t *)(uintptr_t)(g_aim_link + 0x4D) = 1;
            link_sync_voice(g_aim_link, g_aim_link_src);   // voice index (dn144), see link_sync_voice
            uint32_t W = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28);
            if (W >= 0x80000000 && W < 0x84000000 && g_coop_peer_anim_ms && GetTickCount64() - g_coop_peer_anim_ms < 500) {   // SILENCER sync (+0x108)
                uint8_t want = (g_coop_peer_anim & 4) ? 1 : 0;
                {   // COOP_TEST_PEER_UNSIL=<from>-<to> (test, seconds since the session start): the partner's silencer reads OFF then
                    static float u0 = -2.0f, u1 = -1.0f;
                    if (u0 < -1.5f) { char e[32] = {0}; u0 = -1.0f; if (GetEnvironmentVariableA("COOP_TEST_PEER_UNSIL", e, sizeof e)) sscanf(e, "%f-%f", &u0, &u1); }
                    float ts = g_coop_t0 ? (float)(GetTickCount64() - g_coop_t0) / 1000.0f : -1.0f;
                    if (u0 >= 0.0f && ts >= u0 && ts <= u1) want = 0;
                }
                if (*(volatile uint8_t *)(uintptr_t)(W + 0x108) != want) {
                    *(volatile uint8_t *)(uintptr_t)(W + 0x108) = want;
                    static int sl; if (sl++ < 20) logf("coop: silencer: the partner's weapon is %s - their clone's weapon %08x follows", want ? "SILENCED" : "not silenced", W);
                }
            }
            int rclip = (int)g_coop_host_pawnmat[6];
            if (W >= 0x80000000 && W < 0x84000000 && rclip >= 0) {
                uint32_t cp = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
                if (cp >= 0x80000000 && cp < 0x84000000)
                    *(volatile int16_t *)(uintptr_t)(cp + 0x18) = (int16_t)(rclip < 1 ? 1 : rclip);
            }
            coop_shot_catchup(g_p10_gdst);   // hit sync: fire the remote rays the clone missed
            coop_xd_test();                  // --xd-test (host)
            coop_stealth_test();             // COOP_STEALTH_KILL_AT (host test)
            coop_aggro_log();                // host: who each enemy is targeting
            {   uint32_t me0 = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
                coop_retire_step(me0 >= 0x80000000 && me0 < 0x84000000 ? me0 : 0); }
            if (g_cfg.coop_role == 2) coop_enemy_tick(*(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C));   // ENEMY SYNC (joiner)
            if (g_cfg.coop_role == 1 && trig) coop_clone_gunshot();   // the joiner's shots ALERT the AI
            static uint8_t ltrig = 0xFF;
            if (trig != ltrig) {
                ltrig = trig;
                logf("coop: lan fire: remote trigger %u (remote weapon id %d clip %d) -> clone W %08x st %d",
                     trig, (int)g_coop_host_pawnmat[5], rclip, W,
                     (W >= 0x80000000 && W < 0x84000000) ? *(volatile int *)(uintptr_t)(W + 0xD8) : -9);
            }
        }
        static uint32_t lastd;
        if ((g_coop_host_seq - lastd) >= 180) {
            lastd = g_coop_host_seq;
            uint32_t pobj = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
            const volatile float *me = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            logf("coop: m2 lan drive #%u: body %08x at REMOTE feet %.1f %.1f %.1f (donor %08x) | my feet %.1f %.1f %.1f | remote yaw %.1f pitch %.1f",
                 g_coop_host_seq, g_p10_gdst, rx, ry, rz, donor, me[0], me[1], me[2],
                 g_coop_host_yaw, g_coop_host_pitch);
        }
    }

    // Pilot 13f park (--p13-park, solo visual check). USER RULE: the clone stands
    // BESIDE THE PLAYER on the player's own floor (the deck plane the deck NPCs
    // share). Player feet = pobj+0xA0..+0xA8 (game-maintained; y 7.75 on mission 1).
    // Spot = feet + fwd*3.5 + left*1.0 (in view, off the gun side). y IS written:
    // the engine does not re-ground a moved body (run 41: y stayed 2.9 everywhere).
    // Rotation columns stay game-owned. Runs only without fresh LAN data.
    if (g_cfg.p13_park && g_p10_done && g_p10_gdst >= 0x80100000 && g_p10_gdst < 0x84000000 &&
        !(g_coop_host_ms != 0 && GetTickCount64() - g_coop_host_ms <= 400)) {
        uint32_t pobj = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
        if (pobj >= 0x80000000 && pobj < 0x84000000) {
            const volatile float *eye  = (const volatile float *)(uintptr_t)(pobj + 0x100);
            const volatile float *fwd  = (const volatile float *)(uintptr_t)(pobj + 0xF0);
            const volatile float *lrow = (const volatile float *)(uintptr_t)(pobj + 0xD0);
            const volatile float *feet = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            float fx = fwd[0], fz = fwd[2];
            float fl = sqrtf(fx * fx + fz * fz);
            float lx = lrow[0], lz = lrow[2];
            float ll = sqrtf(lx * lx + lz * lz);
            if (fl > 1e-3f && ll > 1e-3f && !(feet[0] == 0.0f && feet[2] == 0.0f) &&
                feet[1] > eye[1] - 3.0f && feet[1] < eye[1]) {
                fx /= fl; fz /= fl; lx /= ll; lz /= ll;
                float bx = feet[0] + 3.5f * fx + 1.0f * lx;
                float by = feet[1];
                float bz = feet[2] + 3.5f * fz + 1.0f * lz;
                // solo aim check: the clone takes the LOCAL player's view forward
                // (pitched) -> facing + aim basis follow where this player looks
                float lf[3] = {fwd[0], fwd[1], fwd[2]};
                // owner report (aim58): turning the view made the clone DRIFT - the
                // spot was recomputed from the view every frame and orbited the
                // player. Latch the spot once; only facing + aim follow the view.
                // Locomotion test (owner request): keep a WORLD-FIXED offset from the
                // player (latched once) so the clone walks alongside when the player
                // walks, and still never orbits when the view turns.
                static int park_latched;
                static float park_off[3];
                if (!park_latched) {
                    park_latched = 1;
                    park_off[0] = bx - feet[0]; park_off[1] = 0.0f; park_off[2] = bz - feet[2];
                    logf("coop: p13f park: OFFSET latched %.1f %.1f from the player's feet", park_off[0], park_off[2]);
                }
                bx = feet[0] + park_off[0]; by = feet[1]; bz = feet[2] + park_off[2];
                static VelTrack lv;                       // the local player's velocity (solo test)
                vel_update(lv, feet[0], feet[2]);
                float pre[3]; rd3(g_p10_gdst + 0xF0, pre);   // did the game rewrite it since our last write?
                float ayaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
                float apitch = *(volatile float *)(uintptr_t)(ctrl + 0x1C);
                if (g_cfg.p13_face) {
                    // --p13-face (front-view aim check): face the camera (yaw + 180,
                    // horizontal forward reversed) but keep the SAME pitch, so the
                    // clone aims up/down toward us as the camera looks up/down
                    lf[0] = -lf[0]; lf[2] = -lf[2];
                    ayaw += 180.0f;
                    if (ayaw > 180.0f) ayaw -= 360.0f;
                    // owner: "have the clone look at the camera" - aim the look straight
                    // at the player's eye (pobj+0x100) from the clone's head (~1.6 m):
                    // yaw = atan2(dx, dz) (F = (sin yaw, 0, cos yaw)); pitch sign taken
                    // from the player's own pitch vs its forward Y (latched once seen)
                    float dx = eye[0] - bx, dy = eye[1] - (by + 1.6f), dz = eye[2] - bz;
                    float dh = sqrtf(dx * dx + dz * dz);
                    if (dh > 0.2f) {
                        static float psign = 0.0f;
                        if (psign == 0.0f && fabsf(apitch) > 3.0f && fabsf(fwd[1]) > 0.05f)
                            psign = ((apitch > 0.0f) == (fwd[1] > 0.0f)) ? 1.0f : -1.0f;
                        // look104: controller yaw == atan2(fwd x, z) -> same convention.
                        // (The gun103 "90 deg off" was the AI aim pose blading the rig;
                        // fixed by the yaw twist in coop_bend_array.)
                        float pyaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
                        float a = 0.0f;
                        ayaw = 57.2957795f * atan2f(dx, dz);
                        apitch = (psign != 0.0f ? psign : 1.0f) * 57.2957795f * atan2f(dy, dh);
                        static uint32_t lk;
                        if ((lk++ % 120) == 0)
                            logf("coop: p13 look-at-camera: yaw %.1f pitch %.1f (ctrl yaw %.1f, atan2 fwd %.1f, rel %.1f, sign %.0f, d %.2f m, dy %.2f)",
                                 ayaw, apitch, pyaw, 57.2957795f * atan2f(fx, fz), a, psign, dh, dy);
                        if ((lk % 120) == 1) {
                            uint32_t cb = g_p10_gdst, ol = g_aim_link;
                            auto ry = [&](uint32_t off) { return 57.2957795f * atan2f(*(volatile float *)(uintptr_t)(cb + off), *(volatile float *)(uintptr_t)(cb + off + 8)); };
                            logf("coop: p13 look-at-camera: CLONE rows yaw(+70) %.1f yaw(+90) %.1f look(+F0) %.1f | root(+110) %.1f (+120) %.1f (+130) %.1f | donor %08x rows(+90) %.1f root(+130) %.1f | link +10 %.1f +18 %.1f +1C %.1f",
                                 ry(0x70), ry(0x90), ry(0xF0), ry(0x110), ry(0x120), ry(0x130), g_last_donor,
                                 g_last_donor ? 57.2957795f * atan2f(*(volatile float *)(uintptr_t)(g_last_donor + 0x90), *(volatile float *)(uintptr_t)(g_last_donor + 0x98)) : -999.f,
                                 g_last_donor ? 57.2957795f * atan2f(*(volatile float *)(uintptr_t)(g_last_donor + 0x130), *(volatile float *)(uintptr_t)(g_last_donor + 0x138)) : -999.f,
                                 ol ? *(volatile float *)(uintptr_t)(ol + 0x10) : -999.f, ol ? *(volatile float *)(uintptr_t)(ol + 0x18) : -999.f,
                                 ol ? *(volatile float *)(uintptr_t)(ol + 0x1C) : -999.f);
                        }
                    }
                }
                uint32_t donor = coop_place_body(g_p10_gdst, bx, by, bz, nullptr);   // facing = movement (loco)
                // solo aim: the local controller's yaw/pitch (deg, +0x18/+0x1C) - the
                // same values packet v4 carries as yaw/pitch for the LAN drive
                coop_aim_body(g_p10_gdst, ayaw, apitch);
                coop_loco_body(g_p10_gdst, lv.vx, lv.vz); // idle at 0 velocity, walk/run = player speed
                // WEAPON step 1 (owner: "the clone need to shoot properly"): FUN_001f0860
                // feeds the weapon state machine (FUN_001eefd0) from the link object:
                // link+0x41 = trigger -> weapon (body+0x278) state +0xD8 = 1 FIRE ->
                // FUN_001e2b90 (bullet fire). Solo check: log the PLAYER's link bytes
                // +0x40..+0x4F and weapon (pobj+0x278: state +0xD8, id +0x44, def +0x28)
                // and MIRROR its trigger into the clone's private link.
                {
                    uint32_t pl = *(volatile uint32_t *)(uintptr_t)(pobj + 0x324);
                    uint32_t cl = g_aim_link;
                    if (pl >= 0x80000000 && pl < 0x84000000) {
                        uint8_t trig = *(volatile uint8_t *)(uintptr_t)(pl + 0x41);
                        if (cl) *(volatile uint8_t *)(uintptr_t)(cl + 0x41) = trig;
                        // solo: the clone's weapon model mirrors the local player's
                        coop_clone_weapon(g_p10_gdst, weapon_type(*(volatile uint32_t *)(uintptr_t)(pobj + 0x278 + 0x28)));
                        coop_clone_team(g_p10_gdst, pobj);
                        static uint8_t last[16]; static uint32_t wn;
                        uint8_t now[16];
                        for (int k = 0; k < 16; k++) now[k] = *(volatile uint8_t *)(uintptr_t)(pl + 0x40 + k);
                        // fire95: body+0x278 = the INVENTORY (its +0xD8 is a pointer); the
                        // live weapon object W = [inv+0x28]: state W+0xD8 (1 = fire), clip
                        // [W+0xF4]+0x18, fire type *[W+0xF4]; id = inv+0x44; armed gate =
                        // body+0x29C (FUN_001f0860 skips the weapon when 0)
                        auto wdesc = [](uint32_t body, char *o, size_t on) {
                            uint32_t inv = body + 0x278;
                            uint32_t W = *(volatile uint32_t *)(uintptr_t)(inv + 0x28);
                            int st = -9, clip = -9, ft = -9;
                            if (W >= 0x80000000 && W < 0x84000000) {
                                st = *(volatile int *)(uintptr_t)(W + 0xD8);
                                uint32_t cp = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
                                if (cp >= 0x80000000 && cp < 0x84000000) {
                                    clip = *(volatile int16_t *)(uintptr_t)(cp + 0x18);
                                    ft = *(volatile int *)(uintptr_t)cp;
                                }
                            }
                            // weapon swap RE: the two inventory slots (def ptrs; def byte 0 =
                            // weapon type id), current slot +0x43, switch state +0x38
                            uint32_t sl = *(volatile uint32_t *)(uintptr_t)(inv + 0x20);
                            uint32_t s0 = 0, s1 = 0; int i0 = -1, i1 = -1;
                            if (sl >= 0x80000000 && sl < 0x84000000) {
                                s0 = *(volatile uint32_t *)(uintptr_t)sl; s1 = *(volatile uint32_t *)(uintptr_t)(sl + 4);
                                if (s0 >= 0x80000000 && s0 < 0x84000000) i0 = *(volatile int8_t *)(uintptr_t)s0;
                                if (s1 >= 0x80000000 && s1 < 0x84000000) i1 = *(volatile int8_t *)(uintptr_t)s1;
                            }
                            snprintf(o, on, "W %08x st %d clip %d ftype %d id %02x armed %08x | slots %08x[%d] %08x[%d] cur %d sw %d",
                                     W, st, clip, ft, *(volatile uint8_t *)(uintptr_t)(inv + 0x44),
                                     *(volatile uint32_t *)(uintptr_t)(body + 0x29C), s0, i0, s1, i1,
                                     *(volatile int8_t *)(uintptr_t)(inv + 0x43), *(volatile int *)(uintptr_t)(inv + 0x38));
                        };
                        char pd[200], cd[200];
                        wdesc(pobj, pd, sizeof pd); wdesc(g_p10_gdst, cd, sizeof cd);
                        static char lastc[200];
                        if (memcmp(now, last, 16) != 0 || strcmp(cd, lastc) != 0 || (wn++ % 300) == 0) {
                            memcpy(last, now, 16); strcpy(lastc, cd);
                            logf("coop: weapon: player link+40 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                                 now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7],
                                 now[8], now[9], now[10], now[11], now[12], now[13], now[14], now[15]);
                            logf("coop: weapon:   PLAYER %s", pd);
                            logf("coop: weapon:   CLONE  %s (clone link+41 %02x)", cd, cl ? *(volatile uint8_t *)(uintptr_t)(cl + 0x41) : 0xEE);
                        }
                    }
                }
                if (g_cfg.aim_test_deg != 0.0f) coop_aim_test_rec1(g_p10_gdst, g_cfg.aim_test_deg, g_cfg.aim_test_rec);
                {   // skeleton map: 3 snapshots (idle, look-up window, later)
                    static uint32_t skn;
                    skn++;
                    if (skn == 200) coop_log_skeleton(g_p10_gdst, "idle");
                    if (skn == 260) coop_log_skeleton(g_p10_gdst, "idle2");
                    if (skn == 900) coop_log_skeleton(g_p10_gdst, "late");
                }
                static uint32_t aimn;
                if ((aimn++ % 120) == 0)
                    logf("coop: aim: write F %.2f %.2f %.2f | found before write %.2f %.2f %.2f",
                         lf[0], lf[1], lf[2], pre[0], pre[1], pre[2]);
                static uint32_t dlog;
                if (dlog != donor) { dlog = donor; logf("coop: p13f park: mat2 donor %08x", donor); }
                static uint32_t besn;
                if ((besn++ % 120) == 0)
                    logf("coop: p13f park BESIDE player: body %08x at %.1f %.1f %.1f (feet %.1f %.1f %.1f)",
                         g_p10_gdst, bx, by, bz, feet[0], feet[1], feet[2]);
            }
        }
    }

    // Pilot 10: the differential tracker. Every 30th frame read the fresh-construct
    // clone's and the real soldier's key fields: if the game touches the clone the
    // way it touches real units, the values evolve identically; wherever they
    // diverge per frame = the render-chain difference.
    if (g_clone_rec >= 0x10000 && g_real_rec >= 0x10000) {
        static uint32_t trk;
        if ((++trk % 30) == 0) {
            uint16_t wc = *(volatile uint16_t *)(uintptr_t)(g_clone_rec + 0x13C);
            uint16_t wr = *(volatile uint16_t *)(uintptr_t)(g_real_rec + 0x13C);
            float cx = *(volatile float *)(uintptr_t)(g_clone_rec + 0x20);
            float cyy = *(volatile float *)(uintptr_t)(g_clone_rec + 0x24);
            float cz = *(volatile float *)(uintptr_t)(g_clone_rec + 0x28);
            float rx = *(volatile float *)(uintptr_t)(g_real_rec + 0x20);
            float ry2 = *(volatile float *)(uintptr_t)(g_real_rec + 0x24);
            float rz = *(volatile float *)(uintptr_t)(g_real_rec + 0x28);
            uint32_t mc = *(volatile uint32_t *)(uintptr_t)(g_clone_rec + 0x70);
            uint32_t mr = *(volatile uint32_t *)(uintptr_t)(g_real_rec + 0x70);
            uint8_t bc = *(volatile uint8_t *)(uintptr_t)(g_clone_rec + 0x13D);
            uint8_t br = *(volatile uint8_t *)(uintptr_t)(g_real_rec + 0x13D);
            uint32_t lbc = *(volatile uint32_t *)(uintptr_t)(g_clone_rec + 0x1BC);
            uint32_t lbr = *(volatile uint32_t *)(uintptr_t)(g_real_rec + 0x1BC);
            logf("coop: trk: clone w%04x pos %.1f %.1f %.1f m%08x 1BC %08x | real w%04x pos %.1f %.1f %.1f m%08x 1BC %08x",
                 wc, cx, cyy, cz, mc, lbc, wr, rx, ry2, rz, mr, lbr);
        }
    }

    // Pilot 11 observer: the registered clone's live state — if the engine's tick
    // took ownership, its +0xA0 position evolves and the vtable/list links hold.
    if (g_p10_done && g_p10_gdst >= 0x10000 && g_p10_gdst < 0x84000000) {
        static uint32_t obsn;
        if ((++obsn % 60) == 0) {
            float qx = *(volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
            float qy = *(volatile float *)(uintptr_t)(g_p10_gdst + 0xA4);
            float qz = *(volatile float *)(uintptr_t)(g_p10_gdst + 0xA8);
            uint32_t nxt = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0xB0);
            uint8_t busy = *(volatile uint8_t *)(uintptr_t)(g_p10_gdst + 0x13B);
            uint32_t vt = *(volatile uint32_t *)(uintptr_t)g_p10_gdst;
            logf("coop: p10: obs: clone %08x vt %08x busy %u next %08x pos %.1f %.1f %.1f",
                 g_p10_gdst, vt, busy, nxt, qx, qy, qz);
            // second-matrix differential: our body vs every natural pawn slot
            {
                const volatile float *m = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x110);
                logf("coop: p13f mat2 OURS %08x +A0 %.1f %.1f %.1f | +140 %.2f %.2f %.2f %.2f | r0 %.2f %.2f %.2f",
                     g_p10_gdst, qx, qy, qz, m[12], m[13], m[14], m[15], m[0], m[1], m[2]);
                uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
                uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000)
                    ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
                if (arr >= 0x80000000 && arr < 0x84000000 && (obsn % 300) == 0) {
                    for (int i = 0; i < 16; i++) {
                        uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + i * 4);
                        if (b < 0x80000000 || b >= 0x84000000 || b == g_p10_gdst) continue;
                        const volatile float *a = (const volatile float *)(uintptr_t)(b + 0xA0);
                        const volatile float *n = (const volatile float *)(uintptr_t)(b + 0x110);
                        logf("coop: p13f mat2 NPC[%d] %08x +A0 %.1f %.1f %.1f | +140 %.2f %.2f %.2f %.2f | r0 %.2f %.2f %.2f",
                             i, b, a[0], a[1], a[2], n[12], n[13], n[14], n[15], n[0], n[1], n[2]);
                        logf("coop: p13f post NPC[%d] %08x +10=%08x +14=%02x +31C=%08x +2F0=%08x +3A7=%02x",
                             i, b, *(volatile uint32_t *)(uintptr_t)(b + 0x10),
                             *(volatile uint8_t *)(uintptr_t)(b + 0x14),
                             *(volatile uint32_t *)(uintptr_t)(b + 0x31C),
                             *(volatile uint32_t *)(uintptr_t)(b + 0x2F0),
                             *(volatile uint8_t *)(uintptr_t)(b + 0x3A7));
                    }
                    {
                        uint32_t b = g_p10_gdst;
                        logf("coop: p13f post OURS %08x +10=%08x +14=%02x +31C=%08x +2F0=%08x +3A7=%02x",
                             b, *(volatile uint32_t *)(uintptr_t)(b + 0x10),
                             *(volatile uint8_t *)(uintptr_t)(b + 0x14),
                             *(volatile uint32_t *)(uintptr_t)(b + 0x31C),
                             *(volatile uint32_t *)(uintptr_t)(b + 0x2F0),
                             *(volatile uint8_t *)(uintptr_t)(b + 0x3A7));
                    }
                }
            }
        }
    }

    float yaw = cpu_of(ctrl + 0x18), pitch = cpu_of(ctrl + 0x1C);
    float rp = cpu_of(ctrl + 0xA0), ry = cpu_of(ctrl + 0xA4);
    float sp = cpu_of(ctrl + 0xB8), sy = cpu_of(ctrl + 0xBC);
    uint32_t obj = *(const uint32_t *)(uintptr_t)(ctrl + 0x8C);
    float m[16] = {};
    if (obj >= 0x10000 && obj < 0x84000000) memcpy(m, (const void *)(uintptr_t)(obj + 0xD0), sizeof m);

    // Pilot 11 census: walk the world tick list (world+0x5CB4 chain, next at +0xB0)
    // and record each entry's identity/position/model-pointer fields. One throttled
    // pass per 600 frames = the map of who actually lives on the render list - this
    // tells apart the pawn/donor bodies (torso rigs) from any full-character
    // entries (the lobby model picker enumerates these).
    {
        static int cen_last = -1;
        int fc = (int)g_frame_count.load();
        if (fc % 1800 == 0 && fc != cen_last && g_cfg.coop_log) {
            cen_last = fc;
            uint32_t wrld = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
            if (wrld >= 0x80000000 && wrld < 0x84000000) {
                uint32_t node = *(volatile uint32_t *)(uintptr_t)(wrld + 0x5CB4);
                int step = 0, logged = 0;
                while (node >= 0x80100000 && node < 0x84000000 && logged < 28 && step < 96) {
                    float nx = *(volatile float *)(uintptr_t)(node + 0xA0);
                    float ny = *(volatile float *)(uintptr_t)(node + 0xA4);
                    float nz = *(volatile float *)(uintptr_t)(node + 0xA8);
                    uint32_t vtn = *(volatile uint32_t *)(uintptr_t)node;
                    uint32_t p110 = *(volatile uint32_t *)(uintptr_t)(node + 0x110);
                    uint32_t p114 = *(volatile uint32_t *)(uintptr_t)(node + 0x114);
                    if (step % 3 == 0) {
                        logf("coop: p11 census [%02d] %08x vt %08x pos %.1f %.1f %.1f +110 %08x +114 %08x",
                             step, node, vtn, nx, ny, nz, p110, p114);
                        logged++;
                    }
                    uint32_t nxt = *(volatile uint32_t *)(uintptr_t)(node + 0xB0);
                    if (nxt == node) break;
                    node = nxt;
                    step++;
                }
            }
        }
    }

    coop_load_keepalive();                       // the partner may still wait at its loading screen for our CLLR
    coop_exit_step(obj);                         // the shared level exit countdown
    coop_real_cp_step();                         // the game's real checkpoint popup: the reacher pulls the partner (CLCK)
    coop_hm_step();                              // hit markers: a hit enemy at 0 health = a kill
    coop_part_step();                            // a level part the partner has and we do not: switch to it here
    {   // COOP_CP_TEST=<s> (test): at <s> s (from the co-op start) run the checkpoint rule as if the PARTNER set one off
        static float at = -2.0f; static int done;
        if (at < -1.0f) { char e[16] = {0}; at = GetEnvironmentVariableA("COOP_CP_TEST", e, sizeof e) ? (float)atof(e) : -1.0f; }
        if (at > 0 && !done && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) / 1000.0f >= at) {
            done = 1;
            if (g_cfg.coop_role == 2) {   // the JOINER starts a section alone (no synced trigger): the host must come to it
                g_cp_ms = 0;
                logf("coop: checkpoint: TEST - a section starts here alone");
                coop_checkpoint_section();
            }
        }
    }
    coop_quit_step();                            // the partner left / went silent: quit the level here
    if (g_coop_clone) coop_squad_donor_step();   // a level without the squad character loads it from a donor level
    if (!g_p10_done && coop_own_spawn_on()) {        // own spawn: no natural spawn came first -> build it here
        const float *pp = (const float *)(uintptr_t)(obj + 0xA0);
        float at[3] = {pp[0] + 2.0f, pp[1], pp[2] + 2.0f};
        coop_spawn_own(at, "first play tick");
    }
    coop_route_step(ctrl, obj);   // route recorder / ghost run (env COOP_ROUTE_REC / COOP_ROUTE)
    {   // COOP_WATCH_HOST=1 (test): the HOST films the watched enemy (its AI runs here; the joiner's enemies copy the host's bones)
        static int wh = -1;
        if (wh < 0) { char e[8] = {0}; wh = GetEnvironmentVariableA("COOP_WATCH_HOST", e, sizeof e) && (e[0] == '1' || e[0] == '2'); }
        if (wh && g_cfg.coop_role == 1) g_watch_host_on = coop_watch_enemy_cam(ctrl, obj);   // =2: drain only (returns false)
    }
    if (g_cfg.coop_role) coop_enid_update(obj);   // enemy identity table (both roles; before the send below)
    {   // LEVEL END probe (day 15): the game object *0x2D45F0 +0x21088 = the mode request (1 / 2 = leave the level)
        static uint32_t last_req = 0xFFFFFFFF, gobj_logged;
        uint32_t go = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
        if (go >= 0x80000000 && go < 0x84000000) {
            if (go != gobj_logged) { gobj_logged = go; logf("coop: level end probe: game object %08x (mode request at %08x), end-action object %08x (code at +4)", go, go + 0x21088, *(volatile uint32_t *)(uintptr_t)0x002D19A4); }
            uint32_t rq = *(volatile uint32_t *)(uintptr_t)(go + 0x21088);
            if (rq != last_req) { logf("coop: level end probe: mode request %u -> %u (mode object %08x)", last_req, rq, *(volatile uint32_t *)(uintptr_t)(go + 0x21070)); last_req = rq; }
        }
    }
    coop_trig_trace(obj);                         // COOP_TRIG_LOG=1
    coop_trig_step(obj);                          // trigger sync (host: test for the joiner; joiner: replay)
    if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000 && !g_coop_peer_downed) {   // clone watchdog
        static uint32_t last_life;
        uint32_t life = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384);
        if (life != last_life) logf("coop: clone guard: clone life state %u -> %u while the peer is up%s", last_life, life, life ? " - SOMETHING ELSE RETIRES IT" : "");
        last_life = life;
    }
    {   // COOP_CENSUS=<sec>[,<sec>..]: classified census of the world tick list ([world+0x5CB4], next +0xB0).
        // OBJECT KINDS (+0xC4; cen1, Naszran yard): 1 = soldier (vt 0028c1e8; enemy when its team +0x39C
        // differs from the player's; the clone is one too), 2 = player (vt 0028cfe0), 4 = DESTRUCTIBLE
        // PROP (vt 0028ed98, 0x200 B; +0x2F0 = damage taken so far; the yard's blasts are centred on
        // these), 3 = debris piece (vt 0028eca8, spawned by a blast), 7 = small static item (vt 0028c640).
        static float cs[4] = {-1, -1, -1, -1}; static int ci = -1;
        if (ci < 0) {
            ci = 0; char e[64] = {0};
            if (GetEnvironmentVariableA("COOP_CENSUS", e, sizeof e)) sscanf(e, "%f,%f,%f,%f", &cs[0], &cs[1], &cs[2], &cs[3]);
        }
        if (ci < 4 && cs[ci] > 0 && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) * 0.001f >= cs[ci]) {
            ci++;
            uint32_t wrld = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
            uint32_t node = (wrld >= 0x80000000 && wrld < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(wrld + 0x5CB4) : 0;
            const volatile float *pf = (const volatile float *)(uintptr_t)(obj + 0xA0);
            static float cat[3]; static int cat_on = -1;   // COOP_CENSUS_AT=x,y,z: centre the 60 m list there
            if (cat_on < 0) { char e2[64] = {0}; cat_on = GetEnvironmentVariableA("COOP_CENSUS_AT", e2, sizeof e2) && sscanf(e2, "%f,%f,%f", &cat[0], &cat[1], &cat[2]) == 3; }
            if (cat_on) pf = cat;
            int step = 0, cnt[8] = {0};
            logf("coop: CENSUS %d at %.0f s - player %08x at %.1f %.1f %.1f (objects within 60 m listed)", ci, cs[ci - 1], obj, pf[0], pf[1], pf[2]);
            while (node >= 0x80000000 && node < 0x84000000 && step < 1500) {
                uint32_t vt = 0, k = 0; float q[3] = {0, 0, 0}, hp = 0;
                if (!coop_safe_copy(&vt, node, 4)) break;
                coop_safe_copy(q, node + 0xA0, 12); coop_safe_copy(&k, node + 0xC4, 4); coop_safe_copy(&hp, node + 0x2F0, 4);
                float dx = q[0] - pf[0], dy = q[1] - pf[1], dz = q[2] - pf[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
                const char *cls = "other";
                if (node == obj) cls = "PLAYER";
                else if (node == g_p10_gdst) cls = "CLONE";
                else if (k == 1 && vt == 0x0028C1E8) cls = is_enemy(node, obj) ? (hp > 0.0f ? "ENEMY" : "ENEMY(dead)") : "ALLY";
                else if (k == 4 && vt == 0x0028ED98) cls = "PROP";
                else if (k == 3) cls = "DEBRIS";
                else if (k == 7) cls = "ITEM";
                cnt[k < 8 ? k : 0]++;
                if (d < 60.0f && k == 4) {   // prop: its TYPE pointer (+0x118; props of one type behave alike) and part positions
                    uint32_t ty = 0; char pt[320] = {0}; int pl = 0; float pp[12][3];
                    coop_safe_copy(&ty, node + 0x118, 4);
                    int np = coop_prop_parts(node, pp, 12);
                    for (int i2 = 0; i2 < np; i2++) pl += snprintf(pt + pl, sizeof pt - pl, " (%.1f %.1f %.1f)", pp[i2][0], pp[i2][1], pp[i2][2]);
                    logf("coop: census %-11s %08x at %.1f %.1f %.1f (%.0f m) damage %.1f | type %08x, %d parts:%s", cls, node, q[0], q[1], q[2], d, hp, ty, np, pt);
                } else if ((d < 60.0f || (k == 1 && strcmp(cls, "ALLY") == 0)) && k != 7)   // allies at any distance (squad survey)
                    logf("coop: census %-11s %08x at %.1f %.1f %.1f (%.0f m) %s %.1f | vt %08x kind %u | team %u +2C0 %08x +2C4 %08x link %08x ctx %08x", cls, node, q[0], q[1], q[2], d, k == 4 ? "damage" : "hp", hp, vt, k,
                         k == 1 ? *(volatile uint32_t *)(uintptr_t)(node + 0x39C) : 0, k == 1 ? *(volatile uint32_t *)(uintptr_t)(node + 0x2C0) : 0,
                         k == 1 ? *(volatile uint32_t *)(uintptr_t)(node + 0x2C4) : 0, k == 1 ? *(volatile uint32_t *)(uintptr_t)(node + 0x324) : 0,
                         k == 1 ? *(volatile uint32_t *)(uintptr_t)(node + 0x31C) : 0);
                else if (d < 12.0f && k == 7)
                    logf("coop: census %-11s %08x at %.1f %.1f %.1f (%.0f m) | vt %08x kind %u", cls, node, q[0], q[1], q[2], d, vt, k);
                if (k == 1 && g_unit_arr) {   // ENEMY IDENTITY hunt: body fields that point into the level unit array
                    char ub[200] = {0}; int ul = 0;
                    for (int o = 0; o < 0x420 && ul < 170; o += 4) {
                        uint32_t v = 0; coop_safe_copy(&v, node + o, 4);
                        if (v >= g_unit_arr && v < g_unit_arr + g_unit_cnt * 0x1D0)
                            ul += snprintf(ub + ul, sizeof ub - ul, " +%03x->unit %u(+%x)", o, (v - g_unit_arr) / 0x1D0, (v - g_unit_arr) % 0x1D0);
                    }
                    logf("coop: census   soldier %08x unit links:%s", node, ul ? ub : " none");
                }
                uint32_t nxt = 0;
                if (!coop_safe_copy(&nxt, node + 0xB0, 4) || nxt == node) break;
                node = nxt; step++;
            }
            logf("coop: CENSUS %d end: %d objects - soldiers %d, players %d, props %d, debris %d, items %d", ci, step + 1, cnt[1], cnt[2], cnt[4], cnt[3], cnt[7]);
            {   // CHARACTER TABLE (squad research): the anim instance (body +0x328) keeps its character entry at +0x50,
                // taken from *0x2D12C8 + 0xF8 + index * 0x60 (FUN_0017E420 from the soldier constructor). Dump the table
                // and every soldier's entry index + type record (body +0x320).
                uint32_t cm = *(volatile uint32_t *)(uintptr_t)0x002D12C8;
                uint32_t tbl = (cm >= 0x80000000 && cm < 0x84000000) ? cm + 0xF8 : 0;
                logf("coop: chartable: manager %08x table %08x", cm, tbl);
                for (int i = 0; tbl && i < 24; i++) {
                    uint32_t w[24] = {0};
                    if (!coop_safe_copy(w, tbl + i * 0x60, 0x60)) break;
                    bool empty = true; for (int k = 0; k < 24; k++) if (w[k]) empty = false;
                    if (empty) { logf("coop: chartable: entry %d empty - stop", i); break; }
                    logf("coop: chartable: entry %d @%08x: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x",
                         i, tbl + i * 0x60, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21], w[22], w[23]);
                }
                uint32_t s16[16]; uint32_t ns = enemy_slots(s16);
                for (uint32_t k = 0; k < ns; k++) {
                    uint32_t b = s16[k], A = 0, ent = 0, ty = 0, tw[4] = {0}, team = 0; float hp = 0;
                    coop_safe_copy(&A, b + 0x328, 4); if (A >= 0x80000000 && A < 0x84000000) coop_safe_copy(&ent, A + 0x50, 4);
                    coop_safe_copy(&ty, b + 0x320, 4); if (ty >= 0x80000000 && ty < 0x84000000) coop_safe_copy(tw, ty, 16);
                    coop_safe_copy(&team, b + 0x39C, 4); coop_safe_copy(&hp, b + 0x2F0, 4);
                    logf("coop: chartable: soldier %08x team %u hp %g -> entry %08x (index %d) | type %08x: %08x %08x %08x %08x", b, team, hp, ent,
                         (tbl && ent >= tbl) ? (int)((ent - tbl) / 0x60) : -1, ty, tw[0], tw[1], tw[2], tw[3]);
                }
            }
        }
    }
    {   // COOP_AIM_AT=enemy|prop (+ COOP_AIM_FROM=<sec>, default 90): TEST PILOT AIM. Each frame the
        // player's look (ctrl +0x18 yaw, +0x1C pitch, + = down) is turned onto the nearest live enemy
        // (chest) or the nearest prop that has not blown up yet (within 45 m; a target is dropped
        // after 6 s). Scripted trigger presses (--press "..s:rt*N") then hit it.
        static int mode = -1; static float from = 90.0f;
        static uint32_t tgt = 0; static uint64_t tgt_ms = 0; static uint32_t done[96]; static int ndone = 0;
        static int tpart = 0;                 // prop mode: the part being shot (done[] holds prop + part)
        static uint32_t aim_type = 0;
        if (mode < 0) {
            char e[16] = {0}; mode = 0;
            static float apt[3];   // COOP_AIM_AT=x,y,z: aim at that POINT (side-objective targets live outside the world list)
            if (GetEnvironmentVariableA("COOP_AIM_AT", e, sizeof e)) {
                char e3[64] = {0}; GetEnvironmentVariableA("COOP_AIM_AT", e3, sizeof e3);
                mode = e[0] == 'e' ? 1 : (e[0] == 'p' ? 2 : (sscanf(e3, "%f,%f,%f", &apt[0], &apt[1], &apt[2]) == 3 ? 3 : 0));
            }
            g_aim_pt[0] = apt[0]; g_aim_pt[1] = apt[1]; g_aim_pt[2] = apt[2];
            char v[16] = {0};
            if (GetEnvironmentVariableA("COOP_AIM_FROM", v, sizeof v)) from = (float)atof(v);
            char ty[16] = {0};
            if (GetEnvironmentVariableA("COOP_AIM_TYPE", ty, sizeof ty)) aim_type = (uint32_t)strtoul(ty, nullptr, 16);   // props of this type only (+0x118)
            if (mode) logf("coop: aim-at: test pilot aims at the nearest %s from %.0f s (prop type filter %08x)", mode == 1 ? "ENEMY" : "PROP", from, aim_type);
        }
        if (mode == 3 && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) * 0.001f >= from && obj >= 0x80000000 && obj < 0x84000000) {
            const volatile float *eye = (const volatile float *)(uintptr_t)(obj + 0x100);
            float dx = g_aim_pt[0] - eye[0], dy = g_aim_pt[1] - eye[1], dz = g_aim_pt[2] - eye[2], h = sqrtf(dx * dx + dz * dz);
            if (h > 0.05f) {
                *(volatile float *)(uintptr_t)(ctrl + 0x18) = 57.2957795f * atan2f(dx, dz);
                *(volatile float *)(uintptr_t)(ctrl + 0x1C) = 57.2957795f * atan2f(-dy, h);
            }
            static int pl; if (!pl++) logf("coop: aim-at: test pilot aims at the POINT %.1f %.1f %.1f", g_aim_pt[0], g_aim_pt[1], g_aim_pt[2]);
        } else
        if (mode && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) * 0.001f >= from && obj >= 0x80000000 && obj < 0x84000000) {
            const volatile float *eye = (const volatile float *)(uintptr_t)(obj + 0x100);
            uint64_t now = GetTickCount64();
            auto blown = [&](const float q[3]) {
                uint32_t n = g_ex_all_n < 64 ? g_ex_all_n : 64;
                for (uint32_t i = 0; i < n; i++) {
                    float dx = g_ex_all[i][0] - q[0], dy = g_ex_all[i][1] - q[1], dz = g_ex_all[i][2] - q[2];
                    if (dx * dx + dy * dy + dz * dz < 2.25f) return true;
                }
                return false;
            };
            auto valid = [&](uint32_t n, int part) {
                uint32_t vt = 0, k = 0; float hp = 0;
                if (n < 0x80000000 || n >= 0x84000000 || !coop_safe_copy(&vt, n, 4)) return false;
                coop_safe_copy(&k, n + 0xC4, 4); coop_safe_copy(&hp, n + 0x2F0, 4);
                if (mode == 1) return k == 1 && vt == 0x0028C1E8 && is_enemy(n, obj) && hp > 0.0f;
                if (k != 4 || vt != 0x0028ED98) return false;
                if (aim_type) { uint32_t t2 = 0; coop_safe_copy(&t2, n + 0x118, 4); if (t2 != aim_type) return false; }
                float pp[12][3]; int np = coop_prop_parts(n, pp, 12);
                return part < np && !blown(pp[part]);
            };
            if (tgt && (!valid(tgt, tpart) || now - tgt_ms > 6000)) {
                if (ndone < 96) done[ndone++] = tgt + (uint32_t)tpart;       // props are 0x200 apart: + part keeps them distinct
                logf("coop: aim-at: target %08x%s finished (%s)", tgt, mode == 2 ? " part" : "", valid(tgt, tpart) ? "6 s timeout" : (mode == 1 ? "dead" : "destroyed"));
                tgt = 0;
            }
            if (!tgt) {
                uint32_t wrld = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
                uint32_t node = (wrld >= 0x80000000 && wrld < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(wrld + 0x5CB4) : 0;
                float best = 45.0f; int step = 0;
                while (node >= 0x80000000 && node < 0x84000000 && step++ < 1500) {
                    float pp[12][3]; int np = 1;
                    uint32_t k4 = 0; coop_safe_copy(&k4, node + 0xC4, 4);
                    if (mode == 2) np = k4 == 4 ? coop_prop_parts(node, pp, 12) : 0;
                    for (int pi = 0; pi < np; pi++) {
                        bool skip = false;
                        for (int i = 0; i < ndone; i++) if (done[i] == node + (uint32_t)pi) skip = true;
                        if (skip || !valid(node, pi)) continue;
                        float q[3];
                        if (mode == 2) { q[0] = pp[pi][0]; q[1] = pp[pi][1]; q[2] = pp[pi][2]; } else coop_safe_copy(q, node + 0xA0, 12);
                        float dx = q[0] - eye[0], dy = q[1] - eye[1], dz = q[2] - eye[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (d < best && d > 1.0f) { best = d; tgt = node; tpart = pi; }
                    }
                    uint32_t nxt = 0;
                    if (!coop_safe_copy(&nxt, node + 0xB0, 4) || nxt == node) break;
                    node = nxt;
                }
                if (tgt) {
                    tgt_ms = now;
                    float q[3]; coop_safe_copy(q, tgt + 0xA0, 12);
                    float pp[12][3];
                    if (mode == 2 && tpart < coop_prop_parts(tgt, pp, 12)) { q[0] = pp[tpart][0]; q[1] = pp[tpart][1]; q[2] = pp[tpart][2]; }
                    uint32_t ty = 0; coop_safe_copy(&ty, tgt + 0x118, 4);
                    if (mode == 1) logf("coop: aim-at: new target ENEMY %08x at %.1f %.1f %.1f (%.1f m)", tgt, q[0], q[1], q[2], best);
                    else logf("coop: aim-at: new target PROP %08x part %d (type %08x) at %.1f %.1f %.1f (%.1f m)", tgt, tpart, ty, q[0], q[1], q[2], best);
                }
            }
            if (tgt) {
                float q[3]; coop_safe_copy(q, tgt + 0xA0, 12);
                float pp[12][3];
                if (mode == 2 && tpart < coop_prop_parts(tgt, pp, 12)) { q[0] = pp[tpart][0]; q[1] = pp[tpart][1]; q[2] = pp[tpart][2]; }
                float dx = q[0] - eye[0], dy = q[1] + (mode == 1 ? 1.2f : 0.0f) - eye[1], dz = q[2] - eye[2];
                float h = sqrtf(dx * dx + dz * dz);
                if (h > 0.05f) {
                    *(volatile float *)(uintptr_t)(ctrl + 0x18) = 57.2957795f * atan2f(dx, dz);
                    *(volatile float *)(uintptr_t)(ctrl + 0x1C) = 57.2957795f * atan2f(-dy, h);
                }
            }
        }
    }
    if (g_cfg.coop_log && (n % g_coop_log_every) == 0)
        logf("coop: call %u frame %u controller %08x | view yaw %+7.3f pitch %+7.3f deg | rates (p %+.4f, y %+.4f) speeds (p %+.4f, y %+.4f) | "
             "cam %08x eye %.3f %.3f %.3f | cam rows %08.4g %08.4g %08.4g | dir %08.4g %08.4g %08.4g",
             n, g_frame_count.load(), ctrl, yaw, pitch, rp, ry, sp, sy, obj, m[12], m[13], m[14],
             m[0], m[1], m[2], m[8], m[9], m[10]);

    if (g_coop_sock != INVALID_SOCKET) {
        // packet v3: eye ypr+pos (markers/remote view) + the sender's PAWN body
        // block (+0x70..+0xAC from mgr+0x79BC[0]) = the LAN drive target for the
        // other side's puppet (stands at this player's feet, facing as this body
        // faces - all game-maintained, no synth offsets).
        // packet v4 (magic 0x434C4152): pawnmat[0..2] = this player's view forward
        // (pobj+0xF0), [3] = 1.0 valid marker, [12..14] = this player's FEET
        // (pobj+0xA0, game-maintained, on the floor plane). v3 read *(mgr+0x79BC) =
        // the slot-ARRAY pointer (not a body) - never the player.
        struct { uint32_t magic, seq, ctrl, obj; float yaw, pitch, pos[3], pawnmat[15]; uint32_t downed; double tms; uint32_t anim, bleed, revive; } pkt;   // tms: the sender's clock (ms, QPC) - interpolation; anim: 1 sprint, 2 reload
        memset(&pkt, 0, sizeof pkt);
        pkt = { 0x434C4152, n, ctrl, obj, yaw, pitch, {m[12], m[13], m[14]}, {}, g_coop_downed ? (g_coop_bled ? 2u : 1u) : 0u };
        pkt.tms = coop_qpc_ms();
        pkt.bleed = g_coop_downed ? (uint32_t)(g_coop_bleed_left_ms > 0 ? g_coop_bleed_left_ms : 0) : 0;   // the revive
        pkt.revive = (uint32_t)g_coop_revive_prog;
        {   // the partner-model clips: our sprint and our reload (the weapon state machine's 4)
            uint32_t Wa = (obj >= 0x80000000 && obj < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(obj + 0x278 + 0x28) : 0;
            int wst = (Wa >= 0x80000000 && Wa < 0x84000000) ? *(volatile int *)(uintptr_t)(Wa + 0xD8) : 0;
            // the reload bit: state 4 (a magazine) or 5 / 6 (a shell-by-shell reload: FUN_001bb340 starts it at 5 when the gun's
            // definition has +199 set, 6 loads a shell each loop until +0x101 is used up, 8 ends it) - owner play on -231: "shotgun
            // reload animation never trigger" (the shotgun never entered state 4)
            pkt.anim = (g_coop_sprinting ? 1u : 0u) | ((wst == 4 || wst == 5 || wst == 6) ? 2u : 0u);
            if (Wa >= 0x80000000 && Wa < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(Wa + 0x108)) pkt.anim |= 4u;   // our weapon is SILENCED
            { pkt.anim |= (uint32_t)(coop_fp_bank_index(Wa) & 0xFF) << 16; }   // our gun's bank (its silenced shot on the partner's copy)
            // owner 20261120: "sync the model with the crouch status of each player" - our controller +0x40 = crouching
            // (FUN_001CC490 picks the crouch speeds from it; the same byte the AI link uses -> body +0x3A1)
            if (ctrl >= 0x80000000 && ctrl < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(ctrl + 0x40)) pkt.anim |= 8u;
            {   // owner 20261215: the partner model's MELEE - bit 0x01000000 while OUR melee runs: weapon state 28 (the swing, from
                // the frame after the press) then 29 (~0.13 s on), back to 0 after ~1 s. Owner play on -232: "melee animation
                // should be sync when the player is doing the action not on button press" (v1 sent the press).
                // COOP_FAKE_MELEE=<s>,<s>,... (test, seconds since the session start): a melee at each
                uint64_t nowm = GetTickCount64();
                if (wst == 28 || wst == 29) pkt.anim |= 0x01000000u;
                static float fm[8]; static int nfm = -1;
                if (nfm < 0) { char e[96] = {0}; nfm = 0; if (GetEnvironmentVariableA("COOP_FAKE_MELEE", e, sizeof e)) for (const char *q = e; *q && nfm < 8;) { fm[nfm++] = (float)atof(q); while (*q && *q != ',') q++; if (*q) q++; } }
                float ts = g_coop_t0 ? (float)(nowm - g_coop_t0) / 1000.0f : -1.0f;
                for (int i = 0; i < nfm; i++) if (ts >= fm[i] && ts < fm[i] + 0.3f) pkt.anim |= 0x01000000u;
            }
            {   // COOP_FAKE_CROUCH=<from>-<to> (test, seconds since the session start): send the crouch bit in that window
                static float fc0 = -2.0f, fc1 = -1.0f;
                if (fc0 < -1.5f) { char e[32] = {0}; fc0 = -1.0f; if (GetEnvironmentVariableA("COOP_FAKE_CROUCH", e, sizeof e)) sscanf(e, "%f-%f", &fc0, &fc1); }
                float ts = g_coop_t0 ? (float)(GetTickCount64() - g_coop_t0) / 1000.0f : -1.0f;
                if (fc0 >= 0.0f && ts >= fc0 && ts <= fc1) pkt.anim |= 8u;
            }
            {   // our free entity-pool entries (+1, 0 = unknown): the host's copies need room on BOTH copies
                extern int coop_pool_free_ext(void);
                int fr = coop_pool_free_ext(); if (fr < 0) fr = 0; if (fr > 250) fr = 250;
                pkt.anim |= (uint32_t)(fr + 1) << 8;
            }
            {   // COOP_FAKE_RELOAD=<from>-<to> (test, seconds since the session start): send the reload bit in that window
                static float fr0 = -2.0f, fr1 = -1.0f;
                if (fr0 < -1.5f) { char e[32] = {0}; fr0 = -1.0f; if (GetEnvironmentVariableA("COOP_FAKE_RELOAD", e, sizeof e)) sscanf(e, "%f-%f", &fr0, &fr1); }
                float ts = g_coop_t0 ? (float)(GetTickCount64() - g_coop_t0) / 1000.0f : -1.0f;
                if (fr0 >= 0.0f && ts >= fr0 && ts <= fr1) pkt.anim |= 2u;
            }
        }
        if (obj >= 0x80000000 && obj < 0x84000000) {
            const volatile float *feet = (const volatile float *)(uintptr_t)(obj + 0xA0);
            const volatile float *fwd = (const volatile float *)(uintptr_t)(obj + 0xF0);
            pkt.pawnmat[0] = fwd[0]; pkt.pawnmat[1] = fwd[1]; pkt.pawnmat[2] = fwd[2];
            pkt.pawnmat[3] = 1.0f;
            {   // [7] valid, [8..10] the crosshair point, [11] its distance
                float ap[3], ad;
                if (coop_crosshair_point(obj, ap, &ad)) {
                    pkt.pawnmat[7] = 1.0f; pkt.pawnmat[8] = ap[0]; pkt.pawnmat[9] = ap[1]; pkt.pawnmat[10] = ap[2]; pkt.pawnmat[11] = ad;
                    static uint32_t al;
                    if ((al++ % 600) == 0) logf("coop: aim point: crosshair at %.1f %.1f %.1f (%.1f m)", ap[0], ap[1], ap[2], ad);
                }
            }
            pkt.pawnmat[12] = feet[0]; pkt.pawnmat[13] = feet[1]; pkt.pawnmat[14] = feet[2];
            if (g_coop_downed && g_downed_pos_ok) {   // our body stays where we went down (the camera spot is ours alone)
                pkt.pawnmat[12] = g_downed_pos[0]; pkt.pawnmat[13] = g_downed_pos[1]; pkt.pawnmat[14] = g_downed_pos[2];
                // owner (day 14): "a downed clone head and body rotate when the other player is close looking at
                // him" - our view while downed is the CHASE CAM behind the survivor, so the yaw / look we sent
                // followed the survivor's view. A downed body keeps the yaw it went down with and aims nowhere.
                float yr = g_downed_yaw * 0.0174532925f;
                pkt.yaw = g_downed_yaw; pkt.pitch = coop_downed_pitch();
                pkt.pawnmat[0] = sinf(yr); pkt.pawnmat[1] = 0.0f; pkt.pawnmat[2] = cosf(yr);
                pkt.pawnmat[7] = 0.0f;   // no crosshair point
            }
            // WEAPON (fire96): [4] = trigger (player link +0x41), [5] = weapon id
            // (inventory obj+0x278 +0x44), [6] = clip ([[inv+0x28]+0xF4]+0x18)
            uint32_t pl = *(volatile uint32_t *)(uintptr_t)(obj + 0x324);
            if (pl >= 0x80000000 && pl < 0x84000000) pkt.pawnmat[4] = *(volatile uint8_t *)(uintptr_t)(pl + 0x41) ? 1.0f : 0.0f;
            uint32_t W = *(volatile uint32_t *)(uintptr_t)(obj + 0x278 + 0x28);
            // [5] = the CURRENT weapon's type (its first byte: SMG 8, pistol 13);
            // inv+0x44 reads 00 until the first switch (swap97)
            pkt.pawnmat[5] = (float)weapon_type(W);
            pkt.pawnmat[6] = -1.0f;
            if (W >= 0x80000000 && W < 0x84000000) {
                uint32_t cp = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
                if (cp >= 0x80000000 && cp < 0x84000000) pkt.pawnmat[6] = (float)*(volatile int16_t *)(uintptr_t)(cp + 0x18);
            }
        }
        sendto(g_coop_sock, (const char *)&pkt, sizeof pkt, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        // HIT SYNC: this frame's real bullet rays (origin + unit dir per pellet)
        for (int i = 0; i < g_shot_out_n; i += 16) {
            struct { uint32_t magic, seq, n; ShotRay r[16]; } sp;
            sp.magic = 0x48534C43; sp.seq = n; sp.n = (uint32_t)(g_shot_out_n - i < 16 ? g_shot_out_n - i : 16);
            memcpy(sp.r, g_shot_out + i, sp.n * sizeof(ShotRay));
            sendto(g_coop_sock, (const char *)&sp, (int)(12 + sp.n * sizeof(ShotRay)), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_shot_stats[0] += sp.n;
        }
        g_shot_out_n = 0;
        if (g_cfg.coop_role == 1) coop_enemy_send(obj, n);   // ENEMY SYNC: host streams enemy state
        for (int i = 0; i < g_enray_out_n; i += 32) {        // PHASE 3: this frame's enemy bullet rays
            struct { uint32_t magic, seq, n; EnemyRay e[32]; } ep;
            ep.magic = 0x52454C43; ep.seq = n; ep.n = (uint32_t)(g_enray_out_n - i < 32 ? g_enray_out_n - i : 32);
            memcpy(ep.e, g_enray_out + i, ep.n * sizeof(EnemyRay));
            sendto(g_coop_sock, (const char *)&ep, (int)(12 + ep.n * sizeof(EnemyRay)), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_enray_stats[0] += ep.n;
        }
        g_enray_out_n = 0;
        if (g_hit_out_n) {                                   // PHASE 3: host-decided hits on the joiner
            struct { uint32_t magic, seq, n; HitMsg h[16]; } hp;
            hp.magic = 0x54484C43; hp.seq = n; hp.n = (uint32_t)g_hit_out_n;
            memcpy(hp.h, g_hit_out, g_hit_out_n * sizeof(HitMsg));
            sendto(g_coop_sock, (const char *)&hp, (int)(12 + hp.n * sizeof(HitMsg)), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_hit_stats[0] += hp.n;
            g_hit_out_n = 0;
        }
        if (g_ex_out_n) {                                    // CLEX: this frame's explosions (both roles)
            struct { uint32_t magic, seq, n; ExMsg x[4]; } ep2;
            ep2.magic = 0x58454C43; ep2.seq = n; ep2.n = (uint32_t)g_ex_out_n;
            memcpy(ep2.x, g_ex_out, g_ex_out_n * sizeof(ExMsg));
            sendto(g_coop_sock, (const char *)&ep2, (int)(12 + ep2.n * sizeof(ExMsg)), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_ex_stats[0] += ep2.n;
            g_ex_out_n = 0;
        }
        if (g_cfg.coop_role == 2 && g_trig_req_n) {          // CLTQ: the joiner's trigger requests (sent 3 times: UDP)
            struct { uint32_t magic, seq, n; uint16_t id[256]; } rq;
            uint32_t qtag = 0;
            int qn = coop_trig_req_pack(rq.id, &qtag);       // in the HOST's indices (TRIGGER LIST MAP); 0 = they wait
            if (qn > 0) {
                rq.magic = 0x51544C43; rq.seq = n; rq.n = (uint32_t)qn | (qtag << 16);
                for (int r3 = 0; r3 < 3; r3++)
                    sendto(g_coop_sock, (const char *)&rq, 12 + qn * 2, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            }
        }
        coop_trig_hobj_send();                               // CLTO: the host's trigger list objects (the joiner's map)
        if (g_cfg.coop_role == 1 && g_sp_sync == 1 && g_sp_led_n) {   // CLSP: the host's spawn-count LEDGER (every 6th frame)
            static uint32_t sf;
            if ((sf++ % 6) == 3) {
                struct { uint32_t magic, seq, n; struct { uint32_t obj, part, cnt; } e[COOP_SP_LED_MAX]; } sp2;
                sp2.magic = 0x50534C43; sp2.seq = n; sp2.n = (uint32_t)g_sp_led_n;
                memcpy(sp2.e, g_sp_led, g_sp_led_n * 12);
                sendto(g_coop_sock, (const char *)&sp2, 12 + g_sp_led_n * 12, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            }
        }
        if (g_cfg.coop_role == 1 && g_trig_sync == 1 && g_trig_n) {   // CLTG: the host's trigger activation counts (every 6th frame)
            static uint32_t tf;
            if ((tf++ % 6) == 0) {
                struct { uint32_t magic, seq, n; uint16_t cnt[512]; } tp;
                tp.magic = 0x47544C43; tp.seq = n; tp.n = (uint32_t)g_trig_n | (coop_sync_tag(g_trig_n) << 16);
                memcpy(tp.cnt, g_trig_cnt, g_trig_n * 2);
                sendto(g_coop_sock, (const char *)&tp, 12 + g_trig_n * 2, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            }
        }
        if (g_xd_out_n) {                                    // explosion / melee hits on the joiner
            struct { uint32_t magic, seq, n; XdMsg x[4]; } xp;
            xp.magic = 0x44584C43; xp.seq = n; xp.n = (uint32_t)g_xd_out_n;   // "CLXD"
            memcpy(xp.x, g_xd_out, g_xd_out_n * sizeof(XdMsg));
            sendto(g_coop_sock, (const char *)&xp, (int)(12 + xp.n * sizeof(XdMsg)), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            g_xd_out_n = 0;
        }
        static uint32_t erl;
        if ((erl++ % 300) == 0 && (g_enray_stats[0] | g_enray_stats[1]))
            logf("coop: enemy ray: sent %u received %u used by puppets %u (shifted onto us %u) | puppet pellets without a host ray %u",
                 g_enray_stats[0], g_enray_stats[1], g_enray_stats[2], g_enray_stats[4], g_enray_stats[3]);
        static uint32_t sl;
        if ((sl++ % 120) == 0 && (g_shot_stats[0] | g_shot_stats[1]))
            logf("coop: hit sync: rays sent %u received %u used by clone pellets %u (extra replay shots %u) dropped stale %u | joiner hits on enemies %u (damage %.0f)",
                 g_shot_stats[0], g_shot_stats[1], g_shot_stats[2], g_shot_stats[4], g_shot_stats[3], g_jhit_n, g_jhit_dmg);
    }
    g_shot_out_n = 0;   // solo / no socket: never accumulate
    g_enray_out_n = 0;
    g_hit_out_n = 0;
    g_xd_out_n = 0;
    g_ex_out_n = 0;
}

// CROSSHAIR POINT (owner: "aim at crosshair point"). The clone's gun sits ~0.5 m below its
// player's eye; aimed PARALLEL to the view it lands low at short range. Each sender now
// traces its own crosshair ray with the game's line test FUN_001DAFF0 (port NOTES: thiscall,
// ECX = end vec4, EAX = start vec4; stack: world *0x2D45D4, mask, entity to ignore, flag,
// out* (+0 hit point, +0x10 normal, +0x20 fraction); mask 0x21 = the game's own LOS/bullet
// tests) and sends the hit point; the clone converges its gun on it.
volatile uint32_t g_rc_fn = 0x001DAFF0, g_rc_end, g_rc_start, g_rc_world, g_rc_mask, g_rc_ign, g_rc_flag, g_rc_out, g_rc_esp;
volatile uint8_t g_rc_ret;
__declspec(naked) void coop_thunk_raycast()
{
    __asm {
        pushad
        mov dword ptr [g_rc_esp], esp
        push dword ptr [g_rc_out]
        push dword ptr [g_rc_flag]
        push dword ptr [g_rc_ign]
        push dword ptr [g_rc_mask]
        push dword ptr [g_rc_world]
        mov ecx, dword ptr [g_rc_end]
        mov eax, dword ptr [g_rc_start]
        call dword ptr [g_rc_fn]
        mov byte ptr [g_rc_ret], al
        mov esp, dword ptr [g_rc_esp]
        popad
        ret
    }
}
// trace from obj's eye along its look; out = the point the crosshair sits on (or 120 m out)
bool coop_crosshair_point(uint32_t obj, float out[3], float *dist)
{
    if (obj < 0x80000000 || obj >= 0x84000000) return false;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (world < 0x80000000 || world >= 0x84000000) return false;
    __declspec(align(16)) static float a[4], b[4], res[16];
    const volatile float *eye = (const volatile float *)(uintptr_t)(obj + 0x100), *F = (const volatile float *)(uintptr_t)(obj + 0xF0);
    const float R = 300.0f;
    for (int k = 0; k < 3; k++) { a[k] = eye[k]; b[k] = eye[k] + F[k] * R; }
    a[3] = b[3] = 1.0f;
    memset(res, 0, sizeof res); res[8] = 2.0f;
    g_rc_world = world; g_rc_mask = 0x21; g_rc_ign = obj; g_rc_flag = 1;
    g_rc_start = (uint32_t)(uintptr_t)a; g_rc_end = (uint32_t)(uintptr_t)b; g_rc_out = (uint32_t)(uintptr_t)res;
    g_rc_ret = 0;
    coop_thunk_raycast();
    float fr = res[8];
    if (g_rc_ret && fr >= 0.0f && fr <= 1.0f) {
        for (int k = 0; k < 3; k++) out[k] = res[k];
        *dist = fr * R;
    } else {
        for (int k = 0; k < 3; k++) out[k] = eye[k] + F[k] * 120.0f;
        *dist = 120.0f;
    }
    return true;
}
volatile float g_hand_world[3]; volatile int g_hand_ok; volatile uint64_t g_hand_ms;   // the clone's gun hand (world), set after each bend
// clone side: the remote crosshair point -> yaw/pitch from the clone's gun height
bool coop_converged_aim(float *yaw, float *pitch)
{
    // OFF by default (owner two-PC play 20261129: "player aim seems to affect the self model when the aim distance changes,
    // creating a jittering effect especially when there is a window; the self model aim shouldn't depend on the aim
    // distance of the player but only the player direction"): aiming the gun from the hand at the crosshair POINT made it
    // jump whenever that point jumped between near and far (a window frame, then the room behind). The partner's model
    // now aims along the partner's look direction only (its bullets fly the partner's real rays anyway).
    // COOP_AIM_POINT=1 = the crosshair-point aim again.
    static int off = -1;
    if (off < 0) { char e[8] = {0}; off = !(GetEnvironmentVariableA("COOP_AIM_POINT", e, sizeof e) && e[0] == '1'); }
    if (off || g_coop_host_pawnmat[7] != 1.0f || !g_coop_host_ms || GetTickCount64() - g_coop_host_ms > 400) return false;
    uint32_t c = g_p10_gdst;
    if (c < 0x80000000 || c >= 0x84000000) return false;
    const volatile float *feet = (const volatile float *)(uintptr_t)(c + 0xA0), *F = (const volatile float *)(uintptr_t)(c + 0x90);
    // gun origin ~ chest front: feet + 1.35 m up + 0.3 m along the body facing
    float o[3] = {feet[0] + 0.3f * F[0], feet[1] + 1.35f, feet[2] + 0.3f * F[2]};
    // play 22:32 (owner: "the rifle aim is still off"): the rifle hand sits ~0.5 m to the
    // SIDE of that centre line (bone 24 model x -0.48) -> the barrel ran parallel to the
    // crosshair ray, half a metre beside it (2-4 deg at the 8-17 m seen in play). Use the
    // clone's real hand (last bend's bone 24, world) when it is fresh and near the body.
    if (g_hand_ok && GetTickCount64() - g_hand_ms < 200) {
        float hx = g_hand_world[0] - feet[0], hz = g_hand_world[2] - feet[2];
        if (hx * hx + hz * hz < 1.5f * 1.5f) for (int k = 0; k < 3; k++) o[k] = g_hand_world[k];
    }
    float dx = g_coop_host_pawnmat[8] - o[0], dy = g_coop_host_pawnmat[9] - o[1], dz = g_coop_host_pawnmat[10] - o[2];
    float h = sqrtf(dx * dx + dz * dz);
    if (h * h + dy * dy < 2.25f) return false;   // closer than 1.5 m: the plain look is better
    *yaw = 57.2957795f * atan2f(dx, dz);
    *pitch = 57.2957795f * atan2f(-dy, h);       // + = down (link convention)
    return true;
}
// The marker's position on the guest's screen, in fractions of the picture rect.
// false = stale packet, off-camera or too close. Runs on the game thread (Swap).
bool coop_marker_screen(float out[2])
{
    if (GetTickCount64() - g_coop_host_ms > 400) return false;
    return coop_project_point((const float *)g_coop_host_pos, out);
}

// THE PARTNER TAG (coop.h). Held: full; released: 3 s more at full, then a 0.5 s fade.
static volatile int g_tag_held;
static volatile uint64_t g_tag_release_ms;
void coop_partner_tag_input(bool held)
{
    if (held == (g_tag_held != 0)) return;
    g_tag_held = held ? 1 : 0;
    if (!held) g_tag_release_ms = GetTickCount64();
    static int tl;
    if (tl++ < 40) logf("coop: partner tag: %s", held ? "shown (Show objectives held)" : "released - fades out in 3 s");
}
float coop_partner_tag_alpha()
{
    if (!g_cfg.coop_role) return 0.0f;
    if (g_tag_held) return 1.0f;
    if (!g_tag_release_ms) return 0.0f;
    uint64_t dt = GetTickCount64() - g_tag_release_ms;
    if (dt < 3000) return 1.0f;
    if (dt < 3500) return 1.0f - (float)(dt - 3000) / 500.0f;
    return 0.0f;
}
bool coop_partner_tag_point(float out[3])
{
    uint32_t c = g_p10_gdst;   // the partner clone
    if (!g_cfg.coop_role || c < 0x80000000 || c >= 0x84000000) return false;
    if (!g_coop_host_ms || GetTickCount64() - g_coop_host_ms > 2000) return false;   // no partner packets: no tag
    if (coop_peer_spectating() || g_hot_spect) return false;   // a hot join spectator (or we are one): nobody to point at
    const volatile float *feet = (const volatile float *)(uintptr_t)(c + 0xA0);
    out[0] = feet[0]; out[1] = feet[1] + 2.05f; out[2] = feet[2];   // a little above the head of a standing soldier
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

// Generic: project a world point through the guest's own camera (fractions of the picture
// rect); false when behind the camera or outside it.
bool coop_project_point(const float wpos[3], float out[2])
{
    float hx = wpos[0], hy = wpos[1], hz = wpos[2];
    uint32_t ctrl = g_coop_last_ctrl;
    if (ctrl < 0x10000 || ctrl >= 0x84000000) return false;
    uint32_t obj = *(const uint32_t *)(uintptr_t)(ctrl + 0x8C);
    if (obj < 0x10000 || obj >= 0x84000000) return false;
    const float *eye = (const float *)(uintptr_t)(obj + 0x100);
    const float *L = (const float *)(uintptr_t)(obj + 0xD0);
    const float *U = (const float *)(uintptr_t)(obj + 0xE0);
    const float *F = (const float *)(uintptr_t)(obj + 0xF0);
    float dx = hx - eye[0], dy = hy - eye[1], dz = hz - eye[2];
    float depth = dx * F[0] + dy * F[1] + dz * F[2];
    if (depth < 0.3f) return false;

    // The fov input is horizontal degrees; 70 = the game's 4:3 default, 86 = the game's
    // widescreen equivalent. Widescreen mode is on by default.
    float adjusted_fov = g_cfg.widescreen && g_cfg.fov <= 70.0f ? 86.0f : g_cfg.fov;
    float hTan = tanf(adjusted_fov * 3.14159265f / 360.0f);
    float vTan = hTan * 0.75f; // the 4:3 vertical extent (calibratable from screenshots)
    float sx = (dx * L[0] + dy * L[1] + dz * L[2]) / (depth * 2 * hTan);
    float sy = (dx * U[0] + dy * U[1] + dz * U[2]) / (depth * 2 * vTan);
    if (sx < -1.05f || sx > 1.05f || sy < -1.05f || sy > 1.05f) return false;
    out[0] = 0.5f + sx * 0.5f;
    out[1] = 0.5f - sy * 0.5f;
    return true;
}
void install_coop_rules(void)
{
    {
        uint32_t site = xbe_va(0x001ED2B0);
        auto *code = (uint8_t *)(uintptr_t)site;
        static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};
        if (memcmp(code, kExpect, 6) != 0) logf("coop: co-op difficulty: 001ed2b0 bytes mismatch - blasts not scaled");
        else {
            g_xdm_resume = site + 6;
            code[0] = 0xE9;
            int32_t rel = (int32_t)((uintptr_t)coop_thunk_player_blast - (site + 5));
            memcpy(code + 1, &rel, 4);
            code[5] = 0x90;
            logf("coop: co-op difficulty: blast hook installed at FUN_001ed2b0");
        }
    }
    {
        uint32_t site = xbe_va(0x001EE1FF);
        auto *code = (uint8_t *)(uintptr_t)site;
        static const uint8_t kExpect[8] = {0x33, 0xC9, 0x8A, 0xAD, 0xB0, 0x5C, 0x00, 0x00};
        if (memcmp(code, kExpect, 8) != 0) logf("coop: special weapons: 001ee1ff bytes mismatch - switch not installed");
        else {
            g_spw_resume = site + 8;
            code[0] = 0xE9;
            int32_t rel = (int32_t)((uintptr_t)coop_thunk_special - (site + 5));
            memcpy(code + 1, &rel, 4);
            code[5] = code[6] = code[7] = 0x90;
            logf("coop: special weapons switch installed at 0x1EE1FF");
        }
    }
}

void udp_init()
{
    if (g_cfg.coop_send.empty()) return;
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return;
    size_t colon = g_cfg.coop_send.rfind(L':');
    if (colon == std::wstring::npos) return;
    std::string host = narrow(g_cfg.coop_send.substr(0, colon));
    int port = _wtoi(g_cfg.coop_send.c_str() + colon + 1);
    g_coop_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    g_coop_t0 = GetTickCount64();   // the --downed-at epoch (process-ish start)
    if (g_coop_sock == INVALID_SOCKET) return;
    g_coop_target.sin_family = AF_INET;
    g_coop_target.sin_port = htons((uint16_t)port);
    InetPtonA(AF_INET, host.c_str(), &g_coop_target.sin_addr);
    if (g_coop_target.sin_addr.s_addr == 0) { g_coop_sock = INVALID_SOCKET; return; }
    logf("coop: telemetry -> udp:%s:%d", host.c_str(), port);
}

void marker_init()
{
    if (g_cfg.coop_listen_port <= 0 || g_cfg.coop_listen_port > 65535) return;
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return;
    g_coop_listens = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_coop_listens == INVALID_SOCKET) return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)g_cfg.coop_listen_port);
    if (bind(g_coop_listens, (const sockaddr *)&a, sizeof a) != 0) {
        logf("coop: cannot bind udp %d; marker off", g_cfg.coop_listen_port);
        g_coop_listens = INVALID_SOCKET;
        return;
    }
    u_long nb = 1;
    ioctlsocket(g_coop_listens, FIONBIO, &nb);
    g_coop_hTan = tanf(g_cfg.fov * 3.14159265f / 360.0f);
    g_coop_vTan = g_coop_hTan * 0.75f;
    logf("coop: marker listening on udp:%d (hTan %.4f vTan %.4f)", g_cfg.coop_listen_port, g_coop_hTan, g_coop_vTan);
}

// The pawn-capture install (split out for the hook-matrix bisect: the pure-read
// pawn hook can be enabled without its redirect).
void install_pawncap()
{
    constexpr uint32_t kPawnSite = 0x001DF449;
    uint32_t psite = xbe_va(kPawnSite);
    auto *pcode = (uint8_t *)(uintptr_t)psite;
    if (pcode[0] == 0x57 && (pcode[1] == 0x89 || pcode[1] == 0x8B) &&
        pcode[3] == 0x33 && pcode[4] == 0xC0) {
        g_pawncap_resume = (volatile void *)(psite + 5);
        pcode[0] = 0xE9;
        int32_t prel = (int32_t)((uintptr_t)coop_thunk_pawncap - (psite + 5));
        memcpy(pcode + 1, &prel, 4);
        logf("coop: pawn capture installed at FUN_001df440 (site +9)");
    } else {
        logf("coop: 001df449 bytes %02x %02x %02x %02x %02x mismatch; no pawn capture",
             pcode[0], pcode[1], pcode[2], pcode[3], pcode[4]);
    }
}

// The hooks the co-op switches turn on (--coop-clone, --skin-hook, --coop-downed ...): at the start with the switches,
// or once from coop_activate when a CO-OP lobby starts a mission (fe/coop_menu.cpp). Never twice.
void install_coop_features()
{
    static bool done;
    if (done) return;
    done = g_cfg.coop_clone;   // ms1: a start WITHOUT the co-op switches installs nothing here - the lobby's call must still run
    // Pilot 12b: the pawn-def capture gate (the LAST new hook relative to the
    // gun-having run 21; bisected with the register hook OFF).
    if (g_cfg.skin_hook) install_skin_hook();   // --skin-hook: arm-aim skeleton work
    if (g_cfg.coop_clone) install_pellet_hook();   // hit sync: per-pellet ray hook
    if (g_cfg.coop_clone) install_partner_muzzle();   // the partner's magnum flash at its muzzle (coop_partner.cpp)
    if (g_cfg.coop_clone) install_damage_hook();   // clone shield + relay: bullets on the clone are skipped (and relayed on the host)
    if (g_cfg.coop_clone) { install_weapon_guard(); install_null_guard(); install_target_guard(); install_dying_guard(); install_coop_rules(); install_react_scale(); install_body_guard(); install_puppet_brain(); install_lookup_guard(); install_trigger_sync(); install_spawn_gate(); install_node_claim(); install_slot_pick(); install_retire_guard(); install_death_guard(); install_pick_guard(); coop_jp_install(); install_anim_sync(); install_projectile_sync(); install_sat_guard(); install_bp_guard(); install_ammo_guard(); install_agent_list_guard(); install_reg_once(); install_throw_trace(); install_objective_sync(); install_prop_sync(); install_piece_sync(); install_pickup_sync(); install_drop_sync(); if (g_cfg.coop_role) { install_no_pause(); install_restart_rule(); } install_clone_shield(); install_explosion_log(); }  // null-weapon guard; clone shield: explosions/stealth damage on the clone is skipped
    install_sight_trace();   // COOP_SIGHT_TRACE=1: every awareness record + its caller chain
    { extern void install_sound_zone_fix(void); install_sound_zone_fix(); }   // the enemy-weapon sound zone holds the merged bank (any mode)
    if (g_cfg.as_log) install_as_log();   // HUD clip discovery
    if (g_cfg.coop_downed || g_cfg.hide_test || g_cfg.msg_test) install_render_gates();   // hide HUD/viewmodel while downed
    install_exit_sync();   // the shared level exit (needs a co-op role)
    if (g_cfg.coop_downed) { install_downed_hook(); install_death_backstop(); }      // downed: killing blows clamp to hp 1 + spectator + X respawns
    // early bend (after the bone-hierarchy pass) = the default for --skin-bones 1;
    // --bend-at-draw keeps the old draw-time bend (helmet does not follow)
    if (g_cfg.skin_hook && g_cfg.skin_bones == 1 && !g_cfg.bend_at_draw) install_bonepass_hook();

}

void install_loop_tail()
{
    static bool done;
    if (done) return;
    // The loop-tail injection hook: with --coop-clone the clone is prepared BEFORE the
    // loader body (coop_level_prepare from level_thunk), so the loop-tail thunk only
    // reads the level object for the clone's position overlay tracking.
    if (g_coop_clone) {
        done = true;
        uint32_t tsite = xbe_va(kLoopTailSite);
        auto *tcode = (uint8_t *)(uintptr_t)tsite;
        if (memcmp(tcode, kLoopTailExpect, sizeof kLoopTailExpect) == 0) {
            g_loop_out = tsite + sizeof kLoopTailExpect;
            tcode[0] = 0xE9;
            int32_t trel = (int32_t)((uintptr_t)level_loop_thunk - (tsite + 5));
            memcpy(tcode + 1, &trel, 4);
            logf("coop: loop-tail injection installed at FUN_001eb544");
        } else {
            logf("coop: loop tail 0x%08x bytes do not match this build; injection off", tsite);
        }
    }

}

// CO-OP lobby (owner, day 15, step 3): the lobby made the link - set what the play script's switches set
// (--coop-role, --coop-send / --coop-listen, --coop-clone --pawn-on --p13-on --skin-hook --skin-bones 1 --coop-log
// --role-label --coop-downed --no-markers) and install the hooks, in the menus before the mission loads. The host
// listens on 44001 and sends to the joiner's 44000, the joiner the other way (two copies on one PC work too).
// SHARED CINEMATIC SKIP (owner, day 15: "if there's a cinematic before a mission both players need to press a button to
// skip; a popup during the cutscene says that a player wants to skip"): "CLSK" = this player pressed skip (fe/coop_menu.cpp)
volatile uint32_t g_coop_peer_skip;
volatile uint64_t g_coop_peer_skip_ms;
// SHARED INTRO-TEXT SKIP (owner two-PC play 20261115: "the intro text at the beginning of the level should be skipped for
// all players when a player presses a button"): "CLIT" = this player skipped the intro text (fe/coop_menu.cpp
// coop_intro_gate); the partner's copy then presses START itself.
volatile uint32_t g_coop_peer_intro;
volatile uint64_t g_coop_peer_intro_ms;

void coop_activate(int role, uint32_t peer_ip)
{
    g_coop_downed = 0; g_coop_peer_downed = 0; g_coop_bled = 0; g_coop_revive_prog = 0; g_coop_peer_revive = 0;   // a new mission: nobody starts downed
    g_coop_host_ms = 0;   // a new session: no partner packet yet (the 20-s silence check starts at the first one)
    g_peer_alive_ms = 0;
    // REJOIN (owner two-PC play 20261120): a second session in the same window kept the first partner's numbers - the
    // loading barrier, the position snapshots and the event sequence filters threw the new partner's packets away.
    // rj2 (owner two-PC play 20261121 on 0.9.2: "the joiner finished loading but the host was still in the loading screen
    // waiting"): the joiner left the lobby after the results (its session ENDED) and joined again - a fresh session there
    // (load numbers from 1) - while the host's session had stayed on ("already active") and kept counting (load #2): it
    // waited for a #2 the joiner never sends. Every mission start from the lobby (both roles call this: the host at START
    // MISSION, the joiner at the host's CLAC) now clears this state, whether the session is new or still on.
    logf("coop: activate: %s - partner state cleared (loads so far %u, snapshots %u)",
         g_cfg.coop_role && g_coop_sock != INVALID_SOCKET ? "mission start in a running session" : "new session", g_load_seq, g_snap_w);
    g_load_base = g_load_seq; g_peer_load_seq = 0; g_load_sent_seq = 0;
    g_load_wait_since = 0; g_load_send_ms = 0; g_load_go_ms = 0; g_coop_load_ui = 0;
    g_snap_w = 0;
    g_an_last_in = 0; g_ob_last_in = 0; g_pj_last_in = 0;
    // two-PC play 20261203 on -156 (joiner crash 0x810e9, coop_thunk_objective, at the start of mission 4 played a second time):
    // the joiner's g_ob_last_in went back to 0 here but the HOST kept resending its last 16 objective actions of the mission
    // before ("CLOB", every 10th frame) - the joiner replayed them on the new level. After mission 1 -> 4 those addresses held
    // other objects ("not an objective node here - skipped"); after 4 -> 4 the same addresses were objective nodes again, not set
    // up yet (+0x20 = 0x32) -> the replay read 0x3E. The host's history belongs to its mission: cleared here (its sequence
    // numbers keep counting up).
    memset(g_ob_hist, 0, sizeof g_ob_hist); g_ob_hist_w = 0;
    g_coop_peer_skip = 0; g_coop_peer_intro = 0;
    coop_return_reset();   // RETURN TO LOBBY: a new mission
    // rj3 (owner two-PC play 20261121 on -88: "they got disconnected after loading the mission after the joiner rejoined
    // the lobby"): the joiner's LEAVE LOBBY sent CLQT; the host (session still on, in its lobby) kept "the partner left"
    // set, and 4 s into the next mission its play tick acted on it (QuitLevel, session ended). A mission start clears it.
    if (g_quit_in) logf("coop: activate: an old 'the partner left' (from the lobby) is cleared - the partner is back");
    if (g_partner_gone) logf("coop: activate: playing alone ends - a partner is here again");
    g_partner_gone = 0;
    if (g_hot_spect) logf("coop: activate: a new mission - hot join spectating ends");
    g_hot_spect = 0;
    coop_jcu_end("a new mission");
    g_quit_in = 0;
    if (g_cfg.coop_role && g_coop_sock != INVALID_SOCKET) { logf("coop: activate: already active (role %d)", g_cfg.coop_role); return; }
    g_session_over = false; g_quit_in = 0; g_coop_end_msg[0] = 0;
    in_addr ia; ia.s_addr = peer_ip;
    char ip[32] = {0};
    inet_ntop(AF_INET, &ia, ip, sizeof ip);
    g_cfg.coop_role = role;
    cheats_apply();   // 0.4.0 merge: the solo cheats go off for the session
    g_cfg.coop_clone = true; g_cfg.pawn_cap = true; g_cfg.p13_redirect = true; g_cfg.skin_hook = true; g_cfg.skin_bones = 1;
    // owner (20261115): "the HOST / JOINER banner on top keeps showing in regular play - only during our tests": the
    // lobby no longer turns it on; only --role-label (the test scripts) does
    g_cfg.coop_log = true; g_cfg.coop_downed = true; g_cfg.no_markers = true;
    g_cfg.coop_send = widen(std::string(ip) + (role == 1 ? ":44000" : ":44001"));
    g_cfg.coop_listen_port = role == 1 ? 44001 : 44000;
    if (g_coop_sock != INVALID_SOCKET) closesocket(g_coop_sock);
    if (g_coop_listens != INVALID_SOCKET) closesocket(g_coop_listens);
    g_coop_sock = INVALID_SOCKET; g_coop_listens = INVALID_SOCKET;
    udp_init();
    marker_init();
    g_coop_marker_on = g_coop_listens != INVALID_SOCKET ? 1 : 0;
    g_coop_clone = 1;
    if (!g_pawncap_on) { g_pawncap_on = 1; install_pawncap(); }
    g_p13_on = 1;
    install_coop_features();
    install_loop_tail();
    install_formation_guard();   // missions 4 / 5: an AI formation with nothing to follow (level survey 20261114)
    install_form_trace();        // formation leave mirror (private brain copies) + COOP_FORM_TRACE=1
    install_think_skip();        // our own bodies' brains do not think (owner 20261114)
    install_loc_probe();         // the game's real checkpoint popup (playtest 20261114 #7)
    install_sprint();            // co-op sprint (owner 20261115)
    logf("coop: ACTIVATED from the CO-OP lobby as %s - peer %s, send :%s, listen :%d (%s)", role == 1 ? "HOST" : "JOINER", ip,
         role == 1 ? "44000" : "44001", g_cfg.coop_listen_port, g_coop_sock != INVALID_SOCKET && g_coop_listens != INVALID_SOCKET ? "sockets up" : "SOCKET FAILED");
}

// HOT JOIN (owner 20261208, step 2): HOST - a joiner took our checkpoint (fe/coop_menu.cpp hot_host_poll) and loads the
// mission: it becomes our partner. Our packets go to its address from now on, and the per-partner state starts again as
// at a mission start (coop_activate): the loading numbers (its load was its own: the next one is #1 for both), the position
// snapshots, the event sequence filters. We play alone until its first state packet (coop_quit_step -> coop_partner_back).
void coop_hot_accept(uint32_t ip)
{
    if (g_cfg.coop_role != 1 || g_coop_sock == INVALID_SOCKET) return;
    in_addr ia; ia.s_addr = ip;
    char txt[32] = {0};
    inet_ntop(AF_INET, &ia, txt, sizeof txt);
    g_coop_target.sin_addr.s_addr = ip;
    g_load_base = g_load_seq; g_peer_load_seq = 0; g_load_sent_seq = 0;
    g_load_wait_since = 0; g_load_send_ms = 0; g_load_go_ms = 0;
    g_snap_w = 0;
    g_an_last_in = 0; g_ob_last_in = 0; g_pj_last_in = 0;
    g_coop_peer_skip = 0; g_coop_peer_intro = 0; g_quit_in = 0;
    g_coop_host_ms = 0; g_peer_alive_ms = 0;
    g_cp_peer_part = -1;   // the old partner's world part (the hot catch-up waits for the new one's)
    g_cp_peer_sec = 0;     // and its section number (the new joiner takes ours once it reaches our part: HOT JOIN PART CATCH-UP)
    extern uint64_t g_hot_wait_ms;
    g_hot_wait_ms = GetTickCount64();
    logf("coop: HOT JOIN: %s is our new partner (packets to %s:%u) - it loads the mission; we play on alone until it is in",
         txt, txt, ntohs(g_coop_target.sin_port));
}

// Install everything. Called once from main after the other input patches.
void install_coop_module()
{
    if (!g_coop_t0) g_coop_t0 = GetTickCount64();   // epoch for --downed-at / --hide-test (udp_init only sets it with --coop-send)
    if (g_cfg.coop_off) { logf("coop: module skipped (--no-coop baseline run)"); return; }
    if (!g_cfg.known_build && !g_cfg.pal_build) return;

    // Route B sockets first (cheap, no game memory touched).
    g_coop_sock = INVALID_SOCKET;
    g_coop_listens = INVALID_SOCKET;
    udp_init();
    marker_init();
    g_coop_marker_on = g_coop_listens != INVALID_SOCKET ? 1 : 0;

    // Stage 1: the player bridge (this-call patch at FUN_001ec450).
    uint32_t site = xbe_va(kSite);
    auto *code = (uint8_t *)(uintptr_t)site;
    if (memcmp(code, kExpect, sizeof kExpect) != 0) {
        logf("coop: code at 0x%08x does not match this build; the co-op bridge stays off", site);
        return;
    }
    g_coop_resume = site + 6;
    if (g_cfg.coop_log)
        logf("coop: bridge installed at FUN_001ec450, logging every %u calls (%s%s)",
             g_coop_log_every, g_coop_sock != INVALID_SOCKET ? "telemetry on" : "telemetry off",
             g_coop_listens != INVALID_SOCKET ? ", marker on" : "");
    else
        logf("coop: bridge installed at FUN_001ec450, logging off");
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;

    // Stage 2 pilot: the clone flag gates the legacy paths; the hook matrix runs on
    // dedicated flags (the regcap stays OFF after the gun bisect until isolated).
    g_coop_clone = g_cfg.coop_clone;
    if (g_cfg.pawn_cap) { g_pawncap_on = 1; install_pawncap(); }
    if (g_cfg.p13_redirect) g_p13_on = 1;
    g_regc_quiet = 1;
    g_regcap_on = g_cfg.pawn_cap ? 0 : 0;   // kept off pending the viewmodel isolation
    uint32_t ssite = xbe_va(kSpawnSite);
    auto *scode = (uint8_t *)(uintptr_t)ssite;
    if (memcmp(scode, kSpawnExpect, sizeof kSpawnExpect) == 0) {
        g_spawn_resume = ssite + sizeof kSpawnExpect;
        scode[0] = 0xE9;
        int32_t srel = (int32_t)((uintptr_t)spawn_thunk - (ssite + 5));
        memcpy(scode + 1, &srel, 4);
        memset(scode + 5, 0x90, sizeof kSpawnExpect - 5);
        logf("coop: spawn capture installed at FUN_001df340");
    }

    // Pilot 12: the world-register capture (the spawner identity hunt: every
    // body registration through FUN_001ce1f0 logs its caller's return address).
    // VIEWMODEL GATE: the hook is suspect #1 for the vanishing first-person gun
    // (bisected: the gun is present in the pre-regcap runs with the same redirect
    // era missing). Default OFF this round; the pawn-side adoption is deterministic.
    constexpr uint32_t kRegSite = 0x001CE1F0;
    if (g_regcap_on) {
    uint32_t rsite = xbe_va(kRegSite);
    auto *rcode = (uint8_t *)(uintptr_t)rsite;
    static const uint8_t kRegExpect[5] = {0x55, 0x8B, 0xEC, 0x83, 0xE4};
    if (memcmp(rcode, kRegExpect, sizeof kRegExpect) == 0) {
        g_regcap_resume = (volatile void *)(rsite + 6);   // after the AND ESP,-16 straddle
        rcode[0] = 0xE9;
        int32_t rrel = (int32_t)((uintptr_t)coop_thunk_regcap - (rsite + 5));
        memcpy(rcode + 1, &rrel, 4);
        logf("coop: register capture installed at FUN_001ce1f0");
    } else {
        logf("coop: 001ce1f0 bytes mismatch; no register capture");
    }
    } else {
        logf("coop: register capture skipped (g_regcap_on = 0, the viewmodel gate)");
    }

    install_coop_features();   // the flag-gated hooks (also run later by coop_activate, from the CO-OP lobby)

    // The spawn-#4 pose redirect is armed by --p13-on above (the def overwrite of
    // the natural soldier = the beat hijack that cost the viewmodel, replaced by
    // the pilot-13e factory replay in coop_pilot10_try).

    // Stage 2 pilot: the clone flag gates the loop-tail injection.
    g_coop_clone = g_cfg.coop_clone;
    g_regc_quiet = 1;   // the capture loggers stay silent (the logf flood was the
                        // prime suspect for the missing first-person viewmodel)

    // Stage 2 capture B: the level driver.
    uint32_t lsite = xbe_va(kLevelSite);
    auto *lcode = (uint8_t *)(uintptr_t)lsite;
    if (memcmp(lcode, kLevelExpect, sizeof kLevelExpect) == 0) {
        g_level_out = lsite + sizeof kLevelExpect;
        lcode[0] = 0xE9;
        int32_t lrel = (int32_t)((uintptr_t)level_thunk - (lsite + 5));
        memcpy(lcode + 1, &lrel, 4);
        logf("coop: level capture installed at FUN_001eb440");
    }

    install_loop_tail();
    install_formation_guard();   // missions 4 / 5: an AI formation with nothing to follow (level survey 20261114)
    install_form_trace();        // formation leave mirror (private brain copies) + COOP_FORM_TRACE=1
    install_think_skip();        // our own bodies' brains do not think (owner 20261114)
    install_loc_probe();         // the game's real checkpoint popup (playtest 20261114 #7)
    install_sprint();            // co-op sprint (owner 20261115)

    // Stage 2 capture C: the stream interpreter journal (FUN_001e1800's 12-byte prologue;
    // the 0x33 after it is the first byte of the next instruction — not part of it).
    constexpr uint32_t kInterpSite = 0x001E1800;
    const uint8_t kInterpExpect[12] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, // push ebp; mov ebp,esp; and esp,-16
        0x81, 0xEC, 0xF8, 0x01, 0x00, 0x00, // sub esp,0x1f8
    };
    uint32_t isite = xbe_va(kInterpSite);
    auto *icode = (uint8_t *)(uintptr_t)isite;
    if (memcmp(icode, kInterpExpect, sizeof kInterpExpect) == 0) {
        g_interp_out = isite + 12;
        icode[0] = 0xE9;
        int32_t irel = (int32_t)((uintptr_t)interp_thunk - (isite + 5));
        memcpy(icode + 1, &irel, 4);
        memset(icode + 5, 0x90, sizeof kInterpExpect - 5);
        logf("coop: stream journal installed at FUN_001e1800");
    } else {
        logf("coop: interpreter site 0x%08x does not match this build; journal off", isite);
    }
}
