// Enemies: spawners, extra copies (ENEMY MULTIPLIERS), the registry, enemy sync, aggro / threats,
// puppets, AI sync.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
// COOP_SPAWNER_DUMP=<sec>[,<sec>..]: every spawner (logic lists 12 / 13) with its gates (RE of area spawning)
void coop_spawner_dump(void)
{
    static float ts[4] = {-1, -1, -1, -1}; static int ti = -1;
    if (ti < 0) { ti = 0; char e[64] = {0}; if (GetEnvironmentVariableA("COOP_SPAWNER_DUMP", e, sizeof e)) sscanf(e, "%f,%f,%f,%f", &ts[0], &ts[1], &ts[2], &ts[3]); }
    if (ti >= 4 || ts[ti] <= 0 || !g_coop_t0 || (float)(GetTickCount64() - g_coop_t0) * 0.001f < ts[ti]) return;
    ti++;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
    uint32_t a5ca8 = 0, a5cac = 0;
    if (world >= 0x80000000) { coop_safe_copy(&a5ca8, world + 0x5CA8, 4); coop_safe_copy(&a5cac, world + 0x5CAC, 4); }
    logf("coop: SPAWNERS at %.0f s: area %08x %08x", ts[ti - 1], a5ca8, a5cac);
    for (int k = 12; k <= 13; k++) {
        uint32_t arr = 0; int n = coop_logic_list(k, &arr);
        for (int i = 0; i < n; i++) {
            uint32_t o = 0; coop_safe_copy(&o, arr + 4 * i, 4);
            if (o < 0x80000000 || o >= 0x84000000) continue;
            uint32_t w[24] = {0}; coop_safe_copy(w, o, 0x60);
            uint8_t b28 = (uint8_t)w[10], b29 = (uint8_t)(w[10] >> 8), b2a = (uint8_t)(w[10] >> 16), b2b = (uint8_t)(w[10] >> 24);
            float t30, t34; memcpy(&t30, &w[12], 4); memcpy(&t34, &w[13], 4);
            logf("coop: spawner L%d[%02d] %08x vt %08x | +18 %08x +1C %08x body %08x | en %u %u gates %u %u | left %d | t %.1f / %.1f | +38 %08x +3C %d +40 %08x +44 %08x",
                 k, i, o, w[0], w[6], w[7], w[9], b28, b29, b2a, b2b, (int)w[11], t30, t34, w[14], (int)w[15], w[16], w[17]);
        }
    }
}
// SPAWN SYNC (day 11). Spawners (logic lists 12 / 13, same objects on both copies) spawn their next
// enemy only after the current one (+0x24) is gone, through FUN_001b3030 (ESI = spawner, AL = ok;
// 0 -> the spawner retries after a short random delay). Split play (ar7): the joiner's local fights
// killed enemies the host still had alive -> the joiner's spawners ran ahead (71 enemies vs the
// host's 23). HOST-AUTHORITATIVE: the host counts each spawner's spawns (+0x24 changing to a new
// body) and sends the counts ("CLSP"); the joiner's spawner may only spawn while its own count is
// behind the host's. Env COOP_SPAWN_SYNC=0 = off.
uint32_t g_sp_obj[256]; int g_sp_n; uint32_t g_sp_T; int g_sp_n_kept;
uint8_t g_sp_cnt[256], g_sp_host_cnt[256]; uint32_t g_sp_last[256]; int g_sp_host_n;
// Two-PC play 20261115 #9 (mission 5, "enemies only on one PC"): the joiner's spawner #36 made its enemy at 326 s, the
// kill sync killed it at 337 s, and the host's copy spawned 3 more (343 / 376 / 421 s) - the joiner's catch-up waited
// until 507 s: it tests the spawner's enemy (+0x24) by its life state, and the game had REUSED that body for another,
// living enemy. g_sp_gone[i] = the enemy this spawner made was seen dead (health <= 0 or life state past 1) - the
// spawner is free from then on, whatever its old body became, until it spawns again.
uint8_t g_sp_gone[256];
// SAME-ADDRESS RESPAWN (owner two-PC play 20261212, Linux host + Windows joiner, mission 1: "some enemies appeared only
// on the host"). The host's spawner 81a66760 made 801e48a0 at 663.6 s; it died, and the ENEMY MULTIPLIERS copy at 689.0 s
// came out on the SAME body address 801e48a0 (the pool reuses addresses). The walk below counts a spawn only when the
// spawner's +0x24 CHANGES, so the copy was never counted: the host's ledger stayed at 1, the joiner was never behind,
// and that enemy (id 6a73d373) fought the joiner unseen for 100+ s (also 81a66d10 / 801e8860, id 9df3c643). The spawn
// gate (FUN_001b3030's entry, ESI = the spawner) now notes every spawn call it lets through (g_sp_try); the walk counts
// an unchanged +0x24 as a NEW spawn when that body was seen dead (g_sp_gone), is alive again, its spawner called its
// spawn since the last pass and the body's owner (+0x10) is not another spawner. A refused call leaves +0x24 on the dead
// body (not alive -> not counted).
uint8_t g_sp_try[256];
// PART CARRY (owner, two-PC play 20261201 on -139, level_04: "enemy desync still occurs for the joiner" - an enemy the
// joiner could not see shot at it): part 4's spawners #0-#3 fired on BOTH copies at the 4 -> 5 switch. The host's
// spawned 50 ms before its switch (ledger part 4); the joiner had switched first, held them while its table was indexed
// again, and from then on looked the host's count up under part 5 (0) - four host enemies (ids 0fd88e22, 62438b32,
// d136ed32, ...) were never made here and fought for 110 s unseen. The joiner keeps its own ledger now; a spawner the
// host is ahead of in the PREVIOUS part spawns its owed enemy in this one (credited to that part), and a spawn this
// copy made there that the host did not counts against this part.
uint64_t g_sp_carry_ms[256];
static uint32_t coop_led_cnt(const g_sp_led_t *l, int n, uint32_t obj, int32_t part)
{
    for (int k = 0; k < n; k++) if (l[k].obj == obj && (int32_t)l[k].part == part) return l[k].cnt;
    return 0;
}
// TELEPORT-WINDOW SPAWN COUNT (two-PC play 20261115 #9, OPEN "missing enemies at teleportation"): the
// trigger / spawn tables drop at a part advance and at a section start and are indexed again 300 ms
// later; the per-frame count walk is off during that window, and a spawn whose new body lands on the
// address the spawner's +0x24 already held (the pool REUSES addresses - gone1: 801e5f20 was spawner
// #13's enemy at 80.4 s, then spawner #23's bfdd4ca2 at 142.3 s on the SAME address) stays invisible
// to the walk forever (b == g_sp_last). Snapshot each indexed spawner's +0x24 and that body's spawn
// ctx (+0x31C) at the DROP; the re-index compares: same address but a different ctx = a new enemy
// made during the switch -> count it there (the walk can never see it); the unchanged body goes into
// g_sp_last so a FRESH re-index does not count an old enemy as a new spawn. A different address is
// left to the walk (kept counts) or the fresh baseline, as before.
uint32_t g_gaps_obj[256], g_gaps_last[256], g_gaps_ctx[256]; int g_gaps_n;
void coop_spawn_gap_snapshot(void)
{
    if (!g_sp_n) return;   // already dropped (an advance re-drops every frame while a slot loads): keep the FIRST baseline
    g_gaps_n = 0;
    for (int i = 0; i < g_sp_n && g_gaps_n < 256; i++) {
        uint32_t o = g_sp_obj[i], b = 0;
        if (!o || !coop_safe_copy(&b, o + 0x24, 4)) continue;
        uint32_t c = 0;
        if (b >= 0x80000000 && b < 0x84000000) coop_safe_copy(&c, b + 0x31C, 4);
        g_gaps_obj[g_gaps_n] = o; g_gaps_last[g_gaps_n] = b; g_gaps_ctx[g_gaps_n] = c;
        g_gaps_n++;
    }
}
int g_sp_sync = -1; uint32_t g_sp_stats[3];   // denied, allowed (joiner), counted
volatile uint32_t g_sg_resume, g_sg_esi, g_sg_deny;
void coop_spawn_table(void)
{
    uint32_t T = *(volatile uint32_t *)(uintptr_t)0x002D45D0;
    if (T == g_sp_T && g_sp_n) return;
    if (!g_sp_T && g_part_ms && GetTickCount64() - g_part_ms < 300) return;   // a level part is being set up: index it after
    static uint32_t old_obj[256], old_last[256]; static uint8_t old_cnt[256]; static int old_n; static int32_t idx_part = -9;
    int32_t wp = coop_world_part();
    old_n = (wp == idx_part) ? g_sp_n_kept : 0;
    if (old_n) { memcpy(old_obj, g_sp_obj, old_n * 4); memcpy(old_cnt, g_sp_cnt, old_n); memcpy(old_last, g_sp_last, old_n * 4); }
    static uint8_t old_gone[256];
    if (old_n) memcpy(old_gone, g_sp_gone, old_n);
    memset(g_sp_cnt, 0, sizeof g_sp_cnt); memset(g_sp_host_cnt, 0, sizeof g_sp_host_cnt); memset(g_sp_last, 0, sizeof g_sp_last); g_sp_host_n = 0;
    memset(g_sp_gone, 0, sizeof g_sp_gone);
    memset(g_sp_try, 0, sizeof g_sp_try);
    idx_part = wp;
    g_sp_idx_part = wp;
    g_sp_T = T; g_sp_n = 0;
    for (int k = 12; k <= 13; k++) {
        uint32_t arr = 0; int n = coop_logic_list(k, &arr);
        for (int i = 0; i < n && g_sp_n < 256; i++) { uint32_t o = 0; coop_safe_copy(&o, arr + 4 * i, 4); g_sp_obj[g_sp_n++] = o; }
    }
    int kept = 0;
    for (int i = 0; i < g_sp_n; i++) for (int j = 0; j < old_n; j++) if (old_obj[j] && old_obj[j] == g_sp_obj[i]) { g_sp_cnt[i] = old_cnt[j]; g_sp_last[i] = old_last[j]; g_sp_gone[i] = old_gone[j]; kept++; break; }
    if (g_gaps_n && g_cfg.coop_role) {   // the teleport-window compare (see coop_spawn_gap_snapshot)
        int credited = 0;
        for (int i = 0; i < g_sp_n; i++) {
            int j = -1;
            for (int k = 0; k < g_gaps_n; k++) if (g_gaps_obj[k] == g_sp_obj[i]) { j = k; break; }
            if (j < 0) continue;
            uint32_t b = 0;
            if (!coop_safe_copy(&b, g_sp_obj[i] + 0x24, 4) || !b || b != g_gaps_last[j]) continue;   // another address: the walk counts it
            uint32_t c = 0;
            if (b >= 0x80000000 && b < 0x84000000) coop_safe_copy(&c, b + 0x31C, 4);
            if (c != g_gaps_ctx[j]) {   // a NEW enemy on the same body address during the table switch
                if (g_sp_cnt[i] < 255) g_sp_cnt[i]++;
                g_sp_stats[2]++;
                g_sp_last[i] = b; g_sp_gone[i] = 0;
                credited++;
                logf("coop: spawn sync: %s spawner %08x made a NEW enemy on the same body %08x during the table switch - counted (count %u)",
                     g_cfg.coop_role == 1 ? "HOST" : "JOINER", g_sp_obj[i], b, g_sp_cnt[i]);
            } else {
                g_sp_last[i] = b;   // the SAME enemy as before the drop: a fresh re-index must not count it as a new spawn
            }
        }
        g_gaps_n = 0;
    }
    g_sp_n_kept = g_sp_n;
    if (g_sp_n) logf("coop: spawn sync: %d spawners indexed (table %08x, world part %d, %d counts kept)", g_sp_n, T, wp, kept);
}
// POOL GUARD (play 20261113_175243 joiner crash 0x189a33): a spawn takes a kind-1 entity pool entry
// (FUN_001df440 -> FUN_001899f0; R+0x22C48+0x7C {entries, used flags, count 16}). The clone holds one
// for the whole level, so the pool can be full while a spawner fires -> FUN_001899f0 returns 0 and
// writes [0+0x20]. Both roles: a spawner may not spawn while the pool is full (it retries after its
// short random delay, the same as any refused spawn).
bool coop_pool_full(void)
{
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, pl[3] = {0};
    if (!coop_safe_copy(pl, R + 0x22C48 + 0x7C, 12) || pl[2] == 0 || pl[2] > 256) return false;
    uint8_t used[256]; if (!coop_safe_copy(used, pl[1], pl[2])) return false;
    for (uint32_t i = 0; i < pl[2]; i++) if (!used[i]) return false;
    return true;
}
uint32_t g_pool_holds;
bool coop_build_test(void);
static void coop_spawn_gate_rule(void);
extern "C" void coop_spawn_gate_check(void)
{
    coop_spawn_gate_rule();
    if (g_sg_deny) return;
    for (int k = 0; k < g_sp_n; k++) if (g_sp_obj[k] == g_sg_esi) { g_sp_try[k] = 1; break; }   // SAME-ADDRESS RESPAWN
}
static void coop_spawn_gate_rule(void)
{
    g_sg_deny = 0;
    if (g_cfg.coop_role == 2 && coop_build_test() && g_p10_done) { g_sg_deny = 1; return; }
    if (g_cfg.coop_role && coop_pool_full()) {
        g_sg_deny = 1;
        if ((g_pool_holds++ % 300) == 0) logf("coop: pool guard: entity pool full - spawner %08x held (%u holds so far)", g_sg_esi, g_pool_holds);
        return;
    }
    if (g_sp_sync != 1 || g_cfg.coop_role != 2) return;
    uint32_t sp = g_sg_esi;
    {   // sw1 (owner two-PC play 20261121: "still some enemies that spawn on the joiner but not the host"): at the part-switch
        // teleport (joiner 877.6) the spawn table is dropped and indexed again ~300 ms later; a spawner that fired in that
        // window was not in the (empty) table and went through unheld - spawners #24 / #25 made two enemies the host
        // never had (own AI, no puppet: +2 enemies on the joiner from then on), and the re-index then credited other
        // spawners for the reused bodies. The joiner now holds every spawn while the table is dropped (3 s at most);
        // a held spawner tries again after its short delay and meets the gate below.
        static ULONGLONG drop_since; static uint32_t wl;
        ULONGLONG now = GetTickCount64();
        if (g_sp_n == 0) {
            if (!drop_since) drop_since = now;
            if (now - drop_since < 3000) {
                g_sg_deny = 1;
                if (wl++ < 40) logf("coop: spawn sync: JOINER spawner %08x held - the spawn table is being indexed again (%.2f s)", sp, (now - drop_since) / 1000.0);
                return;
            }
        } else drop_since = 0;
    }
    int i = -1;
    for (int k = 0; k < g_sp_n; k++) if (g_sp_obj[k] == sp) { i = k; break; }
    if (i < 0) return;                                            // not an indexed spawner: leave it alone
    uint32_t hcnt = 0;                                            // the host's ledger count for THIS object + OUR part
    for (int k = 0; k < g_sp_host_led_n; k++)
        if (g_sp_host_led[k].obj == sp && (int32_t)g_sp_host_led[k].part == g_sp_idx_part) { hcnt = g_sp_host_led[k].cnt; break; }
    {   // PART CARRY (see g_sp_carry_ms): the previous part's difference
        int32_t pp = g_sp_idx_part - 1;
        uint32_t hp = coop_led_cnt((const g_sp_led_t *)g_sp_host_led, g_sp_host_led_n, sp, pp), op = coop_led_cnt(g_sp_led, g_sp_led_n, sp, pp);
        if (hp > op) {
            g_sp_carry_ms[i] = GetTickCount64(); g_sp_stats[1]++;
            static uint32_t cl;
            if (cl++ < 40) logf("coop: spawn sync: JOINER spawner #%d %08x owes the host a spawn from part %d (ours %u, host %u) - let through", i, sp, pp, op, hp);
            return;
        }
        if (op > hp) hcnt = hcnt > op - hp ? hcnt - (op - hp) : 0;   // our extra spawn there stands for the host's here
    }
    if (g_sp_cnt[i] >= hcnt) {
        g_sg_deny = 1; g_sp_stats[0]++;
        static uint32_t dl;
        if ((dl++ % 600) == 0) logf("coop: spawn sync: JOINER spawner #%d %08x held (ours %u, host %u) - %u holds so far", i, sp, g_sp_cnt[i], hcnt, g_sp_stats[0]);
    } else g_sp_stats[1]++;
}
__declspec(naked) void coop_thunk_spawn_gate()       // FUN_001b3030 entry: 8B 46 44 8B 56 40 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_sg_esi], esi
        call coop_spawn_gate_check
        popad
        cmp dword ptr [g_sg_deny], 0
        jne denyspawn
        mov eax, dword ptr [esi + 0x44]
        mov edx, dword ptr [esi + 0x40]
        jmp dword ptr [g_sg_resume]
    denyspawn:
        xor eax, eax
        ret
    }
}
void install_spawn_gate(void)
{
    char e[8] = {0};
    g_sp_sync = (GetEnvironmentVariableA("COOP_SPAWN_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_sp_sync) logf("coop: spawn sync: OFF (COOP_SPAWN_SYNC=0) - the hook stays for the pool guard");
    uint32_t site = xbe_va(0x001B3030);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x8B, 0x46, 0x44, 0x8B, 0x56, 0x40};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: spawn sync: 001b3030 bytes mismatch - not installed"); g_sp_sync = 0; return; }
    g_sg_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_spawn_gate - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: spawn sync installed at FUN_001b3030 (joiner spawners follow the host's spawn counts)");
}
// FORCED SPAWN (play 20261113_184706: "some enemies didn't sync with the joiner"): spawners #31..#41 of
// Veblensk started on the host at 196-263 s with NO synced trigger - a spawner also starts by itself
// when ITS copy's player is near (FUN_001b3070: +0x28 enabled, +0x2A / +0x2B conditions). The joiner
// was elsewhere, so its copies never ran and the host's enemies had no puppet ("not spawned here yet").
// Joiner: a spawner whose host count is ahead of ours and whose current enemy (+0x24) is gone (none,
// or life state not 0/1 - FUN_001b3070's own test) is made to spawn now through the game's spawn
// FUN_001b3030 (ESI = spawner; the spawn gate lets it through because we are behind). At most one per
// spawner per 0.5 s and 3 per frame. Env COOP_FORCE_SPAWN=0 = off.
volatile uint32_t g_fs_esi, g_fs_fn; volatile uint8_t g_fs_ret;
__declspec(naked) void coop_call_spawn()
{
    __asm {
        pushad
        mov esi, dword ptr [g_fs_esi]
        call dword ptr [g_fs_fn]
        mov byte ptr [g_fs_ret], al
        popad
        ret
    }
}
bool coop_copy_joiner_ok(uint32_t o);   // the enemy copies (below)
int coop_copy_catchup_ms(void);
void coop_copy_mark(uint32_t o);
void coop_react_tick(void);   // the in-combat waits (below)
void coop_spawn_force(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = (GetEnvironmentVariableA("COOP_FORCE_SPAWN", e, sizeof e) && e[0] == '0') ? 0 : 1; logf("coop: forced spawn %s", on ? "ON (joiner spawners follow the host's counts)" : "OFF"); }
    if (!on || g_sp_sync != 1 || g_cfg.coop_role != 2 || !g_sp_host_led_n) return;
    static uint64_t last[256];
    static uint32_t nforced;
    uint64_t now = GetTickCount64();
    int budget = 3;
    // m1part test (joiner crash 0x191FED in a spawn): the joiner replayed trigger #56 (its spawner #53 then spawns by
    // itself after its short delay) and 50 ms later the catch-up forced #53 too - two spawns of one spawner at once. A
    // spawner is forced only after it has been behind the host for 1.5 s, and not in the 2 s after a level part switch.
    static uint64_t behind[256], seen_part;
    if (seen_part != g_part_ms) { seen_part = g_part_ms; memset(behind, 0, sizeof behind); memset(last, 0, sizeof last); }
    if (g_part_ms && now - g_part_ms < 2000) return;
    for (int i = 0; i < g_sp_n && budget > 0; i++) {
        uint32_t hcnt = 0;                                          // the host's ledger count for this object + our part
        for (int k = 0; k < g_sp_host_led_n; k++)
            if (g_sp_host_led[k].obj == g_sp_obj[i] && (int32_t)g_sp_host_led[k].part == g_sp_idx_part) { hcnt = g_sp_host_led[k].cnt; break; }
        // CARRY CATCH-UP (two-PC play 20261216 on -237, mission 4): the host made spawners #0 / #3 / #30's ENEMY MULTIPLIERS
        // copies 0.3 s after their originals (423.8 s) and switched part 2 -> 3 at 424.3; the joiner, running ahead, made the
        // originals at host-time 423.6 and switched 0.6 s later - before its catch-up made the copies. The table was then
        // indexed for part 3 and this loop looked the host's count up under part 3 only (0), the copy jobs were cleared, and
        // the gate's PART CARRY (below in coop_spawn_gate_rule) only lets a spawner fire BY ITSELF - which it never does while
        // its enemy lives, so a copy is made by this loop or not at all. Three host enemies (ids 00fa54b3, 0f042423,
        // e20f4a73) fought for ~70 s unseen here ("from part 2, behind ours (3) - not built"). A spawner the host is ahead
        // of in the PREVIOUS part now catches up too: the gate lets that call through and the count walk credits the spawn
        // to that part (g_sp_carry_ms), as for a natural carry spawn.
        bool carry = false;
        if (g_sp_cnt[i] >= hcnt) {
            int32_t pp = g_sp_idx_part - 1;
            if (pp < 0 || coop_led_cnt((const g_sp_led_t *)g_sp_host_led, g_sp_host_led_n, g_sp_obj[i], pp) <=
                              coop_led_cnt(g_sp_led, g_sp_led_n, g_sp_obj[i], pp)) { behind[i] = 0; continue; }
            carry = true;
        }
        {   // COOP_FORCE_CARRY_ONLY=1 (test, joiner): no catch-up inside a part - every debt waits for the part switch (the carry)
            static int co = -1; if (co < 0) { char e[8] = {0}; co = GetEnvironmentVariableA("COOP_FORCE_CARRY_ONLY", e, sizeof e) && e[0] == '1'; }
            if (co && !carry) continue;
        }
        if (!behind[i]) behind[i] = now;
        if (now - last[i] < 500) continue;
        uint32_t o = g_sp_obj[i], cur = 0;
        if (!o || !coop_safe_copy(&cur, o + 0x24, 4)) continue;
        bool copy = false;
        if (cur && !g_sp_gone[i]) { uint32_t life = 0; if (!coop_safe_copy(&life, cur + 0x384, 4) || life == 0 || life == 1) { if (carry ? coop_copy_mul() <= 1.0f : !coop_copy_joiner_ok(o)) continue; copy = true; } }   // its enemy still lives (unless the host made a copy; a carried one the host HAS made - its job went with the part)
        // COPY POP-IN (two-PC play 20261214): a copy waited 1.5 s here on top of the host's own wait - every joiner copy came
        // ~1.6 s after the host's. Our spawner does not fire by itself while its enemy lives, so a copy waits 0.4 s
        // (COOP_COPY_CATCHUP_MS); a natural spawn keeps 1.5 s (the m1part double spawn below).
        if (now - behind[i] < (uint64_t)(copy ? coop_copy_catchup_ms() : 1500)) continue;
        if (coop_pool_full()) {
            // gone1 (two-PC play 20261115 #9 OPEN): the catch-up used to give up SILENTLY while the pool was
            // full - the "missing enemies at the teleport" runs left no trace of WHY. Say it (every 10 s).
            static uint64_t pl; static uint32_t pb;
            if (now - pl > 10000) {
                pl = now; pb = 0;
                for (int k = 0; k < g_sp_n; k++) {
                    uint32_t hc2 = 0;
                    for (int j = 0; j < g_sp_host_led_n; j++) if (g_sp_host_led[j].obj == g_sp_obj[k] && (int32_t)g_sp_host_led[j].part == g_sp_idx_part) { hc2 = g_sp_host_led[j].cnt; break; }
                    if (g_sp_cnt[k] < hc2) pb++;
                }
                if (pb) logf("coop: forced spawn: the entity pool is full - %u spawner(s) behind the host wait for a free entry", pb);
            }
            return;
        }
        {   // two-PC play 20261114 (joiner crash 0x1B2B09, [0 + 0x20]): the host had entered the next section, where these
            // spawners live; on the joiner that section was not set up yet - the spawner's spawn record (+0x18) had no
            // object at +4 (FUN_001B2BC0 -> FUN_001B2AF0 reads [[rec+4]+0x20]). The game never runs such a spawner;
            // the catch-up waits until it is live here.
            uint32_t rec = 0, ro = 0;
            if (!coop_safe_copy(&rec, o + 0x18, 4) || rec < 0x80000000 || rec >= 0x84000000 || !coop_safe_copy(&ro, rec + 4, 4) ||
                ro < 0x80000000 || ro >= 0x84000000) {
                static uint32_t nl;
                if (nl++ < 20) logf("coop: forced spawn: JOINER spawner #%d %08x is not live here yet (record %08x object %08x) - waits", i, o, rec, ro);
                last[i] = now;
                continue;
            }
        }
        last[i] = now; budget--;
        g_fs_esi = o; g_fs_ret = 0; g_fs_fn = xbe_va(0x001B3030);
        coop_call_spawn();
        nforced++;
        if (copy && g_fs_ret) coop_copy_mark(o);
        static uint32_t ncarry;
        if (carry && (ncarry++ < 60 || (ncarry % 50) == 0))
            logf("coop: forced spawn: JOINER spawner #%d %08x owes the host a spawn from part %d (ours %u, host %u) -> %s %s (%u forced)", i, o, g_sp_idx_part - 1,
                 coop_led_cnt(g_sp_led, g_sp_led_n, o, g_sp_idx_part - 1), coop_led_cnt((const g_sp_led_t *)g_sp_host_led, g_sp_host_led_n, o, g_sp_idx_part - 1),
                 copy ? "the host's COPY" : "spawn", g_fs_ret ? "OK" : "refused", nforced);
        else if (!carry && (nforced <= 60 || (nforced % 50) == 0))
            logf("coop: forced spawn: JOINER spawner #%d %08x behind the host (ours %u, host %u) -> %s %s (%u forced)", i, o, g_sp_cnt[i], hcnt, copy ? "the host's COPY" : "spawn", g_fs_ret ? "OK" : "refused", nforced);
    }
}
// ENEMY COPIES (owner 20261119: "the enemy multiplier again" -> "extra copies at spawn"). With the host's DIFFICULTY =
// CO-OP, every enemy a spawner makes on the HOST gets extra copies from the SAME spawner: Normal x2 (one per spawn; was
// x1.5 = a copy every 2nd spawn), Hard x2 (one per spawn), Black Ops x2.5 (one, then two, alternating); Easy none. The copy is the game's own
// spawn FUN_001b3030 (ESI = spawner) - it does not touch the spawner's spawns-left (+0x2C, only its tick FUN_001b3070
// counts down), so the mission's own enemies are unchanged; +0x24 then points at the copy. A copy waits until the enemy
// 0.3 s (COPY TIMING below; was: until the enemy before it had left the spawn point, 1.5 m / 1.5 s) and until the entity pool
// has more than COOP_COPY_RESERVE (3; owner 20261120 "try reserve 3", was 4) free entries (given up after 30 s). Copies are counted like any spawn, so the
// spawn-count ledger carries them to the joiner: there a spawner behind the host while its enemy still lives spawns its
// copy the same way (the same spawner -> the same (ctx, ordinal) id). Cleared at part switches and level loads.
// COOP_COPIES=0 = off; COOP_COPY_MUL=<x> forces the multiplier (tests, any difficulty mode).
extern volatile uint32_t g_coop_peer_anim; extern volatile uint64_t g_coop_peer_anim_ms;

CopyJob g_copy[48]; int g_copy_n; uint64_t g_copy_part_ms; uint32_t g_copy_made, g_copy_dropped;
float coop_diff_damage_mul(void);
float coop_copy_mul(void)
{
    static int on = -1; static float force = 0.0f;
    if (on < 0) {
        char e[16] = {0}; on = !(GetEnvironmentVariableA("COOP_COPIES", e, sizeof e) && e[0] == '0');
        char m[16] = {0}; if (GetEnvironmentVariableA("COOP_COPY_MUL", m, sizeof m)) force = (float)atof(m);
    }
    if (!on || !g_cfg.coop_role) return 1.0f;
    if (force >= 1.0f) return force;
    // owner 20261121: "an ENEMY MULTIPLIERS on / off toggle ... for both VANILLA and CO-OP difficulties" - the host's option
    // (synced) decides the copies alone: Normal x2, Hard x2, Black Ops x2.5 in either difficulty, none when OFF
    if (g_coop_vmult_on) {
        uint32_t game = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
        if (game < 0x80000000 || game >= 0x84000000) return 1.0f;
        int d = *(volatile int *)(uintptr_t)(game + 0x2014C);
        // owner 20261130: "lets put the enemy multiplier to 2x for Normal difficulty" (was 1.5)
        static const float mul[4] = {1.0f, 2.0f, 2.0f, 2.5f};
        return d >= 0 && d < 4 ? mul[d] : 1.0f;
    }
    return 1.0f;
}
int coop_pool_free(void)
{
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, pl[3] = {0};
    if (!coop_safe_copy(pl, R + 0x22C48 + 0x7C, 12) || pl[2] == 0 || pl[2] > 256) return 0;
    uint8_t used[256]; if (!coop_safe_copy(used, pl[1], pl[2])) return 0;
    int n = 0; for (uint32_t i = 0; i < pl[2]; i++) if (!used[i]) n++;
    return n;
}
int coop_pool_free_ext(void) { return coop_pool_free(); }
int coop_copy_reserve(void)
{
    static int r = -1;
    if (r < 0) { char e[16] = {0}; r = GetEnvironmentVariableA("COOP_COPY_RESERVE", e, sizeof e) ? atoi(e) : 3; if (r < 0) r = 0; }
    return r;
}
CopyJob *coop_copy_job(uint32_t obj, bool make)
{
    if (g_copy_part_ms != g_part_ms) {   // a part switch / level load: the spawners and their slots change
        if (g_copy_n) logf("coop: copies: level part changed - %d spawner job(s) cleared", g_copy_n);
        g_copy_part_ms = g_part_ms; g_copy_n = 0;
    }
    for (int i = 0; i < g_copy_n; i++) if (g_copy[i].obj == obj && (int32_t)g_copy[i].part == g_sp_idx_part) return &g_copy[i];
    if (!make) return nullptr;
    if (g_copy_n >= 48) { memmove(&g_copy[0], &g_copy[1], sizeof g_copy[0] * 47); g_copy_n = 47; }
    CopyJob *j = &g_copy[g_copy_n++];
    memset(j, 0, sizeof *j); j->obj = obj; j->part = (uint32_t)g_sp_idx_part;
    return j;
}
bool coop_spawner_live(uint32_t o)   // the spawner's spawn record is set up here (see coop_spawn_force)
{
    uint32_t rec = 0, ro = 0;
    return coop_safe_copy(&rec, o + 0x18, 4) && rec >= 0x80000000 && rec < 0x84000000 && coop_safe_copy(&ro, rec + 4, 4) &&
           ro >= 0x80000000 && ro < 0x84000000;
}
// DIED UNNAMED (hot join kill test hr2, burst fix2 / fix3, 20261208): a soldier killed in the frame it was made (kill
// test #3 on an ENEMY MULTIPLIERS copy made that frame, "id 00000000") never got an id - a dead body leaves the pawn slots
// at once, so the naming (coop_enid_update) never saw it - and the host never named its death: the joiner's copy of it (made
// by the spawn count sync) lived on for good. HOST: when the spawn tracker first sees a spawner's new body DEAD already, it
// is named here from its spawn point and spawn order (its pending entry, as the naming would) and its id goes on the dead
// list (CLEN) - the joiner kills its own. (A first try took any pending entry left 2 s as a death: it hit live soldiers and
// an immortal ally.) COOP_UNNAMED_DEAD=0 = off.
void coop_enid_born_dead(uint32_t b)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_UNNAMED_DEAD", e, sizeof e) && e[0] == '0'); }
    if (!on || g_cfg.coop_role != 1 || coop_enid_of(b)) return;
    uint32_t vt = 0, life = 0, cx = 0; float hp = 1.0f;
    if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8 || !coop_safe_copy(&hp, b + 0x2F0, 4) || !coop_safe_copy(&life, b + 0x384, 4)) return;
    if (hp > 0.0f && life <= 1) return;   // alive: the naming takes it
    if (!coop_safe_copy(&cx, b + 0x31C, 4) || cx < 0x80000000 || cx >= 0x84000000) return;
    uint32_t ord = 0;
    for (int i = 0; i < g_spawn_pend_n; i++)
        if (g_spawn_pend[i].ctx == cx) {
            ord = g_spawn_pend[i].ord;
            memmove(g_spawn_pend + i, g_spawn_pend + i + 1, (g_spawn_pend_n - i - 1) * sizeof g_spawn_pend[0]); g_spawn_pend_n--;
            break;
        }
    if (!ord) return;   // no spawn of its own seen: not ours to name
    uint32_t id = cx * 2654435761u + ord * 0x10001u + 1u;
    g_dead_ids[g_dead_w++ & 63] = id;
    static int ul; if (ul++ < 40) logf("coop: enemy id: %08x (spawn point %08x #%u) died in the frame it was made - id %08x goes on the dead list", b, cx, ord, id);
}
// coop_spawn_track: spawner o made body b (both roles; only the host plans copies)
void coop_copy_on_spawn(uint32_t o, uint32_t b)
{
    float mul = coop_copy_mul();
    CopyJob *j = coop_copy_job(o, mul > 1.0f || g_cfg.coop_role == 2);
    if (!j) return;
    bool ours = b == j->copy_body;
    j->last_body = b; j->born = GetTickCount64();
    for (int k = 0; k < 3; k++) j->at[k] = *(volatile float *)(uintptr_t)(b + 0xA0 + 4 * k);
    if (g_cfg.coop_role != 1 || ours || mul <= 1.0f) return;
    uint32_t pobj = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (!is_enemy(b, pobj)) return;   // allies (squad) are never copied
    j->acc += mul - 1.0f;
    while (j->acc >= 0.999f && j->pend < 3) { j->pend++; j->acc -= 1.0f; }
    if (j->pend) { static int ln; if (ln++ < 200) logf("coop: copies: spawner %08x made %08x - %u cop%s planned (x%.1f)", o, b, j->pend, j->pend == 1 ? "y" : "ies", mul); }
}
// COOP_COPY_REUSE_TEST=1 (test, host; the SAME-ADDRESS RESPAWN fix, see g_sp_try): COOP_KILL_TEST's target is the live
// original of a planned copy (coop_kill_test). Bodies are handed out in address order around a ring (801e4120, +0x3C0,
// ...); a copy lands on its own dead original's address only by chance, after the ring wraps (5 local runs: never). So
// the test STAGES that state: right after a copy is made, the walk is told that this spawner's last body was this very
// address and died (g_sp_last = the copy, g_sp_gone = 1) - what a real same-address reuse leaves. The next walk must
// count it through the new path (gate call seen, alive, owner check) and the joiner must catch up. Not exercised: the
// game's own choice of address.
bool coop_copy_reuse_test(void)
{
    static int t = -1;
    if (t < 0) { char e[8] = {0}; t = GetEnvironmentVariableA("COOP_COPY_REUSE_TEST", e, sizeof e) && e[0] == '1'; if (t) logf("coop: copies: COOP_COPY_REUSE_TEST - the kill test takes the originals of planned copies; each copy is staged as a same-address respawn"); }
    return t == 1 && g_cfg.coop_role == 1;
}
// COPY TIMING (two-PC play 20261214, owner: "enemy duplicates take time to spawn leaving the player with enough time to
// see them pop out of nowhere"): a copy waited until its original had walked 1.5 m off the spawn point (at least 1.5 s;
// median 1.52 s, 30 of 141 over 3 s) - by then the original was in sight and the player looking that way. The wait kept
// two soldiers off one spot; ENEMY SPACING (20261205) now moves them apart every frame. A copy is made 0.3 s after its
// original (COOP_COPY_DELAY_MS, both roles); a copy still waiting after 1 s (no free pool entry) is made only when its
// spawn point is out of both players' view (coop_copy_in_view). COOP_COPY_LEAVE=1 = the old walk-off rule.
static int coop_env_ms(const char *name, int def)
{
    char e[16] = {0};
    return GetEnvironmentVariableA(name, e, sizeof e) ? atoi(e) : def;
}
int coop_copy_delay_ms(void) { static int v = -1; if (v < 0) { v = coop_env_ms("COOP_COPY_DELAY_MS", 300); if (v < 0) v = 0; } return v; }
int coop_copy_catchup_ms(void) { static int v = -1; if (v < 0) { v = coop_env_ms("COOP_COPY_CATCHUP_MS", 400); if (v < 0) v = 0; } return v; }
static bool coop_copy_leave_rule(void) { static int v = -1; if (v < 0) v = coop_env_ms("COOP_COPY_LEAVE", 0) == 1; return v == 1; }
// is the copy's spawn point in a player's sight? (the host player and the joiner's clone: within 80 m and 75 deg of the
// way they look, or within 4 m; walls are not tested - a hidden spot in front of a player waits too)
static bool coop_copy_in_view(const CopyJob *j)
{
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    const uint32_t who[2] = {me, g_p10_gdst};
    for (int w = 0; w < 2; w++) {
        uint32_t b = who[w], vt = 0;
        if (b < 0x80000000 || b >= 0x84000000 || !coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8) continue;
        float p[3], L[3], F[3];
        if (!coop_safe_copy(p, b + 0xA0, 12) || !coop_safe_copy(L, b + 0xF0, 12) || !coop_safe_copy(F, b + 0x90, 12)) continue;
        float dx = j->at[0] - p[0], dz = j->at[2] - p[2], d = sqrtf(dx * dx + dz * dz);
        if (d < 4.0f) return true;
        if (d > 80.0f) continue;
        float lx = L[0], lz = L[2], ll = sqrtf(lx * lx + lz * lz);
        if (!(ll > 0.1f)) { lx = F[0]; lz = F[2]; ll = sqrtf(lx * lx + lz * lz); }
        if (!(ll > 0.1f)) return true;   // no direction: assume it sees the spot
        if ((dx * lx + dz * lz) / (d * ll) > 0.2588f) return true;   // cos 75 deg
    }
    return false;
}
// is the copy ready? (COOP_COPY_LEAVE=1: has the enemy before the copy left the spawn point? or gone / 8 s passed)
int coop_copy_ready(CopyJob *j, uint64_t now)
{
    if (!coop_copy_leave_rule()) return now - j->born >= (uint64_t)coop_copy_delay_ms() ? 1 : 0;
    if (now - j->born < 1500) return 0;
    uint32_t b = j->last_body; float hp = 0.0f; uint32_t life = 2;
    if (b && coop_safe_copy(&hp, b + 0x2F0, 4) && coop_safe_copy(&life, b + 0x384, 4) && hp > 0.0f && life <= 1) {
        float dx = *(volatile float *)(uintptr_t)(b + 0xA0) - j->at[0], dz = *(volatile float *)(uintptr_t)(b + 0xA8) - j->at[2];
        if (dx * dx + dz * dz < 1.5f * 1.5f) return now - j->born > 8000 ? -1 : 0;   // still on the spot
    }
    return 1;
}
uint32_t coop_copy_spawn(uint32_t o)
{
    g_fs_esi = o; g_fs_ret = 0; g_fs_fn = xbe_va(0x001B3030);
    coop_call_spawn();
    uint32_t nb = 0;
    if (g_fs_ret) coop_safe_copy(&nb, o + 0x24, 4);
    return nb;
}
void coop_copy_step(void)   // HOST: make the planned copies
{
    if (g_cfg.coop_role != 1 || g_sp_sync != 1) return;
    coop_copy_job(0, false);   // the part-switch clear
    if (g_part_ms && GetTickCount64() - g_part_ms < 2000) return;
    uint64_t now = GetTickCount64();
    for (int i = 0; i < g_copy_n; i++) {
        CopyJob *j = &g_copy[i];
        if (!j->pend) continue;
        int r = coop_copy_ready(j, now);
        if (r < 0 || now - j->born > 30000) {
            g_copy_dropped += j->pend;
            logf("coop: copies: spawner %08x - %u planned cop%s dropped (%s)", j->obj, j->pend, j->pend == 1 ? "y" : "ies", r < 0 ? "its enemy stays on the spawn point" : "no free pool entry, or its spawn point in view, for 30 s");
            j->pend = 0; continue;
        }
        if (!r) continue;
        int fr = coop_pool_free();
        {   // two-PC play 20261120 (-66, owner: "some enemies desync"): the joiner's pool was full when the host had room -> its
            // catch-up spawn of the copy waited ("the entity pool is full - 1 spawner(s) behind the host wait") and that enemy
            // was missing on the joiner. The joiner's free entries ride in its packet (anim bits 8..15, +1): a copy needs room
            // on BOTH copies.
            bool fresh = g_coop_peer_anim_ms && now - g_coop_peer_anim_ms < 1000;
            int pf = fresh ? (int)((g_coop_peer_anim >> 8) & 0xFF) - 1 : -1;
            if (pf >= 0 && pf < fr) fr = pf;
        }
        if (fr <= coop_copy_reserve()) {
            static uint64_t pl; if (now - pl > 10000) { pl = now; logf("coop: copies: %d free pool entr%s (the fuller of both copies; reserve %d) - copies wait", fr, fr == 1 ? "y" : "ies", coop_copy_reserve()); }
            continue;
        }
        if (!coop_spawner_live(j->obj)) continue;
        if (now - j->born > 1000 && !coop_copy_leave_rule() && coop_copy_in_view(j)) {   // late (the pool waited): not in sight
            static uint64_t vl; if (now - vl > 5000) { vl = now; logf("coop: copies: spawner %08x - a late copy waits: its spawn point is in a player's view (%.1f s after the original)", j->obj, (now - j->born) * 0.001f); }
            continue;
        }
        j->copy_body = 0;
        uint32_t nb = coop_copy_spawn(j->obj);
        j->pend--;
        if (!nb) { g_copy_dropped++; logf("coop: copies: spawner %08x refused the copy", j->obj); continue; }
        j->copy_body = nb;
        g_copy_made++;
        logf("coop: copies: spawner %08x made the copy %08x (%u made, %u dropped; %d free pool entries before; %.2f s after the original)", j->obj, nb, g_copy_made, g_copy_dropped, fr, (now - j->born) * 0.001f);
        if (coop_copy_reuse_test()) for (int k = 0; k < g_sp_n; k++) if (g_sp_obj[k] == j->obj) {   // test: stage a same-address respawn
            logf("coop: copies: TEST - spawner #%d %08x staged as if its dead enemy had been %08x (walk: last %08x -> %08x, gone 1)", k, j->obj, nb, g_sp_last[k], nb);
            g_sp_last[k] = nb; g_sp_gone[k] = 1;
            break;
        }
        return;   // one per frame
    }
}
// ENEMY SPACING (owner 20261205: "Yes build it"). The joiner crash at 0x69955 (see COLLISION GUARD, coop_combat.cpp):
// an ENEMY MULTIPLIERS copy comes from the same spawner as its original, walks to the same post and stands on the very
// same spot (mission 1: 801e7960 and its copy 801e48a0 at 8.9 9.6 -11.3 for 40 s, gap 0.00 m on the joiner). Live
// soldiers on one spot pass, but their deaths start two physics bodies on top of each other and the game's shape test
// finds no direction between them. The original game never puts two soldiers on one post. HOST: every frame, two live
// soldiers (enemies or squadmates) closer than 0.6 m (and within 1 m in height) are moved apart along the line between
// them (a fixed direction from their addresses when they share the spot exactly), up to 5 cm each per frame, feet +0xA0
// and the tick snapshot +0x190 together (no speed seen). The joiner's puppets follow the host's feet, so both copies
// keep the gap. COOP_SPACING=0 = off.
void coop_enemy_spacing(void)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_SPACING", e, sizeof e) && e[0] == '0'); logf("coop: enemy spacing %s", on ? "ON (host: two soldiers on one spot are moved 0.6 m apart)" : "OFF (COOP_SPACING=0)"); }
    if (!on || g_cfg.coop_role != 1) return;
    uint32_t pobj = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    uint32_t s[16], b[16]; float p[16][3]; int n = 0;
    uint32_t ns = enemy_slots(s);
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t o = s[i], vt = 0, life = 2; float hp = 0.0f, f[3];
        if (o == g_p10_gdst || o == pobj) continue;
        if (!coop_safe_copy(&vt, o, 4) || vt != 0x0028C1E8) continue;
        if (!coop_safe_copy(&hp, o + 0x2F0, 4) || !(hp > 0.0f) || !coop_safe_copy(&life, o + 0x384, 4) || life > 1) continue;
        if (!coop_safe_copy(f, o + 0xA0, 12) || !(fabsf(f[0]) < 1e6f && fabsf(f[1]) < 1e6f && fabsf(f[2]) < 1e6f)) continue;
        b[n] = o; p[n][0] = f[0]; p[n][1] = f[1]; p[n][2] = f[2]; n++;
    }
    const float MIN = 0.6f, STEP = 0.05f;
    static int nl; static uint64_t lt;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) {
        float dx = p[j][0] - p[i][0], dz = p[j][2] - p[i][2], dy = p[j][1] - p[i][1];
        if (dy > 1.0f || dy < -1.0f) continue;
        float d2 = dx * dx + dz * dz;
        if (d2 >= MIN * MIN) continue;
        float d = sqrtf(d2), ux, uz;
        if (d < 0.001f) { float a = (float)((b[i] ^ b[j]) >> 4 & 0xFF) * (6.2831853f / 256.0f); ux = cosf(a); uz = sinf(a); }
        else { ux = dx / d; uz = dz / d; }
        float m = (MIN - d) * 0.5f; if (m > STEP) m = STEP;
        uint64_t now = GetTickCount64();
        if (nl < 40 && now - lt > 2000) {
            nl++; lt = now;
            logf("coop: enemy spacing: %08x and %08x stood %.3f m apart at %.2f %.2f %.2f -> moved apart (keeps 0.6 m; %d soldiers checked)",
                 b[i], b[j], d, p[i][0], p[i][1], p[i][2], n);
        }
        const uint32_t who[2] = {b[i], b[j]}; const float sg[2] = {-m, m};
        for (int k = 0; k < 2; k++) {
            volatile float *f = (volatile float *)(uintptr_t)(who[k] + 0xA0), *pv = (volatile float *)(uintptr_t)(who[k] + 0x190);
            f[0] += sg[k] * ux; f[2] += sg[k] * uz;
            pv[0] += sg[k] * ux; pv[2] += sg[k] * uz;
        }
        p[i][0] -= m * ux; p[i][2] -= m * uz; p[j][0] += m * ux; p[j][2] += m * uz;
    }
}
// JOINER: a spawner behind the host whose enemy still lives = the host made a copy -> make ours once that enemy left the
// spawn point (the forced spawn's catch-up handles the case where it is gone)
void coop_copy_mark(uint32_t o)   // the joiner's copy: its spawn is not an original
{
    CopyJob *j = coop_copy_job(o, false);
    if (j) coop_safe_copy(&j->copy_body, o + 0x24, 4);
}
bool coop_copy_joiner_ok(uint32_t o)
{
    if (coop_copy_mul() <= 1.0f) return false;
    CopyJob *j = coop_copy_job(o, false);
    return j && coop_copy_ready(j, GetTickCount64()) != 0;
}

void coop_spawn_track(void)   // both roles: count each spawner's spawns (+0x24 -> a new body)
{
    if (g_sp_sync != 1 || !g_cfg.coop_role) return;
    coop_spawn_table();
    for (int i = 0; i < g_sp_n; i++) {
        uint32_t o = g_sp_obj[i], b = 0;
        if (!o || !coop_safe_copy(&b, o + 0x24, 4)) continue;
        bool tried = g_sp_try[i] != 0; g_sp_try[i] = 0;
        bool reborn = false;   // SAME-ADDRESS RESPAWN (see g_sp_try)
        if (b && b == g_sp_last[i] && g_sp_gone[i] && tried) {
            float hp = 0.0f; uint32_t life = 2;
            reborn = coop_safe_copy(&hp, b + 0x2F0, 4) && hp > 0.0f && coop_safe_copy(&life, b + 0x384, 4) && life <= 1;
            // body +0x10 = its spawner's owner interface (spawner + 0x50) or 0 (no owner, +0x14 = 0; seen from the spawn
            // on for some spawners) - never another spawner's: one that names ANOTHER spawner is that one's enemy
            uint32_t ow = 0;
            if (reborn && coop_safe_copy(&ow, b + 0x10, 4) && ow && ow != o + 0x50) reborn = false;
            static int rl;
            if (reborn && rl++ < 60) logf("coop: spawn sync: %s spawner #%d %08x made a NEW enemy on the same body %08x as its dead one - counted",
                                          g_cfg.coop_role == 1 ? "HOST" : "JOINER", i, o, b);
        }
        if (b && (b != g_sp_last[i] || reborn)) {
            // the joiner's PART CARRY spawn (let through by the gate in the last 3 s) belongs to the previous part
            bool carry = g_cfg.coop_role == 2 && g_sp_carry_ms[i] && GetTickCount64() - g_sp_carry_ms[i] < 3000;
            g_sp_carry_ms[i] = 0;
            int32_t lpart = carry ? g_sp_idx_part - 1 : g_sp_idx_part;
            if (!carry && g_sp_cnt[i] < 255) g_sp_cnt[i]++;
            g_sp_stats[2]++;
            g_sp_gone[i] = 0;
            {   // the ledger (both roles; only the host's is sent): the counts survive part switches (see the block at the top)
                int q = -1;
                for (int k = 0; k < g_sp_led_n; k++) if (g_sp_led[k].obj == o && (int32_t)g_sp_led[k].part == lpart) { q = k; break; }
                if (q < 0 && g_sp_led_n < COOP_SP_LED_MAX) { q = g_sp_led_n++; g_sp_led[q].obj = o; g_sp_led[q].part = (uint32_t)lpart; g_sp_led[q].cnt = 0; }
                if (q < 0) { static uint32_t fl; if ((fl++ % 50) == 0) logf("coop: spawn sync: WARNING the spawn-count ledger is full (%d) - spawner %08x part %d not counted", g_sp_led_n, o, lpart); }
                if (q >= 0 && g_sp_led[q].cnt < 255) g_sp_led[q].cnt++;
            }
            if (carry) logf("coop: spawn sync: JOINER spawner #%d %08x made %08x - the spawn owed from part %d", i, o, b, lpart);
            static int cl;
            if (cl++ < 150) logf("coop: spawn sync: %s spawner #%d %08x spawned %08x (count %u)", g_cfg.coop_role == 1 ? "HOST" : "JOINER", i, o, b, g_sp_cnt[i]);
            coop_copy_on_spawn(o, b);   // the enemy copies (co-op difficulty)
            coop_enid_born_dead(b);     // killed in the frame it was made: its death must reach the joiner
        }
        if (b && b == g_sp_last[i] && !g_sp_gone[i]) {
            float hp = 1.0f; uint32_t life = 0;
            if ((coop_safe_copy(&hp, b + 0x2F0, 4) && hp <= 0.0f) || (coop_safe_copy(&life, b + 0x384, 4) && life > 1)) g_sp_gone[i] = 1;
        }
        g_sp_last[i] = b;
    }
}

// COOP_REG_DUMP=<sec>[,<sec>]: the AI TARGET REGISTRY (*0x2D1988: entries of 12 B from +0xFB0 =
// {type, object, x}; FUN_001aed40 reads type 0/1/2) - which objects the enemies can target (RE)
// ENTITY POOL WATCH (play 20261113 joiner crash at 0x189a33): FUN_001df440 (spawn) registers the body
// (+0x378 = registry idx via FUN_001880c0) then FUN_001899f0 takes a per-kind pool entry (R+0x22C48
// +0x7C kind 1 / +0x88 kind 2: {entries, used flags, count}; entry+0x20 = body, body+0x344 = entry).
// A full pool returns 0 -> write to 0x20. FUN_001abcc0 (unregister) frees both. Logs usage every 10 s.
// REGISTRY VALVE (play 20261113_195507: the joiner's target registry (32 slots, mask R+0xFA8) went from
// 9 to 31 entries in 10 s at 221-231 s and stayed full; from then on new bodies got +0x378 = -1, which
// FUN_001abcc0 (unregister) skips - their pool entries leaked too, the pool filled with corpses and the
// joiner's spawns were held for the rest of the session -> "some enemies didn't sync"). Cause not yet
// identified (the dump above shows the entries when it happens again). Valve: with 30+ entries used, an
// entry whose body is not in the game's active pawn list and is not our player / the clone / a squad
// roster member is released - through the game's own FUN_001abcc0 when the body still points at it
// (+0x378 == index and +0x344 = its pool entry), otherwise by clearing the bit (type 5, as unregister does).
volatile uint32_t g_rv_fn, g_rv_body, g_rv_reg;
__declspec(naked) void coop_call_unregister()
{
    __asm {
        pushad
        mov ebx, dword ptr [g_rv_body]
        push dword ptr [g_rv_reg]
        call dword ptr [g_rv_fn]
        popad
        ret
    }
}
void coop_registry_valve(void)
{
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, mask = 0;
    if (R < 0x80000000 || R >= 0x84000000 || !coop_safe_copy(&mask, R + 0xFA8, 4)) return;
    {   // COOP_REG_LEAK_TEST=1 (test only): at 90 s fill every free slot with a stale type-0 entry (object 0)
        static int lt = -1;
        if (lt < 0) { char e[8] = {0}; lt = GetEnvironmentVariableA("COOP_REG_LEAK_TEST", e, sizeof e) && e[0] == '1'; }
        if (lt == 1 && g_coop_t0 && GetTickCount64() - g_coop_t0 > 90000) {
            lt = 2;
            for (int i = 0; i < 32; i++) if (!(mask & (1u << i))) {
                *(volatile uint32_t *)(uintptr_t)(R + 0xFB0 + i * 0xC) = 0;
                *(volatile uint32_t *)(uintptr_t)(R + 0xFB4 + i * 0xC) = 0;
                mask |= 1u << i;
            }
            *(volatile uint32_t *)(uintptr_t)(R + 0xFA8) = mask;
            logf("coop: registry valve TEST: registry filled with stale entries");
        }
    }
    int used = 0; for (int i = 0; i < 32; i++) if (mask & (1u << i)) used++;
    if (used < 30) return;
    uint32_t act[16]; uint32_t na = enemy_slots(act);
    uint32_t keep[6] = {g_p10_gdst, 0, 0, 0, 0, 0};
    coop_safe_copy(&keep[1], R + 0x22974, 16);                 // squad roster (slot 3 = our player)
    int freed = 0;
    for (int i = 0; i < 32; i++) {
        if (!(mask & (1u << i))) continue;
        uint32_t e3[3] = {0, 0, 0}; coop_safe_copy(e3, R + 0xFB0 + i * 0xC, 12);
        uint32_t b = e3[1];
        if (e3[0] == 1) {   // a type-1 logic entry its object no longer owns (its +0x30 points elsewhere) = leaked
            uint32_t own = 0xFFFFFFFF;
            if (b >= 0x80000000 && b < 0x84000000 && coop_safe_copy(&own, b + 0x30, 4) && own == (uint32_t)i) continue;
            *(volatile uint32_t *)(uintptr_t)(R + 0xFB0 + i * 0xC) = 5;
            *(volatile uint32_t *)(uintptr_t)(R + 0xFA8) &= ~(1u << i);
            freed++;
            static int tl;
            if (tl++ < 60) logf("coop: registry valve: leaked type-1 entry %d of logic object %08x (it owns %d) released", i, b, (int)own);
            continue;
        }
        if (e3[0] != 0) continue;
        bool live = false;
        for (uint32_t k = 0; k < na; k++) if (act[k] == b) live = true;
        for (int k = 0; k < 5; k++) if (keep[k] && keep[k] == b) live = true;
        if (live) continue;
        uint32_t idx = 0xFFFFFFFF, pe = 0, back = 0;
        bool ok = b >= 0x80000000 && b < 0x84000000 && coop_safe_copy(&idx, b + 0x378, 4) && idx == (uint32_t)i &&
                  coop_safe_copy(&pe, b + 0x344, 4) && pe >= 0x80000000 && pe < 0x84000000 && coop_safe_copy(&back, pe + 0x20, 4) && back == b;
        if (ok) { g_rv_fn = xbe_va(0x001ABCC0); g_rv_body = b; g_rv_reg = R; coop_call_unregister(); }
        else {
            *(volatile uint32_t *)(uintptr_t)(R + 0xFB0 + i * 0xC) = 5;
            *(volatile uint32_t *)(uintptr_t)(R + 0xFA8) &= ~(1u << i);
            if (b >= 0x80000000 && b < 0x84000000 && idx == (uint32_t)i) *(volatile uint32_t *)(uintptr_t)(b + 0x378) = 0xFFFFFFFF;
        }
        freed++;
        static int vl;
        if (vl++ < 60) logf("coop: registry valve (%s): entry %d body %08x (idx %d, pool entry %08x) not an active pawn -> released %s",
                            g_cfg.coop_role == 1 ? "HOST" : "JOINER", i, b, (int)idx, pe, ok ? "via FUN_001abcc0" : "(bit cleared)");
    }
    if (freed) logf("coop: registry valve: %d of %d entries released", freed, used);
}
void coop_pool_watch(void)
{
    coop_registry_valve();
    static uint32_t f;
    if ((++f % 600) != 0) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, pl[3] = {0}, regmask = 0;
    if (!coop_safe_copy(pl, R + 0x22C48 + 0x7C, 12) || pl[2] > 256) return;
    coop_safe_copy(&regmask, R + 0xFA8, 4);
    uint8_t used[256] = {0}; coop_safe_copy(used, pl[1], pl[2]);
    int nu = 0, dead = 0, gone = 0; char list[512]; int lp = 0; list[0] = 0;
    for (uint32_t i = 0; i < pl[2]; i++) {
        if (!used[i]) continue;
        nu++;
        uint32_t e = 0, b = 0, life = 9, idx = 0; coop_safe_copy(&e, pl[0] + 4 * i, 4); coop_safe_copy(&b, e + 0x20, 4);
        coop_safe_copy(&life, b + 0x384, 4); coop_safe_copy(&idx, b + 0x378, 4);
        if (life) dead++;
        if (g_cfg.coop_role == 1 && g_p10_gdst && b != g_p10_gdst) {   // an ally whose target is the clone?
            uint32_t t = 1, ct = 2, br = 0, ti = 0xFFFFFFFF, ci = 0xFFFFFFFE;
            coop_safe_copy(&t, b + 0x39C, 4); coop_safe_copy(&ct, g_p10_gdst + 0x39C, 4);
            coop_safe_copy(&br, b + 0x324, 4); if (br) coop_safe_copy(&ti, br + 0x2A8, 4);
            coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
            if (t == ct && ti == ci) logf("coop: ally check: ally %08x (team %u) TARGETS the joiner clone", b, t);
        }
        if (lp < 480) lp += snprintf(list + lp, sizeof list - lp, " %08x/%u/%d%s", b, life, (int)idx, b == g_p10_gdst ? "C" : "");
        { uint32_t A = 0, blk = 0; coop_safe_copy(&A, b + 0x328, 4); if (A) coop_safe_copy(&blk, A + 0x54, 4);
          static int al; if (al++ < 40) logf("coop: anim block: body %08x A %08x blk %08x", b, A, blk); }
    }
    (void)gone;
    int nreg = 0; for (int i = 0; i < 32; i++) if (regmask & (1u << i)) nreg++;
    if (nreg > 24) {   // play 20261113_195507: the joiner's registry filled with 22 non-soldier entries in 10 s - who?
        static uint64_t lastd;
        uint64_t now = GetTickCount64();
        if (now - lastd > 30000) {
            lastd = now;
            char rl[900]; int rp = 0; rl[0] = 0;
            for (int i = 0; i < 32 && rp < 860; i++) {
                if (!(regmask & (1u << i))) continue;
                uint32_t e3[3] = {0, 0, 0}, vt = 0, kind = 0, life = 9; float pos[3] = {0, 0, 0};
                coop_safe_copy(e3, R + 0xFB0 + i * 0xC, 12);
                if (e3[1] >= 0x80000000 && e3[1] < 0x84000000) { coop_safe_copy(&vt, e3[1], 4); coop_safe_copy(&kind, e3[1] + 0xC4, 4); coop_safe_copy(&life, e3[1] + 0x384, 4); coop_safe_copy(pos, e3[1] + 0xA0, 12); }
                rp += snprintf(rl + rp, sizeof rl - rp, " [%d t%u %08x vt%08x k%u L%u @%.0f,%.0f,%.0f]", i, e3[0], e3[1], vt, kind, life, pos[0], pos[1], pos[2]);
            }
            logf("coop: registry dump (%s, %d used):%s", g_cfg.coop_role == 1 ? "HOST" : "JOINER", nreg, rl);
        }
    }
    logf("coop: pool watch (%s): kind-1 pool %d / %u used (%d not alive), registry mask %08x (%d) | body/life/idx:%s",
         g_cfg.coop_role == 1 ? "HOST" : "JOINER", nu, pl[2], dead, regmask, nreg, list);
}
void coop_reg_dump(uint32_t me)
{
    static float ts[3] = {-1, -1, -1}; static int ti = -1;
    if (ti < 0) { ti = 0; char e[48] = {0}; if (GetEnvironmentVariableA("COOP_REG_DUMP", e, sizeof e)) sscanf(e, "%f,%f,%f", &ts[0], &ts[1], &ts[2]); }
    if (ti >= 3 || ts[ti] <= 0 || !g_coop_t0 || (float)(GetTickCount64() - g_coop_t0) * 0.001f < ts[ti]) return;
    ti++;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x2D1988;
    if (R < 0x80000000 || R >= 0x84000000) return;
    uint32_t hdr[4] = {0}; coop_safe_copy(hdr, R + 0xFA0, 16);
    logf("coop: REGISTRY %08x at %.0f s: +FA0 %08x %08x %08x %08x | player %08x clone %08x", R, ts[ti - 1], hdr[0], hdr[1], hdr[2], hdr[3], me, g_p10_gdst);
    for (int i = 0; i < 4; i++) {   // the SIGHT CANDIDATE list FUN_001ad440 loops (registry +0x22974, 4 entries)
        uint32_t c = 0, k = 0, idx = 0, t = 0; coop_safe_copy(&c, R + 0x22974 + 4 * i, 4);
        if (c >= 0x80000000 && c < 0x84000000) { coop_safe_copy(&k, c + 0xC4, 4); coop_safe_copy(&idx, c + 0x378, 4); coop_safe_copy(&t, c + 0x39C, 4); }
        logf("coop: sight candidate[%d] %08x%s kind %u +378 %d team %u", i, c, c == me ? " = OUR PLAYER" : (c == g_p10_gdst ? " = THE CLONE" : ""), k, (int)idx, t);
    }
    { uint32_t ci = 0; if (g_p10_gdst) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4); logf("coop: clone +378 = %d", (int)ci); }
    for (int i = 0; i < 48; i++) {
        uint32_t e3[3] = {0}; coop_safe_copy(e3, R + 0xFB0 + i * 0xC, 12);
        if (!e3[0] && !e3[1] && !e3[2]) continue;
        uint32_t k = 0, t = 0, vt = 0; float q[3] = {0, 0, 0};
        if (e3[1] >= 0x80000000 && e3[1] < 0x84000000) { coop_safe_copy(&vt, e3[1], 4); coop_safe_copy(&k, e3[1] + 0xC4, 4); coop_safe_copy(&t, e3[1] + 0x39C, 4); coop_safe_copy(q, e3[1] + 0xA0, 12); }
        logf("coop: registry[%02d] type %u obj %08x%s x %08x | vt %08x kind %u team %u at %.1f %.1f %.1f", i, e3[0], e3[1],
             e3[1] == me ? " = OUR PLAYER" : (e3[1] == g_p10_gdst ? " = THE CLONE" : ""), e3[2], vt, k, t, q[0], q[1], q[2]);
    }
}
// ENEMY ANIMATION SYNC (day 13; owner: "sync every enemy behaviour tree and every animation node to the
// joiner including scripted ones", "enemies also have hit reactions when shot").
// Every body animation of a soldier is requested through two calls of the anim library (blk = the anim
// block [[body+0x328]+0x54]; hash = the animation's id, the same value on both machines):
//   FUN_00091e00(blk, hash, char blend, char flag)  - play with a blend (-> FUN_00097240 / FUN_000970c0)
//   FUN_00091e70(blk, hash)                         - play at once (-> FUN_000970c0)
// (both cdecl, return AL; the internal sink FUN_00096fd0 sets blk+0x10 = hash, blk+0xC = clip; queued
// follow-ups FUN_00094c80 / FUN_00094da0 / FUN_00097150 run inside the local playback on both copies.)
// HOST: every call on an enemy's block is recorded ("CLAN" events, each sent in 2 packets: UDP) plus a
// snapshot of every enemy's current hash + time twice a second ("CLAS").
// JOINER: the puppets' OWN calls are dropped (their local AI would pick its own animations); the host's
// events are replayed on the puppet's block through the same call; a snapshot whose hash differs from
// the puppet's -> FUN_00091e70 + the host's time. Dying / dead puppets keep their local calls (the kill
// path plays the death). Behaviour (the brain) stays local + the CLAI whitelist (the broad brain mirror
// crashed the joiner, play213): what the joiner SEES is the animation, and that now comes from the host.
// Env COOP_ANIM_SYNC=0 = off.
int g_an_on = -1;
volatile uint32_t g_an_blk, g_an_hash, g_an_a3, g_an_a4, g_an_which, g_an_skip, g_an_replay;
volatile uint32_t g_an_resume[2];
uint32_t g_an_hblk[16], g_an_hbody[16]; int g_an_hn;       // host: enemy blocks this frame
uint32_t g_an_pblk[48], g_an_pbody[48]; int g_an_pn;       // joiner: puppet blocks / bodies this frame

AnimEv g_an_out[64]; int g_an_out_n; AnimEv g_an_prev[64]; int g_an_prev_n;
uint32_t g_an_seq, g_an_last_in;
volatile uint32_t g_an_clone_lock;   // the clone's anim block while it holds a forced pose (downed): its own calls are dropped
extern volatile uint32_t g_an_donor_lock;   // the reload donor's block (defined with coop_reload_donor_step)
uint32_t g_an_stats[6];   // host events, joiner drops, joiner replays, snapshot fixes, replays with no puppet, snapshots
// ---- ENEMY SYNC, phase 1 (owner: host-authoritative enemies). The HOST owns enemy
// health and death; the JOINER's enemies take no damage of their own and die when the
// host says so. Pairing: both copies allocate pawn bodies in the same order (same
// level, same spawn order), so the body ADDRESS is the shared id - checked per entry
// (the joiner logs any id whose local body is not a live enemy).
//  - host: every 6 frames sends "CLEN" (magic 0x4E454C43, seq, n, n x {body, hp,
//    feet[3]}) for every pawn slot (mgr+0x79BC, 16) that is an enemy (team != the
//    player's, not the clone, not immortal).
//  - joiner: local enemies get body+0x3B0 = 1 (the game's own no-damage byte: tested by
//    FUN_001e74b0 / FUN_001dfa90, hit reactions still play). A host death (hp <= 0) for a
//    locally live body -> +0x3B0 = 0, hp = 0.01, and one pellet from the clone through
//    FUN_001dbd50 with the ray forced to the enemy's chest (0.6 m in front, from the
//    clone's side): the game's own bullet path kills it (death reaction, AI notify,
//    ragdoll). Retried every 250 ms (max 8) until the local hp reads 0.
uint32_t enemy_slots(uint32_t out[16])
{
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
    uint32_t n = 0;
    for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++) {
        uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
        if (b >= 0x80000000 && b < 0x84000000 && !coop_is_self(b)) out[n++] = b;   // the self model is no enemy
    }
    return n;
}
bool is_enemy(uint32_t b, uint32_t pobj)
{
    if (b == g_p10_gdst || coop_is_self(b) || b == pobj || pobj < 0x80000000 || pobj >= 0x84000000) return false;
    if (*(volatile uint32_t *)(uintptr_t)b != 0x0028C1E8) return false;                       // pawn vtable
    if (*(volatile uint32_t *)(uintptr_t)(b + 0x39C) == *(volatile uint32_t *)(uintptr_t)(pobj + 0x39C)) return false;
    float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
    return hp < 1e30f;                                                                         // not an immortal squadmate
}
// ALLY SYNC (owner 20261203: "squadmate ally sync, just as the enemies, the host will sync the squadmate ally to the joiner and
// they will only be aware of the host and follow the host"). Each copy ran its own squad: on the joiner the squadmates
// followed the joiner, fought their own fights and spoke their own lines. Now the squadmates (and any other friendly NPC: a
// soldier body of our player's team that is not a player, our clone or the self model) ride the enemy sync: the HOST sends
// them in CLEN / CLAI / CLAN / CLER like its enemies; on the JOINER each one with the same spawn id becomes a PUPPET (private
// link driven from the host's stream - position, facing, look, speed, fire; the host's clip calls; the host's rays), so they
// stand, walk, aim and shoot exactly as the host's squad does - which follows the HOST's player (slot 3 of the host's roster,
// as in single play). Its own AI on the joiner keeps running on the class object, never seen. Ally-only rules: no "build
// missing" (squad types), no enemy accuracy / clone hitbox / hit relay to the joiner (those stay enemy-only). An ally that
// dies on the host leaves its list and is killed here like an enemy. COOP_ALLY_SYNC=0 = off (each copy runs its own squad).
static int g_ally_sync = -1;
bool is_ally_npc(uint32_t b, uint32_t pobj)
{
    if (g_ally_sync < 0) { char e[8] = {0}; g_ally_sync = !(GetEnvironmentVariableA("COOP_ALLY_SYNC", e, sizeof e) && e[0] == '0'); logf("coop: ally sync %s", g_ally_sync ? "ON (the host's squadmates drive the joiner's)" : "OFF (COOP_ALLY_SYNC=0)"); }
    if (!g_ally_sync || !g_cfg.coop_role) return false;
    if (b == g_p10_gdst || coop_is_self(b) || b == pobj || pobj < 0x80000000 || pobj >= 0x84000000) return false;
    uint32_t vt = 0, team = 0xFFFFFFFF, pteam = 0xFFFFFFFE, life = 1, kind = 0; float hp = 0.0f;
    if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8) return false;                         // a soldier body
    if (!coop_safe_copy(&team, b + 0x39C, 4) || !coop_safe_copy(&pteam, pobj + 0x39C, 4) || team != pteam) return false;
    if (coop_safe_copy(&kind, b + 0xC4, 4) && kind == 2) return false;                         // a player
    if (!coop_safe_copy(&life, b + 0x384, 4) || life != 0) return false;                       // alive (a dying one leaves the list)
    return coop_safe_copy(&hp, b + 0x2F0, 4) && hp > 0.0f;
}
bool is_synced_npc(uint32_t b, uint32_t pobj) { return is_enemy(b, pobj) || is_ally_npc(b, pobj); }
// COOP_ENEMY_DUMP=<s> (diagnostic, owner 20261208: "test the catch-up journal - does it put the enemies at the right place
// with the right state"): every <s> seconds each copy logs every soldier in the game's pawn slots - the shared enemy id,
// feet, health, life state, enemy / ally - with the PC's tick count (both copies on one PC line up by it).
// PAWN LIST DUMP (diagnostic, pt183 crash): the AI manager's active pawn list (*0x2D1980 + 0x79B4 capacity, +0x79B8 count,
// +0x79BC entries) with each body's pool entry (+0x344), health, life state, link and brain
void coop_pawn_list_dump(const char *why)
{
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    if (mgr < 0x80000000 || mgr >= 0x84000000) { logf("coop: pawn list (%s): no AI manager", why); return; }
    uint32_t cap = 0, cnt = 0, arr = 0;
    coop_safe_copy(&cap, mgr + 0x79B4, 4); coop_safe_copy(&cnt, mgr + 0x79B8, 4); coop_safe_copy(&arr, mgr + 0x79BC, 4);
    char b[1400]; int bp = 0; b[0] = 0;
    for (uint32_t i = 0; i < cap && i < 32 && bp < 1300 && arr >= 0x80000000 && arr < 0x84000000; i++) {
        uint32_t o = 0; coop_safe_copy(&o, arr + 4 * i, 4);
        if (!o) continue;
        uint32_t pe = 0, life = 9, link = 0, br = 0; float hp = 0;
        coop_safe_copy(&pe, o + 0x344, 4); coop_safe_copy(&life, o + 0x384, 4); coop_safe_copy(&hp, o + 0x2F0, 4); coop_safe_copy(&link, o + 0x324, 4);
        if (link >= 0x80000000 && link < 0x84000000) coop_safe_copy(&br, link + 0x8C, 4);
        bp += snprintf(b + bp, sizeof b - bp, " [%u] %08x pool %08x hp %.0f L%u link %08x", i, o, pe, hp > 1e6f ? -1.0f : hp, life, link);
    }
    logf("coop: pawn list (%s): capacity %u count %u array %08x:%s", why, cap, cnt, arr, b);
}
void coop_enemy_dump(void)
{
    static int every = -1; static uint64_t last;
    if (every < 0) { char e[16] = {0}; every = GetEnvironmentVariableA("COOP_ENEMY_DUMP", e, sizeof e) ? atoi(e) : 0; }
    if (every <= 0 || !g_cfg.coop_role) return;
    uint64_t now = GetTickCount64();
    if (now - last < (uint64_t)every * 1000) return;
    last = now;
    uint32_t pobj = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    char b[1400]; int bp = 0; int alive = 0, dead = 0;
    for (uint32_t i = 0; i < ns && bp < 1300; i++) {
        uint32_t o = s[i], vt = 0, life = 9; float hp = 0, f[3] = {0, 0, 0};
        if (o == g_p10_gdst || o == pobj || o == g_coop_self_body) continue;
        if (!coop_safe_copy(&vt, o, 4) || vt != 0x0028C1E8) continue;
        coop_safe_copy(&hp, o + 0x2F0, 4); coop_safe_copy(&life, o + 0x384, 4); coop_safe_copy(f, o + 0xA0, 12);
        bool en_ = is_enemy(o, pobj);
        if (hp > 0.0f && life <= 1) alive++; else dead++;
        bp += snprintf(b + bp, sizeof b - bp, " [%s %08x %.1f %.1f %.1f hp %.0f L%u]", en_ ? "E" : "A", coop_enid_of(o), f[0], f[1], f[2], hp, life);
    }
    logf("coop: enemy dump @%llu: %d alive, %d down / dead (our part %d):%s", (unsigned long long)now, alive, dead, coop_world_part(), b);
}
// JOINER PERCEPTION (day 9): the AI notices a shooter through the GUNSHOT BROADCAST in
// the weapon fire code FUN_001dbd50 (0x1dbe06), done only for a PLAYER-kind owner
// (+0xC4 == 2):  ECX = *0x2D1988 (AI registry; roster of 16 agents at +0x2B8C),
// EDI = the shooter's position (root matrix row 3, 16-byte aligned - MOVAPS),
// EAX = noise class (only 0xB = skip matters), stack arg = the shooter body (RET 4).
// FUN_001a22b0 -> FUN_0019fea0 per active agent (distance weight, same team weaker) ->
// FUN_00195450 -> FUN_0018c620 records the sighting in the agent's awareness list
// (class object +0x700, entities at +0x788 + k*0x20) -> the threat candidates -> the
// target. The joiner's clone is a soldier-kind body, so its shots never broadcast and
// the yard never noticed the joiner (ag197/200). Host: broadcast for the clone while the
// joiner's trigger is held (every 300 ms), exactly like the player's own shots.
volatile uint32_t g_bc_fn = 0x001A22B0, g_bc_reg, g_bc_src, g_bc_esp, g_bc_cls;
uint64_t g_jshot_ms;   // the joiner's last gunshot broadcast (the aggro manager: nearby enemies engage the joiner)
__declspec(align(16)) float g_bc_pos[4];
__declspec(naked) void coop_thunk_broadcast()
{
    __asm {
        pushad
        mov dword ptr [g_bc_esp], esp
        push dword ptr [g_bc_src]          // the shooter (FUN_001a22b0's stack arg, RET 4)
        mov ecx, dword ptr [g_bc_reg]
        lea edi, [g_bc_pos]
        mov eax, dword ptr [g_bc_cls]      // noise class of the clone's weapon (0xB = silent: the game skips it)
        call dword ptr [g_bc_fn]
        mov esp, dword ptr [g_bc_esp]
        popad
        ret
    }
}
extern volatile uint32_t g_coop_peer_anim; extern volatile uint64_t g_coop_peer_anim_ms;
void coop_clone_gunshot(void)
{
    static int off = -1;
    if (off < 0) { char e[8] = {0}; off = GetEnvironmentVariableA("COOP_JOINER_NOISE", e, sizeof e) && e[0] == '0'; }
    if (off) return;
    uint32_t c = g_p10_gdst;
    if (c < 0x80000000 || c >= 0x84000000 || *(volatile uint32_t *)(uintptr_t)(c + 0x384) != 0) return;
    uint32_t reg = *(volatile uint32_t *)(uintptr_t)0x2D1988;
    if (reg < 0x80000000 || reg >= 0x84000000) return;
    static uint64_t last;
    uint64_t now = GetTickCount64();
    if (now - last < 70) return;   // ~ the SMG fire rate: the player broadcasts once per shot (pc207: 300 ms let the host outweigh the joiner)
    last = now;
    // SILENCERS (owner 20261119: "sync silencers with players, enemies still detect the joiner with silencers"): a weapon
    // with byte +0x108 set is SILENCED (FUN_001DBD50 then plays the fixed silenced-shot sound 1b5f6830 / 9731828d). Our
    // broadcast for the clone and the aggro manager's "heard" ignored it. The joiner's packet carries the bit (anim 4):
    // a silenced joiner shot makes no broadcast and is not "heard".
    {
        bool fresh = g_coop_peer_anim_ms && now - g_coop_peer_anim_ms < 500;
        if (fresh && (g_coop_peer_anim & 4)) {
            static int sl; if (sl++ < 10) logf("coop: perception: the joiner's shot is SILENCED - no gunshot broadcast, not heard");
            return;
        }
    }
    g_bc_cls = 0;
    const volatile float *rt = (const volatile float *)(uintptr_t)(c + 0x140);   // root bone world translation
    g_bc_pos[0] = rt[0]; g_bc_pos[1] = rt[1]; g_bc_pos[2] = rt[2]; g_bc_pos[3] = 1.0f;
    g_bc_reg = reg; g_bc_src = c;
    coop_thunk_broadcast();
    g_jshot_ms = now;
    static int ln;
    if (ln++ < 10) logf("coop: perception: joiner gunshot broadcast at %.1f %.1f %.1f (clone %08x)", g_bc_pos[0], g_bc_pos[1], g_bc_pos[2], c);
}
// DOWNED = NOT A TARGET (day 9, owner: "fix enemies targeting downed player").
// The AI drops an entity whose life state +0x384 is non-zero: FUN_001954e0 (per-frame
// awareness) clears its tracked entity when [ent+0x384] != 0, and the target/threat code
// (FUN_001a0ba0, FUN_001a7bd0, FUN_001ab2f0) only takes entities with +0x384 == 0. Every
// player damage function gates on +0x384 == 0 too (FUN_001ed1e0/2b0/700/990), so a
// flagged player is also invulnerable. The game itself only writes 0 (spawn) and 4
// (removal, FUN_001d2dd0) there; nothing tests for 1 -> 1 = "downed".
// Flagged while downed: our own player (both roles) and, on the host, the joiner's
// clone while the joiner is downed (the AI runs on the host only). Only objects we
// flagged are restored to 0, and only if they still read 1.
// pc206: with the joiner's shots broadcast (coop_clone_gunshot) the game's OWN selection
// notices the joiner (first noticed = whoever it heard/saw first). pc207/208: but with
// both players firing it keeps every enemy on the PLAYER-kind body (AI code special-cases
// +0xC4 == 2), so "most threatening" needs the manager: ON by default, env COOP_AGGRO=0 off.
int g_aggro_off = -1;
void coop_downed_lifestate(void)
{
    if (g_aggro_off < 0) { char e[8] = {0}; g_aggro_off = GetEnvironmentVariableA("COOP_AGGRO", e, sizeof e) && e[0] == '0'; }
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (me < 0x80000000 || me >= 0x84000000) me = 0;
    static uint32_t me_set, clone_set;
    auto flag = [](uint32_t obj, bool want, uint32_t &set, const char *who) {
        volatile uint32_t *ls = obj ? (volatile uint32_t *)(uintptr_t)(obj + 0x384) : nullptr;
        if (want && ls) {
            if (*ls == 0) {
                *ls = 1; set = obj;
                logf("coop: downed: %s %08x life state 0 -> 1 (enemies drop it, no damage)", who, obj);
            }
        } else if (set) {
            volatile uint32_t *ps = (volatile uint32_t *)(uintptr_t)(set + 0x384);
            if (*ps == 1) *ps = 0;
            logf("coop: downed: %s %08x life state -> 0 (a target again)", who, set);
            set = 0;
        }
    };
    flag(me, (g_cfg.coop_downed && g_coop_downed != 0) || g_hot_spect, me_set, "our player");   // + the hot join spectator
    bool peer = g_cfg.coop_downed && g_cfg.coop_role == 1 && g_coop_peer_downed && g_coop_host_ms &&
                GetTickCount64() - g_coop_host_ms <= 1000;
    uint32_t c = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? g_p10_gdst : 0;
    flag(c, peer && c, clone_set, "the joiner's clone");
    // CLONE HEALTH: log on any change of the clone's identity, every 5 s otherwise
    if (c) {
        static uint32_t lvt, llink, lA, lblk, lix; static uint64_t lms;
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)c, link = *(volatile uint32_t *)(uintptr_t)(c + 0x324);
        uint32_t A = *(volatile uint32_t *)(uintptr_t)(c + 0x328), blk = coop_clone_anim_block();
        uint64_t now = GetTickCount64();
        bool changed = vt != lvt || link != llink || A != lA || blk != lblk || g_clone_ix != lix;
        if (changed || now - lms >= 5000) {
            const volatile float *f = (const volatile float *)(uintptr_t)(c + 0xA0);
            logf("coop: clone health%s: body %08x vt %08x life %u link %08x (ours %08x) anim %08x blk %08x rig %08x n %d | bends: bone pass %u, draw %u (fresh %u) | aim yaw %.0f pitch %.0f tw %.0f | at %.1f %.1f %.1f",
                 changed ? " CHANGED" : "", c, vt, *(volatile uint32_t *)(uintptr_t)(c + 0x384), link, g_aim_link, A, blk,
                 g_clone_ix, g_clone_nb, g_bend_bp_calls, g_bend_draw_calls, g_bend_draw_fresh,
                 g_aim_yaw_deg, g_aim_pitch_deg, g_bend_tw, f[0], f[1], f[2]);
            lvt = vt; llink = link; lA = A; lblk = blk; lix = g_clone_ix; lms = now;
        }
    }
}
// AGGRO LOG (host; owner: "an enemy attacks the first player he sees and his aggro
// changes depending on the most threatening player" - check what the game does).
// Each enemy's AI agent = its link object (body+0x324); its current target is a
// registry index at +0x2A8 -> [*0x2D1988 + 0xFB4 + idx*0xC] (kind at +0xFB0, 0 =
// entity). FUN_001ab4a0 keeps 3 scored threat candidates and picks the highest.
// THREAT table (host): damage each player dealt to each enemy, decaying (~6 s time constant)

Threat g_threat[16]; int g_threat_n;
Threat *coop_threat_get(uint32_t enemy, bool make)
{
    for (int i = 0; i < g_threat_n; i++) if (g_threat[i].enemy == enemy) return &g_threat[i];
    if (!make) return nullptr;
    if (g_threat_n >= 16) {                       // recycle the oldest record
        int o = 0;
        for (int i = 1; i < 16; i++) if (g_threat[i].ms < g_threat[o].ms) o = i;
        memset(&g_threat[o], 0, sizeof g_threat[o]); g_threat[o].enemy = enemy; g_threat[o].ms = GetTickCount64();
        return &g_threat[o];
    }
    Threat *t = &g_threat[g_threat_n++];
    memset(t, 0, sizeof *t); t->enemy = enemy; t->ms = GetTickCount64();
    return t;
}
void coop_threat_decay(Threat *t)
{
    uint64_t now = GetTickCount64();
    float dt = (float)(now - t->ms) / 1000.0f;
    if (dt > 0) { float k = expf(-dt / 6.0f); t->host *= k; t->clone *= k; }
    t->ms = now;
}
void coop_threat_add(uint32_t enemy, uint32_t attacker, float dmg)
{
    if (!(dmg > 0.0f) || dmg > 1e6f) return;
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (me && is_enemy(enemy, me)) {
        static int dl;
        if (dl++ < 30) logf("coop: aggro: enemy %08x damaged %.1f by %08x (host %08x, joiner clone %08x)", enemy, dmg, attacker, me, g_p10_gdst);
    }
    if (attacker != me && (attacker != g_p10_gdst || !g_p10_gdst)) return;
    if (!me || !is_enemy(enemy, me)) return;
    Threat *t = coop_threat_get(enemy, true);
    coop_threat_decay(t);
    if (attacker == me) t->host += dmg; else { t->clone += dmg; g_jhit_n++; g_jhit_dmg += dmg; }
    if (g_cfg.coop_role == 1) coop_hm_hit(enemy, attacker == me ? 1 : 2);   // the host owns enemy health: it sees every hit
    static int ln;
    if (ln++ < 40 || (ln % 20) == 0) logf("coop: aggro: %s hit enemy %08x for %.1f -> threat host %.0f joiner %.0f",
                        attacker == me ? "HOST" : "JOINER", enemy, dmg, t->host, t->clone);
}
// FILE A THREAT the game's way (owner 20261201, "does our aggro code affect the enemies' cone sighting?" -> "Yes, fix it"): in
// the -143 play 52 of 75 enemies that took the joiner as their target got him from this manager on "heard" with the game's
// own pick "none" - the AI held a target it had never perceived and moved / looked as if searching (measured: 46% looking
// > 35 deg off an unseen joiner vs 25% for the host). FUN_001a7bd0(threat slots = brain + 0x160, entity, 1) is what the
// game's own perception calls for what an enemy notices (the joiner perception thunk lets the clone through it).
volatile uint32_t g_ft_ecx, g_ft_ent, g_ft_fn, g_ft_esp, g_ft_ret, g_ft_n;
__declspec(naked) void coop_thunk_file_threat()   // thiscall (ECX = threat slots), 2 stack args, RET 8
{
    __asm {
        pushad
        mov dword ptr [g_ft_esp], esp
        push 1
        push dword ptr [g_ft_ent]
        mov ecx, dword ptr [g_ft_ecx]
        call dword ptr [g_ft_fn]
        mov dword ptr [g_ft_ret], eax
        mov esp, dword ptr [g_ft_esp]
        popad
        ret
    }
}
// SIGHT (owner 20261115: "modify the priorities: 1. hear the player 2. see the player 3. get hurt by the player").
// The game's own perception only knows the host's player (the clone is outside the AI roster): an enemy never SAW the
// joiner. coop_enemy_sees: within 40 m, in front of the enemy (or within 6 m), and the game's line test (FUN_001DAFF0,
// mask 0x21, ignoring the enemy) from the enemy's eye to the target's chest is clear (or stops within 1 m of it).
bool coop_enemy_sees(uint32_t enemy, uint32_t target)
{
    if (enemy < 0x80000000 || enemy >= 0x84000000 || target < 0x80000000 || target >= 0x84000000) return false;
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (world < 0x80000000 || world >= 0x84000000) return false;
    const volatile float *ef = (const volatile float *)(uintptr_t)(enemy + 0xA0), *tf = (const volatile float *)(uintptr_t)(target + 0xA0);
    float dx = tf[0] - ef[0], dy = tf[1] - ef[1], dz = tf[2] - ef[2];
    float d2 = dx * dx + dz * dz;
    if (d2 > 40.0f * 40.0f || fabsf(dy) > 12.0f) return false;
    if (d2 > 36.0f) {   // in front: the body's forward row (+0x90), horizontal, within ~70 degrees
        const volatile float *F = (const volatile float *)(uintptr_t)(enemy + 0x90);
        float fl = sqrtf(F[0] * F[0] + F[2] * F[2]), dl = sqrtf(d2);
        if (fl > 0.1f && (F[0] * dx + F[2] * dz) / (fl * dl) < 0.34f) return false;
    }
    __declspec(align(16)) static float a[4], b[4], res[16];
    a[0] = ef[0]; a[1] = ef[1] + 1.6f; a[2] = ef[2]; a[3] = 1.0f;
    b[0] = tf[0]; b[1] = tf[1] + 1.3f; b[2] = tf[2]; b[3] = 1.0f;
    memset(res, 0, sizeof res); res[8] = 2.0f;
    g_rc_world = world; g_rc_mask = 0x21; g_rc_ign = enemy; g_rc_flag = 1;
    g_rc_start = (uint32_t)(uintptr_t)a; g_rc_end = (uint32_t)(uintptr_t)b; g_rc_out = (uint32_t)(uintptr_t)res;
    g_rc_ret = 0;
    coop_thunk_raycast();
    if (!g_rc_ret || !(res[8] >= 0.0f && res[8] <= 1.0f)) return true;   // nothing in between
    float len = sqrtf(dx * dx + (dy - 0.3f) * (dy - 0.3f) + dz * dz);
    return res[8] * len >= len - 1.0f;                                    // it stopped at the target itself
}
// release the enemy's current combat behaviour (+0x648) like FUN_001ab4a0 does on a switch
volatile uint32_t g_bh_obj, g_bh_fn, g_bh_esp;
__declspec(naked) void coop_thunk_behaviour_release()
{
    __asm {
        pushad
        mov dword ptr [g_bh_esp], esp
        mov ecx, dword ptr [g_bh_obj]
        call dword ptr [g_bh_fn]
        mov esp, dword ptr [g_bh_esp]
        popad
        ret
    }
}
void coop_set_enemy_target(uint32_t link, int idx)
{
    uint32_t beh = *(volatile uint32_t *)(uintptr_t)(link + 0x648);
    if (beh >= 0x80000000 && beh < 0x84000000) {
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)beh;
        if (vt >= 0x10000 && vt < 0x84000000) {
            g_bh_obj = beh; g_bh_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x10);
            coop_thunk_behaviour_release();
        }
        *(volatile uint32_t *)(uintptr_t)(link + 0x648) = 0;
    }
    *(volatile int *)(uintptr_t)(link + 0x2A8) = idx;
    *(volatile uint8_t *)(uintptr_t)(link + 0x2A1) = 1;   // FUN_001ab4a0's "plan again" flag
}

// FREE OUR 2 SLOTS (owner 20261116: "do both, retire stragglers and free our 2 slots"). The clone and the self model
// run on PRIVATE copies of their brains (coop_make_private_link); the class agents they were built with stayed
// ATTACHED (agent+0x88 = 1) and their kind-1 pool entries stayed taken - co-op had 14 enemy slots. Now, right after the
// private copy: the class agent's DETACH (vt+8 = FUN_001cc980, ECX = the agent; the game's own call when a body lets
// its brain go) and the pool release FUN_00189970 (ECX = R+0x22C48, push body; it clears body+0x344 too). The registry
// slot stays (enemies must still target the clone). COOP_FREE_SLOTS=0 = off.
int coop_free_slots_on()
{
    static int on = -1;
    // slots1 (route test): both copies crashed - the joiner in an AI update 28 s later (0x1955A1, another agent), the host
    // in the game's own pool release of one of our bodies (0x1899BF, +0x344 already 0). The game still treats both
    // bodies as normal pawns: OFF by default, COOP_FREE_SLOTS=1 to experiment.
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_FREE_SLOTS", e, sizeof e) && e[0] == '1'; }
    return on;
}
volatile uint32_t g_fs2_agent, g_fs2_fn, g_fs2_body, g_fs2_pool, g_fs2_esp;
__declspec(naked) void coop_thunk_agent_detach()
{
    __asm {
        pushad
        mov dword ptr [g_fs2_esp], esp
        mov ecx, dword ptr [g_fs2_agent]
        call dword ptr [g_fs2_fn]
        mov esp, dword ptr [g_fs2_esp]
        popad
        ret
    }
}
__declspec(naked) void coop_thunk_pool_release()
{
    __asm {
        pushad
        mov dword ptr [g_fs2_esp], esp
        mov ecx, dword ptr [g_fs2_pool]
        push dword ptr [g_fs2_body]
        mov eax, 0x00189970
        call eax
        mov esp, dword ptr [g_fs2_esp]
        popad
        ret
    }
}
uint8_t *g_clone_link_snap;   // the clone's private brain as it was when its class agent was freed
uint32_t g_clone_link_snap_base;
bool coop_src_freed(uint32_t src) { for (int i = 0; i < 4; i++) if (src && g_freed_src[i] == src) return true; return false; }
void coop_free_class_slot(uint32_t body, uint32_t src, uint32_t priv, const char *who)
{
    if (!coop_free_slots_on() || !body || src < 0x80000000 || src >= 0x84000000 || coop_src_freed(src)) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988;
    if (R < 0x80000000 || R >= 0x84000000) return;
    uint32_t vt = *(volatile uint32_t *)(uintptr_t)src, fn = 0;
    if (vt != 0x0028BEF0 || !coop_safe_copy(&fn, vt + 8, 4) || fn != 0x001CC980) {
        logf("coop: free slots: %s class %08x is not a plain agent (vt %08x) - left as it is", who, src, vt);
        return;
    }
    if (priv && body == g_p10_gdst) {   // the clone: keep a copy of its private brain for the re-copy path (spawn reuse)
        if (!g_clone_link_snap) g_clone_link_snap = (uint8_t *)_aligned_malloc(0x1FE0, 16);
        if (g_clone_link_snap) { memcpy(g_clone_link_snap, (const void *)(uintptr_t)priv, 0x1FE0); g_clone_link_snap_base = priv; }
    }
    uint8_t att = *(volatile uint8_t *)(uintptr_t)(src + 0x88);
    uint32_t pe = *(volatile uint32_t *)(uintptr_t)(body + 0x344);
    if (att) { g_fs2_agent = src; g_fs2_fn = fn; coop_thunk_agent_detach(); }
    if (pe) { g_fs2_pool = R + 0x22C48; g_fs2_body = body; coop_thunk_pool_release(); }
    for (int i = 0; i < 4; i++) if (!g_freed_src[i]) { g_freed_src[i] = src; break; }
    logf("coop: free slots: %s %08x - class agent %08x detached (was %u, now %u), pool entry %08x released (body +0x344 now %08x)",
         who, body, src, att, *(volatile uint8_t *)(uintptr_t)(src + 0x88), pe, *(volatile uint32_t *)(uintptr_t)(body + 0x344));
}
// a new private brain for the clone from the snapshot (self-pointers rebased from the snapshot's old address)
uint32_t coop_clone_link_from_snap(uint32_t body)
{
    if (!g_clone_link_snap || !body) return 0;
    const uint32_t SZ = 0x1FE0;
    uint32_t cp = (uint32_t)(uintptr_t)_aligned_malloc(SZ, 16);
    if (!cp) return 0;
    memcpy((void *)(uintptr_t)cp, g_clone_link_snap, SZ);
    for (uint32_t off = 0; off < SZ; off += 4) {
        uint32_t v = *(volatile uint32_t *)(uintptr_t)(cp + off);
        if (v >= g_clone_link_snap_base && v < g_clone_link_snap_base + SZ) *(volatile uint32_t *)(uintptr_t)(cp + off) = cp + (v - g_clone_link_snap_base);
    }
    *(volatile uint32_t *)(uintptr_t)(cp + 0x8C) = body;
    *(volatile uint32_t *)(uintptr_t)(body + 0x324) = cp;
    return cp;
}

// RETIRE STRAGGLERS (host; owner 20261116 "retire stragglers"): two-PC play #19 - the host's kind-1 pool sat at 16 / 16
// for 90 s (378-468 s) with enemies the players had walked past; the next area's spawners were refused 3000+ times until
// the part switch flushed the old part. When the pool has <= 1 free entry: the farthest live enemy more than 70 m from
// BOTH players that targets neither of them is despawned the game's own way (FUN_001e68b0, ECX = *0x2D1980, EAX = the
// body: brain detach, cleanup, unregister + pool release - what the game does on a part switch); the spawner that made
// it is switched off first (no refill behind the players). One per 2 s. The joiner mirrors it ("left the host's enemy
// list -> dead"). COOP_RETIRE=0 = off, COOP_RETIRE_M=<m>.
volatile uint32_t g_rt_body, g_rt_esp;
__declspec(naked) void coop_thunk_despawn()
{
    __asm {
        pushad
        mov dword ptr [g_rt_esp], esp
        mov ecx, dword ptr ds:[0x002D1980]
        mov eax, dword ptr [g_rt_body]
        mov edx, 0x001E68B0
        call edx
        mov esp, dword ptr [g_rt_esp]
        popad
        ret
    }
}
void coop_retire_step(uint32_t me)
{
    static int on = -1; static float dist = 70.0f;
    if (on < 0) {
        char e[16] = {0};
        // retire1 (route test): the game's despawn FUN_001e68b0 called on a LIVE enemy mid-frame crashed the host at once
        // (0x19FD97: FUN_001a2230 reads the brain the despawn had just released) - the part flush despawns after other
        // cleanup. OFF by default until it retires by a kill instead; COOP_RETIRE=1 to experiment.
        on = GetEnvironmentVariableA("COOP_RETIRE", e, sizeof e) && e[0] == '1';
        if (GetEnvironmentVariableA("COOP_RETIRE_M", e, sizeof e)) dist = (float)atof(e);
        logf("coop: retire stragglers %s (%.0f m)", on ? "ON" : "OFF", dist);
    }
    if (!on || g_cfg.coop_role != 1 || !me || !g_p10_gdst || g_coop_teardown) return;
    static uint64_t last;
    uint64_t now = GetTickCount64();
    if (now - last < 2000) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, pl[3] = {0};
    if (R < 0x80000000 || R >= 0x84000000 || !coop_safe_copy(pl, R + 0x22C48 + 0x7C, 12) || pl[2] == 0 || pl[2] > 256) return;
    uint8_t used[256]; if (!coop_safe_copy(used, pl[1], pl[2])) return;
    uint32_t nused = 0; for (uint32_t i = 0; i < pl[2]; i++) if (used[i]) nused++;
    if (nused + 1 < pl[2]) return;                                   // room left: nothing to do
    last = now;
    const volatile float *hp = (const volatile float *)(uintptr_t)(me + 0xA0), *cp = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    uint32_t pick = 0; float best = dist * dist;
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t b = s[i];
        if (!is_enemy(b, me) || b == g_p10_gdst || b == g_coop_self_body) continue;
        if (*(volatile uint32_t *)(uintptr_t)(b + 0x384) != 0) continue;
        uint32_t link = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (link >= 0x80000000 && link < 0x84000000) {   // fighting one of us: never
            int idx = *(volatile int *)(uintptr_t)(link + 0x2A8);
            uint32_t ent = 0;
            if (idx >= 0 && idx < 4096 && *(volatile uint32_t *)(uintptr_t)(R + 0xFB0 + idx * 0xC) == 0)
                ent = *(volatile uint32_t *)(uintptr_t)(R + 0xFB4 + idx * 0xC);
            if (ent == me || ent == g_p10_gdst) continue;
        }
        const volatile float *e = (const volatile float *)(uintptr_t)(b + 0xA0);
        float dh = (e[0] - hp[0]) * (e[0] - hp[0]) + (e[1] - hp[1]) * (e[1] - hp[1]) + (e[2] - hp[2]) * (e[2] - hp[2]);
        float dc = (e[0] - cp[0]) * (e[0] - cp[0]) + (e[1] - cp[1]) * (e[1] - cp[1]) + (e[2] - cp[2]) * (e[2] - cp[2]);
        float d = dh < dc ? dh : dc;
        if (d > best) { best = d; pick = b; }
    }
    if (!pick) {
        static uint64_t nl;
        if (now - nl > 20000) { nl = now; logf("coop: retire stragglers: pool %u / %u full, no enemy past %.0f m from both of us", nused, pl[2], dist); }
        return;
    }
    for (int i = 0; i < g_sp_n; i++) {   // its spawner stays off (no refill behind us)
        uint32_t cur = 0;
        if (g_sp_obj[i] && coop_safe_copy(&cur, g_sp_obj[i] + 0x24, 4) && cur == pick) { *(volatile uint8_t *)(uintptr_t)(g_sp_obj[i] + 0x28) = 0; break; }
    }
    logf("coop: retire stragglers: pool %u / %u full - enemy %08x %.0f m from the nearer of us is despawned", nused, pl[2], pick, sqrtf(best));
    g_rt_body = pick;
    coop_thunk_despawn();
}
// AGGRO STATE PER ENEMY LIFE (owner 20261220: "some enemies still focus heavily on the host on spawn"; "aggro records not
// being cleared on enemy death must be it since the joiner respawned late and all the enemies were targeting the host
// before"). The threat record (g_threat), the sight memory and the target track were keyed by BODY ADDRESS only, and the
// game reuses a dead enemy's body for the next spawn (the pool, FUN_001af880's free list). A new enemy in a reused body
// inherited the dead one's choice: no FIRST NOTICE, coop_set_enemy_target to the old pick at once - after a stretch with
// the joiner down every record said HOST, so the next spawns went straight for the host. Now the enemy-id registry, which
// already ends a life (dead / gone / a new enemy in the slot) and starts one (a new id on a body), clears all three.
struct AggroTrack { uint32_t body, ent; };
static AggroTrack g_ag_tr[16]; static int g_ag_ntr;
struct AggroSight { uint32_t body; uint64_t at; bool j, h; uint64_t jms, hms; };   // jms / hms: last time each player was seen
static AggroSight g_ag_sight[16];
void coop_aggro_forget(uint32_t body, const char *why)
{
    if (!body) return;
    for (int i = 0; i < g_threat_n; i++) {
        if (g_threat[i].enemy != body) continue;
        Threat &t = g_threat[i];
        static uint32_t fl;
        if (t.chosen && fl++ < 120)
            logf("coop: aggro: enemy %08x %s - its aggro record is cleared (was on the %s, threat host %.0f joiner %.0f)", body, why,
                 t.chosen == g_p10_gdst ? "JOINER" : "HOST", t.host, t.clone);
        g_threat[i] = g_threat[--g_threat_n];
        memset(&g_threat[g_threat_n], 0, sizeof g_threat[0]);
        break;
    }
    for (int k = 0; k < g_ag_ntr; k++) if (g_ag_tr[k].body == body) g_ag_tr[k].ent = 0xFFFFFFFF;
    for (int k = 0; k < 16; k++) if (g_ag_sight[k].body == body) g_ag_sight[k].body = 0;
}
// NODE CLAIM (same report, the game's own spawn-time aggro): FUN_001acec0 / FUN_001ace40 are the update and start of the
// brain's "go to a node" behaviour (vtable 0x28D400, brain + 0xD20 + 0x160 - what a spawner or script sends an enemy to a
// position with). Its claim step FUN_001acce0 takes the node, starts the walk (FUN_00195d70) and then, when the enemy has
// perceived nobody yet (brain +0x280 == -1), files THE player as its threat: FUN_001a7bd0(brain + 0x160, world + 0x30, 1)
// at 0x1ACE21 - world + 0x30 is the host's player only. The selection (FUN_001ab4a0) then made the host its target before
// either player was seen or heard. The walk stays; the threat it files is now the co-op choice: the player this enemy's
// life already chose, else the nearer of the two that are up. Host only (the AI runs there); COOP_NODE_AGGRO=0 = vanilla.
volatile uint32_t g_nc_ent, g_nc_fn, g_nc_resume;
static int g_nc_on = -1;
extern "C" uint32_t __cdecl coop_node_claim_target(uint32_t brain)
{
    uint32_t world = *(volatile uint32_t *)(uintptr_t)0x2D45D4, host = world + 0x30;
    if (g_cfg.coop_role != 1 || g_aggro_off == 1 || !g_nc_on) return host;
    uint32_t clone = g_p10_gdst;
    if (clone < 0x80000000 || clone >= 0x84000000 || brain < 0x80000000 || brain >= 0x84000000) return host;
    uint32_t body = *(volatile uint32_t *)(uintptr_t)(brain + 0x8C);
    if (body < 0x80000000 || body >= 0x84000000) return host;
    bool host_up = *(volatile uint32_t *)(uintptr_t)(host + 0x384) == 0, clone_up = *(volatile uint32_t *)(uintptr_t)(clone + 0x384) == 0;
    const volatile float *eb = (const volatile float *)(uintptr_t)(body + 0xA0), *hb = (const volatile float *)(uintptr_t)(host + 0xA0),
                         *cb = (const volatile float *)(uintptr_t)(clone + 0xA0);
    float dh = sqrtf((eb[0] - hb[0]) * (eb[0] - hb[0]) + (eb[1] - hb[1]) * (eb[1] - hb[1]) + (eb[2] - hb[2]) * (eb[2] - hb[2]));
    float dc = sqrtf((eb[0] - cb[0]) * (eb[0] - cb[0]) + (eb[1] - cb[1]) * (eb[1] - cb[1]) + (eb[2] - cb[2]) * (eb[2] - cb[2]));
    uint32_t pick; const char *why;
    Threat *th = coop_threat_get(body, false);
    if (!clone_up && host_up) { pick = host; why = "the joiner is down"; }
    else if (!host_up && clone_up) { pick = clone; why = "the host is down"; }
    else if (th && (th->chosen == host || th->chosen == clone)) { pick = th->chosen; why = "its aggro choice"; }
    else { pick = dc <= dh ? clone : host; why = "the nearer"; }
    static uint32_t n[2];
    uint32_t &c = n[pick == clone];
    if (c++ < 60 || (c % 50) == 0)
        logf("coop: aggro: enemy %08x claims a move node with no target yet - the game files the HOST's player as its threat; co-op files the %s (%s; dist host %.1f m, joiner %.1f m; host %u / joiner %u so far)",
             body, pick == clone ? "JOINER" : "HOST", why, dh, dc, n[0], n[1]);
    return pick;
}
__declspec(naked) void coop_thunk_node_claim()   // at 0x1ACE21: ECX = brain + 0x160, ESI = brain; resumes at 0x1ACE32
{
    __asm {
        pushad
        push esi
        call coop_node_claim_target
        add esp, 4
        mov dword ptr [g_nc_ent], eax
        popad
        push 1
        push dword ptr [g_nc_ent]
        call dword ptr [g_nc_fn]
        jmp dword ptr [g_nc_resume]
    }
}
void install_node_claim(void)
{
    char e[8] = {0};
    g_nc_on = !(GetEnvironmentVariableA("COOP_NODE_AGGRO", e, sizeof e) && e[0] == '0');
    if (!g_nc_on) { logf("coop: node claim aggro: OFF (COOP_NODE_AGGRO=0) - the game files the host's player"); return; }
    uint32_t site = xbe_va(0x001ACE21);
    auto *code = (uint8_t *)(uintptr_t)site;
    // mov edx, [0x2d45d4]; push 1; add edx, 0x30; push edx; call FUN_001a7bd0 (E8 rel32)
    static const uint8_t kExpect[13] = {0x8B, 0x15, 0xD4, 0x45, 0x2D, 0x00, 0x6A, 0x01, 0x83, 0xC2, 0x30, 0x52, 0xE8};
    if (memcmp(code, kExpect, 13) != 0) { logf("coop: node claim aggro: 001ace21 bytes mismatch - not installed"); g_nc_on = 0; return; }
    int32_t callrel; memcpy(&callrel, code + 13, 4);
    g_nc_fn = site + 17 + callrel;   // FUN_001a7bd0 (its entry may carry the joiner perception hook - wanted: it lets the clone in)
    g_nc_resume = site + 17;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_node_claim - (site + 5));
    memcpy(code + 1, &rel, 4);
    for (int i = 5; i < 17; i++) code[i] = 0x90;
    logf("coop: node claim aggro installed at 0x1ACE21 (a move order's threat goes through the co-op choice; call %08x)", g_nc_fn);
}
// THE BRAIN'S CURRENT THREAT SLOT (owner 20261220, two-PC play on -246: "some enemies still seem to aggro only on the host on
// spawn"). The manager picked the joiner for 169 of 173 first notices, yet fresh spawns turned to the host: at 788-795 s six new
// enemies FIRST NOTICED the JOINER (the nearer, 8 m), and 4 s later (the hold) three switched JOINER -> HOST on "seen" (host 2,
// joiner 0). 801e75a0's brain yaw was 99.6 deg = the bearing to the HOST (99.7), the joiner at 8.0 deg: it faced the host while
// its target was the joiner, so the forward sight test saw only the host. CAUSE: the brain fights its CURRENT THREAT SLOT -
// brain + 0x280 = an index into the 3 slots at brain + 0x160 (0x60 each: +0 registry index, +0xC score, +0x18 distance,
// +0x20 last position) - ~40 AI functions (FUN_001a2c40, FUN_0019a460, FUN_001aa7a0 ...) aim, move and look at
// brain + 0x280 * 0x60 + 0x178 / 0x180. FUN_001ab4a0 picks the slot (only while +0x280 == -1) and then copies its entity into
// +0x2A8. coop_set_enemy_target wrote +0x2A8 alone: the slot stayed the one the game's own perception had filed - the host -
// so the enemy kept looking, turning and walking toward the host. Now, when this manager has settled on a player and the
// current slot holds someone else: that player is filed the game's way (FUN_001a7bd0 -> its slot, 0..2) and made the current
// slot, and the behaviour is released for a new plan (what FUN_001ab4a0 does on its own switch). At most every 0.5 s per enemy.
// COOP_AGGRO_SLOT=0 = off.
static uint32_t coop_slot_entity(uint32_t link, int s)
{
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x2D1988;
    if (s < 0 || s > 2 || R < 0x80000000 || R >= 0x84000000) return 0;
    int ri = *(volatile int *)(uintptr_t)(link + 0x160 + s * 0x60);
    if (ri < 0 || ri >= 4096 || *(volatile uint32_t *)(uintptr_t)(R + 0xFB0 + ri * 0xC) != 0) return 0;
    return *(volatile uint32_t *)(uintptr_t)(R + 0xFB4 + ri * 0xC);
}
// ...and the game's own threat update must not undo it. FUN_001aef40 (each think) scores the 3 slots (FUN_0019f6e0, score
// at slot +0xC) and, when the best slot is not the current one and the switch timer slots + 0x128 has run out (it restarts at
// game time + [0x295C70]), makes the best one current (0x1AF010) - first run slot4: 801e48a0 went back to the squadmate's /
// host's slot every ~3 s (71.3 / 74.7 / 77.7 s) and the pointing above fought it. Hook at 0x1AEFD0 (cmp edi, -1 / je, right
// after the score loop; EDI = the best slot, EBP = the slots = brain + 0x160): when the game has a best slot and this enemy's
// aggro choice is a player who is up and already sits in one of its slots, that slot is the best. "Nobody" (-1) stays the
// game's. Host only, with the slot pointing (COOP_AGGRO_SLOT=0 = both off).
volatile uint32_t g_sp2_best, g_sp2_resume, g_sp2_none;
static int g_slot_on = -1;
extern "C" int __cdecl coop_slot_pick(uint32_t base, int best)
{
    if (best < 0 || best > 2 || g_slot_on != 1 || g_cfg.coop_role != 1 || g_aggro_off == 1) return best;
    uint32_t brain = *(volatile uint32_t *)(uintptr_t)(base + 0x130);
    if (brain < 0x80000000 || brain >= 0x84000000 || base != brain + 0x160) return best;
    uint32_t body = *(volatile uint32_t *)(uintptr_t)(brain + 0x8C);
    Threat *th = coop_threat_get(body, false);
    uint32_t want = th ? th->chosen : 0;
    if (!want || coop_slot_entity(brain, best) == want) return best;
    if (want != g_p10_gdst && want != *(volatile uint32_t *)(uintptr_t)0x2D45D4 + 0x30) return best;
    if (*(volatile uint32_t *)(uintptr_t)(want + 0x384) != 0) return best;   // our choice is down: the game decides
    for (int k = 0; k < 3; k++) {
        if (coop_slot_entity(brain, k) != want) continue;
        static uint32_t n;
        if (n++ < 40 || (n % 200) == 0) {
            uint32_t be = coop_slot_entity(brain, best);
            logf("coop: aggro: enemy %08x - the game's threat update preferred slot %d (%s, score %.2f) - the aggro choice keeps slot %d (%s, score %.2f) (%u so far)",
                 body, best, !be ? "none" : be == g_p10_gdst ? "JOINER" : be == *(volatile uint32_t *)(uintptr_t)0x2D45D4 + 0x30 ? "HOST" : "another",
                 *(volatile float *)(uintptr_t)(base + best * 0x60 + 0xC), k, want == g_p10_gdst ? "JOINER" : "HOST",
                 *(volatile float *)(uintptr_t)(base + k * 0x60 + 0xC), n);
        }
        return k;
    }
    return best;
}
__declspec(naked) void coop_thunk_slot_pick()   // at 0x1AEFD0
{
    __asm {
        pushad
        push edi
        push ebp
        call coop_slot_pick
        add esp, 8
        mov dword ptr [g_sp2_best], eax
        popad
        mov edi, dword ptr [g_sp2_best]
        cmp edi, -1
        je nobody
        jmp dword ptr [g_sp2_resume]   // 0x1AEFD9
    nobody:
        jmp dword ptr [g_sp2_none]     // 0x1AF070
    }
}
void install_slot_pick(void)
{
    char e[8] = {0};
    g_slot_on = !(GetEnvironmentVariableA("COOP_AGGRO_SLOT", e, sizeof e) && e[0] == '0');
    if (!g_slot_on) { logf("coop: aggro slot pick: OFF (COOP_AGGRO_SLOT=0)"); return; }
    uint32_t site = xbe_va(0x001AEFD0);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[5] = {0x83, 0xFF, 0xFF, 0x0F, 0x84};   // cmp edi, -1; je rel32
    if (memcmp(code, kExpect, 5) != 0) { logf("coop: aggro slot pick: 001aefd0 bytes mismatch - not installed"); g_slot_on = 0; return; }
    int32_t jrel; memcpy(&jrel, code + 5, 4);
    g_sp2_none = site + 9 + jrel;
    g_sp2_resume = site + 9;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_slot_pick - (site + 5));
    memcpy(code + 1, &rel, 4);
    for (int k = 5; k < 9; k++) code[k] = 0x90;
    logf("coop: aggro slot pick installed at 0x1AEFD0 (the game's threat update keeps the aggro choice's slot; nobody -> %08x)", g_sp2_none);
}
void coop_aggro_point_slot(uint32_t b, uint32_t link, uint32_t want, int widx, uint32_t i)
{
    if (g_slot_on != 1 || !want || widx < 0) return;   // install_slot_pick reads COOP_AGGRO_SLOT
    int cur = *(volatile int *)(uintptr_t)(link + 0x280);
    uint32_t cent = coop_slot_entity(link, cur);
    if (cent == want) return;
    static uint32_t pb[16]; static uint64_t pm[16];
    int fs = (int)(i & 15);
    uint64_t now = GetTickCount64();
    if (pb[fs] != b) { pb[fs] = b; pm[fs] = 0; }
    if (now - pm[fs] < 500) return;
    pm[fs] = now;
    g_ft_ecx = link + 0x160; g_ft_ent = want; g_ft_fn = xbe_va(0x001A7BD0);
    coop_thunk_file_threat();
    int s = (int)g_ft_ret;
    static uint32_t n, nf;
    if (s < 0 || s > 2 || coop_slot_entity(link, s) != want) {
        if (nf++ < 30) logf("coop: aggro: enemy %08x - the %s could not be filed as a threat (-> %d); its slot stays %d", b, want == g_p10_gdst ? "JOINER" : "HOST", s, cur);
        return;
    }
    *(volatile int *)(uintptr_t)(link + 0x280) = s;
    coop_set_enemy_target(link, widx);   // the behaviour goes, a new plan against the new slot (FUN_001ab4a0's switch)
    if (n++ < 120 || (n % 100) == 0)
        logf("coop: aggro: enemy %08x threat slot %d (%s) -> %d (%s): it now looks / moves at its target (%u so far)", b, cur,
             !cent ? "none" : cent == g_p10_gdst ? "JOINER" : cent == *(volatile uint32_t *)(uintptr_t)0x2D45D4 + 0x30 ? "HOST" : "another", s,
             want == g_p10_gdst ? "JOINER" : "HOST", n);
}
void coop_aggro_log(void)
{
    if (g_cfg.coop_role != 1) return;
    uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
    if (me < 0x80000000 || me >= 0x84000000) return;
    uint32_t reg = *(volatile uint32_t *)(uintptr_t)0x2D1988;
    if (reg < 0x80000000 || reg >= 0x84000000) return;
    typedef AggroTrack Track;
    AggroTrack *tr = g_ag_tr; int &ntr = g_ag_ntr;
    static uint32_t frames;
    frames++;
    if (frames == 600 || frames == 3000) {   // where are the two players in the AI entity registry?
        int ih = -1, ic = -1, nent = 0, last = -1;
        for (int i = 0; i < 4096; i++) {
            if (*(volatile uint32_t *)(uintptr_t)(reg + 0xFB0 + i * 0xC) != 0) continue;
            uint32_t e = *(volatile uint32_t *)(uintptr_t)(reg + 0xFB4 + i * 0xC);
            if (e < 0x80000000 || e >= 0x84000000) continue;
            nent++; last = i;
            if (e == me && ih < 0) ih = i;
            if (e == g_p10_gdst && ic < 0) ic = i;
        }
        logf("coop: aggro: registry %08x: %d entity records (last idx %d); host player idx %d (+0x2A8 field %d), joiner clone idx %d (body +0x2A8 %d)",
             reg, nent, last, ih, *(volatile int *)(uintptr_t)(me + 0x2A8), ic,
             g_p10_gdst ? *(volatile int *)(uintptr_t)(g_p10_gdst + 0x2A8) : -9);
    }
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    int on_host = 0, on_clone = 0, other = 0, none = 0;
    {   // PERCEPTION HUNT: where does an engaged enemy's AI object hold the HOST body pointer?
        static int scans;
        if (scans < 3 && (frames % 120) == 0) {
            for (uint32_t i = 0; i < ns && scans < 3; i++) {
                uint32_t b = s[i];
                if (!is_enemy(b, me)) continue;
                uint32_t link = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
                if (link < 0x80000000 || link >= 0x84000000 || *(volatile int *)(uintptr_t)(link + 0x2A8) != 0) continue;
                char buf[900]; int o = snprintf(buf, sizeof buf, "coop: perception hunt: enemy %08x link %08x holds host %08x at", b, link, me);
                for (uint32_t off = 0; off < 0x1FE0 && o < 860; off += 4)
                    if (*(volatile uint32_t *)(uintptr_t)(link + off) == me) o += snprintf(buf + o, sizeof buf - o, " +%X", off);
                logf("%s", buf);
                scans++;
            }
        }
    }
    auto label = [&](uint32_t e, char *buf, size_t n) {
        if (e == me) snprintf(buf, n, "HOST");
        else if (e && e == g_p10_gdst) snprintf(buf, n, "JOINER-CLONE");
        else if (!e) snprintf(buf, n, "none");
        else snprintf(buf, n, "%08x", e);
    };
    static uint64_t hshot_ms;   // the host's own shots (its weapon in the fire state) - level 3 "heard" for the host
    {
        uint32_t W = *(volatile uint32_t *)(uintptr_t)(me + 0x278 + 0x28);
        if (W >= 0x80000000 && W < 0x84000000 && *(volatile int *)(uintptr_t)(W + 0xD8) == 1 && !*(volatile uint8_t *)(uintptr_t)(W + 0x108)) hshot_ms = GetTickCount64();   // a silenced shot is not "heard"
    }
    typedef AggroSight Sight;
    AggroSight *sight = g_ag_sight;
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t b = s[i];
        if (!is_enemy(b, me)) continue;
        uint32_t link = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (link < 0x80000000 || link >= 0x84000000) continue;
        coop_react_probe(b, link, me);   // the reaction probe (diagnostics, COOP_REACT_PROBE=1)
        int idx = *(volatile int *)(uintptr_t)(link + 0x2A8);
        uint32_t ent = 0;
        if (idx >= 0 && idx < 4096 && *(volatile uint32_t *)(uintptr_t)(reg + 0xFB0 + idx * 0xC) == 0)
            ent = *(volatile uint32_t *)(uintptr_t)(reg + 0xFB4 + idx * 0xC);
        if (ent == me) on_host++; else if (ent && ent == g_p10_gdst) on_clone++; else if (ent) other++; else none++;
        Track *t = nullptr;
        for (int k = 0; k < ntr; k++) if (tr[k].body == b) t = &tr[k];
        if (!t && ntr < 16) { t = &tr[ntr++]; t->body = b; t->ent = 0xFFFFFFFF; }
        // ---- AGGRO MANAGER: first seen, then the most threatening player ----
        static int idx_host = -1, idx_clone = -1;
        if (frames % 300 == 1 || idx_host < 0 || idx_clone < 0) {
            idx_host = idx_clone = -1;
            for (int r = 0; r < 512; r++) {
                if (*(volatile uint32_t *)(uintptr_t)(reg + 0xFB0 + r * 0xC) != 0) continue;
                uint32_t e = *(volatile uint32_t *)(uintptr_t)(reg + 0xFB4 + r * 0xC);
                if (e == me && idx_host < 0) idx_host = r;
                if (e && e == g_p10_gdst && idx_clone < 0) idx_clone = r;
            }
        }
        // DOWNED DROP (owner 20261118, -46 play: "the enemies stay aggro on a downed player"): the switch rule below runs
        // only for an enemy it counts as engaged; five far enemies (50-60 m) kept the downed joiner as their target for
        // 22-36 s (host 275 -> 297..311). Now any enemy whose brain target (+0x2A8) is a DOWNED player is pointed at the
        // other player at once when that one is up (both down: the mission fails anyway).
        if (!g_aggro_off && idx_host >= 0 && idx_clone >= 0 && g_p10_gdst && (idx == idx_host || idx == idx_clone)) {
            bool host_dn = *(volatile uint32_t *)(uintptr_t)(me + 0x384) != 0, clone_dn = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) != 0;
            bool on_dn = idx == idx_host ? host_dn : clone_dn, other_up = idx == idx_host ? !clone_dn : !host_dn;
            if (on_dn && other_up) {
                int to = idx == idx_host ? idx_clone : idx_host;
                coop_set_enemy_target(link, to);
                if (Threat *dth = coop_threat_get(b, true)) { dth->chosen = to == idx_host ? me : g_p10_gdst; dth->chosen_ms = GetTickCount64(); }
                static int dl; if (dl++ < 100) logf("coop: aggro: enemy %08x drops the downed %s -> %s", b, idx == idx_host ? "HOST" : "JOINER", to == idx_host ? "HOST" : "JOINER");
                idx = to;
                ent = to == idx_host ? me : g_p10_gdst;
            }
        }
        // COOP_AGGRO_TEST=<sec> (diagnostics): from that time on, every engaged enemy is
        // credited 400 joiner threat once (deterministic switch test; the scripted
        // Naszran scene's shots go into the ground)
        static int aggro_test = -2;
        if (aggro_test == -2) { char e[16] = {0}; aggro_test = GetEnvironmentVariableA("COOP_AGGRO_TEST", e, sizeof e) ? atoi(e) : -1; }
        if (aggro_test > 0 && ent && (int64_t)(GetTickCount64() - g_coop_t0) >= (int64_t)aggro_test * 1000) {
            Threat *tt = coop_threat_get(b, true);
            if (!tt->tested) { coop_threat_decay(tt); tt->clone += 400.0f; tt->tested = 1;
                logf("coop: aggro: TEST +400 joiner threat on enemy %08x", b); }
        }
        // an IDLE enemy the joiner has hurt engages the joiner (the game's own perception
        // only knows the host player; the clone is outside the AI agent roster)
        Threat *idle_th = (!ent && g_p10_gdst) ? coop_threat_get(b, false) : nullptr;
        bool idle_hit = idle_th && idle_th->clone > 0.5f && *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) == 0;
        // owner (day 15): "enemies don't detect the joiner with the sound he makes - they never turn". The gunshot
        // broadcast reaches them, but an enemy that is IDLE or fighting a SQUADMATE stayed with the game's pick (the
        // manager below only touched enemies already on a player). The joiner fired in the last 0.6 s within 30 m
        // of this enemy and it is not on a player -> it engages the joiner (the threat rules then decide as before).
        // PRIORITIES (owner 20261115): 1 HEAR (the player fired within 30 m in the last 0.6 s) > 2 SEE (line of sight,
        // coop_enemy_sees; for the host also the game's own pick, its perception) > 3 HURT (threat). An enemy goes for
        // the player with the higher level; a higher level takes over at once (at most one switch a second); on a tie
        // it keeps its target, and between two "hurt" players the old threat rule decides.
        uint64_t nowp = GetTickCount64();
        bool clone_up = g_p10_gdst && *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) == 0;
        auto near30 = [&](uint32_t who) {
            const volatile float *eb = (const volatile float *)(uintptr_t)(b + 0xA0), *cb = (const volatile float *)(uintptr_t)(who + 0xA0);
            float hx = eb[0] - cb[0], hy = eb[1] - cb[1], hz = eb[2] - cb[2];
            return hx * hx + hy * hy + hz * hz < 50.0f * 50.0f;
        };
        // two-PC play #8 (owner: "enemies don't seem to react to the joiner's gunfire"): 12 enemies switched on "heard",
        // all within 30 m. Now 50 m and the last 1.5 s.
        bool heard = !g_aggro_off && clone_up && g_jshot_ms && nowp - g_jshot_ms < 1500 && near30(g_p10_gdst);
        bool heard_h = hshot_ms && nowp - hshot_ms < 1500 && near30(me);
        Sight *sg = &sight[i & 15];
        if (sg->body != b) { sg->body = b; sg->at = 0; sg->j = sg->h = false; sg->jms = sg->hms = 0; }
        // AGGRO POLISH (owner 20261120, -72 play: "one enemy at the start flip-flopping between the host and the joiner";
        // 801e66a0 switched on "seen" at 129.9 / 142.1 / 147.1 / 154.9 / 160.2 s, distances 21-24 m to both): a player
        // stepping behind cover for a moment lost "seen", the other was in view -> a switch after 1 s, and back. Now
        // SIGHT MEMORY: a player counts as seen for COOP_AGGRO_SEEN_MS (2500) after the last clear line test.
        static int seen_mem = -1;
        if (seen_mem < 0) { char e[16] = {0}; seen_mem = GetEnvironmentVariableA("COOP_AGGRO_SEEN_MS", e, sizeof e) ? atoi(e) : 2500; if (seen_mem < 0) seen_mem = 0; }
        if (!g_aggro_off && nowp - sg->at >= 300) {   // a line test per enemy and player at most every 0.3 s
            sg->at = nowp;
            bool sj = clone_up && coop_enemy_sees(b, g_p10_gdst);
            bool sh = *(volatile uint32_t *)(uintptr_t)(me + 0x384) == 0 && coop_enemy_sees(b, me);
            if (sj) sg->jms = nowp;
            if (sh) sg->hms = nowp;
            sg->j = sj || (clone_up && sg->jms && nowp - sg->jms < (uint64_t)seen_mem);
            sg->h = sh || (*(volatile uint32_t *)(uintptr_t)(me + 0x384) == 0 && sg->hms && nowp - sg->hms < (uint64_t)seen_mem);
        }
        bool seen = sg->j;
        if (!g_aggro_off && (idle_hit || heard || seen || (ent && (ent == me || ent == g_p10_gdst))) && idx_host >= 0 && idx_clone >= 0) {
            bool host_ok = *(volatile uint32_t *)(uintptr_t)(me + 0x384) == 0;
            bool clone_ok = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) == 0;
            Threat *th = coop_threat_get(b, true);
            coop_threat_decay(th);
            // HEARING MEMORY (owner 20261201 on -144: "some enemies still can't decide who to attack"): 62 switches in that play
            // were HOST -> JOINER on "heard" (level 3 for 1.5 s) and 27 back JOINER -> HOST on "seen" 4 s later - the heard
            // joiner fell to level 0 the moment the shot was 1.5 s old. A player heard in the last COOP_AGGRO_HEARD_MS (6000)
            // counts as level 2 (= seen): a heard joiner vs a seen host is a tie, and a tie keeps the current target.
            static int hmem = -1;
            if (hmem < 0) { char e[16] = {0}; hmem = GetEnvironmentVariableA("COOP_AGGRO_HEARD_MS", e, sizeof e) ? atoi(e) : 6000; if (hmem < 0) hmem = 0; }
            bool heard_mem = clone_up && g_jshot_ms && nowp - g_jshot_ms < (uint64_t)hmem && near30(g_p10_gdst);
            bool heard_mem_h = hshot_ms && nowp - hshot_ms < (uint64_t)hmem && near30(me);
            int lvJ = heard ? 3 : (seen || heard_mem) ? 2 : th->clone > 5.0f ? 1 : 0;
            // two-PC play #21 (owner: "some spawned enemies only target the host"): the host counted as SEEN whenever the
            // enemy's current target was the host (ent == me) - its own pick, or the one this manager set - while the
            // joiner needed the real line test: 106 switches back to the host on "seen" vs 5 for the joiner; an enemy left
            // the joiner 1-3 s after his last shot. Both players now need the same sight test.
            int lvH = heard_h ? 3 : (sg->h || heard_mem_h) ? 2 : th->host > 5.0f ? 1 : 0;
            if (!host_ok) lvH = -1;
            if (!clone_ok) lvJ = -1;
            uint64_t now = nowp;
            uint32_t want = th->chosen;
            if (!want) {   // FIRST NOTICED: the higher level; a tie -> the game's own pick (else the joiner)
                // owner (#22): "some enemies still target the host on spawn - maybe a spawn logic aims them at the host".
                // A tie went to the game's own pick, and the game (spawn scripts, its perception) only knows the host's
                // player. A tie now goes to the NEARER player (both up).
                bool tie = lvJ == lvH;
                if (tie && lvJ >= 0) {
                    const volatile float *eb = (const volatile float *)(uintptr_t)(b + 0xA0), *hb = (const volatile float *)(uintptr_t)(me + 0xA0),
                                         *cb = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
                    float dh = (eb[0] - hb[0]) * (eb[0] - hb[0]) + (eb[1] - hb[1]) * (eb[1] - hb[1]) + (eb[2] - hb[2]) * (eb[2] - hb[2]);
                    float dc = (eb[0] - cb[0]) * (eb[0] - cb[0]) + (eb[1] - cb[1]) * (eb[1] - cb[1]) + (eb[2] - cb[2]) * (eb[2] - cb[2]);
                    want = dc <= dh ? g_p10_gdst : me;
                    // the game's own perception already picked the JOINER (its sight pass saw the clone): a tie keeps him
                    // (local runs: "FIRST NOTICES the HOST (none, tie -> the nearer; game pick joiner)" sent such enemies away)
                    if (ent == g_p10_gdst) want = g_p10_gdst;
                } else want = lvJ > lvH ? g_p10_gdst : me;
                th->chosen = want; th->chosen_ms = now;
                logf("coop: aggro: enemy %08x FIRST NOTICES the %s (%s%s; game pick %s)", b, want == me ? "HOST" : "JOINER",
                     (want == me ? lvH : lvJ) == 3 ? "heard" : (want == me ? lvH : lvJ) == 2 ? "seen" : (want == me ? lvH : lvJ) == 1 ? "hurt" : "none",
                     tie ? ", tie -> the nearer" : "", ent == me ? "host" : ent == g_p10_gdst ? "joiner" : "none");
            } else {
                int lvCur = want == me ? lvH : lvJ, lvOth = want == me ? lvJ : lvH;
                uint32_t other = want == me ? g_p10_gdst : me;
                float cur = want == me ? th->host : th->clone, oth = want == me ? th->clone : th->host;
                bool sw = false; const char *why = "";
                if (lvCur < 0 && lvOth >= 0) { sw = true; why = "target downed"; }
                // AGGRO POLISH: an enemy keeps a new target at least COOP_AGGRO_HOLD ms (default 4000, was 1000) unless that
                // target goes down; HEARD (the other player fired within 50 m) still pulls after 1 s - a shot is a real event
                // and the hold would make enemies ignore the joiner's gunfire again.
                else if (lvOth > lvCur) {
                    static int hold = -1;
                    if (hold < 0) { char e[16] = {0}; hold = GetEnvironmentVariableA("COOP_AGGRO_HOLD", e, sizeof e) ? atoi(e) : 4000; if (hold < 0) hold = 0; }
                    uint64_t need = lvOth == 3 ? 1000 : (uint64_t)hold;
                    if (now - th->chosen_ms >= need) { sw = true; why = lvOth == 3 ? "heard" : lvOth == 2 ? "seen" : "hurt"; }
                }
                else if (lvOth == lvCur && lvCur <= 1 && now - th->chosen_ms >= 3000 && oth > cur * 1.5f + 10.0f) { sw = true; why = "more threat"; }
                if (sw) {
                    static uint32_t sl;
                    if (sl++ < 200) logf("coop: aggro: enemy %08x switches %s -> %s (%s; levels host %d joiner %d, threat host %.0f joiner %.0f)", b,
                                         want == me ? "HOST" : "JOINER", other == me ? "HOST" : "JOINER", why, lvH, lvJ, th->host, th->clone);
                    want = other; th->chosen = want; th->chosen_ms = now;
                }
            }
            bool want_ok = want == me ? host_ok : clone_ok;
            if (want_ok && ent != want) {
                coop_set_enemy_target(link, want == me ? idx_host : idx_clone);
                ent = want;
            }
            if (want_ok) coop_aggro_point_slot(b, link, want, want == me ? idx_host : idx_clone, i);
            // the joiner chosen on HEARD or SEEN (this manager's tests): the AI files him as a threat the game's own way, so it
            // knows where he is (a hurt joiner is filed by the game's own damage code already). At most every 0.5 s per enemy.
            static int fte = -1;
            if (fte < 0) { char e[8] = {0}; fte = !(GetEnvironmentVariableA("COOP_AGGRO_FILE", e, sizeof e) && e[0] == '0'); }
            if (fte && want == g_p10_gdst && clone_ok && (heard || seen)) {
                static uint32_t ftb[16]; static uint64_t ftm[16];
                int fs = (int)(i & 15);
                if (ftb[fs] != b) { ftb[fs] = b; ftm[fs] = 0; }
                if (nowp - ftm[fs] >= 500) {
                    ftm[fs] = nowp;
                    g_ft_ecx = link + 0x160; g_ft_ent = g_p10_gdst; g_ft_fn = xbe_va(0x001A7BD0);
                    coop_thunk_file_threat();
                    if (g_ft_n++ < 20 || (g_ft_n % 200) == 0)
                        logf("coop: aggro: enemy %08x files the JOINER as a threat the game's way (%s) -> %d (%u so far)", b, heard ? "heard" : "seen", (int)g_ft_ret, g_ft_n);
                }
            }
        }
        if (t && t->ent != ent) {
            char a1[16], a2[16];
            label(t->ent == 0xFFFFFFFF ? 0 : t->ent, a1, sizeof a1); label(ent, a2, sizeof a2);
            const float *eb = (const float *)(uintptr_t)(b + 0xA0), *hp = (const float *)(uintptr_t)(me + 0xA0);
            float dh = sqrtf((eb[0] - hp[0]) * (eb[0] - hp[0]) + (eb[2] - hp[2]) * (eb[2] - hp[2])), dc = -1.0f;
            if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) {
                const float *cp = (const float *)(uintptr_t)(g_p10_gdst + 0xA0);
                dc = sqrtf((eb[0] - cp[0]) * (eb[0] - cp[0]) + (eb[2] - cp[2]) * (eb[2] - cp[2]));
            }
            static int ln;
            if (ln++ < 120)
                logf("coop: aggro: enemy %08x target %s -> %s (dist host %.1f m, joiner clone %.1f m; host life %u clone life %u)",
                     b, a1, a2, dh, dc, *(volatile uint32_t *)(uintptr_t)(me + 0x384),
                     g_p10_gdst ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x384) : 0);
            t->ent = ent;
        }
    }
    if ((frames % 600) == 0 && (on_host | on_clone | other))
        logf("coop: aggro: %d enemies on the HOST, %d on the JOINER clone, %d on others, %d idle | host hp %.0f, joiner clone hits so far %u",
             on_host, on_clone, other, none, *(volatile float *)(uintptr_t)(me + 0x2F0), g_hit_stats[0]);
}
EnemyRec g_en_host[16]; int g_en_host_n; uint32_t g_en_host_seq;
// ADOPT a host id for a local body: the id encodes the spawn point (cx * 2654435761 + ord * 0x10001 + 1)
// and the ctx sits ON OUR BODIES (+0x31C). A host id that decodes cleanly (a whole division, ord 1..255)
// against exactly one live local body's ctx = the SAME spawn point: the copies' ordinals diverged (the
// joiner's forced catch-up spawns at another moment), not the enemy. Adopt the host's id for that body -
// the host never uses the joiner's own ids, so nothing else breaks. Several candidates -> the nearest to
// the record's feet (a wrong ctx decodes cleanly only 1/65536 of the time, and then it is far away).
uint32_t coop_enid_adopt(uint32_t id, const float *feet)
{
    uint32_t cand[16]; float cd[16]; int nc = 0;
    for (int i = 0; i < g_enid_n && nc < 16; i++) {
        EnId &en = g_enid[i];
        if (!en.live || en.id == id) continue;
        uint64_t d = (uint64_t)id - (uint64_t)en.ctx * 2654435761ull - 1ull;
        if (d % 0x10001ull) continue;
        uint32_t ord = (uint32_t)(d / 0x10001ull);
        if (ord < 1 || ord > 255) continue;
        cand[nc] = en.body; cd[nc] = 0.0f;
        if (feet) {
            const volatile float *fb = (const volatile float *)(uintptr_t)(en.body + 0xA0);
            float dx = fb[0] - feet[0], dy = fb[1] - feet[1], dz = fb[2] - feet[2];
            cd[nc] = dx * dx + dy * dy + dz * dz;
        }
        nc++;
    }
    if (!nc) return 0;
    int best = 0;
    if (nc > 1) {
        if (feet) { for (int i = 1; i < nc; i++) if (cd[i] < cd[best]) best = i; if (cd[best] > 625.0f) return 0; }
        else return 0;   // several candidates and no position to decide: skip
    }
    for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].body == cand[best]) {
        uint32_t ord = (uint32_t)(((uint64_t)id - (uint64_t)g_enid[i].ctx * 2654435761ull - 1ull) / 0x10001ull);
        static int al;
        if (al++ < 60) logf("coop: enemy id: ADOPTED the host's id %08x for body %08x (spawn point %08x, host ord %u, ours was %08x)",
                            id, cand[best], g_enid[i].ctx, ord, g_enid[i].id);
        g_enid[i].id = id;
        return cand[best];
    }
    return 0;
}
// BUILD MISSING HOST ENEMIES ON THE JOINER (two-PC play 20261115 #19, mission 5; owner: "go with option 1"). The host's
// part-4 spawners fired at the very moment the joiner advanced to part 5 - the joiner's part-4 spawners were streamed
// out, so those enemies could never spawn here ("not spawned here yet" for the rest of the level). The host now sends
// each enemy's level part (when it appeared), its spawner and its type index. A host enemy with no body here, from a
// part BEHIND ours (its spawner is gone here) or whose spawner is not in our table for 10 s, is BUILT here with the
// clone's factory call (the same type record, at the host's feet) and takes the host's id - the enemy sync drives it
// like any other puppet, hits go to the host's body, the host's death kills it. A joiner that is BEHIND the host's part
// waits (the teleport and the forced catch-up make the real one). COOP_BUILD_MISSING=0 turns it off;
// COOP_BUILD_WPN=1 builds with the host enemy's own weapon words (default: the common rifle, loaded on every level).
// BRAIN FOR A BUILT ENEMY (two-PC play 20261116 #20, mission 5: 40+ "no free brain" with 4 of 16 bodies in use). The
// free list (*0x2D1988 + 0x22CDC, next at +0x1F00) gets back whatever the detach (FUN_001CC980, 0x1CCA42) finds at a
// dying body's +0x324 - for a puppet that is OUR private link copy (heap, 0x0Dxxxxxx), not the game's brain. The game's
// own spawns take it and the spawn hook swaps in the class (coop_log_pawn_def); coop_pop_brain() refused it. Here: walk
// the list (32 nodes), take the first node that is a game brain, or one of our private links whose class is free (not
// a live body's brain, not behind another live link, not our own bodies', not on the list itself), unlink that node.
bool coop_brain_in_use(uint32_t c)
{
    for (int q = 0; q < g_own_brains_n; q++) if (g_own_brains[q] == c) return true;
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980, arr = 0;
    if (mgr >= 0x80000000 && mgr < 0x84000000) arr = *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC);
    for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16; i++) {
        uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
        if (b < 0x80000000 || b >= 0x84000000 || !(*(volatile float *)(uintptr_t)(b + 0x2F0) > 0.0f)) continue;
        uint32_t l = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (l == c) return true;
        for (int q = 0; q < g_pl_n; q++) if (g_pl[q].body == b && g_pl[q].link == l && g_pl[q].orig == c) return true;
    }
    if (g_aim_link_src == c || g_self_link_src == c) return true;
    return false;
}
uint32_t coop_pop_brain_any(const char **how)
{
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988;
    if (R < 0x80000000 || R >= 0x84000000) return 0;
    uint32_t lo = R + 0x2B00, hi = R + 0x2B00 + 16 * 0x1FE0;
    uint32_t nodes[32]; int nn = 0;
    for (uint32_t o = *(volatile uint32_t *)(uintptr_t)(R + 0x22CDC); o && nn < 32; ) {
        nodes[nn++] = o;
        uint32_t nx = 0;
        if (!coop_safe_copy(&nx, o + 0x1F00, 4)) break;
        o = nx;
    }
    for (int i = 0; i < nn; i++) {
        uint32_t o = nodes[i], use = 0;
        if (o == g_aim_link || o == g_self_link) continue;
        if (o >= lo && o < hi && (o - lo) % 0x1FE0 == 0) { if (!coop_brain_in_use(o)) { use = o; *how = "a game brain"; } }
        else {
            uint32_t c = 0;
            for (int q = 0; q < g_pl_n && !c; q++) if (g_pl[q].link == o) c = g_pl[q].orig;
            for (int q = 0; q < 128 && !c; q++) if (g_pl_all[q].link == o) c = g_pl_all[q].orig;
            bool listed = false;
            for (int k = 0; k < nn; k++) if (nodes[k] == c) listed = true;
            if (c >= lo && c < hi && (c - lo) % 0x1FE0 == 0 && !listed && !coop_brain_in_use(c)) { use = c; *how = "the class behind our private link"; }
        }
        if (!use) continue;
        uint32_t nx = *(volatile uint32_t *)(uintptr_t)(o + 0x1F00);
        if (i == 0) *(volatile uint32_t *)(uintptr_t)(R + 0x22CDC) = nx;
        else *(volatile uint32_t *)(uintptr_t)(nodes[i - 1] + 0x1F00) = nx;
        static int bl;
        if (bl++ < 40) logf("coop: build missing: brain %08x = %s (free-list node %d of %d: %08x)", use, *how, i, nn, o);
        return use;
    }
    static uint64_t lt; uint64_t now = GetTickCount64();
    if (now - lt > 5000) {
        lt = now;
        char buf[200]; int bo = 0; buf[0] = 0;
        for (int i = 0; i < nn && i < 12 && bo < 180; i++) bo += snprintf(buf + bo, sizeof buf - bo, " %08x", nodes[i]);
        logf("coop: build missing: no usable brain on the free list (%d nodes:%s)", nn, buf);
    }
    return 0;
}
// BUILT BODIES LEAVE THE CULLING TREE (two-PC play 20261117 -23, joiner AV 0x1C6196 at 671.6 s - the 4th time: #21, #23,
// #28, this one). The crashing call is NOT a level script: the world update (0x1EE8E7) walks the SPATIAL CULLING TREE
// (world + 0x4960, FUN_000D1500; FUN_000D0510 = the view test) and calls FUN_001B7440(node, visibility) for every
// node; node + 0x34 = the object, its vtable +0x14 (FUN_001C6150 for a pawn) = "visible yes / no", which walks the
// TYPE's part data. Natural bodies of a part leave the tree before its slot is reloaded; the bodies WE built (build-
// missing, a part-P type) stay - once part P + 2 streams into P's slot, the next visibility pass on them (alive or a
// corpse) reads garbage. Here: when our world reaches part P + 2, each built body still carrying our name gets its
// visibility call with "no" once (the data is still intact in that frame - the load only starts) and its culling
// node's object pointer cleared (FUN_001B7440 skips a node whose +0x34 is 0 - the game's own test). The node is found
// in the body: the offset k where [body + k + 0x34] == body (logged). COOP_BUILT_HIDE_TEST=1 (tests): at part P + 1.

BuiltBody g_bb[32]; int g_bb_n; uint32_t g_bb_seq = 0xFFFFFFFF;
void coop_bb_note(uint32_t body, uint32_t id, int tpart)
{
    if (g_bb_seq != g_load_seq) { g_bb_seq = g_load_seq; g_bb_n = 0; }
    if (g_bb_n < 32) { g_bb[g_bb_n].body = body; g_bb[g_bb_n].id = id; g_bb[g_bb_n].tpart = (int8_t)tpart; g_bb[g_bb_n].done = 0; g_bb_n++; }
}
volatile uint32_t g_vis_body, g_vis_flag, g_vis_esp;
__declspec(naked) void coop_thunk_vis()
{
    __asm {
        pushad
        mov dword ptr [g_vis_esp], esp
        mov ecx, dword ptr [g_vis_body]
        mov edx, dword ptr [ecx]
        push dword ptr [g_vis_flag]
        call dword ptr [edx + 0x14]
        mov esp, dword ptr [g_vis_esp]
        popad
        ret
    }
}
void coop_bb_step(void)
{
    if (g_cfg.coop_role != 2 || g_bb_seq != g_load_seq || !g_bb_n) return;
    static int test = -1;
    if (test < 0) { char e[8] = {0}; test = GetEnvironmentVariableA("COOP_BUILT_HIDE_TEST", e, sizeof e) && e[0] == '1'; }
    int32_t wp = coop_world_part();
    if (wp < 0) return;
    for (int i = 0; i < g_bb_n; i++) {
        BuiltBody &bb = g_bb[i];
        if (bb.done || bb.tpart < 0 || wp < bb.tpart + (test ? 1 : 2)) continue;
        bb.done = 1;
        uint32_t b = bb.body, vt = 0, n8 = 0, nc = 0;
        if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8 || !coop_safe_copy(&n8, b + 8, 4) || !coop_safe_copy(&nc, b + 0xC, 4) ||
            n8 != 0x504F4F43 || nc != 0x4D495353) {
            logf("coop: built body %08x (part %d) is no longer ours (a new spawn took the slot) - left alone", b, bb.tpart);
            continue;
        }
        int k = -1;
        for (int o = 0; o <= 0x3C0; o += 4) { uint32_t v = 0; if (coop_safe_copy(&v, b + o + 0x34, 4) && v == b) { k = o; break; } }
        uint32_t life = 0; float hp = 0; coop_safe_copy(&life, b + 0x384, 4); coop_safe_copy(&hp, b + 0x2F0, 4);
        g_vis_body = b; g_vis_flag = 0;
        coop_thunk_vis();
        if (k >= 0) *(volatile uint32_t *)(uintptr_t)(b + k + 0x34) = 0;
        for (int q = 0; q < g_enid_n; q++) if (g_enid[q].live && g_enid[q].body == b) { g_enid[q].live = 0; }
        logf("coop: built body %08x (type of part %d, %s, hp %.0f) - our world is at part %d: hidden, culling node at +%x %s",
             b, bb.tpart, life ? "dead" : "alive", hp, wp, k, k >= 0 ? "detached" : "NOT FOUND (only hidden)");
    }
}
uint64_t g_miss_ms; uint32_t g_miss_built;
// COOP_BUILD_TEST=1 (test only): the joiner's own spawners never spawn (the spawn gate refuses them) and every host
// enemy without a body here is built after 3 s - exercises the build, the pairing, the puppet drive and the kills.
int g_build_test = -1;
bool coop_build_test(void) { if (g_build_test < 0) { char e[8] = {0}; g_build_test = GetEnvironmentVariableA("COOP_BUILD_TEST", e, sizeof e) && e[0] == '1'; } return g_build_test == 1; }
uint32_t coop_build_missing(const EnemyRec &r)
{
    static int on = -1, wpn = -1;
    if (on < 0) {
        char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_BUILD_MISSING", e, sizeof e) && e[0] == '0');
        char w[8] = {0}; wpn = !(GetEnvironmentVariableA("COOP_BUILD_WPN", w, sizeof w) && w[0] == '0');   // #23: default ON (the rifle showed as an invisible gun on shotgunners)
        logf("coop: build missing: %s (weapon: %s)", on ? "ON" : "OFF", wpn ? "the host's" : "the common rifle");
    }
    if (!on || g_cfg.coop_role != 2 || !r.id || !(r.hp > 0.0f) || !g_p10_done) return 0;
    {   // BACKSTOP (two-PC play 20261214): an id on the host's dead list is never built - the build would die in the same
        // frame (step 1b of the enemy tick) and come back 2 s later. Its cause (two host bodies with one id) is fixed by the
        // table sizes (coop.cpp); this line says if it ever happens again.
        bool dead = false;
        for (int k = 0; k < 64; k++) if (g_dead_ids[k] == r.id) dead = true;
        if (dead) { static uint32_t dl; if ((dl++ % 50) == 0) logf("coop: build missing: host enemy %08x (id %08x) is alive in the host's list but its id is on the host's dead list - not built (%u so far)", r.body, r.id, dl); return 0; }
    }
    if (g_bb_seq == g_load_seq) for (int i = 0; i < g_bb_n; i++) if (g_bb[i].done && g_bb[i].id == r.id) return 0;   // hidden: its part is gone here
    struct Miss { uint32_t id; uint64_t first, tried; };
    static Miss ms[32]; static uint32_t mw, seen_seq = 0xFFFFFFFF;
    if (seen_seq != g_load_seq) { seen_seq = g_load_seq; memset(ms, 0, sizeof ms); }
    uint64_t now = GetTickCount64();
    int k = -1;
    for (int i = 0; i < 32; i++) if (ms[i].id == r.id) { k = i; break; }
    if (k < 0) {
        k = -1;
        for (int i = 0; i < 32 && k < 0; i++) if (!ms[i].id || (now - ms[i].first > 60000 && now - ms[i].tried > 60000)) k = i;
        if (k < 0) k = (int)(mw++ % 32);
        ms[k].id = r.id; ms[k].first = now; ms[k].tried = 0;
    }
    Miss &m = ms[k];
    if (now - m.first < 3000 || (m.tried && now - m.tried < 2000) || now - g_miss_ms < 500) return 0;
    if (g_part_ms && now - g_part_ms < 2000) return 0;
    int32_t ours = coop_world_part();
    bool sp_here = false;
    for (int i = 0; i < g_sp_n; i++) if (r.sp && g_sp_obj[i] == r.sp) sp_here = true;
    const char *why = nullptr;
    if (r.part != 0xFF && ours >= 0 && ours > (int32_t)r.part + 1) {   // -23 crash RE: a part two behind ours = its type data is being reloaded
        static uint32_t fl; if ((fl++ % 50) == 0) logf("coop: build missing: host enemy id %08x is from part %u, ours is %d - too far behind to build safely", r.id, r.part, ours);
        return 0;
    }
    if (r.part != 0xFF && ours >= 0 && ours > (int32_t)r.part) {
        // bm9 (owner two-PC play 20261122: the joiner crashed at 0x93d8c in the model code, mission 4 part 6): at part 5
        // it built a host enemy of part 4, then at part 6 four more - part 4's data was being overwritten, they stayed
        // in the game (hidden), and 0.7 s later a spawn crashed in the model setup. Earlier crashes #21 / #23 came from
        // such bodies too. An enemy of a part we have already left is not built at all: it fights the partner back
        // there, where we are not.
        static uint32_t bl; if ((bl++ % 50) == 0) logf("coop: build missing: host enemy id %08x is from part %u, behind ours (%d) - not built (its part's data is going away here)", r.id, r.part, ours);
        return 0;
    }
    else if (!sp_here && now - m.first >= 10000 && (r.part == 0xFF || ours >= (int32_t)r.part)) why = "its spawner is not in our table";
    else if (coop_build_test()) why = "COOP_BUILD_TEST";
    if (!why) return 0;
    m.tried = now;
    if (coop_pool_full()) { static uint32_t pl; if ((pl++ % 20) == 0) logf("coop: build missing: host enemy id %08x - the entity pool is full, waiting", r.id); return 0; }
    uint32_t lm = *(volatile uint32_t *)(uintptr_t)0x002D1980;
    if (lm < 0x80000000 || lm >= 0x84000000 || r.tidx >= 0x2C) { static uint32_t tl; if (tl++ < 20) logf("coop: build missing: host enemy id %08x - no type index (%u)", r.id, r.tidx); return 0; }
    uint32_t type = lm + 0x7A20 + r.tidx * 0x40, w0 = 0, w2 = 0;
    coop_safe_copy(&w0, type, 4); coop_safe_copy(&w2, type + 8, 4);
    {   // the same readiness test as the clone's own spawn (a type record can still hold a previous level's resource)
        uint32_t res = w0, blk = 0, len = 0, probe = 0;
        bool ok = res >= 0x80000000 && res < 0x84000000 && (uint8_t)w2 == r.tslot &&
                  coop_safe_copy(&blk, res + 0x38, 4) && coop_safe_copy(&len, res + 0x3C, 4) &&
                  len < 0x10000 && (len == 0 || (blk >= 0x80000000 && blk < 0x84000000 && coop_safe_copy(&probe, blk, 4) &&
                                                  coop_safe_copy(&probe, blk + len - 1 - ((len - 1) & 3), 4)));
        if (!ok) { static uint32_t nl; if (nl++ < 20) logf("coop: build missing: host enemy id %08x - type %02x not usable here (resource %08x, slot %u vs host %u)", r.id, r.tidx, res, w2, r.tslot); return 0; }
    }
    int before = g_own_brains_n;
    // the def words: TEAM (15) always from the host body; with the host's spawn def: the name hash (8, 9), +0xCAC (17),
    // the look record (18; team 1's enemy head - only when its bytes here match the host's: level data at the same
    // address), the weapon (10, 11; COOP_BUILD_WPN=1). Group (12, 13) and patrol (20, 21) stay none: we drive it.
    g_build_ovr_mask = 1u << 15; g_build_ovr[15] = r.team;
    const char *look = "default";
    if (r.havedef) {
        // NOT the name hash (8, 9): two-PC play #21 crashed the joiner at 0x1C6196 - a part-6 trigger action (FUN_001B7440,
        // target cached at +0x34 by NAME when the part loaded) found our built part-4 enemy by the host soldier's name and
        // ran vtable +0x14 -> FUN_001C6150 on its type record, whose part-4 data the part-6 load had overwritten. Our
        // "MISS" name is one no script knows (like the clone's).
        // NOT word 17 (+0xCAC) either: #23 crashed the same way with the "MISS" name - the same host enemy (481dcb92,
        // spawner 81abfc60) both times, its corpse found by a part-6 trigger action. Word 17 was the last per-soldier
        // field we copied; a built enemy now carries nothing a level script can match.
        if (wpn && r.dw[10 - 8]) { g_build_ovr[10] = r.dw[2]; g_build_ovr[11] = r.dw[3]; g_build_ovr_mask |= 3u << 10; }
        uint32_t ap = r.dw[18 - 8], here[4] = {0};
        if (ap >= 0x80000000 && ap < 0x84000000 && coop_safe_copy(here, ap, 16) && !memcmp(here, r.afp, 16)) { g_build_ovr[18] = ap; g_build_ovr_mask |= 1u << 18; look = "the host's"; }
        else if (ap) look = "default (the host's look record does not match here)";
    }
    const char *bhow = "";
    g_build_brain = coop_pop_brain_any(&bhow);
    if (!g_build_brain) { g_build_ovr_mask = 0; return 0; }
    uint32_t b = coop_build_one(type, r.tidx, r.feet, r.byaw, 0x4D495353);   // "MISS"
    uint32_t g_build_ovr_mask_was = g_build_ovr_mask;
    g_build_ovr_mask = 0;
    g_own_brains_n = before;   // an enemy's brain, not one of our own bodies' (the think-step guard keeps those)
    g_miss_ms = now;
    if (!b) { logf("coop: build missing: host enemy id %08x - the build failed", r.id); return 0; }
    // the request's team word did not reach the body (bm3: team 1 asked, team 0 built - friendly, so is_enemy() left it
    // undriven and the host's kills never reached it): the host body's team goes on directly.
    if (*(volatile uint32_t *)(uintptr_t)(b + 0x39C) != r.team) *(volatile uint32_t *)(uintptr_t)(b + 0x39C) = r.team;
    int slot = -1;
    for (int i = 0; i < g_enid_n; i++) if (!g_enid[i].live) { slot = i; break; }
    if (slot < 0 && g_enid_n < 48) slot = g_enid_n++;
    if (slot < 0) { logf("coop: build missing: built %08x but the id table is full", b); return 0; }
    EnId &en = g_enid[slot];
    en.body = b; en.ctx = 0; en.id = r.id; en.live = 1; en.killing = 0; en.ms = now; en.part = (uint8_t)ours; en.built = 1;
    g_miss_built++;
    coop_bb_note(b, r.id, ours - 1);   // the type data lives until our world passes the part we built in
    logf("coop: build missing: host enemy %08x (id %08x, part %u, spawner %08x, type %02x, team %u, def %s, look %s, weapon %08x %08x) has no body here - %s - BUILT %08x team %u at %.1f %.1f %.1f (our part %d, %u built)",
         r.body, r.id, r.part, r.sp, r.tidx, r.team, r.havedef ? "the host's" : "none", look, (g_build_ovr_mask_was & (1u << 10)) ? r.dw[2] : 0x97C60000u, (g_build_ovr_mask_was & (1u << 10)) ? r.dw[3] : 0x54461272u,
         why, b, *(volatile uint32_t *)(uintptr_t)(b + 0x39C), r.feet[0], r.feet[1], r.feet[2], ours, g_miss_built);
    return b;
}
void coop_enemy_recv(const EnemyRec *e, int n)
{
    coop_bb_step();
    // en122: a body the host killed LEAVES the host's pawn slots (it never reports hp 0)
    // -> an id present in the previous update and missing now = dead (kept as hp 0)
    // ENEMY IDENTITY: each host record -> OUR body with the same id (the address the host sent is
    // only remembered for translating its other packets). No local enemy with that id yet = it has
    // not spawned here (our player has not reached that trigger): the record is skipped for now.
    EnemyRec tr[16]; int tn = 0;
    for (int i = 0; i < n && tn < 16; i++) {
        uint32_t local = coop_enid_local(e[i].id);
        if (e[i].id) {
            int ik = -1;
            for (int k = 0; k < 48; k++) if (g_idhost[k].id == e[i].id) ik = k;
            if (ik < 0) ik = (int)(g_idhost_w++ % 48);
            g_idhost[ik].id = e[i].id; g_idhost[ik].host = e[i].body;
        }
        int hk = -1;
        for (int k = 0; k < g_hmap_n; k++) if (g_hmap[k].host == e[i].body) hk = k;
        if (hk < 0) { hk = g_hmap_n < 48 ? g_hmap_n++ : (int)(g_hmap_w++ % 48); g_hmap[hk].host = e[i].body; }
        g_hmap[hk].local = local; g_hmap[hk].id = e[i].id; g_hmap[hk].seq = g_en_host_seq + 1;   // seq: this packet (counted at the end)
        if (!local) {
            // play 20261115 #14 (the later-part desync): the copies' spawn ordinals at a shared spawn point
            // diverge (the forced catch-up spawns at another moment) and the host's id then never matches
            // any local body - "not spawned here yet" for the rest of the level (the play: the host's
            // 801e5f20 / id 0fd88e22 for 90 s). A host id that decodes against a live local body's ctx =
            // the same spawn point -> adopt it (see coop_enid_adopt).
            local = coop_enid_adopt(e[i].id, e[i].feet);
        }
        bool ally = false;
        {   // ally sync: a host squadmate (our player's team) is never built here - it waits for our own spawn of it
            uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0, mt = 0xFFFFFFFF;
            if (R >= 0x80000000 && R < 0x84000000 && coop_safe_copy(&me, R + 0x22980, 4) && me >= 0x80000000 && me < 0x84000000 &&
                coop_safe_copy(&mt, me + 0x39C, 4) && mt == e[i].team) ally = true;
        }
        if (!local && !ally) {
            local = coop_build_missing(e[i]);
            if (local) g_hmap[hk].local = local;
        }
        if (!local) {
            static uint32_t ml;
            if ((ml++ % 600) == 0) logf("coop: enemy sync: host %s %08x (id %08x) is not spawned here yet - skipped", ally ? "SQUADMATE" : "enemy", e[i].body, e[i].id);
            continue;
        }
        tr[tn] = e[i]; tr[tn].body = local; tn++;
    }
    e = tr; n = tn;
    EnemyRec next[16]; int nn = 0;
    for (int i = 0; i < n && nn < 16; i++) next[nn++] = e[i];
    for (int i = 0; i < g_en_host_n && nn < 16; i++) {
        bool still = false;
        for (int k = 0; k < n; k++) if (e[k].body == g_en_host[i].body) still = true;
        if (still) continue;
        EnemyRec gone = g_en_host[i];
        if (gone.hp > 0.0f) logf("coop: enemy sync: %08x left the host's enemy list -> dead", gone.body);
        gone.hp = 0.0f;
        static uint64_t gone_ms[16]; (void)gone_ms;
        next[nn++] = gone;   // carried while it stays missing (cheap; at most 16)
    }
    memcpy(g_en_host, next, nn * sizeof(EnemyRec));
    g_en_host_n = nn;
    g_en_host_seq++;
}
// COOP_ANIMDUMP=1 (diagnostics, both roles): once a second from 65 s to 110 s, append a
// record per enemy to port\animdump_<role>.bin: {u32 magic 'ADMP', u32 t_ms, u32 body,
// u32 link, u32 A, u32 blk, link[0x1FE0], A[0x100], blk[0x9D0]} -> offline diff of what the
// anim player holds on the host vs the joiner's puppet.
void coop_anim_dump(uint32_t pobj)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_ANIMDUMP", e, sizeof e) && e[0] == '1'; }
    if (!on || !g_coop_t0) return;
    uint64_t t = GetTickCount64() - g_coop_t0;
    static uint64_t next = 65000;
    if (t < next || t > 110000) return;
    next = t - (t % 1000) + 1000;
    static FILE *f;
    if (!f) f = fopen(g_cfg.coop_role == 1 ? "animdump_host.bin" : "animdump_joiner.bin", "wb");
    if (!f) return;
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t b = s[i];
        if (!is_enemy(b, pobj)) continue;
        uint32_t link = *(volatile uint32_t *)(uintptr_t)(b + 0x324), A = *(volatile uint32_t *)(uintptr_t)(b + 0x328);
        uint32_t blk = (A >= 0x80000000 && A < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(A + 0x54) : 0;
        if (link < 0x10000 || A < 0x80000000 || blk < 0x80000000 || blk >= 0x84000000) continue;
        uint32_t hdr[6] = {0x504D4441, (uint32_t)t, b, link, A, blk};
        fwrite(hdr, 4, 6, f);
        fwrite((const void *)(uintptr_t)link, 1, 0x1FE0, f);   // the whole AI object
        fwrite((const void *)(uintptr_t)A, 1, 0x100, f);
        fwrite((const void *)(uintptr_t)blk, 1, 0x9D0, f);
    }
    fflush(f);
}
// ENEMY AI-STATE MIRROR (day 9; owner: "joiner enemy animation node and behaviour tree
// doesn't sync completely"). ad211: during a Naszran firefight the host's AI changed 351
// VALUE fields of each enemy's AI object (link, 0x1FE0 B) that the joiner's puppet never
// got (its private link is a frozen spawn-time copy): +0x40 crouch (-> body+0x3A1), the
// +0x48..+0x58 action/aim fields, combat timers/states (+0x850, +0xC94..+0xCA0, ...).
// The puppet body reads ONLY the private link (the joiner's own AI runs on the original
// class object), so: host sends every changed non-pointer dword of each enemy's link
// (u16 dword index + u32 value), a full refresh every 2 s; the joiner writes them into
// the puppet's private link, skipping pointer-like values on either side and the fields
// the puppet drive owns. "CLAI" (0x49414C43): {magic, seq, n_enemies} then per enemy
// {u32 body, u16 count, u16 pad, count x {u16 idx, u16 pad, u32 value}}.
bool ai_ptrlike(uint32_t v) { return (v >= 0x80000000 && v < 0x84000000) || (v >= 0x00100000 && v < 0x10000000); }
bool ai_owned(uint32_t off)   // fields the puppet drive (or the clone/private-link setup) owns
{
    return off == 0x10 || off == 0x14 || off == 0x18 || off == 0x1C || off == 0x20 || off == 0x4C ||   // facing, look, speed, +0x4D may-hurt
           (off >= 0x60 && off <= 0x78) || off == 0x84 || off == 0x8C || off == 0xD8;      // move dir, speed, body, voice
}
// play213 (owner run): the BROAD mirror crashed the joiner at 176 s - AV 0x1904ad reading
// [[[arg+4]+0x14]+0x20]+0x324 = the TEAM record's player body (null for the enemy team):
// mirrored brain state (indices / behaviour states meaningful only on the host) sends the
// puppet's per-tick AI into paths it never takes locally. Default is now a WHITELIST of
// body-facing fields; COOP_AI_MIRROR=all = the broad mirror (test only), =0 = off.
int g_ai_mode = -1;   // 0 off, 1 whitelist, 2 all
bool ai_whitelisted(uint32_t off)
{
    return off == 0x40 || off == 0x48 || off == 0x50 || off == 0x54 || off == 0x58 || off == 0x80 ||
           off == 0x114 || off == 0x120 || off == 0x140;
}
void coop_ai_mode_init(void)
{
    if (g_ai_mode >= 0) return;
    char e[8] = {0};
    if (!GetEnvironmentVariableA("COOP_AI_MIRROR", e, sizeof e)) g_ai_mode = 1;
    else g_ai_mode = e[0] == '0' ? 0 : (e[0] == 'a' ? 2 : 1);
    logf("coop: ai mirror mode %s", g_ai_mode == 0 ? "OFF" : g_ai_mode == 1 ? "whitelist" : "ALL (test)");
}
void coop_ai_send(uint32_t pobj, uint32_t seq)
{
    coop_ai_mode_init();
    if (!g_ai_mode) return;
    struct Shadow { uint32_t body; uint32_t v[0x7F8]; uint64_t full_ms; };
    static Shadow *sh; static int nsh;
    if (!sh) sh = (Shadow *)calloc(16, sizeof(Shadow));
    static uint8_t buf[60000];
    uint32_t *hdr = (uint32_t *)buf; hdr[0] = 0x49414C43; hdr[1] = seq; hdr[2] = 0;
    size_t o = 12;
    uint64_t now = GetTickCount64();
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    static uint32_t stat_fields, stat_pk;
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t b = s[i];
        if (!is_synced_npc(b, pobj)) continue;
        uint32_t link = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (link < 0x80000000 || link >= 0x84000000) continue;
        Shadow *w = nullptr;
        for (int k = 0; k < nsh; k++) if (sh[k].body == b) w = &sh[k];
        // full refreshes are staggered per enemy (a full record is ~12 KB; 7 at once overflow a datagram)
        if (!w) { if (nsh >= 16) continue; w = &sh[nsh]; memset(w, 0, sizeof *w); w->body = b; w->full_ms = now - 2000 + 300 * nsh; nsh++; }
        if (o + 8 + 0x7F8 * 8 > sizeof buf) break;
        bool full = now - w->full_ms >= 2000;
        if (full) w->full_ms = now;
        uint32_t *eh = (uint32_t *)(buf + o); eh[0] = b; size_t cnt_at = o + 4; o += 8;
        uint32_t cnt = 0;
        const volatile uint32_t *L = (const volatile uint32_t *)(uintptr_t)link;
        for (uint32_t k = 0; k < 0x7F8; k++) {
            uint32_t v = L[k];
            if (ai_ptrlike(v) || ai_owned(k * 4)) continue;
            if (g_ai_mode == 1 && !ai_whitelisted(k * 4)) continue;
            if (!full && v == w->v[k]) continue;
            w->v[k] = v;
            uint32_t *e = (uint32_t *)(buf + o); e[0] = k; e[1] = v; o += 8; cnt++;
        }
        *(uint32_t *)(buf + cnt_at) = cnt;
        hdr[2]++;
        stat_fields += cnt;
    }
    if (hdr[2]) { sendto(g_coop_sock, (const char *)buf, (int)o, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target); stat_pk++; }
    static uint64_t lastlog;
    if (now - lastlog >= 10000) { lastlog = now; logf("coop: ai mirror HOST: %u packets, %u fields sent (last packet %u B)", stat_pk, stat_fields, (unsigned)o); }
}
// joiner: latest field updates per body, applied in coop_enemy_tick to the puppet links

AiUpd *g_ai_in; int g_ai_in_n;
void coop_ai_recv(const uint8_t *p, int len)
{
    if (!g_ai_in) g_ai_in = (AiUpd *)calloc(16, sizeof(AiUpd));
    uint32_t ne = *(const uint32_t *)(p + 8);
    int o = 12;
    for (uint32_t i = 0; i < ne && o + 8 <= len; i++) {
        uint32_t b = *(const uint32_t *)(p + o), cnt = *(const uint32_t *)(p + o + 4); o += 8;
        if (cnt > 0x7F8 || o + (int)cnt * 8 > len) return;
        b = coop_host_to_local(b);                     // enemy identity: the host's body -> ours
        if (!b) { o += cnt * 8; continue; }            // not spawned here: nothing to mirror
        AiUpd *u = nullptr;
        for (int k = 0; k < g_ai_in_n; k++) if (g_ai_in[k].body == b) u = &g_ai_in[k];
        if (!u) { if (g_ai_in_n >= 16) { o += cnt * 8; continue; } u = &g_ai_in[g_ai_in_n++]; u->body = b; u->n = 0; }
        for (uint32_t k = 0; k < cnt && u->n < 0x7F8; k++) {
            uint32_t idx = *(const uint32_t *)(p + o), val = *(const uint32_t *)(p + o + 4); o += 8;
            u->idx[u->n] = idx; u->val[u->n] = val; u->n++;
        }
    }
}
void coop_ai_apply(uint32_t body, uint32_t link)
{
    if (!g_ai_in || link < 0x10000) return;
    for (int k = 0; k < g_ai_in_n; k++) {
        AiUpd &u = g_ai_in[k];
        if (u.body != body || !u.n) continue;
        volatile uint32_t *L = (volatile uint32_t *)(uintptr_t)link;
        static uint32_t applied, skipped;
        for (uint32_t j = 0; j < u.n; j++) {
            uint32_t i = u.idx[j];
            if (i >= 0x7F8 || ai_owned(i * 4)) continue;
            coop_ai_mode_init();
            if (g_ai_mode == 0 || (g_ai_mode == 1 && !ai_whitelisted(i * 4))) continue;   // the joiner enforces its own mode too
            if (ai_ptrlike(L[i])) { skipped++; continue; }   // a pointer here on the joiner: never overwrite
            L[i] = u.val[j]; applied++;
        }
        u.n = 0;
        static uint64_t lastlog;
        uint64_t now = GetTickCount64();
        if (now - lastlog >= 10000) { lastlog = now; logf("coop: ai mirror JOINER: %u fields applied, %u skipped (pointer here)", applied, skipped); }
    }
}
// keep the identity table current: every live pawn in the manager's 16 slots has an id
void coop_enid_update(uint32_t pobj)
{
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    for (int i = 0; i < g_enid_n; i++) {
        EnId &e = g_enid[i];
        if (!e.live) continue;
        bool ok = false;
        for (uint32_t k = 0; k < ns; k++) if (s[k] == e.body) ok = true;
        if (ok) {
            uint32_t vt = 0, cx = 0; float hp = 0;
            ok = coop_safe_copy(&vt, e.body, 4) && vt == 0x0028C1E8 && coop_safe_copy(&cx, e.body + 0x31C, 4) && cx == e.ctx &&
                 coop_safe_copy(&hp, e.body + 0x2F0, 4) && hp > 0.0f;
            if (ok && e.killing && hp > 1.0f) ok = false;     // tg4: the game already put a NEW enemy into this body slot
        }
        if (!ok) {
            e.live = 0;
            coop_aggro_forget(e.body, "ended (dead or gone)");   // AGGRO STATE PER ENEMY LIFE
            if (g_cfg.coop_role == 1) {
                g_dead_ids[g_dead_w++ & 63] = e.id;     // the host's word: this enemy is gone
                for (int q = 0; q < 32; q++) if (g_lasthit[q].body == e.body) {
                    KillDir &kd = g_killdir[g_killdir_w++ & 15];
                    kd.id = e.id; memcpy(kd.dir, g_lasthit[q].dir, 12); memcpy(kd.pt, g_lasthit[q].pt, 12);
                    kd.cause = g_lasthit[q].cause; memcpy(kd.bv, g_lasthit[q].bv, sizeof kd.bv); memcpy(kd.braw, g_lasthit[q].braw, sizeof kd.braw);
                    g_lasthit[q].body = 0;
                    break;
                }
            }
            else coop_pup_release(e.body, "its enemy ended");
        }
    }
    for (uint32_t k = 0; k < ns; k++) {
        uint32_t b = s[k], vt = 0, cx = 0; float hp = 0;
        if (b == g_p10_gdst || b == pobj) continue;
        if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8 || !coop_safe_copy(&hp, b + 0x2F0, 4) || !(hp > 0.0f)) continue;
        if (coop_enid_of(b)) continue;
        coop_safe_copy(&cx, b + 0x31C, 4);
        uint32_t ord = 0; const char *how = "spawn order";
        for (int i = 0; i < g_spawn_pend_n; i++)
            if (g_spawn_pend[i].ctx == cx) {
                ord = g_spawn_pend[i].ord;
                memmove(g_spawn_pend + i, g_spawn_pend + i + 1, (g_spawn_pend_n - i - 1) * sizeof g_spawn_pend[0]); g_spawn_pend_n--;
                break;
            }
        if (!ord) {   // no spawn seen for it (alive before the hook, or an unknown ctx): the spawn count so far, at least 1
            how = "fallback";
            for (int i = 0; i < g_spawn_ctx_n; i++) if (g_spawn_ctx[i].ctx == cx && g_spawn_ctx[i].part == coop_ctx_part(cx)) ord = g_spawn_ctx[i].count;
            if (!ord) ord = 1;
        }
        int slot = -1;
        for (int i = 0; i < g_enid_n; i++) if (!g_enid[i].live) { slot = i; break; }
        if (slot < 0 && g_enid_n < 48) slot = g_enid_n++;
        if (slot < 0) continue;
        EnId &e = g_enid[slot];
        e.body = b; e.ctx = cx; e.id = cx * 2654435761u + ord * 0x10001u + 1u; e.live = 1; e.killing = 0; e.ms = GetTickCount64();
        e.part = (uint8_t)coop_world_part(); e.built = 0;
        coop_aggro_forget(b, "starts a new life on this body");   // AGGRO STATE PER ENEMY LIFE: nothing from a dead one
        for (int q = 0; q < g_enid_n; q++) {   // build-missing: our own spawner made the real one after all -> park the built stand-in
            EnId &o = g_enid[q];
            if (q == slot || !o.live || !o.built || o.id != e.id) continue;
            volatile float *f = (volatile float *)(uintptr_t)(o.body + 0xA0);
            f[1] -= 200.0f;
            o.id = 0xB1D00000u | (uint32_t)q;   // an id the host never sends
            logf("coop: build missing: our spawner made id %08x after all (body %08x) - the built stand-in %08x is parked", e.id, b, o.body);
        }
        static int il;
        if (il++ < 80) logf("coop: enemy id: body %08x = spawn point %08x #%u -> id %08x (%s)", b, cx, ord, e.id, how);
        {   // ID CHECK (two-PC play 20261214, see TABLE SIZES in coop.cpp): a fallback name or an id another live body
            // carries is what made copies share their original's id - logged past the 80-line cap above
            uint32_t other = 0;
            for (int q = 0; q < g_enid_n && !other; q++) if (q != slot && g_enid[q].live && !g_enid[q].built && g_enid[q].id == e.id) other = g_enid[q].body;
            static uint32_t dl;
            if ((other || how[0] == 'f') && dl++ < 200)
                logf("coop: enemy id: %s - body %08x = spawn point %08x #%u -> id %08x (%s %08x; %d spawn points known)", other ? "DUPLICATE" : "fallback",
                     b, cx, ord, e.id, other ? "also on live body" : "no other body", other, g_spawn_ctx_n);
        }
    }
}
void coop_enemy_send(uint32_t pobj, uint32_t seq)
{
    coop_anim_dump(pobj);
    static uint32_t fr;
    if ((fr++ % 3) != 0) return;   // 20 Hz
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    struct { uint32_t magic, seq, n; EnemyRec e[16]; uint32_t dead[64]; } pk;
    pk.magic = 0x4E454C43; pk.seq = seq; pk.n = 0;
    for (uint32_t i = 0; i < ns; i++) {
        if (!is_synced_npc(s[i], pobj)) continue;   // the enemies and the squad (ally sync)
        EnemyRec &r = pk.e[pk.n++];
        r.body = s[i];
        r.hp = *(volatile float *)(uintptr_t)(s[i] + 0x2F0);
        for (int k = 0; k < 3; k++) r.feet[k] = *(volatile float *)(uintptr_t)(s[i] + 0xA0 + 4 * k);
        // phase 2: the enemy's OWN body state (links can be shared per character class)
        const volatile float *F = (const volatile float *)(uintptr_t)(s[i] + 0x90);    // body pose fwd row
        const volatile float *L = (const volatile float *)(uintptr_t)(s[i] + 0xF0);    // look fwd (pitched)
        r.byaw = 57.2957795f * atan2f(F[0], F[2]);
        r.lyaw = 57.2957795f * atan2f(L[0], L[2]);
        float ly = L[1] < -1.0f ? -1.0f : (L[1] > 1.0f ? 1.0f : L[1]);
        r.lpitch = -57.2957795f * asinf(ly);        // link pitch: + = down (look104 sign)
        {   // play 20261113_182730 ("enemies' pitch and yaw when aiming don't sync"): an AI soldier's look
            // vector +0xF0 carries no pitch (always ~0 in the logs). The AI's own aim angles are its brain's
            // +0x18 (yaw) / +0x1C (pitch) - the same fields the puppet's private link is driven through.
            uint32_t br = *(volatile uint32_t *)(uintptr_t)(s[i] + 0x324), self = 0;
            float ay = 0, ap = 0;
            if (br >= 0x80000000 && br < 0x84000000 && coop_safe_copy(&self, br + 0x8C, 4) && self == s[i] &&
                coop_safe_copy(&ay, br + 0x18, 4) && coop_safe_copy(&ap, br + 0x1C, 4) &&
                ay > -720.0f && ay < 720.0f && ap > -90.0f && ap < 90.0f) { r.lyaw = ay; r.lpitch = ap; }
            // the anim input "aim_bearing" (FUN_0017c180) = brain +0x10 (facing) - brain +0x14 (aim yaw);
            // "aim_pitch" (FUN_0017a3b0) = brain +0x1C. The puppet's +0x14 was never written (frozen at spawn).
            float f10 = 0, f14 = 0;
            r.bear = 0.0f;
            if (self == s[i] && coop_safe_copy(&f10, br + 0x10, 4) && coop_safe_copy(&f14, br + 0x14, 4) && f10 > -720.0f && f10 < 720.0f && f14 > -720.0f && f14 < 720.0f) {
                float d = f10 - f14; while (d > 180.0f) d -= 360.0f; while (d < -180.0f) d += 360.0f;
                r.bear = d;
            }
        }
        uint32_t W = *(volatile uint32_t *)(uintptr_t)(s[i] + 0x278 + 0x28);
        r.fire = (W >= 0x80000000 && W < 0x84000000 && *(volatile int *)(uintptr_t)(W + 0xD8) == 1) ? 1u : 0u;
        r.id = coop_enid_of(s[i]);
        {   // build-missing: the level part it appeared in, its spawner, its type index and weapon words
            r.part = 0xFF; r.sp = 0; r.tidx = 0xFF; r.tslot = 0xFF; r.havedef = 0; memset(r.dw, 0, sizeof r.dw); memset(r.afp, 0, sizeof r.afp);
            r.team = *(volatile uint32_t *)(uintptr_t)(s[i] + 0x39C);
            for (int q = 0; q < g_enid_n; q++) if (g_enid[q].live && g_enid[q].body == s[i]) r.part = g_enid[q].part;
            for (int q = 0; q < g_sp_n && !r.sp; q++) { uint32_t cur = 0; if (g_sp_obj[q] && coop_safe_copy(&cur, g_sp_obj[q] + 0x24, 4) && cur == s[i]) r.sp = g_sp_obj[q]; }
            uint32_t lm = *(volatile uint32_t *)(uintptr_t)0x002D1980, ty = 0, cx = 0;
            coop_safe_copy(&ty, s[i] + 0x320, 4);
            if (lm >= 0x80000000 && lm < 0x84000000 && ty >= lm + 0x7A20 && ty < lm + 0x7A20 + 0x2C * 0x40 && ((ty - lm - 0x7A20) & 0x3F) == 0) {
                r.tidx = (uint8_t)((ty - lm - 0x7A20) >> 6);
                uint32_t sl = 0; coop_safe_copy(&sl, ty + 8, 4); r.tslot = (uint8_t)sl;
            }
            coop_safe_copy(&cx, s[i] + 0x31C, 4);
            for (int q = 0; q < g_ctx_wpn_n; q++) if (cx && g_ctx_wpn[q].ctx == cx) { memcpy(r.dw, g_ctx_wpn[q].dw, sizeof r.dw); memcpy(r.afp, g_ctx_wpn[q].afp, 16); r.havedef = 1; }
        }
        r.tgt = 0;
        {   // the enemy's chosen target (brain +0x2A8 = registry index) -> who it is
            uint32_t br = *(volatile uint32_t *)(uintptr_t)(s[i] + 0x324), ti = 0xFFFFFFFF, ci = 0xFFFFFFFE, pi = 0xFFFFFFFD;
            if (br >= 0x80000000 && br < 0x84000000) coop_safe_copy(&ti, br + 0x2A8, 4);
            if (g_p10_gdst) coop_safe_copy(&ci, g_p10_gdst + 0x378, 4);
            coop_safe_copy(&pi, pobj + 0x378, 4);
            if (ti == ci) r.tgt = 2; else if (ti == pi) r.tgt = 1;
        }
        if (r.tgt) {   // diagnostics: the brain's aim vs the geometric angle to its target
            uint32_t tb = r.tgt == 2 ? g_p10_gdst : pobj;
            static uint32_t dl;
            if (tb && (dl++ % 400) == 0) {
                const volatile float *pf = (const volatile float *)(uintptr_t)(s[i] + 0xA0), *tp = (const volatile float *)(uintptr_t)(tb + 0xA0);
                float dx = tp[0] - pf[0], dy = (tp[1] + 1.3f) - (pf[1] + 1.6f), dz = tp[2] - pf[2], hl = sqrtf(dx * dx + dz * dz);
                logf("coop: enemy aim HOST: %08x on %s: brain yaw %.1f pitch %.1f bearing %.1f | geometric yaw %.1f pitch(+down) %.1f (%.1f m) | fire %u",
                     s[i], r.tgt == 2 ? "the JOINER" : "the host", r.lyaw, r.lpitch, r.bear, 57.2957795f * atan2f(dx, dz), -57.2957795f * atan2f(dy, hl), hl, r.fire);
            }
        }
    }
    // the dead-id ring rides right after the n records
    memcpy((char *)&pk + 12 + pk.n * sizeof(EnemyRec), g_dead_ids, sizeof g_dead_ids);
    sendto(g_coop_sock, (const char *)&pk, (int)(12 + pk.n * sizeof(EnemyRec) + sizeof g_dead_ids), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    {   // CLKD: the recent deaths' last hits (16 x {id, dir, point}), with every enemy packet
        struct { uint32_t magic, n; KillDir k[16]; } kp;
        kp.magic = 0x444B4C43; kp.n = 16; memcpy(kp.k, g_killdir, sizeof g_killdir);
        sendto(g_coop_sock, (const char *)&kp, sizeof kp, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    }
    coop_ai_send(pobj, seq);
    static uint32_t ln;
    if ((ln++ % 20) == 0) {
        char buf[512]; int o = 0;
        for (uint32_t i = 0; i < pk.n && o < 440; i++)
            o += snprintf(buf + o, sizeof buf - o, " %08x hp %.0f (%.1f %.1f %.1f)", pk.e[i].body, pk.e[i].hp, pk.e[i].feet[0], pk.e[i].feet[1], pk.e[i].feet[2]);
        logf("coop: enemy sync HOST: %u enemies:%s", pk.n, o ? buf : " -");
    }
}
void coop_enemy_tick(uint32_t pobj)
{
    coop_anim_dump(pobj);
    static struct { uint32_t body; int tries; uint64_t next; uint32_t id; } pend[16];   // id: the enemy the kill is FOR (tg4: the address alone hit its successor)
    static int npend;
    struct Pup { uint32_t body, link, orig; VelTrack v; uint32_t seq; uint64_t ms; };
    static Pup pup[16]; static int npup;
    uint64_t now = GetTickCount64();
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    // 1) local enemies are immune unless a kill is pending for them
    for (uint32_t i = 0; i < ns; i++) {
        if (!is_synced_npc(s[i], pobj)) continue;
        bool pending = false;
        for (int k = 0; k < npend; k++) if (pend[k].body == s[i]) pending = true;
        if (!pending) *(volatile uint8_t *)(uintptr_t)(s[i] + 0x3B0) = 1;
    }
    // 1b) enemy identity: a local enemy whose id is in the host's DEAD ring died there (possibly before
    //     it even spawned here) -> pending kill
    for (uint32_t i = 0; i < ns; i++) {
        if (!is_synced_npc(s[i], pobj) || !(*(volatile float *)(uintptr_t)(s[i] + 0x2F0) > 0.0f)) continue;
        uint32_t id = coop_enid_of(s[i]);
        if (!id) continue;
        bool dead = false, have = false;
        for (int k = 0; k < 64; k++) if (g_dead_ids[k] == id) dead = true;
        if (!dead) continue;
        for (int k = 0; k < npend; k++) if (pend[k].body == s[i]) have = true;
        if (!have && npend < 16) {
            pend[npend++] = {s[i], 0, now, id};
            coop_enid_mark_killing(s[i]);
            logf("coop: enemy sync: %08x (id %08x) is DEAD on the host -> kill", s[i], id);
        }
    }
    // 2) host deaths -> pending kills; pairing check once per host packet
    static uint32_t seen_seq;
    if (g_en_host_seq != seen_seq) {
        seen_seq = g_en_host_seq;
        for (int i = 0; i < g_en_host_n; i++) {
            const EnemyRec &r = g_en_host[i];
            bool local_enemy = false;
            for (uint32_t k = 0; k < ns; k++) if (s[k] == r.body && is_synced_npc(r.body, pobj)) local_enemy = true;
            float lhp = local_enemy ? *(volatile float *)(uintptr_t)(r.body + 0x2F0) : -1.0f;
            static uint32_t badlog;
            if (!local_enemy && r.hp > 0.0f && badlog++ < 10)
                logf("coop: enemy sync: host enemy %08x has NO live local enemy at that address (pairing miss)", r.body);
            // playtest 20261114 #3 (mission 1, the last section): the joiner got there 8 s before the host; the host's
            // DEAD records of its OLD enemies matched the joiner's NEW section enemies by body ADDRESS (bodies are
            // reused) -> 20 fresh enemies killed at once, so they never fought the joiner and later showed as "not
            // spawned here". An address match counts only when the enemy ids agree (both known).
            uint32_t lid = local_enemy ? coop_enid_of(r.body) : 0;
            bool other = r.id && r.id != lid;   // playtest #5: a fresh body with no id yet (lid 0) was killed by address - it waits for its id
            static uint32_t olog;
            if (local_enemy && r.hp <= 0.0f && lhp > 0.0f && other && olog++ < 40)
                logf("coop: enemy sync: host says %08x DEAD but that is another enemy here (host id %08x, ours %08x) - kept", r.body, r.id, lid);
            if (local_enemy && r.hp <= 0.0f && lhp > 0.0f && !other) {
                bool have = false;
                for (int k = 0; k < npend; k++) if (pend[k].body == r.body) have = true;
                if (!have && npend < 16) {
                    pend[npend++] = {r.body, 0, now, coop_enid_of(r.body)};
                    coop_enid_mark_killing(r.body);
                    logf("coop: enemy sync: host says %08x DEAD (local hp %.1f) -> kill", r.body, lhp);
                }
            }
            static uint32_t plog;
            if (local_enemy && (plog++ % 400) == 0) {
                const volatile float *f = (const volatile float *)(uintptr_t)(r.body + 0xA0);
                float dx = f[0] - r.feet[0], dz = f[2] - r.feet[2];
                logf("coop: enemy sync: %08x host hp %.0f local hp %.0f | position gap %.2f m", r.body, r.hp, lhp, sqrtf(dx * dx + dz * dz));
            }
        }
    }
    // 2b) PHASE 2 puppets: every live paired enemy gets a PRIVATE link (the joiner's AI
    //     keeps writing the class object; the body reads ours) driven from the host:
    //     facing +0x10, look +0x18/+0x1C, speed/dir from the host feet stream, trigger
    //     +0x41; feet pulled to the host's (extrapolated) feet, +0x190 shifted along.
    for (int i = 0; i < g_en_host_n; i++) {
        const EnemyRec &r = g_en_host[i];
        if (!(r.hp > 0.0f)) continue;
        bool local_enemy = false, pending = false;
        for (uint32_t k = 0; k < ns; k++) if (s[k] == r.body && is_synced_npc(r.body, pobj)) local_enemy = true;
        for (int k = 0; k < npend; k++) if (pend[k].body == r.body) pending = true;
        if (!local_enemy || pending || !(*(volatile float *)(uintptr_t)(r.body + 0x2F0) > 0.0f)) {
            static uint32_t sk1;
            if ((sk1++ % 900) == 0) logf("coop: enemy sync: %08x not driven: local_enemy %d pending %d hp %.1f", r.body, (int)local_enemy, (int)pending, *(volatile float *)(uintptr_t)(r.body + 0x2F0));
            continue;
        }
        Pup *u = nullptr;
        for (int k = 0; k < npup; k++) if (pup[k].body == r.body) u = &pup[k];
        if (!u && npup >= 16) {
            // id3 (Veblensk): the table filled with enemies long dead (16 distinct addresses, never
            // freed) and every later enemy was paired but NEVER driven (7 puppets for 46 ids, gaps up
            // to 67 m). Reuse an entry whose body is not a live enemy any more.
            for (int k = 0; k < npup && !u; k++) {
                bool live = false;
                for (uint32_t q = 0; q < ns; q++)
                    if (s[q] == pup[k].body && is_synced_npc(s[q], pobj) && *(volatile float *)(uintptr_t)(s[q] + 0x2F0) > 0.0f) live = true;
                if (!live || !pup[k].link) { u = &pup[k]; memset(u, 0, sizeof *u); u->body = r.body; }
            }
            if (!u) { static uint32_t sk2; if ((sk2++ % 900) == 0) logf("coop: enemy sync: %08x not driven: puppet table full of live enemies", r.body); continue; }
        }
        if (!u) { u = &pup[npup++]; memset(u, 0, sizeof *u); u->body = r.body; }
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)(r.body + 0x324);
        if (g_pup_hold && cur != u->link) continue;   // the level is going: no new private links (coop_pup_release_all)
        if (cur != u->link) {          // first time, or the body was re-spawned with a new class link
            if (cur < 0x80000000 || cur >= 0x84000000) {
                // tg3: the body already carries one of OUR private links (from an earlier enemy in this
                // body slot whose table entry was reused) - 14 paired enemies were never driven. Adopt it:
                // it is a private link for this body; the class object to restore before a kill is the
                // spawn owner whose +0x8C points at this body.
                uint32_t back = 0, orig = 0;
                if (cur >= 0x10000 && coop_safe_copy(&back, cur + 0x8C, 4) && back == r.body) {
                    for (int q = 0; q < g_class_objs_n; q++) {
                        uint32_t b8 = 0;
                        if (coop_safe_copy(&b8, g_class_objs[q] + 0x8C, 4) && b8 == r.body) orig = g_class_objs[q];
                    }
                    u->link = cur; u->orig = orig;
                    coop_pup_note(r.body, cur, orig);
                    memset(&u->v, 0, sizeof u->v);
                    logf("coop: enemy sync: %08x PUPPET (private link %08x ADOPTED, class %08x)", r.body, cur, orig);
                } else {
                    static uint32_t sk3;
                    if ((sk3++ % 900) == 0) logf("coop: enemy sync: %08x not driven: its link %08x is not a class object (ours was %08x)", r.body, cur, u->link);
                    continue;
                }
            } else {
            u->orig = cur;
            u->link = coop_make_private_link(r.body, cur);
            if (!u->link) continue;
            coop_pup_note(r.body, u->link, cur);
            memset(&u->v, 0, sizeof u->v);
            logf("coop: enemy sync: %08x PUPPET (private link %08x <- %08x)%s", r.body, u->link, cur, is_ally_npc(r.body, pobj) ? " - a SQUADMATE (ally sync: it follows the host)" : "");
            }
        }
        uint32_t o = u->link;
        {   // play219: a local-only event (a destructible explosion) left this puppet unarmed
            // (body+0x29C = 0) while the host's enemy is alive -> the joiner's brain for it
            // crashed. Keep the puppet's last weapon.
            auto &arm = g_pup_arm; int &narm = g_pup_narm;
            int ai = -1;
            for (int k = 0; k < narm; k++) if (arm[k].body == r.body) ai = k;
            if (ai < 0 && narm < 16) { ai = narm++; arm[ai].body = r.body; arm[ai].w = 0; }
            else if (ai < 0) {   // full: take over the entry of a body that is not a live enemy any more
                for (int k = 0; k < narm && ai < 0; k++) {
                    bool live = false;
                    for (uint32_t q = 0; q < ns; q++) if (s[q] == arm[k].body && *(volatile float *)(uintptr_t)(s[q] + 0x2F0) > 0.0f) live = true;
                    if (!live) { ai = k; arm[ai].body = r.body; arm[ai].w = 0; }
                }
            }
            volatile uint32_t *wp = (volatile uint32_t *)(uintptr_t)(r.body + 0x29C);
            if (ai >= 0) {
                if (*wp >= 0x80000000 && *wp < 0x84000000) arm[ai].w = *wp;
                else if (arm[ai].w) {
                    static int rl;
                    if (rl++ < 10) logf("coop: enemy sync: puppet %08x lost its weapon locally (+29C %08x) - restored %08x", r.body, *wp, arm[ai].w);
                    *wp = arm[ai].w;
                }
            }
        }
        coop_ai_apply(r.body, o);      // the host AI's value fields first; the drive below owns its own
        if (u->seq != g_en_host_seq) { u->seq = g_en_host_seq; u->ms = now; vel_update(u->v, r.feet[0], r.feet[2]); }
        float age = (float)(now - u->ms) / 1000.0f; if (age > 0.25f) age = 0.25f;
        float sp = sqrtf(u->v.vx * u->v.vx + u->v.vz * u->v.vz), dx = 0, dz = 0;
        if (sp < 0.15f) sp = 0.0f; else { dx = u->v.vx / sp; dz = u->v.vz / sp; }
        *(volatile float *)(uintptr_t)(o + 0x10) = r.byaw;
        float lyaw = r.lyaw, lpitch = r.lpitch, aimyaw = r.byaw - r.bear;   // +0x14 so that the bearing equals the host's
        if (r.tgt == 2 && !g_coop_downed && pobj >= 0x80000000 && pobj < 0x84000000) {   // never at us while we are downed
            // the host's enemy is on US: aim from this puppet's eyes at our own chest, measured here (the
            // copies' positions differ by a few cm..m; the host's angle would miss us). Only while the host's
            // look already points our way (within 35 deg), so a turning / moving enemy keeps the host's look.
            const volatile float *pf = (const volatile float *)(uintptr_t)(r.body + 0xA0), *me = (const volatile float *)(uintptr_t)(pobj + 0xA0);
            float dx = me[0] - pf[0], dy = (me[1] + 1.3f) - (pf[1] + 1.6f), dz = me[2] - pf[2];
            float hl = sqrtf(dx * dx + dz * dz);
            if (hl > 0.5f) {
                float ay = 57.2957795f * atan2f(dx, dz), ap = -57.2957795f * atan2f(dy, hl);
                float dyaw = ay - r.lyaw; while (dyaw > 180.0f) dyaw -= 360.0f; while (dyaw < -180.0f) dyaw += 360.0f;
                // two-PC play 20261119 (-61, owner on the joiner's screen: "enemies don't notice the joiner when he fires" ->
                // they "faced elsewhere"; the host was 50-120 m away, its enemies on the joiner hit him 3-4 %): the host's
                // copy of an enemy that targets us often does not face us. COOP_PUPPET_FACE (default on): a puppet the host
                // has on US always looks / aims at us, and a standing one also turns its body to us; =0 = the old 35 deg rule.
                static int face = -1;
                // owner 20261120 (after the 0.7.1 play): "remove the enemy facing the joiner fix" - OFF by default now
                // (COOP_PUPPET_FACE=1 turns it back on); the old 35 deg rule stays, the 10-s facing log stays.
                if (face < 0) { char e[8] = {0}; face = GetEnvironmentVariableA("COOP_PUPPET_FACE", e, sizeof e) && e[0] == '1'; }
                {   // how often the host's look misses us (every 10 s: puppet-frames on us, within 35 / 90 deg, beyond)
                    static uint32_t n35, n90, nfar; static uint64_t fl;
                    float ad = fabsf(dyaw);
                    if (ad < 35.0f) n35++; else if (ad < 90.0f) n90++; else nfar++;
                    if (now - fl > 10000 && n35 + n90 + nfar) {
                        fl = now; static int fln;
                        if (fln++ < 120) logf("coop: enemy aim: puppets on US: host look within 35 deg %u, 35-90 %u, beyond 90 %u (frames, last 10 s)%s", n35, n90, nfar, face ? " - we face them at us" : " - the host's facing kept");
                        n35 = n90 = nfar = 0;
                    }
                }
                if (face && fabsf(dyaw) >= 35.0f) {
                    lyaw = ay; lpitch = ap; aimyaw = ay;
                    if (sp == 0.0f) *(volatile float *)(uintptr_t)(o + 0x10) = ay;   // standing: the body turns to us too
                }
                if (fabsf(dyaw) < 35.0f) {
                    lyaw = ay; lpitch = ap; aimyaw = ay;
                    static uint32_t al;
                    if ((al++ % 600) == 0) logf("coop: enemy aim: puppet %08x aims at US: host look %.0f/%.0f -> local %.0f/%.0f (%.1f m)", r.body, r.lyaw, r.lpitch, ay, ap, hl);
                }
            }
        }
        *(volatile float *)(uintptr_t)(o + 0x14) = aimyaw;
        *(volatile float *)(uintptr_t)(o + 0x18) = lyaw;
        *(volatile float *)(uintptr_t)(o + 0x1C) = lpitch;
        *(volatile float *)(uintptr_t)(o + 0x20) = sp;  *(volatile float *)(uintptr_t)(o + 0x84) = sp;
        *(volatile float *)(uintptr_t)(o + 0x60) = dx;  *(volatile float *)(uintptr_t)(o + 0x64) = 0.0f; *(volatile float *)(uintptr_t)(o + 0x68) = dz;
        *(volatile float *)(uintptr_t)(o + 0x70) = dx;  *(volatile float *)(uintptr_t)(o + 0x74) = 0.0f; *(volatile float *)(uintptr_t)(o + 0x78) = dz;
        *(volatile uint8_t *)(uintptr_t)(o + 0x41) = (uint8_t)(r.fire ? 1 : 0);
        *(volatile uint8_t *)(uintptr_t)(o + 0x4D) = 0;   // phase 3: local puppet bullets never hurt us (the host decides)
        link_sync_voice(o, u->orig);   // puppets take hit reactions (pain barks) too
        // position: target = host feet + velocity * packet age; snap > 2 m, else blend 25%
        float tx = r.feet[0] + u->v.vx * age, ty = r.feet[1], tz = r.feet[2] + u->v.vz * age;
        volatile float *f = (volatile float *)(uintptr_t)(r.body + 0xA0);
        float ex = tx - f[0], ey = ty - f[1], ez = tz - f[2], gap = sqrtf(ex * ex + ez * ez);
        float a = gap > 2.0f ? 1.0f : 0.25f;
        float mx = ex * a, my = ey * a, mz = ez * a;
        f[0] += mx; f[1] += my; f[2] += mz;
        volatile float *pv = (volatile float *)(uintptr_t)(r.body + 0x190);   // never read as speed
        pv[0] += mx; pv[1] += my; pv[2] += mz;
        static uint32_t pl;
        if ((pl++ % 600) == 0)
            logf("coop: enemy sync: puppet %08x gap %.2f m speed %.2f yaw %.0f look %.0f/%.0f aim yaw %.0f (bearing %.0f) pitch %.0f fire %u tgt %u (%d puppets)",
                 r.body, gap, sp, r.byaw, r.lyaw, r.lpitch, aimyaw, r.bear, lpitch, r.fire, r.tgt, npup);
    }
    // --downed-at N (joiner): one synthetic 26-dmg "host hit" N seconds after launch
    // so the downed sequence (pin -> guard clamp -> hp 1 -> spectator) fires
    // deterministically, without waiting for the yard's stochastic fire.
    if (g_cfg.downed_at > 0 && g_cfg.coop_role == 2 && !g_coop_downed && g_p10_gdst) {
        static int fired = 0;
        if (!fired && (int64_t)(GetTickCount64() - g_coop_t0) >= (int64_t)g_cfg.downed_at * 1000) {
            fired = 1;
            coop_downed_test_fire(pobj);
        }
    }
    coop_enray_catchup();   // host enemy shots our puppets did not fire themselves
    coop_hit_apply(pobj);   // phase 3: the host's hits on our clone hurt our player
    coop_xd_apply(pobj);    // explosion / melee hits on our clone (host) hurt our player
    // 3) run pending kills
    for (int k = 0; k < npend; k++) {
        uint32_t b = pend[k].body;
        float hp = *(volatile float *)(uintptr_t)(b + 0x2F0);
        // tg4 (312 failed kills): the game refilled the body slot with a NEW enemy before the kill was
        // seen as done, and the kill (tracked by address) kept shooting the newcomer. The kill belongs
        // to an enemy ID: once this body no longer carries it, the target is gone.
        if (pend[k].id && coop_enid_of(b) != pend[k].id) {
            static int gl;
            if (gl++ < 60) logf("coop: enemy sync: %08x kill done - its enemy (id %08x) is gone, the slot now holds id %08x", b, pend[k].id, coop_enid_of(b));
            coop_pup_release(b, "kill target gone");
            pend[k] = pend[--npend]; k--;
            continue;
        }
        // play 20261116 #28: the forced pellet's damage lands ONE FRAME LATE (the impact processes on the
        // next world step) - by then the death chain has started (life 1, the ragdoll playing) while the body
        // still sits in the pawn slots at hp 0.010. The kill LANDED: stop the tries (the old loop kept
        // shooting the ragdoll, and with the dying-puppet shield the deferred damage was refused entirely -
        // the host's dead enemies stayed alive here for minutes).
        uint32_t life28 = 0;
        if (coop_safe_copy(&life28, b + 0x384, 4) && life28 != 0) {
            static int dl9;
            if (dl9++ < 60) logf("coop: enemy sync: %08x kill landed (life %u, the ragdoll is playing) - done", b, life28);
            coop_pup_release(b, "kill landed");
            pend[k] = pend[--npend]; k--;
            continue;
        }
        // owner (two-PC play 20261130 on -138, "enemy still desync"): one enemy took 8 forced shots and lived on here only
        // (801e6a60, level_04) - the shots never reached it. After the 8th miss the kill ends with the game's own MELEE hit
        // on the body from the partner's model (vt+0x48, as for a host melee death), then gives up for good.
        {   // COOP_KILL_SKIP_SHOTS=1 (test): no forced shots - every host-ordered kill goes straight to the final blast
            static int kss = -1; if (kss < 0) { char e[8] = {0}; kss = GetEnvironmentVariableA("COOP_KILL_SKIP_SHOTS", e, sizeof e) && e[0] == '1'; }
            if (kss && hp > 0.0f && pend[k].tries < 8) { pend[k].tries = 8; pend[k].next = now; }
        }
        if (hp > 0.0f && pend[k].tries == 8 && now >= pend[k].next && g_p10_gdst >= 0x80000000) {
            for (int qq = 0; qq < npup; qq++)
                if (pup[qq].body == b && pup[qq].orig && *(volatile uint32_t *)(uintptr_t)(b + 0x324) == pup[qq].link) {
                    *(volatile uint32_t *)(uintptr_t)(b + 0x324) = pup[qq].orig; pup[qq].link = 0;
                }
            *(volatile uint8_t *)(uintptr_t)(b + 0x3B0) = 0;
            // the game's own MELEE hit (vt+0x48: hit vec*, dir*, damage, attacker) from the partner's model, as for a host
            // melee death (a synthetic BLAST with no attacker left hp 0.01 and no death - local test 20261130)
            const volatile float *fb = (const volatile float *)(uintptr_t)(b + 0xA0), *fc = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
            __declspec(align(16)) static float fmv[4], fmd[4];
            fmv[0] = fb[0]; fmv[1] = fb[1] + 1.2f; fmv[2] = fb[2]; fmv[3] = 1.0f;   // at its chest
            float ddx = fb[0] - fc[0], ddz = fb[2] - fc[2], dl = sqrtf(ddx * ddx + ddz * ddz);
            if (dl < 0.01f) { ddx = 0.0f; ddz = 1.0f; dl = 1.0f; }
            fmd[0] = ddx / dl; fmd[1] = 0.0f; fmd[2] = ddz / dl; fmd[3] = 0.0f;     // away from the partner
            float big = 5000.0f;
            uint32_t vt = *(volatile uint32_t *)(uintptr_t)b;
            g_bk_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_bk_this = b;
            g_bk_a[0] = (uint32_t)(uintptr_t)fmv; g_bk_a[1] = (uint32_t)(uintptr_t)fmd; memcpy((void *)&g_bk_a[2], &big, 4); g_bk_a[3] = g_p10_gdst;
            g_bk_a[4] = g_bk_a[5] = g_bk_a[6] = 0;
            g_kill_final_body = b;   // the puppet shield lets this one hit through
            coop_thunk_blast_kill();
            g_kill_final_body = 0;
            logf("coop: enemy sync: %08x still alive after 8 forced shots - finished with a MELEE hit from the partner -> hp %.2f", b, *(volatile float *)(uintptr_t)(b + 0x2F0));
            pend[k].tries = 9; pend[k].next = now + 500;
            continue;
        }
        if (hp > 0.0f && pend[k].tries == 8) continue;   // the blast waits for its time
        if (hp > 0.0f && pend[k].tries == 9 && now < pend[k].next) continue;   // the blast's death lands a few frames later (life != 0 above)
        if (!(hp > 0.0f) || pend[k].tries >= 9) {
            logf("coop: enemy sync: %08x %s after %d forced shot(s)", b, hp > 0.0f ? "STILL ALIVE (gave up)" : "killed", pend[k].tries);
            pend[k] = pend[--npend]; k--;
            continue;
        }
        if (now < pend[k].next || g_p10_gdst < 0x80000000) continue;
        {   // sp1 / sp3 / ar3: every renderer crash (0x69955) followed a kill shot on a body spawned 0-40 ms
            // before - its render setup was not done. A host-ordered kill waits until the enemy is 1.5 s old.
            uint64_t born = 0;
            for (int q = 0; q < g_enid_n; q++) if (g_enid[q].live && g_enid[q].body == b) born = g_enid[q].ms;
            if (born && now - born < 1500) continue;
        }
        const volatile float *f = (const volatile float *)(uintptr_t)(b + 0xA0);
        const volatile float *c = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
        float chest[3] = {f[0], f[1] + 1.2f, f[2]};
        float d[3] = {chest[0] - c[0], chest[1] - (c[1] + 1.4f), chest[2] - c[2]};
        float l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (l < 0.01f) { d[0] = 0; d[1] = 0; d[2] = 1; l = 1; }
        for (int i = 0; i < 3; i++) { d[i] /= l; g_kill_ray.d[i] = d[i]; g_kill_ray.o[i] = chest[i] - 0.6f * d[i]; }
        bool blasted = false;
        for (int q = 0; q < 16 && pend[k].id && pend[k].tries == 0; q++) if (g_killdir[q].id == pend[k].id && g_killdir[q].cause == 2) {
            // the host's enemy died in a BLAST: the same blast call kills our puppet (full damage, no falloff)
            const KillDir &kd = g_killdir[q];
            for (int qq = 0; qq < npup; qq++)
                if (pup[qq].body == b && pup[qq].orig && *(volatile uint32_t *)(uintptr_t)(b + 0x324) == pup[qq].link) {
                    *(volatile uint32_t *)(uintptr_t)(b + 0x324) = pup[qq].orig; pup[qq].link = 0;
                }
            *(volatile uint8_t *)(uintptr_t)(b + 0x3B0) = 0;
            __declspec(align(16)) static float v0[4], v1[4], v3[4];
            memcpy(v0, kd.bv[0], 16); memcpy(v1, kd.bv[1], 16); memcpy(v3, kd.bv[2], 16);
            float big = 5000.0f;
            uint32_t vt = *(volatile uint32_t *)(uintptr_t)b;
            g_bk_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x2C); g_bk_this = b;
            g_bk_a[0] = (uint32_t)(uintptr_t)v0; g_bk_a[1] = (uint32_t)(uintptr_t)v1; memcpy((void *)&g_bk_a[2], &big, 4);
            g_bk_a[3] = (uint32_t)(uintptr_t)v3; g_bk_a[4] = kd.braw[4]; g_bk_a[5] = kd.braw[5]; g_bk_a[6] = 0;
            // owner (two-PC play 20261201 on -141): "grenades don't seem to trigger the enemy flying to a direction determined
            // by the explosion" - all 14 host BLAST deaths replayed here stayed at hp 0.01: the dying-puppet shield looked for
            // an attacker the blast / melee call does not carry and refused the kill's own hit; a fallback shot killed them.
            g_kill_final_body = b;   // the kill sync's own replayed hit passes the shield
            coop_thunk_blast_kill();
            g_kill_final_body = 0;
            blasted = true;
            static int bk;
            if (bk++ < 30) logf("coop: kill dir: %08x (id %08x) killed by the host's BLAST (kind %u) at %.1f %.1f %.1f -> hp %.2f",
                                b, pend[k].id, kd.braw[5], v0[0], v0[1], v0[2], *(volatile float *)(uintptr_t)(b + 0x2F0));
            break;
        }
        for (int q = 0; q < 16 && !blasted && pend[k].id && pend[k].tries == 0; q++) if (g_killdir[q].id == pend[k].id && g_killdir[q].cause == 3 && g_p10_gdst) {
            // the host's enemy died from a MELEE hit: the same directional hit kills our puppet
            const KillDir &kd = g_killdir[q];
            for (int qq = 0; qq < npup; qq++)
                if (pup[qq].body == b && pup[qq].orig && *(volatile uint32_t *)(uintptr_t)(b + 0x324) == pup[qq].link) {
                    *(volatile uint32_t *)(uintptr_t)(b + 0x324) = pup[qq].orig; pup[qq].link = 0;
                }
            *(volatile uint8_t *)(uintptr_t)(b + 0x3B0) = 0;
            __declspec(align(16)) static float mv[4], md[4];
            memcpy(mv, kd.bv[0], 16); memcpy(md, kd.bv[1], 16);
            float big = 5000.0f;
            uint32_t vt = *(volatile uint32_t *)(uintptr_t)b;
            g_bk_fn = *(volatile uint32_t *)(uintptr_t)(vt + 0x48); g_bk_this = b;
            g_bk_a[0] = (uint32_t)(uintptr_t)mv; g_bk_a[1] = (uint32_t)(uintptr_t)md; memcpy((void *)&g_bk_a[2], &big, 4); g_bk_a[3] = g_p10_gdst;
            g_bk_a[4] = g_bk_a[5] = g_bk_a[6] = 0;
            // owner (two-PC play 20261201 on -141): "grenades don't seem to trigger the enemy flying to a direction determined
            // by the explosion" - all 14 host BLAST deaths replayed here stayed at hp 0.01: the dying-puppet shield looked for
            // an attacker the blast / melee call does not carry and refused the kill's own hit; a fallback shot killed them.
            g_kill_final_body = b;   // the kill sync's own replayed hit passes the shield
            coop_thunk_blast_kill();
            g_kill_final_body = 0;
            blasted = true;
            static int mk;
            if (mk++ < 30) logf("coop: kill dir: %08x (id %08x) killed by the host's MELEE hit -> hp %.2f", b, pend[k].id, *(volatile float *)(uintptr_t)(b + 0x2F0));
        }
        if (blasted) { pend[k].tries++; pend[k].next = now + 250; continue; }
        for (int q = 0; q < 16 && pend[k].id; q++) if (g_killdir[q].id == pend[k].id) {   // the host's real killing hit
            const KillDir &kd = g_killdir[q];
            float hl = sqrtf(kd.dir[0] * kd.dir[0] + kd.dir[1] * kd.dir[1] + kd.dir[2] * kd.dir[2]);
            if (hl < 0.1f) break;
            float tp[3] = {chest[0], chest[1], chest[2]};
            float gx = kd.pt[0] - chest[0], gy = kd.pt[1] - chest[1], gz = kd.pt[2] - chest[2];
            // pj1: the host's exact hit point can miss this copy's pose (4-5 tries) -> only the FIRST try goes
            // through that point; later tries keep the host's direction through the chest
            if (pend[k].tries == 0 && gx * gx + gy * gy + gz * gz < 1.5f * 1.5f) { tp[0] = kd.pt[0]; tp[1] = kd.pt[1]; tp[2] = kd.pt[2]; }
            for (int i = 0; i < 3; i++) { g_kill_ray.d[i] = kd.dir[i] / hl; g_kill_ray.o[i] = tp[i] - 0.6f * g_kill_ray.d[i]; }
            static int kl;
            if (kl++ < 30) logf("coop: kill dir: %08x (id %08x) killed along the host's last hit %.2f %.2f %.2f at %.1f %.1f %.1f", b, pend[k].id,
                                g_kill_ray.d[0], g_kill_ray.d[1], g_kill_ray.d[2], tp[0], tp[1], tp[2]);
            break;
        }
        // mf1: a kill gave up after 8 forced shots - every ray along the host's direction was taken but never
        // reached the body (something on this copy sits in that line). From the 3rd try on: straight DOWN onto
        // the chest from 0.6 m above it (overhead cover is rare); the knockback then points down.
        if (pend[k].tries >= 2) {
            g_kill_ray.d[0] = 0.0f; g_kill_ray.d[1] = -1.0f; g_kill_ray.d[2] = 0.0f;
            g_kill_ray.o[0] = chest[0]; g_kill_ray.o[1] = chest[1] + 0.6f; g_kill_ray.o[2] = chest[2];
            static int dl; if (dl++ < 20) logf("coop: kill dir: %08x try %d - the host's line missed, firing down onto the chest", b, pend[k].tries);
        }
        // en124: the joiner crashed 2.2 s after a puppet's death at 0x19202f - its AI agent
        // still drives the ORIGINAL class link (ECX 8014b260), which never saw the death
        // (it ran on our private copy) -> restore the original link before the kill shot
        for (int q = 0; q < npup; q++)
            if (pup[q].body == b && pup[q].orig && *(volatile uint32_t *)(uintptr_t)(b + 0x324) == pup[q].link) {
                *(volatile uint32_t *)(uintptr_t)(b + 0x324) = pup[q].orig;
                logf("coop: enemy sync: %08x link restored %08x -> %08x before the kill", b, pup[q].link, pup[q].orig);
                pup[q].link = 0;   // dead bodies are skipped; a re-spawn at this address is re-privatized
            }
        *(volatile uint8_t *)(uintptr_t)(b + 0x3B0) = 0;
        *(volatile float *)(uintptr_t)(b + 0x2F0) = 0.01f;
        // play 20261114_100655: the kill shot is the CLONE's pellet - its muzzle flash and fire sound played at
        // the host's clone for every host-ordered kill (squadmates', grenades', ...) with the host not firing.
        // The ray is forced (0.6 m in front of the victim), so the shooter's place does not matter: the PARKED
        // self model (100 m below the level) fires it - flash and sound out of sight and hearing. Fallback: the clone.
        uint32_t shooter = g_p10_gdst;
        if (g_coop_self_body && g_self_link && !g_coop_downed) {
            uint32_t Ws = *(volatile uint32_t *)(uintptr_t)(g_coop_self_body + 0x278 + 0x28), cs = 0;
            if (Ws >= 0x80000000 && Ws < 0x84000000) cs = *(volatile uint32_t *)(uintptr_t)(Ws + 0xF4);
            if (cs >= 0x80000000 && cs < 0x84000000) {
                shooter = g_coop_self_body;
                *(volatile uint8_t *)(uintptr_t)(g_self_link + 0x4D) = 1;   // "may hurt now"
            }
        }
        { static int sl; if (sl++ < 5) logf("coop: kill shot: fired by the %s %08x", shooter == g_p10_gdst ? "CLONE (no parked self model)" : "parked SELF MODEL (no flash / sound at the clone)", shooter); }
        uint32_t W = *(volatile uint32_t *)(uintptr_t)(shooter + 0x278 + 0x28);
        uint32_t ctx = (W >= 0x80000000 && W < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(W + 0xF4) : 0;
        if (ctx >= 0x80000000 && ctx < 0x84000000) {
            if (!g_shot_fn) g_shot_fn = xbe_va(0x001DBD50);
            g_kill_ray_on = 1;
            g_shot_ctx_arg = ctx;
            g_kill_dbg_victim = b; g_kill_dbg_dmg = 0;
            int16_t clip0 = *(volatile int16_t *)(uintptr_t)(ctx + 0x18);
            if (clip0 < 2) *(volatile int16_t *)(uintptr_t)(ctx + 0x18) = 2;     // the kill shot must not be a dry pull
            coop_thunk_shot();
            static int kd;
            if (kd++ < 40) logf("coop: kill shot: victim %08x try %d | ray taken %d | clip %d -> %d | W %08x type %d | hp now %.3f +3B0 %u | clone link +4D %u | dist %.1f m",
                                b, pend[k].tries, g_kill_ray_on ? 0 : 1, (int)clip0, (int)*(volatile int16_t *)(uintptr_t)(ctx + 0x18), W, weapon_type(W),
                                *(volatile float *)(uintptr_t)(b + 0x2F0), *(volatile uint8_t *)(uintptr_t)(b + 0x3B0),
                                g_aim_link ? *(volatile uint8_t *)(uintptr_t)(g_aim_link + 0x4D) : 9, l);
            g_kill_ray_on = 0;
        }
        pend[k].tries++;
        pend[k].next = now + 250;
    }
}

// ---- PHASE 3: enemy damage to the joiner, decided on the HOST.
// Naszran trace (nas135-137): enemy bullet hits are queued per bullet by FUN_001bac00 and
// applied later through FUN_001d89e0 -> the victim's vtable+0x20: FUN_001ed990 for the
// player (writes +0x2F0 at 0x1edaf8, 26 per hit from 41 m), FUN_001e74b0 for pawns -
// the SAME thiscall arguments: (hitvec*, part, damage, p5, p6, attacker [, flags]); the
// damage comes from the shot (weapon stats + distance), not from the victim type. Both
// gate on the attacker's link byte +0x4D ("may hurt now"; 0 for the dock enemy that was
// fighting the squad -> the en128-129 forced shots never hurt the player).
//  - host: entry hook on FUN_001e74b0 (55 8B EC 83 E4 F0, resume +6); victim == the
//    joiner's clone and attacker an enemy with link+0x4D != 0 -> queue a HitMsg; sent
//    as "CLHT" (magic 0x54484C43) after the state packet.
//  - joiner: each HitMsg -> FUN_001ed990 on our player (ECX), attacker = the paired
//    puppet with its link +0x4D forced to 1 for the call. Puppet links keep +0x4D = 0
//    the rest of the time, so the joiner's local copies of enemy bullets never hurt it.
volatile uint32_t g_dmg_victim, g_dmg_args, g_dmg_resume;
// CLONE SHIELD (day 6, dn144/145): re-asserting hp FLT_MAX cannot stop the death
// path - a class-kill style damage fn zeroes hp AND latches the death state in one
// frame, and the game's death processing then crashes on the private link's
// uninitialized fields (dn144: FUN_0017d130 voice table[link+0xD8]; dn145: AV at
// 0019fd97 deeper in the same chain). The clone is a PUPPET - its real health
// lives on the other machine - so ALL local damage is skipped: entry hooks on the
// three pawn damage virtuals return without running the body when the victim is
// our clone. The FUN_001e74b0 hook still relays the hit to the joiner (the relay
// reads the args before the skip). Epilogues verified from the XBE:
// 001e74b0/001df830 = ret 0x1C (7 stack args), 001dfa90 = ret 0x10 (4 args).
volatile uint32_t g_dmg_skip = 0;
// DESTRUCTIBLE SYNC part 1 (day 9; 8 of 9 owner-session joiner crashes): a destructible blew
// up on the JOINER first (its DESTRUCT.bks load), the local blast killed the joiner's copy of
// an enemy the host still had alive at 100 hp (22:44: "host enemy 801e4120 has NO live local
// enemy"), and the dead copy's AI then read its null weapon. The host owns enemy health and
// deaths, so on the joiner NO local damage reaches a puppet: every damage virtual skips a
// victim whose immune byte +0x3B0 is set (coop_enemy_tick sets it on every paired enemy and
// clears it only for the host-ordered kill shot, which therefore still lands).
volatile uint32_t g_pi_hits[4];
extern "C" void coop_puppet_brain_check(void)
{
    g_pb_skip = 0;
    // playtest #6 / cpprobe (joiner AV 0x1A7F5E right after "the partner left ... quitting it"): the session end turns
    // co-op off (this returned at the role check below) and the quit tears the level down while enemies still ran
    // their AI - one re-armed by the weapon guard with a weapon already gone. Until the next level load no AI update runs.
    if (g_coop_teardown) { g_pb_skip = 1; return; }
    uint32_t br = g_pb_eax;
    if (!g_cfg.coop_role || br < 0x80000000 || br >= 0x84000000) return;
    uint32_t body = *(volatile uint32_t *)(uintptr_t)(br + 0x8C);
    if (body < 0x80000000 || body >= 0x84000000 || body == g_p10_gdst) return;
    if (coop_is_self(body)) { g_pb_skip = 1; return; }                                // the self model has no AI
    // realcp test (joiner AV 0x19D493 in the think step of a dying puppet): the checkpoint move took the joiner 137 m
    // from its enemies, the host despawned them, the joiner killed its puppets - the kill puts each puppet's real class
    // link back, so it no longer looked like a puppet and its AI ran on a brain that never thought. A body being
    // killed here does not run the AI (the kill shot and the death need none).
    if (g_cfg.coop_role == 2 && coop_enid_is_killing(body)) { g_pb_skip = 1; return; }
    if (*(volatile uint32_t *)(uintptr_t)body != 0x0028C1E8) return;                  // pawns only
    {   // two-PC play 20261129 on -121 (joiner AV 0x195591, mission 4, 27 s in, right after two enemies spawned from the host's
        // replayed trigger #2): FUN_001954e0 (the brain step) reads, unchecked, the target the body's roster index names
        // ([[*0x2D1988 + 0x22C40 + [body+0x39C]*4] + 0x20]) and the brain's +0x1EF0 -> +0x10, then that target's weapon
        // (+0x29C) - one of them held a float (3f708fb2). A brain whose links do not lead to real objects skips its step for
        // the frame (a fresh spawn's data arrives a frame later).
        auto bad = [](uint32_t v) { return v && (v < 0x80000000 || v >= 0x84000000); };
        const char *why = nullptr; uint32_t badv = 0;
        uint32_t idx = 0, roster = *(volatile uint32_t *)(uintptr_t)0x2D1988, slot = 0, tgt = 0;
        if (coop_safe_copy(&idx, body + 0x39C, 4) && roster >= 0x80000000 && roster < 0x84000000) {
            if (idx >= 0x400) { why = "a roster index out of range"; badv = idx; }
            else if (coop_safe_copy(&slot, roster + 0x22C40 + idx * 4, 4)) {
                if (bad(slot)) { why = "a roster slot that is not an object"; badv = slot; }
                else if (slot && coop_safe_copy(&tgt, slot + 0x20, 4) && bad(tgt)) { why = "a roster target that is not an object"; badv = tgt; }
            }
        }
        uint32_t f = 0, ft = 0;
        if (!why && coop_safe_copy(&f, br + 0x1EF0, 4)) {
            if (bad(f)) { why = "a +0x1EF0 link that is not an object"; badv = f; }
            else if (f && coop_safe_copy(&ft, f + 0x10, 4) && bad(ft)) { why = "a +0x1EF0 target that is not an object"; badv = ft; }
        }
        // two-PC play 20261210 on -189 (joiner AV 0x1955a1, mission 1, 2 s after the host killed three enemies at once and their
        // slots were reused by new spawns): the brain's formation leader ([brain+0x1EF0]+0x10) was a body with a weapon (+0x29C)
        // but NO brain link (+0x324 = 0) - FUN_001954e0 then reads [[leader+0x324]+0x41]. Cause NOT found yet (a killed leader
        // the formation still names?): a logged BACKSTOP with the leader's state, to name the body next time.
        {
            uint32_t lw = 0, ll = 0;
            if (!why && ft && !bad(ft) && coop_safe_copy(&lw, ft + 0x29C, 4) && lw && coop_safe_copy(&ll, ft + 0x324, 4) && !ll) {
                uint32_t lvt = 0, life = 0, lidx = 0; coop_safe_copy(&lvt, ft, 4); coop_safe_copy(&life, ft + 0x384, 4); coop_safe_copy(&lidx, ft + 0x39C, 4);
                why = "a formation leader (+0x1EF0 -> +0x10) with no brain link (+0x324 = 0)"; badv = ft;
                static uint32_t nl2;
                if (nl2++ < 20) logf("coop: brain guard: formation %08x of body %08x names leader %08x: vt %08x life %u roster idx %u weapon %08x (the leader's kill / spawn lines above tell which enemy it was)", f, body, ft, lvt, life, lidx, lw);
            }
        }
        // pt183 (two-PC play 20261208 on -183, joiner AV 0x1a6c11, mission 3, 65 s in, right after its spawn #12): the action
        // component at brain +0xE40 (FUN_001a6bd0, esi) read [[brain+0xE44]+0x28] = c956c5c8 - not an object - and then +0x28
        // of it. That brain (8013b360) had been skipped ~18,000 times before on a body with no +0x344 component. Cause NOT found
        // yet: a logged BACKSTOP - the step is skipped while that chain does not lead to objects (the values are logged).
        uint32_t ac = 0, ad = 0;
        if (!why && coop_safe_copy(&ac, br + 0xE44, 4) && ac) {
            if (bad(ac)) { why = "an action (+0xE44) that is not an object"; badv = ac; }
            else if (coop_safe_copy(&ad, ac + 0x28, 4) && bad(ad)) { why = "an action def (+0xE44 -> +0x28) that is not an object"; badv = ad; }
        }
        if (why) {
            g_pb_skip = 1;
            static uint32_t nl;
            if (nl++ < 20) logf("coop: brain guard: body %08x (brain %08x, action %08x) has %s (%08x) - its AI step is skipped this frame", body, br, ac, why, badv);
            return;
        }
    }
    // vb2 (AV 0x19d700) / vb3 (AV 0x18d5de): the brain reads [[brain+0x8C]+0x344]+0x60 with no null
    // check and the joiner's puppet body had +0x344 = 0 -> skip the update on such frames (both roles)
    if (*(volatile uint32_t *)(uintptr_t)(body + 0x344) == 0) {
        g_pb_skip = 1;
        static uint32_t nl;
        if ((nl++ % 3600) == 0) logf("coop: brain guard: body %08x (brain %08x) has no +0x344 component - AI update skipped (%u so far)", body, br, nl);
        return;
    }
    // playtest 20261114 #6 (joiner crash 0x1A7F5E in a puppet's AI update right after "the partner LEFT"): the session end
    // switches co-op off in the same frame it quits the level, and the puppets (private brain links) ran the game's AI
    // during the teardown. The JOINER's puppets stay skipped until the level is gone (the last co-op role counts).
    static int last_role;
    if (g_cfg.coop_role) last_role = g_cfg.coop_role;
    if ((g_cfg.coop_role ? g_cfg.coop_role : last_role) != 2 || g_pb_keep) return;
    uint32_t link = *(volatile uint32_t *)(uintptr_t)(body + 0x324);
    if (link == br || (link >= 0x80000000 && link < 0x84000000) || link < 0x10000) return;   // not privatized = not a puppet (now)
    g_pb_skip = 1;
    if ((g_pb_count++ % 36000) == 0) logf("coop: puppet brain: AI update skipped for puppet %08x (brain %08x, private link %08x) - %u skips so far", body, br, link, g_pb_count);
}
__declspec(naked) void coop_thunk_puppet_brain()
{
    __asm {
        pushad
        mov dword ptr [g_pb_eax], eax
        call coop_puppet_brain_check
        popad
        cmp dword ptr [g_pb_skip], 0
        jne skipbrain
        push ebx
        push edi
        mov edi, eax
        mov eax, dword ptr [edi + 0x8C]
        jmp dword ptr [g_pb_resume]
    skipbrain:
        ret
    }
}
void install_puppet_brain(void)
{
    char e[8] = {0};
    // vb3: with every puppet brain skipped the joiner crashed EARLIER (55 s) - the full skip is
    // EXPERIMENTAL and OFF by default; COOP_PUPPET_BRAIN=0 turns it on.
    g_pb_keep = (GetEnvironmentVariableA("COOP_PUPPET_BRAIN", e, sizeof e) && e[0] == '0') ? 0 : 1;
    uint32_t site = xbe_va(0x001E5EF0);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[10] = {0x53, 0x57, 0x8B, 0xF8, 0x8B, 0x87, 0x8C, 0x00, 0x00, 0x00};
    if (memcmp(code, kExpect, 10) != 0) { logf("coop: puppet brain: 001e5ef0 bytes mismatch - not installed"); return; }
    g_pb_resume = site + 10;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_puppet_brain - (site + 5));
    memcpy(code + 1, &rel, 4);
    memset(code + 5, 0x90, 5);
    logf("coop: puppet brain hook installed at FUN_001e5ef0 (null-component guard on; full puppet-brain skip %s)", g_pb_keep ? "off" : "ON (COOP_PUPPET_BRAIN=0)");
}
// Two-PC play 20261115 #4 (0.4.0 merge, mission 1: "the joiner crashed when he teleported to the checkpoint the host
// triggered"): 3.6 s after the CLCK move the joiner was in the next level part (section 1, new spawns, a burst of host
// kills) and an AI behaviour test crashed at 0x18BF3E (read of 0x54, edi = 0x20). The caller at 0x1930AE looks an
// object up by id in the level table *0x2D45D0 (FUN_001B7EF0) and passes result + 0x20 in EAX to FUN_0018BF30
// (stdcall, 3 stack args, ret 0xC, bool in AL; also called at 0x18BFE0 and 0x19470F) with no null check: the object
// belonged to the part the AI came from. Guard: EAX below 0x10000 -> false. Displaced: 53 8B 5C 24 08.
volatile uint32_t g_lg_resume, g_lg_hits;
