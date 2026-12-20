// The session: pause, restart, mission failed, message boxes / hints, skip / quit / level exit,
// loading barrier, heartbeat.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
#include "checkpoints.h"
#include <cmath>
void coop_open_pause_page()
{
    g_pp_fe = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D199C);
    if (!g_pp_fe) return;
    uint32_t fn = xbe_va(0x00122630);
    __asm {
        pushad
        mov esi, dword ptr [g_pp_fe]
        call fn
        popad
    }
}
void coop_input_pause_notice(uint32_t input, bool on)
{
    g_pp_in = input; g_pp_flag = on ? 1 : 0;
    uint32_t fn = xbe_va(0x000C2380);
    __asm {
        pushad
        mov esi, dword ptr [g_pp_in]
        mov edi, esi
        mov eax, dword ptr [g_pp_flag]
        call fn
        popad
    }
}
extern "C" void __cdecl coop_pause_req(uint32_t game)
{
    if (!g_cfg.coop_role || game < 0x80000000 || game >= 0x84000000 || g_coop_mission_failed) return;
    volatile int32_t *req = (volatile int32_t *)(uintptr_t)(game + 0x21088);
    if (*req != 1 && *req != 2) return;
    uint32_t I = *(volatile uint32_t *)(uintptr_t)0x002D45E8;
    bool open = *req == 1;
    if (I >= 0x80000000 && I < 0x84000000) {
        coop_input_pause_notice(I, open);                                  // FUN_000c2380 (AL, ESI = EDI = input): what the game tells its input devices
        *(volatile uint8_t *)(uintptr_t)(I + 0xAEC) = open ? 1 : 0;      // the player's input goes to the menu
    }
    if (open && *(volatile uint8_t *)(uintptr_t)(game + 0x210CB)) coop_open_pause_page();   // FUN_00122630: the pause menu page (as the game does)
    static uint32_t n;
    if (n++ < 40) logf("coop: menu-only pause: %s - the game is not paused (input %s)", *req == 1 ? "pause menu opens" : "pause menu closes", *req == 1 ? "to the menu" : "back to play");
    *req = 0;
}
// GUN HOLD (owner 20261122 on -93: the last pause-menu delay, 0.14 - 1.77 s, "try to remove it"). Opening the pause
// menu, the front end (FUN_00120940, FE +0x3924 = 1 from FUN_00122630) asks the first-person gun system FUN_001d4f30
// (stdcall gun hash lo / hi, EAX = the gun manager, AL = done) for NO gun (0, 0) - the gun is let go to make room for
// the menu's page (PseMenu.bin), loaded once that request is done. In single player the game stands still meanwhile;
// in a session the world runs and the player's weapon code (FUN_001dec70 / FUN_001f0650) kept asking for the gun again,
// so the two requests undid each other (fpguns\*.db reopened every 85 ms) until the menu's won. While the pause menu
// is up (our input block), a request for a real gun now answers "not done yet" and changes nothing; the menu's request
// goes through, and the gun comes back when the menu closes - as in single player.
volatile uint32_t g_gunreq_block, g_gunreq_resume, g_gunreq_holds;
extern "C" void __cdecl coop_gunreq_check(uint32_t lo, uint32_t hi)
{
    g_gunreq_block = 0;
    if (!g_cfg.coop_role || (lo == 0 && hi == 0) || !coop_game_paused()) return;
    {   // rs4: only while a menu page is really up (a restart / quit from the menu leaves no page)
        uint32_t fe = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D199C);
        if (!fe || !*(volatile char *)(uintptr_t)(fe + 0x3840)) return;
    }
    g_gunreq_block = 1;
    if (g_gunreq_holds++ % 600 == 0) logf("coop: gun hold: the pause menu is up - the game's request for its gun %08x%08x waits (%u so far)", hi, lo, g_gunreq_holds);
}
__declspec(naked) void coop_thunk_gunreq()   // FUN_001d4f30 entry: 53 8B 5C 24 0C (push ebx; mov ebx, [esp+0xc]) re-executed
{
    __asm {
        pushad
        push dword ptr [esp + 0x28]          // hi
        push dword ptr [esp + 0x28]          // lo
        call coop_gunreq_check
        add esp, 8
        popad
        cmp dword ptr [g_gunreq_block], 0
        jne holdgun
        push ebx
        mov ebx, dword ptr [esp + 0xC]
        jmp dword ptr [g_gunreq_resume]
    holdgun:
        xor eax, eax
        ret 8
    }
}
__declspec(naked) void coop_thunk_pause_req()   // FUN_0020d400 entry: 51 8B 54 24 08 (push ecx; mov edx, [esp+8]) re-executed
{
    __asm {
        pushad
        push dword ptr [esp + 0x24]             // the game object (our caller's argument)
        call coop_pause_req
        add esp, 4
        popad
        push ecx
        mov edx, dword ptr [esp + 8]
        jmp dword ptr [g_preq_resume]
    }
}
// NO STOPPING HINTS (owner two-PC play 20261121: "the joiner had tutorial hints that would freeze his game and add a blur,
// both shouldn't be there ... could cause desync and most likely caused the crash on the joiner"). Joiner 291.7 - 302.2:
// a tutorial hint (PRESS A TO CONTINUE) stopped its whole game for 10.5 s - world, co-op step and all - then the co-op
// sync caught up in one frame (7 kills, forced spawns) and 3 s later the joiner crashed (0x69955). The HUD's hint code
// asks FUN_0012a900 whether a hint id is one of the 5 "stopping" hints (table 0x28AA80); yes = game +0x21098 = 3 (the
// game stops) + the blur (0x131c47..). In co-op it now always answers no: the hint shows as a normal on-screen tip that
// goes away by itself - no stop, no blur, on either player.
volatile uint32_t g_hint_resume;
__declspec(naked) void coop_thunk_hint()   // 0x12a900: B8 80 AA 28 00 (mov eax, 0x28aa80) re-executed
{
    __asm {
        cmp dword ptr [g_np_on], 0
        jne nostop
        mov eax, 0x0028AA80
        jmp dword ptr [g_hint_resume]
    nostop:
        xor al, al
        ret
    }
}
// pb4 diagnosis (owner two-PC play 20261121 on -91: "pause still hangs for some time"; host 1447.8: the menu's page
// 10.7 s late, bg1_shg.db reopened 127 times although the bank job was passed over 1674 times): while the pause menu is
// up, every loader slot this hook lets through (a slot that is pending and is NOT passed over) is logged once per
// slot / state / callback - its index, state bytes, callback, bytes read and file name.
volatile uint32_t g_ld_diag_slot, g_ld_diag_why;
extern "C" void coop_ld_diag(void)
{
    uint32_t sl = g_ld_diag_slot - 0x135;
    if (sl < 0x10000) return;
    uint8_t st[4] = {0};
    for (int i = 0; i < 4; i++) st[i] = *(volatile uint8_t *)(uintptr_t)(sl + 0x134 + i);
    if (!st[0] && !st[1] && !st[3]) return;   // not pending: nothing to report
    uint32_t cb = *(volatile uint32_t *)(uintptr_t)(sl + 0x110), rdn = *(volatile uint32_t *)(uintptr_t)(sl + 0x11C);
    static uint32_t seen[64]; static int ns, lines;
    uint32_t key = (sl & 0xFFFF) ^ (cb << 8) ^ (st[0] << 1) ^ (st[1] << 2) ^ (st[3] << 3) ^ ((rdn ? 1u : 0u) << 30) ^ (g_ld_diag_why << 28);
    for (int i = 0; i < ns; i++) if (seen[i] == key) return;
    if (ns < 64) seen[ns++] = key;
    if (lines++ >= 60) return;
    char name[48] = {0};
    for (int i = 0; i < 47; i++) { char c = *(volatile char *)(uintptr_t)(sl + 0x10 + i); if (!c) break; name[i] = (c >= 32 && c < 127) ? c : '?'; }
    logf("coop: pause loader: slot %08x (#%d) let through (%s) - read %u open %u done %u, callback %08x%s, %u bytes read, '%s'",
         sl, (int)((sl - *(volatile uint32_t *)(uintptr_t)0x002D45D8) / 0x13C), g_ld_diag_why == 1 ? "reading, not at its start" : g_ld_diag_why == 2 ? "not a sound-bank job" : "?",
         st[0], st[1], st[3], cb, cb == g_bank_cb ? " (sound bank)" : "", rdn, name);
}
__declspec(naked) void coop_thunk_loader()   // 0x1fbbc0: 8A 50 FF 84 D2 (mov dl, [eax-1]; test dl, dl) + 75 22
{
    __asm {
        mov dl, byte ptr [eax - 1]
        test dl, dl
        jne readcheck
        cmp dword ptr [g_bank_deny], 0
        je normal
        push ecx
        mov ecx, dword ptr [eax - 0x25]       // slot +0x110 (eax = slot + 0x135)
        cmp ecx, dword ptr [g_bank_cb]
        pop ecx
        jne normal
        lock inc dword ptr [g_bank_slot_skips]
        jmp dword ptr [g_ld_next]
    normal:
        cmp dword ptr [g_bank_deny], 0
        je normal2
        pushad
        mov dword ptr [g_ld_diag_slot], eax
        mov dword ptr [g_ld_diag_why], 2
        call coop_ld_diag
        popad
        mov dl, byte ptr [eax - 1]                // restore the flags the original test gave (dl = 0 here)
        test dl, dl
    normal2:
        jmp dword ptr [g_ld_cont]
    readcheck:   // pb3: the failing bank job sits in the READ state and starts over each tick (slot +0x11C = 0 bytes
                 // read, the file reopened) - at that point no read is in progress, so it can be passed over too
        cmp dword ptr [g_bank_deny], 0
        je reading
        push ecx
        mov ecx, dword ptr [eax - 0x25]       // slot +0x110: the job's callback
        cmp ecx, dword ptr [g_bank_cb]
        jne readpop
        cmp dword ptr [eax - 0x19], 0         // slot +0x11C: bytes read so far
        jne readpop
        pop ecx
        lock inc dword ptr [g_bank_slot_skips]
        jmp dword ptr [g_ld_next]
    readpop:
        pop ecx
        pushad
        mov dword ptr [g_ld_diag_slot], eax
        mov dword ptr [g_ld_diag_why], 1
        call coop_ld_diag
        popad
        mov dl, byte ptr [eax - 1]
        test dl, dl
    reading:
        jmp dword ptr [g_ld_read]
    }
}
bool coop_pause_menu_up()
{
    uint32_t S = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
    if (!(S >= 0x80000000 && S < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(S + 0x210C8) != 0)) return false;
    uint32_t fe = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D199C);
    const char *page = fe ? (const char *)(uintptr_t)(fe + 0x3840) : "";
    return _strnicmp(page, "PauseMenu", 9) == 0;
}
extern "C" void coop_bank_gate_check(void)
{
    static ULONGLONG start; static uint32_t skipped; static bool page_logged;
    bool up = g_np_on && coop_pause_menu_up();
    ULONGLONG now = GetTickCount64();
    if (up) {
        if (!start) { start = now; skipped = 0; page_logged = false; }
        skipped++;
        if (!page_logged && g_pse_open_ms >= start) {
            page_logged = true;
            logf("coop: pause: the menu's page was read %.2f s after the pause (sound banks on hold, the world runs)", (g_pse_open_ms - start) / 1000.0);
        }
    } else if (start) {
        logf("coop: pause: menu closed after %.1f s - sound-bank loads held %u times, a queued bank job passed over %u times; they run again",
             (now - start) / 1000.0, skipped, g_bank_slot_skips);
        g_bank_slot_skips = 0;
        start = 0;
    }
    g_bank_deny = up ? 1 : 0;
}
__declspec(naked) void coop_thunk_bank()
{
    __asm {
        pushad
        call coop_bank_gate_check
        popad
        cmp dword ptr [g_bank_deny], 0
        jne skipbank
        sub esp, 0x118
        jmp dword ptr [g_bank_resume]
    skipbank:
        ret 4
    }
}
__declspec(naked) void coop_thunk_world()
{
    __asm {
        cmp dword ptr [g_np_on], 0
        je plain
        push ecx
        mov ecx, dword ptr ds:[0x002D45F0]
        test ecx, ecx
        je plainpop
        cmp byte ptr [ecx + 0x210C8], 0
        je plainpop
        mov byte ptr [ecx + 0x210C8], 0
        pop ecx
        inc dword ptr [g_np_runs]
        call dword ptr [g_np_world_fn]
        push ecx
        mov ecx, dword ptr ds:[0x002D45F0]
        mov byte ptr [ecx + 0x210C8], 1
        pop ecx
        ret
    plainpop:
        pop ecx
    plain:
        jmp dword ptr [g_np_world_fn]
    }
}
// RESTART RULE (owner: "only the host has the capacity to restart the mission, the joiner can only quit"). The
// front end's command table ([*0x2D199C]: {name hash, handler} x 0x6E) - pause menu: RestartLevel FUN_00124250,
// QuitLevel FUN_00124850; mission failed screen: RestartMission FUN_00124190, ContinueMission FUN_001240d0,
// QuitFromMissionFailed FUN_00124750 (all void(), RET). JOINER: the three restarts do nothing (quit works).
// HOST: a restart first tells the joiner ("CLRT" {which}, 3x), whose copy then runs the same handler.
// The joiner's packet loop runs inside the player update (not on the failed screen) -> coop_fe_poll reads
// "CLRT" / "CLMF" from the front end update FUN_00124330 while the world has not stepped for 0.5 s.
volatile uint32_t g_rr_resume[3], g_rr_which, g_rr_skip, g_rr_replay;
const char *k_rt_name[3] = {"RestartLevel (pause)", "RestartMission (failed)", "ContinueMission (failed)"};
extern "C" void coop_rt_check(void)
{
    g_rr_skip = 0;
    if (!g_cfg.coop_role || g_rr_replay) return;
    int w = (int)g_rr_which;
    if (g_cfg.coop_role == 2) { g_rr_skip = 1; logf("coop: restart rule: JOINER chose %s - only the host can restart", k_rt_name[w]); return; }
    static uint32_t seq;
    // CONTINUE FROM THE SAME CHECKPOINT (owner 20261219: "the continue mission seems to load the checkpoint for the joiner but
    // the joiner doesn't quite catch up to the host"): the game's CONTINUE restarts each copy at ITS OWN last checkpoint
    // (0x2A7EDC) - a joiner who joined late, or whose world was a part behind when the host passed a checkpoint, kept an
    // older one and came back sections behind the host. The host's CONTINUE now carries its checkpoint (the snapshot the
    // co-op host keeps for hot joiners, checkpoints.cpp); the joiner whose own checkpoint differs restarts at the host's.
    struct { uint32_t magic, which, seq, n; uint8_t snap[1400]; } m;
    m.magic = 0x54524C43; m.which = (uint32_t)w; m.seq = ++seq + (uint32_t)(GetTickCount64() & 0xFFFF0000u); m.n = 0;
    if (w == 2) {
        std::vector<uint8_t> blob;
        if (checkpoints_coop_pack(blob) && blob.size() <= sizeof m.snap) { memcpy(m.snap, blob.data(), blob.size()); m.n = (uint32_t)blob.size(); }
        logf("coop: restart rule: CONTINUE - our checkpoint %d goes with it (%u bytes)", *(volatile int32_t *)(uintptr_t)0x002A7EDC, m.n);
    }
    for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&m, 16 + (int)m.n, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    logf("coop: restart rule: HOST chose %s -> the joiner restarts too", k_rt_name[w]);
    coop_restart_reset();
}
__declspec(naked) void coop_thunk_rt0()   // FUN_00124250: 8B 0D E4 12 2D 00
{
    __asm {
        pushad
        mov dword ptr [g_rr_which], 0
        call coop_rt_check
        popad
        cmp dword ptr [g_rr_skip], 0
        jne skip0
        mov ecx, dword ptr ds:[0x002D12E4]
        jmp dword ptr [g_rr_resume + 0]
    skip0:
        ret
    }
}
__declspec(naked) void coop_thunk_rt1()   // FUN_00124190: 53 56 8B 35 9C 19 2D 00
{
    __asm {
        pushad
        mov dword ptr [g_rr_which], 1
        call coop_rt_check
        popad
        cmp dword ptr [g_rr_skip], 0
        jne skip1
        push ebx
        push esi
        mov esi, dword ptr ds:[0x002D199C]
        jmp dword ptr [g_rr_resume + 4]
    skip1:
        ret
    }
}
__declspec(naked) void coop_thunk_rt2()   // FUN_001240d0: 56 8B 35 9C 19 2D 00
{
    __asm {
        pushad
        mov dword ptr [g_rr_which], 2
        call coop_rt_check
        popad
        cmp dword ptr [g_rr_skip], 0
        jne skip2
        push esi
        mov esi, dword ptr ds:[0x002D199C]
        jmp dword ptr [g_rr_resume + 8]
    skip2:
        ret
    }
}
void install_restart_rule(void)
{
    struct { uint32_t va; uint8_t k[8]; int len; void *th; } site[3] = {
        {0x00124250, {0x8B, 0x0D, 0xE4, 0x12, 0x2D, 0x00}, 6, (void *)coop_thunk_rt0},
        {0x00124190, {0x53, 0x56, 0x8B, 0x35, 0x9C, 0x19, 0x2D, 0x00}, 8, (void *)coop_thunk_rt1},
        {0x001240D0, {0x56, 0x8B, 0x35, 0x9C, 0x19, 0x2D, 0x00}, 7, (void *)coop_thunk_rt2}};
    for (int i = 0; i < 3; i++) if (memcmp((void *)(uintptr_t)xbe_va(site[i].va), site[i].k, site[i].len) != 0) { logf("coop: restart rule: %08x mismatch - not installed", site[i].va); return; }
    for (int i = 0; i < 3; i++) {
        uint32_t a = xbe_va(site[i].va); auto *c = (uint8_t *)(uintptr_t)a;
        g_rr_resume[i] = a + site[i].len;
        c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)site[i].th - (a + 5)); memcpy(c + 1, &rel, 4);
        for (int k = 5; k < site[i].len; k++) c[k] = 0x90;
    }
    logf("coop: restart rule installed (joiner: no restart; host restart -> joiner restarts too)");
}
// a restart begins: nobody is downed any more and the mission is no longer failed (mf7: the flags survived
// the reload -> both still "downed" -> the failed screen came straight back)
static uint64_t g_peer_spect_ms, g_hot_go_ms;   // the hot join spectator (below)
static int g_pg_parked;                         // the parked clone (below)
void coop_restart_reset(void)
{
    g_coop_downed = 0; g_coop_peer_downed = 0; g_coop_bled = 0; g_coop_revive_prog = 0; g_coop_peer_revive = 0;
    extern volatile uint32_t g_coop_mission_failed; g_coop_mission_failed = 0;
    uint32_t S = *(volatile uint32_t *)(uintptr_t)0x002D45F0, cur = 0;
    if (S >= 0x80000000 && S < 0x84000000 && coop_safe_copy(&cur, S + 0x21070, 4) && cur >= 0x80000000 && cur < 0x84000000)
        *(volatile uint32_t *)(uintptr_t)(cur + 0xC) &= ~1u;
    logf("coop: restart: downed / mission failed state cleared");
    coop_pup_release_all("restart");
    // owner (two-PC play 20261208 on -183): "if a joiner hot joins and the host dies then restarts the mission, the joiner is
    // still stuck in spectating" - the go waits for a checkpoint / an objective that a restart takes back to the start. A
    // restart (pause RESTART, the failed screen's RESTART / CONTINUE; both roles run this) brings both players in: the joiner's
    // spectating ends where the restart puts it, the host stops treating it as a spectator.
    if (g_hot_spect) {
        g_hot_spect = 0;
        strncpy(g_coop_info_msg, "YOU JOINED THE GAME", sizeof g_coop_info_msg - 1);
        g_coop_info_msg_until = GetTickCount64() + 5000;
        logf("coop: HOT JOIN: a restart - spectating ends, we play from the restart");
    }
    if (g_peer_spect_ms || g_hot_go_ms) { g_peer_spect_ms = 0; g_hot_go_ms = 0; g_pg_parked = 0; logf("coop: HOT JOIN: a restart - the spectating joiner plays from the restart too"); }
    coop_journal_clear("restart");
    coop_jcu_end("a restart");
    coop_sync_flush("restart");
    coop_out_pose_end(0); coop_out_pose_end(1);
    g_out_pose_block_until = GetTickCount64() + 3000;   // the partner's last "out" packets are still on the way   // the OUT poses end now, while their bodies still live (the clip lock let go)
    // rs4 (owner two-PC play 20261122: "the host restarted the game from the pause menu only to be stuck in the loading
    // screen"): RestartLevel leaves the pause menu without the game's unpause request, so the menu-only pause's input
    // block stayed on - and the gun hold kept the restart's gun load waiting for ever. A restart ends the pause.
    uint32_t I = *(volatile uint32_t *)(uintptr_t)0x002D45E8;
    if (I >= 0x80000000 && I < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(I + 0xAEC)) {
        *(volatile uint8_t *)(uintptr_t)(I + 0xAEC) = 0;
        logf("coop: restart: the pause menu's input block is cleared (the restart left the menu)");
    }
}

void coop_rt_apply(uint32_t which, uint32_t seq, const uint8_t *snap, int snap_len)   // joiner: the host restarted
{
    static uint32_t last = 0xFFFFFFFF;
    if (g_cfg.coop_role != 2 || which > 2 || seq == last) return;   // mf5: the 3 copies restarted 3 times
    last = seq;
    static const uint32_t va[3] = {0x00124250, 0x00124190, 0x001240D0};
    logf("coop: restart rule: the HOST restarted (%s) -> restarting here", k_rt_name[which]);
    if (which == 2) checkpoints_coop_continue(snap, snap_len > 0 ? (size_t)snap_len : 0);   // the host's checkpoint, if ours differs
    coop_restart_reset();
    g_rr_replay = 1; ((rt_fn)(uintptr_t)xbe_va(va[which]))(); g_rr_replay = 0;
}
// MISSION FAILED (owner: "if both players are downed it is a mission failed"). The session's game state
// (*0x2D45F0 +0x21070) during play is the play state (+0x20F78, vt 00295338); its update FUN_0020eb60 reads
// flags at state+0xC: bit 1 -> the FAILED overlay (session+0x2103C, vt 002952F4, enter FUN_0020c630 =
// "MissionFailed" screen: RestartMission / ContinueMission / QuitFromMissionFailed), bit 2 -> +0x2104C. HOST:
// both players downed for 1.5 s -> set bit 1 on its state and tell the joiner ("CLMF", 3x), who does the same.
// The failed screen's restarts follow the restart rule (host only, the joiner follows).
// Test: COOP_HOST_DOWN_AT=<sec> downs the host once (the joiner's --downed-at downs the joiner).
volatile uint32_t g_coop_mission_failed;   // set at the failure, cleared with the level reset
void coop_set_mission_failed(const char *why)
{
    g_coop_mission_failed = 1;
    uint32_t S = *(volatile uint32_t *)(uintptr_t)0x002D45F0, cur = 0;
    if (S < 0x80000000 || S >= 0x84000000 || !coop_safe_copy(&cur, S + 0x21070, 4) || cur < 0x80000000 || cur >= 0x84000000) return;
    uint32_t vt = 0; coop_safe_copy(&vt, cur, 4);
    *(volatile uint32_t *)(uintptr_t)(cur + 0xC) |= 1;
    logf("coop: MISSION FAILED (%s): state %08x (+%05X, vt %08x) flags +0xC |= 1", why, cur, cur - S, vt);
}
void coop_mission_fail_step(uint32_t obj)
{
    if (!g_cfg.coop_role || !g_cfg.coop_downed) return;
    {   // COOP_HOST_DOWN_AT=<sec> (test, host): down our player once
        static int hd = -2;
        if (hd == -2) { char e[16] = {0}; hd = GetEnvironmentVariableA("COOP_HOST_DOWN_AT", e, sizeof e) ? atoi(e) : -1; }
        if (hd > 0 && g_cfg.coop_role == 1 && !g_coop_downed && g_coop_t0 && GetTickCount64() - g_coop_t0 >= (uint64_t)hd * 1000 && obj >= 0x80000000) {
            hd = -1; logf("coop: host down test at %d s", (int)((GetTickCount64() - g_coop_t0) / 1000));
            extern volatile uint32_t g_pd_fn;
            if (!g_pd_fn) g_pd_fn = xbe_va(0x001ED990);   // the player damage fn (set on the joiner by coop_hit_apply only)
            coop_downed_test_fire(obj);
        }
    }
    if (g_cfg.coop_role != 1) return;
    static uint64_t both_since; static int sent;
    bool both = g_coop_downed && ((g_coop_peer_downed && g_coop_host_ms && GetTickCount64() - g_coop_host_ms < 2000) || g_partner_gone || coop_peer_spectating());
    if (!both) { both_since = 0; sent = 0; return; }
    if (!both_since) { both_since = GetTickCount64(); logf(g_partner_gone ? "coop: DOWNED with no partner (playing alone) - mission failed in 1.5 s" : "coop: BOTH players downed - mission failed in 1.5 s"); }
    if (sent || GetTickCount64() - both_since < 1500) return;
    sent = 1;
    struct { uint32_t magic; } m = {0x464D4C43};
    for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&m, sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
    coop_set_mission_failed(g_partner_gone ? "downed with no partner" : "both players downed");
}
void coop_mf_apply(void)
{
    static uint64_t last;
    if (g_cfg.coop_role != 2 || GetTickCount64() - last < 3000) return;   // the 3 copies of the packet count once
    last = GetTickCount64();
    coop_set_mission_failed("the host says both players are downed");
}
// STATE SCAN (diagnostic, the mission-failed state object): session(*0x2D45F0) dwords that are game-state vtables
void coop_state_scan(void)
{
    static int done;
    if (done || g_cfg.coop_role != 1 || !g_coop_t0 || GetTickCount64() - g_coop_t0 < 70000) return;
    done = 1;
    uint32_t S = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
    char b[700]; int bp = 0; b[0] = 0;
    for (uint32_t o = 0x20000; o < 0x21200 && bp < 650; o += 4) {
        uint32_t v = 0; coop_safe_copy(&v, S + o, 4);
        if (v >= 0x00294000 && v < 0x00296000) { uint32_t e3 = 0; coop_safe_copy(&e3, v + 0xC, 4); bp += snprintf(b + bp, sizeof b - bp, " +%05X vt %08x(+C %08x)", o, v, e3); }
    }
    uint32_t cur = 0; coop_safe_copy(&cur, S + 0x21070, 4);
    logf("coop: state scan: session %08x current state %08x (+%05X):%s", S, cur, cur - S, b);
}
bool coop_game_paused(void);
// called by coop_on_player_update (the bridge) every frame: skip the game's player update while paused in co-op
void coop_pause_gate()
{
    bool p = g_cfg.coop_role && coop_game_paused();
    if (p != (g_skip_player != 0)) logf("coop: pause: the pause menu is %s - our player's update %s", p ? "OPEN" : "closed", p ? "is held (no move / fire / throw)" : "runs again");
    g_skip_player = p ? 1 : 0;
    // pm1 (owner 20261206: "players can still move while bringing up the pause menu"): holding the player's update left
    // its last movement request in the player's controller (= our body's link +0x324: +0x20 speed 4.50, +0x60 direction) -
    // a player running when the menu opened ran on at 4.5 m/s under the menu (test w4/w5: 4.6 m into a wall). While the
    // menu is up the requested speed is zeroed every frame (w7: stopped at once, START closed the menu, walking resumed);
    // the update writes a fresh one once it runs again.
    static uint64_t pm_lt; static int pm_n;
    if (!p) pm_n = 0;
    if (p) {
        uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0, L = 0;
        if (R >= 0x80000000 && R < 0x84000000 && coop_safe_copy(&me, R + 0x22980, 4) && me >= 0x80000000 && me < 0x84000000 &&
            coop_safe_copy(&L, me + 0x324, 4) && L >= 0x80000000 && L < 0x84000000) {
            volatile float *c = (volatile float *)(uintptr_t)L;
            c[0x20 / 4] = 0.0f;   // the requested speed only (zeroing more of the controller - +0x41 / +0x60.. - kept START from closing the menu)
            uint64_t now = GetTickCount64();
            if (pm_n < 6 && now - pm_lt >= 250) {   // the first 1.5 s of each menu: where we stand
                float f[3] = {0, 0, 0}; coop_safe_copy(f, me + 0xA0, 12);
                pm_lt = now; pm_n++;
                logf("coop: pause: menu up - our feet %.3f %.3f %.3f (movement request zeroed, controller %08x)", f[0], f[1], f[2], L);
            }
        }
    }
}
bool coop_game_paused(void)   // the in-level pause menu is open (input layer: no mouse-look while it is)
{
    uint32_t I = *(volatile uint32_t *)(uintptr_t)0x002D45E8;
    return g_np_on && I >= 0x80000000 && I < 0x84000000 && *(volatile uint8_t *)(uintptr_t)(I + 0xAEC) != 0;
}
void install_no_pause(void)
{
    char e[8] = {0};
    if (GetEnvironmentVariableA("COOP_NO_PAUSE", e, sizeof e) && e[0] == '0') { logf("coop: no-pause: OFF (COOP_NO_PAUSE=0)"); return; }
    uint32_t site = xbe_va(0x0020F7FF), fn = xbe_va(0x001F1080);
    auto *c = (uint8_t *)(uintptr_t)site;
    int32_t cur = 0; memcpy(&cur, c + 1, 4);
    if (c[0] != 0xE8 || site + 5 + cur != fn) { logf("coop: no-pause: 0020f7ff is not a call to FUN_001f1080 - not installed"); return; }
    g_np_world_fn = fn;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_world - (site + 5));
    memcpy(c + 1, &rel, 4);
    g_np_on = 1;
    logf("coop: no-pause installed at 0x20f7ff (the world update runs under the in-level pause menu)");
    {   // no stopping hints (see coop_thunk_hint)
        static const uint8_t kHint[5] = {0xB8, 0x80, 0xAA, 0x28, 0x00};
        uint32_t hsite = xbe_va(0x0012A900);
        auto *hc = (uint8_t *)(uintptr_t)hsite;
        if (memcmp(hc, kHint, 5) != 0) logf("coop: no stopping hints: 0x12a900 is not mov eax, 0x28aa80 - not installed");
        else {
            g_hint_resume = hsite + 5;
            int32_t r4 = (int32_t)((uintptr_t)coop_thunk_hint - (hsite + 5));
            hc[0] = 0xE9; memcpy(hc + 1, &r4, 4);
            logf("coop: no stopping hints installed at 0x12a900 (tutorial hints show as tips - no game stop, no blur)");
        }
    }
    {   // MENU-ONLY PAUSE (see coop_thunk_pause_req); the earlier sound-bank gate / loader skip are no longer installed
        char e[8] = {0};
        if (GetEnvironmentVariableA("COOP_MENU_PAUSE", e, sizeof e) && e[0] == '0') { logf("coop: menu-only pause: OFF (COOP_MENU_PAUSE=0)"); }
        else {
            static const uint8_t kPr[5] = {0x51, 0x8B, 0x54, 0x24, 0x08};
            uint32_t ps = xbe_va(0x0020D400);
            auto *pc = (uint8_t *)(uintptr_t)ps;
            if (memcmp(pc, kPr, 5) != 0) logf("coop: menu-only pause: 0x20d400 is not push ecx; mov edx, [esp+8] - not installed");
            else {
                g_preq_resume = ps + 5;
                int32_t r5 = (int32_t)((uintptr_t)coop_thunk_pause_req - (ps + 5));
                pc[0] = 0xE9; memcpy(pc + 1, &r5, 4);
                logf("coop: menu-only pause installed at 0x20d400 (the pause key opens the menu; the game is not paused)");
                static const uint8_t kGr[5] = {0x53, 0x8B, 0x5C, 0x24, 0x0C};
                uint32_t gs = xbe_va(0x001D4F30);
                auto *gc = (uint8_t *)(uintptr_t)gs;
                if (memcmp(gc, kGr, 5) != 0) logf("coop: gun hold: 0x1d4f30 is not push ebx; mov ebx, [esp+0xc] - not installed");
                else {
                    g_gunreq_resume = gs + 5;
                    int32_t r6 = (int32_t)((uintptr_t)coop_thunk_gunreq - (gs + 5));
                    gc[0] = 0xE9; memcpy(gc + 1, &r6, 4);
                    logf("coop: gun hold installed at 0x1d4f30 (no gun reload while the pause menu is up)");
                }
            }
        }
    }
}
// AGENT LIST GUARD (mf6 joiner crash 0x195e61 at the RESTART reload): FUN_001abd30 (level unload) runs
// FUN_00195e00 on each of the 16 brains; a brain whose +0x134 says "in the agent list" (1 / 2) is unlinked
// from the list at registry+0x1298 (next at +4) - on the joiner that list was EMPTY (head 0) while a puppet's
// brain still claimed membership, and the walk read [0+4]. Patch at 0x195e61 (39 48 04 74 0E = cmp [eax+4],
// ecx; je 0x195e74): an empty list skips to the function's own exit path 0x195e87.
volatile uint32_t g_al_found, g_al_next, g_al_exit, g_al_hits;
void coop_as_set(const char *path, const char *value)
{
    if (!g_asv_fn) g_asv_fn = xbe_va(0x00101790);
    g_asv_path = (uint32_t)(uintptr_t)path; g_asv_val = (uint32_t)(uintptr_t)value;
    coop_thunk_as_setvar();
}
// hide157: hiding _level1/_level2 did NOT hide the HUD and gating FUN_00177000 did NOT
// hide the gun. skip158 (--skip-caller, one candidate per stage, frames inspected):
//   caller 0x1EE981 -> the GUN + ARMS vanish (HUD, world intact): the call at 0x1EE97C =
//     FUN_00176f60 (bucket flush, plain RET, ESI = *0x2D67F4 + 0xCAE4, flag byte 0x2F3C44
//     set around it) = the first-person viewmodel bucket.
//   caller 0x000DA507 -> the HUD vanishes (gun intact): FUN_000da4b0 (HUD movie draw).
//     In gameplay the frame driver is FUN_0020ba30: CALL FUN_00129340 at 0x20BAA5 (the
//     0x20BC21 site in FUN_0020bbc0 is the other driver - why hide156 changed nothing).
// ---- GAME-FONT TEXT probe: the HUD message box element (FUN_0013b9f0 builds each UI
// layer i at ui + i*0xA8, ui = *0x2D12E4; FUN_001340c0 initialises *(layer + 0x20) =
// the HUD_messagebox element: +0x80 text ptr -> +0xB4 wide buffer, +0x78 timer (> 0 =
// shown, FUN_00130bd0 counts it down, fade over +0x7C), +0x60/+0x68 position).
uint32_t coop_msgbox(void)
{
    uint32_t ui = *(volatile uint32_t *)(uintptr_t)0x2D12E4;
    if (ui < 0x80000000 || ui >= 0x84000000) return 0;
    // msg164: *(ui + 0x20) shares the class but its +0x2A0.. hint fields read 0xCCCC (not
    // that object). The HINT box = *(ui + 0x18): FUN_0013b9f0 inits it with FUN_0012a230
    // (which writes +0x3B0 = 0, the hint state).
    uint32_t e = *(volatile uint32_t *)(uintptr_t)(ui + 0x18);
    if (e < 0x80000000 || e >= 0x84000000) return 0;
    if (*(volatile uint16_t *)(uintptr_t)(e + 0x2A4) > 4) return 0;   // sanity: queue count 0..4
    return e;
}
void coop_msgbox_text(const char *text, float seconds)
{
    uint32_t e = coop_msgbox();
    if (!e) return;
    static int dumped;
    if (!dumped++) {
        char buf[1200]; int o = 0;
        for (int k = 0; k < 0x100 && o < 1150; k += 4)
            o += snprintf(buf + o, sizeof buf - o, "%s%08x", (k % 32) ? " " : "\n   ", *(volatile uint32_t *)(uintptr_t)(e + k));
        logf("coop: msgbox element %08x (ui %08x):%s", e, *(volatile uint32_t *)(uintptr_t)0x2D12E4, buf);
    }
    volatile uint16_t *w = (volatile uint16_t *)(uintptr_t)(e + 0xB4);
    int i = 0;
    for (; text[i] && i < 120; i++) w[i] = (uint16_t)(unsigned char)text[i];
    w[i] = 0;
    *(volatile uint32_t *)(uintptr_t)(e + 0x80) = e + 0xB4;
    *(volatile float *)(uintptr_t)(e + 0x78) = seconds;
    if (*(volatile float *)(uintptr_t)(e + 0x7C) < seconds) *(volatile float *)(uintptr_t)(e + 0x7C) = seconds;
}

// ---- CO-OP MESSAGES IN THE GAME'S OWN HINT BOX (game font). msg163: writing the box
// buffer alone shows nothing - the box runs its own state machine (FUN_00129d80, vtable
// slot 7 of the message box class 0x290F34): queue ring +0x250 (4 ids), index +0x2A0,
// count +0x2A4; state +0x3B0 0 = build text (loc "HINT_INGAME_%d" -> obj+0x140) ->
// 1 fade in -> 2 hold -> 3 dequeue. The text is post-processed by FUN_00113bf0(obj+0x140)
// at 0x129EB2 (push EDI; call) - that CALL is re-pointed to coop_thunk_hinttext, which
// writes our wide text into the buffer when a co-op message is wanted, then runs the
// original. coop_hint_tick re-queues a hint (id 1) whenever the box's queue is empty.
const char *volatile g_hint_text;   // the wanted co-op message (null = none)
volatile uint32_t g_hint_buf, g_orig_hinttext;
extern "C" void coop_on_hinttext(void)
{
    const char *t = g_hint_text;
    if (!t || g_hint_buf < 0x10000) return;
    volatile uint16_t *w = (volatile uint16_t *)(uintptr_t)g_hint_buf;
    int i = 0;
    for (; t[i] && i < 0x70; i++) w[i] = (uint16_t)(unsigned char)t[i];
    w[i] = 0;
    static int ln;
    if (ln++ < 6) logf("coop: hint box text -> \"%s\"", t);
}
__declspec(naked) void coop_thunk_hinttext()
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 0x24]      // our caller's arg = the text buffer
        mov dword ptr [g_hint_buf], eax
        call coop_on_hinttext
        popad
        jmp dword ptr [g_orig_hinttext]       // FUN_00113bf0 (cdecl, caller cleans)
    }
}
void coop_hint_tick(const char *want)
{
    g_hint_text = want;
    uint32_t e = coop_msgbox();
    if (!want || !e) return;
    volatile uint16_t *count = (volatile uint16_t *)(uintptr_t)(e + 0x2A4);
    volatile uint16_t *idx = (volatile uint16_t *)(uintptr_t)(e + 0x2A0);
    static uint64_t dl;
    if (GetTickCount64() - dl > 1000) {
        dl = GetTickCount64();
        logf("coop: hint box %08x: count %u idx %u ids %d %d %d %d active %u state %d t %.2f vt7 %08x",
             e, *count, *idx, *(volatile int32_t *)(uintptr_t)(e + 0x250), *(volatile int32_t *)(uintptr_t)(e + 0x254),
             *(volatile int32_t *)(uintptr_t)(e + 0x258), *(volatile int32_t *)(uintptr_t)(e + 0x25C),
             *(volatile uint8_t *)(uintptr_t)(e + 0x3A9), *(volatile int32_t *)(uintptr_t)(e + 0x3B0),
             *(volatile float *)(uintptr_t)(e + 0x3AC), *(volatile uint32_t *)(uintptr_t)(*(volatile uint32_t *)(uintptr_t)e + 0x1C));
    }
    if (*(volatile int32_t *)(uintptr_t)(e + 0x3B0) == 2) {   // dump the two text nodes once while held
        static int nd;
        if (!nd++) {
            char buf[2400]; int o = 0;
            for (int k = 0; k < 0x140 && o < 2300; k += 4)
                o += snprintf(buf + o, sizeof buf - o, "%s%g", (k % 32) ? " " : "\n   ", *(volatile float *)(uintptr_t)(e + k));
            logf("coop: hint box nodes (floats, +0x00..+0x13C):%s", buf);
        }
    }
    if (*count != 0) return;                                  // a hint is queued / showing
    uint32_t slot = (*idx + *count) & 3;
    *(volatile int32_t *)(uintptr_t)(e + 0x250 + 4 * slot) = 1;   // any valid hint id: its text is replaced
    *count = (uint16_t)(*count + 1);
    static int ln;
    if (ln++ < 6) logf("coop: hint box: queued a co-op message (\"%s\")", want);
}
void coop_send_intro_skip()
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m = 0x54494C43;   // "CLIT"
    for (int i = 0; i < 3; i++) sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
// sk7: "CLSA" = we skipped on BOTH presses. A partner that still waits for our press (it can have reached it before its own
// wait began) completes; anything else ignores it, so no request lingers into the next movie.
bool coop_skip_waiting();   // fe/coop_menu.cpp
void coop_send_skip_done()
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m = 0x41534C43;   // "CLSA"
    for (int i = 0; i < 3; i++) sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_send_skip()
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m = 0x4B534C43;
    for (int i = 0; i < 3; i++) sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}

// SESSION END (owner, day 15: "if a player quits the session, the co-op session ends for both players and they are
// brought back to the main menu with a message explaining the reason"). "CLQT" (x5) = this player left: the pause
// menu's QuitLevel (fe/coop_menu.cpp), LEAVE LOBBY / Back in a lobby after a mission, or the window closing
// (request_exit -> coop_on_exit). The partner: in a level it quits it through the game's own QuitLevel handler
// (0x124850, what the pause menu runs); a level with no partner state for 20 s ends the same way (connection lost).
// Then co-op goes off on this copy (a new lobby can start again) and the menus go to the title with the message
// (fe/coop_menu.cpp coop_menu_session_ended).
char g_coop_end_msg[96];
volatile unsigned long long g_coop_end_msg_until;
volatile int g_quit_in;      // 1 = the partner's CLQT came
bool g_session_over;
void coop_send_quit()
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m = 0x54514C43;
    for (int i = 0; i < 5; i++) sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
bool coop_in_mission()
{
    uint32_t go = *(volatile uint32_t *)(uintptr_t)0x002D45F0;
    if (go < 0x80000000 || go >= 0x84000000) return false;
    return *(volatile uint32_t *)(uintptr_t)(go + 0x21070) == go + 0x20F78;
}
void coop_on_exit()
{
    coop_tl_dump("window closes");
    coop_hr_log("window closes");
    if (g_cfg.coop_role && !g_session_over) { logf("coop: session: this window closes - telling the partner (CLQT)"); coop_send_quit(); }
}
void coop_quit_recv()
{
    if (!g_cfg.coop_role || g_session_over || g_quit_in) return;
    g_quit_in = 1;
    logf("coop: session: the partner LEFT the co-op session (CLQT)");
}
static void coop_off();   // below: co-op off on this copy
void coop_session_end(int reason)
{
    if (g_session_over || !g_cfg.coop_role) return;
    g_session_over = true;
    g_partner_gone = 0; g_coop_hot_join = 0; g_hot_wait_ms = 0; g_hot_spect = 0; coop_jcu_end("the session ends");
    // owner (two-PC play 20261130 on -132): the menus kept the DOWNED banner of a player who was down when the mission was
    // left - nobody is downed once the session is over
    g_coop_downed = 0; g_coop_peer_downed = 0; g_coop_bled = 0; g_coop_revive_prog = 0; g_coop_peer_revive = 0;
    if (coop_in_mission()) g_coop_teardown = 1;   // a level is being quit (pause QUIT, the partner left): no AI update until the next load
    coop_sync_flush("session end / quit");
    coop_pup_release_all("session end / quit");   // owner 20261207: "does the prop-sync also flush when you quit the game ... finished a level"
    {   // rs5: a quit from the pause menu leaves it without the unpause request too - drop the menu-only pause's input block
        uint32_t I = *(volatile uint32_t *)(uintptr_t)0x002D45E8;
        if (I >= 0x80000000 && I < 0x84000000) *(volatile uint8_t *)(uintptr_t)(I + 0xAEC) = 0;
    }
    if (reason == 0) coop_send_quit();
    const char *msg = reason == 0 ? "YOU LEFT THE CO-OP SESSION" : reason == 1 ? "YOUR PARTNER LEFT THE CO-OP SESSION" : "CONNECTION TO YOUR PARTNER LOST";
    strncpy(g_coop_end_msg, msg, sizeof g_coop_end_msg - 1);
    g_coop_end_msg_until = GetTickCount64() + 12000;
    logf("coop: session: ENDED (%s) - co-op off on this copy, back to the title", msg);
    coop_off();
    coop_menu_session_ended(reason);
}
// BACK FROM MISSION SELECT (owner 20261220: "on the host coop lobby when pressing start mission it goes directly to the
// mission selection menu but if the host decide to go back, its goes to the game main menu instead of the host lobby"):
// START MISSION (host) / CLAC (joiner) turned co-op on; the host's Back before a mission is picked undoes that on both
// copies (fe/coop_menu.cpp, "CLCN") - co-op off with no CLQT (nobody left: both players are still in the lobby) and no
// session-end message. A lobby after a mission (the session was already on) keeps it on: fe/coop_menu.cpp does not call this.
void coop_deactivate(const char *why)
{
    if (!g_cfg.coop_role) return;
    g_partner_gone = 0; g_coop_hot_join = 0; g_hot_wait_ms = 0; g_hot_spect = 0;
    g_coop_downed = 0; g_coop_peer_downed = 0; g_coop_bled = 0; g_coop_revive_prog = 0; g_coop_peer_revive = 0;
    g_quit_in = 0;
    logf("coop: session: co-op off on this copy (%s) - no message to the partner, the lobby goes on", why);
    coop_off();
}
// co-op off on this copy (a new lobby can activate again; the hooks stay, they test the role)
static void coop_off()
{
    g_cfg.coop_role = 0;
    g_coop_clone = 0; g_p13_on = 0; g_cfg.coop_clone = false;
    cheats_apply();   // 0.4.0 merge: the solo cheats come back
    g_coop_marker_on = 0;
    g_coop_exit_ui = 0; g_coop_load_ui = 0;
    if (g_coop_sock != INVALID_SOCKET) { closesocket(g_coop_sock); g_coop_sock = INVALID_SOCKET; }
    if (g_coop_listens != INVALID_SOCKET) { closesocket(g_coop_listens); g_coop_listens = INVALID_SOCKET; }
    g_coop_host_ms = 0;
}
// RETURN TO LOBBY (owner 20261205: "add a Return to Lobby option in the pause menu and in the mission failed menu"): the
// row (fe/pages.cpp, co-op only) calls PCCoop(50) -> coop_return_to_lobby(0): "CLRL" (x5) to the partner, then this copy
// leaves the mission with the game's own handler - QuitLevel FUN_00124850 from the pause menu, QuitFromMissionFailed
// FUN_00124750 on the mission failed screen - and the menus open the lobby instead of the title (coop_menu_after_mission:
// the host's lobby with the same code, the joiner rejoins it, as after the results). The session stays on (role, sockets).
// The partner: its play tick (coop_quit_step) or, on the mission failed screen, its menu poll does the same with the
// partner flag. Cleared at every mission start (coop_return_reset from coop_activate).
void coop_exit_reset();   // below (the shared level exit)
volatile int g_rl_in;     // the partner's CLRL came
static bool g_rl_done;    // this mission already returns to the lobby
void coop_send_return()
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m = 0x4C524C43;   // "CLRL"
    for (int i = 0; i < 5; i++) sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_return_recv()
{
    if (g_cfg.coop_role != 2 || g_session_over || g_rl_in || g_rl_done) return;   // the host decides (owner 20261206)
    g_rl_in = 1;
    logf("coop: return to lobby: the partner chose RETURN TO LOBBY (CLRL)");
}
void coop_return_reset() { g_rl_in = 0; g_rl_done = false; }
void coop_return_to_lobby(int partner)
{
    if (!g_cfg.coop_role || g_session_over || g_rl_done) return;
    if (!partner && g_cfg.coop_role != 1) { logf("coop: return to lobby: only the host can choose it - ignored"); return; }   // owner 20261206
    if (!coop_in_mission()) { logf("coop: return to lobby: not in a mission - nothing to leave"); g_rl_in = 0; return; }
    g_rl_done = true; g_rl_in = 0;
    bool failed = g_coop_mission_failed != 0;
    if (!partner) coop_send_return();
    logf("coop: return to lobby: %s - both players leave the mission for the lobby (from the %s)", partner ? "the partner chose it" : "we chose it",
         failed ? "mission failed screen" : "pause menu");
    g_coop_downed = 0; g_coop_peer_downed = 0; g_coop_bled = 0; g_coop_revive_prog = 0; g_coop_peer_revive = 0;
    g_coop_teardown = 1;   // no AI update / weapon re-arm while the level is torn down (as the session-end quit)
    coop_sync_flush("RETURN TO LOBBY");
    coop_pup_release_all("RETURN TO LOBBY");
    {   // rs5: leaving from the pause menu skips the unpause request - drop the menu-only pause's input block
        uint32_t I = *(volatile uint32_t *)(uintptr_t)0x002D45E8;
        if (I >= 0x80000000 && I < 0x84000000) *(volatile uint8_t *)(uintptr_t)(I + 0xAEC) = 0;
    }
    coop_exit_reset();
    g_coop_load_ui = 0;
    strncpy(g_coop_end_msg, partner ? "YOUR PARTNER RETURNED TO THE LOBBY" : "RETURNING TO THE LOBBY", sizeof g_coop_end_msg - 1);
    g_coop_end_msg_until = GetTickCount64() + 8000;
    coop_menu_after_mission(g_cfg.coop_role);   // the next title / mission select page becomes the lobby
    typedef void(__cdecl * Handler)(const char *);
    ((Handler)(uintptr_t)xbe_va(failed ? 0x00124750 : 0x00124850))("");
    g_coop_mission_failed = 0;
}
static void coop_partner_gone(int reason);
// a mission is on its way but not in play: its briefing / a cutscene movie (FE page FMVPlayer), its load, the loading barrier
bool coop_mission_starting()
{
    if (g_load_seq > g_load_base && !g_load_go_ms) return true;   // from a load's start until the barrier lets the level start
    uint32_t fe = *(volatile uint32_t *)(uintptr_t)xbe_va(0x002D199C);
    const char *page = fe ? (const char *)(uintptr_t)(fe + 0x3840) : "";
    return _strnicmp(page, "FMVPlayer", 9) == 0;
}
// the front end's poll (fe/coop_menu.cpp): what the play tick cannot do because it does not run
void coop_menu_control_step()
{
    if (!g_cfg.coop_role || g_session_over) return;
    if (g_rl_in && coop_in_mission()) coop_return_to_lobby(1);   // e.g. on the mission failed screen
    // owner (two-PC play 20261205: "leaving the lobby didn't end the coop session"): the partner's CLQT reached a copy in
    // the menus (a lobby after a mission) and only set g_quit_in - the session end ran in the play tick alone. Now it ends
    // here too: co-op off, the title with "YOUR PARTNER LEFT THE CO-OP SESSION".
    if (g_quit_in && !coop_in_mission()) {
        // hot joining test 20261208 (hj4): the joiner left while the HOST waited at the loading barrier - "in the menus"
        // ended the host's session. A mission on its way (the briefing / a cutscene movie, the load, the barrier) is part
        // of the game: the host plays on alone there too.
        if (g_cfg.coop_role == 1 && coop_mission_starting()) {
            static int al = -1;
            if (al < 0) { char e[8] = {0}; al = !(GetEnvironmentVariableA("COOP_PLAY_ALONE", e, sizeof e) && e[0] == '0'); }
            if (al) { coop_partner_gone(1); return; }
        }
        logf("coop: session: the partner left while we are in the menus - the session ends here too");
        coop_session_end(1);
    }
}
// PLAY ON ALONE (owner 20261208, hot joining step 1: "if a joiner exits the current game, the game doesn't end for the host,
// it continues and tells the host the partner left"). The HOST in a level whose partner left (CLQT) or went silent for 20 s
// no longer quits it: the session stays on (role, sockets, the lobby code - a new partner can join later), and everything
// that waited on the partner goes on without them while g_partner_gone is set: the loading barrier, the shared movie /
// intro skips, the shared level exit (ends at once), the enemy think's "the clone is a player" and the mission failed rule
// (downed alone = MISSION FAILED, no one can revive). The partner's clone is parked 100 m under the spot where it was
// (coop_partner_park). Cleared at the next mission start from the lobby (coop_activate) and at the session end. The JOINER
// whose host left still quits (the host runs the world). COOP_PLAY_ALONE=0 = the old quit.
volatile int g_partner_gone;
volatile int g_coop_hot_join;        // JOINER: joining a running game (fe/coop_menu.cpp hot_start) until our level is loaded
uint64_t g_hot_wait_ms;              // HOST: a hot joiner took our checkpoint (coop_hot_accept) - its first state packet ends playing alone
static float g_pg_park[3];
// hj8 (host AV 0x1bebac, a null unlink in the world's update of the clone body): the clone had stayed parked from the first
// partner's leave (a spectating hot joiner never drives it); at that joiner's leave the park was taken AGAIN from the
// parked spot - 200 m under the level - and the game's update of that body crashed. The park spot is now taken only from
// a clone a real partner drove since (coop_partner_driven); otherwise the old spot is kept.
static uint32_t g_pg_body;
static bool g_pg_driven = true;
void coop_partner_driven(void) { g_pg_driven = true; }
void coop_partner_park(void)
{
    if ((!g_partner_gone && !coop_peer_spectating()) || !g_p10_done) return;
    uint32_t c = g_p10_gdst;
    if (c < 0x80100000 || c >= 0x84000000) return;
    volatile float *f = (volatile float *)(uintptr_t)(c + 0xA0), *sn = (volatile float *)(uintptr_t)(c + 0x190);
    if (!g_pg_parked) {
        if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) return;
        bool keep = g_pg_body == c && !g_pg_driven;   // still at its old park spot: stay there (hj8)
        if (!keep) { g_pg_park[0] = f[0] + 3.0f; g_pg_park[1] = f[1] - 100.0f; g_pg_park[2] = f[2]; }   // +3 m: never on another body's point (m2c)
        g_pg_body = c; g_pg_driven = false;
        coop_place_body(c, g_pg_park[0], g_pg_park[1], g_pg_park[2], nullptr);
        g_pg_parked = 1;
        logf("coop: play alone: the partner's clone %08x parked at %.1f %.1f %.1f (%s)", c, g_pg_park[0], g_pg_park[1], g_pg_park[2],
             keep ? "its park spot of before - nobody drove it since" : "100 m under its last spot");
    }
    for (int k = 0; k < 3; k++) { float d = g_pg_park[k] - f[k]; f[k] += d; sn[k] += d; }   // held there: no fall
    coop_loco_body(c, 0.0f, 0.0f);
}
// HOT JOIN SPECTATOR (owner 20261208, step 4: "when a player hot joins the game, he goes immediately in spectator mode with
// a text telling the joiner that he will join once the host reaches a checkpoint or completes an objective"). JOINER: from
// its level's load (coop_load_gate) g_hot_spect is on - the downed spectator's chase cam on the host (coop.cpp), the HUD and
// gun hidden (coop_update_gates), no input (input/xinput.cpp), not a target and no damage (coop_downed_lifestate), the text
// every second, and "CLHS" to the host every 500 ms. HOST: while CLHS is fresh (1.5 s; assumed from the joiner's arrival)
// the joiner's clone stays parked out of the level (coop_partner_park), is nobody's target, has no PARTNER tag, and a downed
// host / the level exit count as alone. At the host's next KEPT CHECKPOINT (coop_journal_mark) or COMPLETED OBJECTIVE
// (coop_main_obj_poll, any objective reaching state 3) the host sends "CLHG" {its feet, its yaw} (again every 500 ms while
// CLHS still comes, 10 s): the joiner respawns next to the host (coop_respawn_at) and plays. COOP_HOT_GO_AT=<s> (test, host):
// the go at that time after the co-op start.
volatile int g_hot_spect;
bool coop_peer_spectating() { return g_cfg.coop_role == 1 && g_peer_spect_ms && GetTickCount64() - g_peer_spect_ms < 1500; }
void coop_hot_spect_recv(void)
{
    if (g_cfg.coop_role != 1) return;
    if (!coop_peer_spectating()) logf("coop: HOT JOIN: the joiner spectates (CLHS) - its clone stays out of the level until a checkpoint / an objective");
    g_peer_spect_ms = GetTickCount64();
}
static void coop_hot_go_send(void)
{
    uint32_t ctrl = g_coop_last_ctrl, po = 0;
    if (ctrl >= 0x80000000 && ctrl < 0x84000000) coop_safe_copy(&po, ctrl + 0x8C, 4);
    if (po < 0x80000000 || po >= 0x84000000 || g_coop_sock == INVALID_SOCKET) return;
    struct { uint32_t magic; float feet[3]; float yaw; } m;
    m.magic = 0x47484C43;   // "CLHG"
    for (int k = 0; k < 3; k++) m.feet[k] = *(volatile float *)(uintptr_t)(po + 0xA0 + 4 * k);
    m.yaw = *(volatile float *)(uintptr_t)(ctrl + 0x18);
    for (int r = 0; r < 3; r++) sendto(g_coop_sock, (const char *)&m, (int)sizeof m, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_hot_go(const char *why)
{
    if (g_cfg.coop_role != 1 || !coop_peer_spectating() || g_hot_go_ms) return;
    g_hot_go_ms = GetTickCount64();
    logf("coop: HOT JOIN: %s - the spectating joiner joins now, next to us (CLHG)", why);
    coop_hot_go_send();
}
static void coop_hot_step(void)   // every play tick, both roles
{
    uint64_t now = GetTickCount64();
    if (g_cfg.coop_role == 2 && g_hot_spect) {
        static uint64_t sent;
        if (now - sent >= 500 && g_coop_sock != INVALID_SOCKET) {
            sent = now;
            uint32_t m = 0x53484C43;   // "CLHS"
            sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        }
        strncpy(g_coop_info_msg, "SPECTATING - YOU WILL JOIN WHEN THE HOST REACHES A CHECKPOINT OR COMPLETES AN OBJECTIVE", sizeof g_coop_info_msg - 1);
        g_coop_info_msg_until = now + 1200;
    }
    if (g_cfg.coop_role != 1) return;
    {   // COOP_HOT_GO_AT=<s> (test): the go at that time after the co-op start
        static int at = -2;
        if (at == -2) { char e[16] = {0}; at = GetEnvironmentVariableA("COOP_HOT_GO_AT", e, sizeof e) ? atoi(e) : -1; }
        if (at > 0 && g_coop_t0 && now - g_coop_t0 >= (uint64_t)at * 1000 && coop_peer_spectating() && !g_hot_go_ms) { at = -1; coop_hot_go("TEST (COOP_HOT_GO_AT)"); }
    }
    if (g_hot_go_ms) {
        if (!coop_peer_spectating()) { g_hot_go_ms = 0; g_pg_parked = 0; g_peer_spect_ms = 0; logf("coop: HOT JOIN: the joiner stopped spectating - its clone is driven again"); }
        else if (now - g_hot_go_ms > 10000) { g_hot_go_ms = 0; logf("coop: HOT JOIN: the joiner still spectates 10 s after the go - waiting for the next checkpoint / objective"); }
        else { static uint64_t rs; if (now - rs >= 500) { rs = now; coop_hot_go_send(); } }
    }
}
void coop_hot_go_recv(const uint8_t *raw, int len)
{
    if (g_cfg.coop_role != 2 || !g_hot_spect || len < 20) return;
    float feet[3], yaw;
    memcpy(feet, raw + 4, 12); memcpy(&yaw, raw + 16, 4);
    if (!std::isfinite(feet[0]) || !std::isfinite(feet[1]) || !std::isfinite(feet[2]) || !std::isfinite(yaw)) return;
    if (coop_jcu_hold_go()) return;   // HOT JOIN PART CATCH-UP: our world is not on the host's part yet - joined at its end
    g_hot_spect = 0;
    coop_respawn_at(feet, yaw);
    strncpy(g_coop_info_msg, "YOU JOINED THE GAME", sizeof g_coop_info_msg - 1);
    g_coop_info_msg_until = GetTickCount64() + 5000;
    logf("coop: HOT JOIN: the host's go (CLHG) - spectating ends, we join next to the host at %.1f %.1f %.1f", feet[0], feet[1], feet[2]);
}
static void coop_partner_back(void)
{
    g_partner_gone = 0; g_hot_wait_ms = 0;
    g_peer_spect_ms = GetTickCount64(); g_hot_go_ms = 0;   // a hot joiner spectates first (its CLHS follows)
    strncpy(g_coop_info_msg, "A PLAYER JOINED YOUR GAME", sizeof g_coop_info_msg - 1);
    g_coop_info_msg_until = GetTickCount64() + 6000;
    logf("coop: HOT JOIN: the new partner's first state packet is here - playing alone ends, its clone is driven again");
    coop_catchup_begin();   // step 3: what we did since its checkpoint
}
// START ALONE (owner 20261208: "allow the host to start a level with no player"): the lobby's START MISSION with nobody in it
// starts the session as playing alone from the first frame - the loading barrier, the skips and the shared exit do not wait,
// the partner's clone is parked once built, and the lobby keeps answering so a player can join the running game.
void coop_start_alone()
{
    g_partner_gone = 1; g_pg_parked = 0;
    g_coop_host_ms = 0; g_peer_alive_ms = 0;
    logf("coop: play alone: the host starts the mission with nobody in the lobby (a player can join it later)");
}
static void coop_partner_gone(int reason)
{
    g_partner_gone = 1; g_pg_parked = 0;
    g_quit_in = 0;
    g_coop_host_ms = 0; g_peer_alive_ms = 0;   // no partner: every "fresh partner" test reads stale from now on
    g_coop_peer_downed = 0; g_coop_peer_revive = 0; g_coop_revive_prog = 0;
    coop_out_pose_end(0);                      // the clone's OUT pose (gun, clip, lock back)
    coop_sync_flush(reason == 1 ? "the partner left - playing on alone" : "partner lost - playing on alone");
    uint64_t now = GetTickCount64();
    strncpy(g_coop_info_msg, reason == 1 ? "YOUR PARTNER LEFT - YOU PLAY ON ALONE" : "CONNECTION TO YOUR PARTNER LOST - YOU PLAY ON ALONE", sizeof g_coop_info_msg - 1);
    g_coop_info_msg_until = now + 8000;
    logf("coop: play alone: %s - the HOST plays on alone (the session stays on; downed alone = mission failed)",
         reason == 1 ? "the partner left (CLQT)" : "no partner state for 20 s");
}
// play tick: the partner left (or went silent for 20 s) while we are in a level -> quit it here (the joiner) or play on
// alone (the host)
void coop_quit_step()
{
    if (!g_cfg.coop_role || g_session_over) return;
    if (g_rl_in) { coop_return_to_lobby(1); return; }   // the partner chose RETURN TO LOBBY
    if (g_partner_gone) {                                // playing on alone: nobody to wait for
        g_quit_in = 0;
        if (g_hot_wait_ms) {   // a hot joiner is loading: our heartbeat to it, its first state packet = it is in
            coop_heartbeat_send();
            if (g_coop_host_ms && GetTickCount64() - g_coop_host_ms < 1000) coop_partner_back();
            else if (GetTickCount64() - g_hot_wait_ms > 180000) { g_hot_wait_ms = 0; logf("coop: HOT JOIN: the joiner never arrived (3 min) - still alone"); }
        }
        return;
    }
    coop_hot_step();
    uint64_t nowq = GetTickCount64();
    coop_heartbeat_send();
    // two-PC play 20261117 (-26, mission 6 again): the heartbeat went out, but the receive loop runs only in PLAY - during
    // the cutscene nobody read the socket (the last "recv #" 1 s before it), the heartbeats piled up unread and the 20-s
    // quit fired anyway. A packet WAITING in the socket = the partner is alive (peeked, not taken: the play loop reads it).
    if (g_coop_listens != INVALID_SOCKET) {
        char pk[8]; sockaddr_in pf{}; int pfl = sizeof pf;
        if (recvfrom(g_coop_listens, pk, sizeof pk, MSG_PEEK, (sockaddr *)&pf, &pfl) >= 4 || WSAGetLastError() == WSAEMSGSIZE) g_peer_alive_ms = nowq;
    }
    int reason = 0;
    if (g_quit_in) reason = 1;
    else if (g_coop_host_ms && nowq - g_coop_host_ms > 20000 && (!g_peer_alive_ms || nowq - g_peer_alive_ms > 20000)) reason = 2;
    if (!reason) return;
    {
        static int alone = -1;
        if (alone < 0) { char e[8] = {0}; alone = !(GetEnvironmentVariableA("COOP_PLAY_ALONE", e, sizeof e) && e[0] == '0'); }
        if (alone && g_cfg.coop_role == 1 && coop_in_mission()) { coop_partner_gone(reason); return; }
    }
    logf("coop: session: %s while in a level - quitting it (QuitLevel)", reason == 1 ? "the partner left" : "no partner state for 20 s");
    g_coop_teardown = 1;   // quit crashes 0x1A7F5E (#6, cpprobe): no AI update / weapon re-arm while the level is torn down
    coop_sync_flush("the partner left - quitting the level");
    typedef void(__cdecl * Handler)(const char *);
    ((Handler)(uintptr_t)xbe_va(0x00124850))("");
    coop_session_end(reason);
}

// SHARED LEVEL EXIT (owner, day 15: "if one player reaches a level exit a 20 s countdown starts; the level exits at
// zero or when both players are in the exit; if a player is downed while the other is at the exit, the level ends for
// both"). The level end = the mission mode object's vt+0x18 (FUN_001F45B0: mode +0xC |= 2; the mode loop then runs the
// end cutscene, results, autosave, mission select), called by the objective code when an objective with flag bit 0
// (the final "reach the exit" one) completes - inside the exit trigger's activation (Veblensk trigger #17 -> objective
// node 81A943E0). The vtable slot (0x295350) is re-pointed to coop_thunk_exit:
// - HOST: the call starts the 20 s countdown instead. The player who reached the exit: the joiner when the call comes
//   from the trigger sync's joiner block (g_exit_by_joiner), else the host; the exit point = that player's feet.
//   Ends (mode +0xC |= 2 here, "CLXE" x5 to the joiner) at zero, when the other player stands within 6 m of the exit
//   point, or when the other player is downed. "CLXT" {seconds left} every 250 ms for the joiner's screen.
// - JOINER: its own calls (the host's objective replayed) are swallowed; "CLXE" ends the level here (fallback: its
//   countdown ran out and no CLXE came within 3 s).
// - No co-op role: the original.
volatile int g_coop_exit_ui;
volatile uint32_t g_exit_by_joiner;
volatile uint32_t g_exit_pass, g_exit_mode, g_exit_arg;
volatile uint32_t g_exit_orig = 0x001F45B0;
bool g_exit_on, g_exit_done;
int g_exit_who;            // 1 host, 2 joiner (host side)
float g_exit_pt[3];
ULONGLONG g_exit_t0, g_exit_send_ms, g_exit_peer_ms;
int g_exit_peer_left = -1; // joiner: the host's seconds left
static const int kExitSecs = 20;
void coop_exit_reset()
{
    g_exit_on = g_exit_done = false; g_exit_who = 0; g_coop_exit_ui = 0; g_exit_peer_left = -1; g_exit_peer_ms = 0;
}
void coop_exit_apply(const char *why)
{
    if (g_exit_done) return;
    g_exit_done = true; g_exit_on = false; g_coop_exit_ui = 0;
    uint32_t go = *(volatile uint32_t *)(uintptr_t)0x002D45F0, mode = 0;
    if (go >= 0x80000000 && go < 0x84000000) mode = *(volatile uint32_t *)(uintptr_t)(go + 0x21070);
    if (mode < 0x80000000 || mode >= 0x84000000) { logf("coop: level exit: no mode object - not ended (%s)", why); return; }
    *(volatile uint32_t *)(uintptr_t)(mode + 0xC) |= 2;   // what FUN_001F45B0 does
    logf("coop: level exit: THE LEVEL ENDS (%s) - mode %08x", why, mode);
    coop_sync_flush("the level ends (shared exit)");
    coop_pup_release_all("the level ends");
    coop_menu_after_mission(g_cfg.coop_role);   // results + autosave, then back to the lobby
}
void coop_exit_send(uint32_t magic, int left)
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m[2] = {magic, (uint32_t)left};
    sendto(g_coop_sock, (const char *)m, 8, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
extern "C" void coop_exit_request(void)
{
    g_exit_pass = 0;
    if (!g_cfg.coop_role || g_coop_sock == INVALID_SOCKET) { g_exit_pass = 1; return; }
    if (g_cfg.coop_role == 2) {
        static int jl; if (jl++ < 10) logf("coop: level exit: JOINER local level end swallowed - the host decides (CLXE)");
        return;
    }
    if (g_exit_on || g_exit_done) return;
    g_exit_on = true; g_exit_t0 = GetTickCount64(); g_exit_send_ms = 0;
    g_exit_who = g_exit_by_joiner ? 2 : 1;
    uint32_t pobj = 0;
    { uint32_t ctrl = 0x801FD6A0; coop_safe_copy(&pobj, ctrl + 0x8C, 4); }
    uint32_t src = g_exit_who == 2 ? g_p10_gdst : pobj;
    if (src >= 0x80000000 && src < 0x84000000) coop_safe_copy(g_exit_pt, src + 0xA0, 12);
    logf("coop: level exit: the %s reached the exit at %.1f %.1f %.1f - %d s countdown for both", g_exit_who == 2 ? "JOINER" : "HOST",
         g_exit_pt[0], g_exit_pt[1], g_exit_pt[2], kExitSecs);
}
__declspec(naked) void coop_thunk_exit()   // mission mode vt+0x18 (thiscall, 1 arg, ret 4)
{
    __asm {
        pushad
        mov dword ptr [g_exit_mode], ecx
        call coop_exit_request
        popad
        cmp dword ptr [g_exit_pass], 0
        je skipexit
        jmp dword ptr [g_exit_orig]
    skipexit:
        ret 4
    }
}
void coop_exit_recv(const uint8_t *raw, int len)
{
    if (g_cfg.coop_role != 2 || len < 8) return;
    uint32_t magic = *(const uint32_t *)raw;
    int left = (int)*(const uint32_t *)(raw + 4);
    if (magic == 0x45584C43) { coop_exit_apply("the host ended it (CLXE)"); return; }
    if (g_exit_done) return;
    if (g_exit_peer_left < 0) logf("coop: level exit: the host reports the exit reached - %d s", left);
    g_exit_peer_left = left; g_exit_peer_ms = GetTickCount64();
    g_coop_exit_ui = left > 0 ? left : 1;
}
void coop_exit_step(uint32_t obj)
{
    if (!g_cfg.coop_role) return;
    ULONGLONG now = GetTickCount64();
    {   // COOP_EXIT_TEST=<s>[,<metres>[,j]] (host, test): at <s> s fire the level end as if a player reached the exit; the
        // exit point is moved <metres> along +x (the other player counts as away); j = the joiner reached it
        static float at = -2.0f, off = 0.0f; static int byj = 0, fired = 0;
        if (at < -1.0f) {
            char e[32] = {0}; at = -1.0f;
            if (GetEnvironmentVariableA("COOP_EXIT_TEST", e, sizeof e)) { char j = 0; sscanf(e, "%f,%f,%c", &at, &off, &j); byj = j == 'j'; }
        }
        if (g_cfg.coop_role == 1 && at > 0 && !fired && g_coop_t0 && (float)(now - g_coop_t0) / 1000.0f >= at) {
            fired = 1;
            logf("coop: level exit: TEST - the level end fires now (%s at the exit, point moved %.1f m)", byj ? "joiner" : "host", off);
            g_exit_by_joiner = byj; coop_exit_request(); g_exit_by_joiner = 0;
            g_exit_pt[0] += off;
        }
    }
    if (g_cfg.coop_role == 2) {   // the fallback: our shown countdown ran out and no CLXE came
        if (!g_exit_done && g_exit_peer_left >= 0 && now - g_exit_peer_ms > (ULONGLONG)(g_exit_peer_left * 1000 + 3000))
            coop_exit_apply("countdown over and no word from the host for 3 s");
        return;
    }
    if (!g_exit_on || g_exit_done) return;
    int left = kExitSecs - (int)((now - g_exit_t0) / 1000);
    g_coop_exit_ui = left > 0 ? left : 1;
    if (now - g_exit_send_ms >= 250) { g_exit_send_ms = now; coop_exit_send(0x54584C43, left > 0 ? left : 0); }
    // the OTHER player (not the one at the exit)
    float o[3] = {0, 0, 0};
    uint32_t other = g_exit_who == 2 ? obj : g_p10_gdst;
    bool other_down = g_exit_who == 2 ? g_coop_downed != 0 : (g_coop_peer_downed != 0 || g_partner_gone || coop_peer_spectating());
    bool have = other >= 0x80000000 && other < 0x84000000 && coop_safe_copy(o, other + 0xA0, 12);
    float dx = o[0] - g_exit_pt[0], dy = o[1] - g_exit_pt[1], dz = o[2] - g_exit_pt[2];
    const char *why = nullptr;
    if (left <= 0) why = "the countdown reached zero";
    else if (other_down) why = g_partner_gone ? "no partner (playing alone)" : "the other player is downed";
    else if (have && dx * dx + dz * dz < 36.0f && fabsf(dy) < 3.0f) why = "both players are at the exit";
    if (why) {
        for (int i = 0; i < 5; i++) coop_exit_send(0x45584C43, 0);
        coop_exit_apply(why);
    }
}
void install_exit_sync()
{
    if (!g_cfg.coop_role) return;
    static bool done; if (done) return; done = true;
    volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)0x00295350;
    if (*slot != 0x001F45B0) { logf("coop: level exit: mission mode vt+0x18 is %08x, not 001F45B0 - not installed", *slot); return; }
    DWORD old = 0;
    VirtualProtect((void *)slot, 4, PAGE_READWRITE, &old);
    *slot = (uint32_t)(uintptr_t)coop_thunk_exit;
    VirtualProtect((void *)slot, 4, old, &old);
    logf("coop: level exit: mission mode vt+0x18 (the level end) re-pointed - shared exit, %d s countdown", kExitSecs);
}

// LOADING BARRIER (owner, day 15: "each player doesn't have the same computer and the loading speed depends on that -
// the level starts once every player has finished loading"). The level-load state machine FUN_001EDC90 (stdcall, the
// world *0x2D45D4) is called every frame by the game-mode loop FUN_0020B770 (call at 0x20B7CC) until it returns 1; its
// last step (state 0x16: FUN_00203610 ready) sets state 0x1C and returns 1 - the level starts. The call is re-pointed
// to coop_load_gate: the first time a load finishes, this copy sends "CLLR" + its load number (counted at every load
// start, state 1 / 0x37, so both copies number their loads alike) and, while the partner's CLLR for that load has not
// come, puts the state back to 0x16 and reports "not yet" - the loading screen stays, with a bottom note. CLLR is
// repeated every 250 ms until 5 s after we went on (the partner may still wait). 120 s without the partner = go on.
volatile int g_coop_load_ui;
volatile uint32_t g_orig_load;
uint32_t g_load_seq; uint32_t g_peer_load_seq, g_load_sent_seq;
// REJOIN (owner two-PC play 20261120: "loading sync doesnt work"): g_load_seq counts every load since this game started,
// so after a second session in the same window (or one copy restarted) the two copies' numbers no longer matched - the
// barrier opened at once ("both loaded after 0.0 s") or waited for a number the partner never sends. The barrier now
// numbers loads from this session's start (coop_activate sets g_load_base); g_load_seq itself keeps counting (level
// prepare and the per-load caches compare against it).
uint32_t g_load_base;
uint32_t coop_load_n() { return g_load_seq - g_load_base; }
ULONGLONG g_load_wait_since, g_load_send_ms, g_load_go_ms;
void coop_load_recv(uint32_t seq)
{
    if (seq > g_peer_load_seq) {
        g_peer_load_seq = seq;
        logf("coop: loading: the partner finished load #%u (ours #%u%s)", seq, coop_load_n(), g_load_wait_since ? ", we wait" : "");
    }
}
void coop_load_send(uint32_t seq)
{
    if (g_coop_sock == INVALID_SOCKET) return;
    uint32_t m[2] = {0x524C4C43, seq};
    sendto(g_coop_sock, (const char *)m, 8, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_poll_control();
// keeps telling the partner we are loaded (it may still be waiting); from the load gate and the play tick
void coop_load_keepalive()
{
    if (!g_load_sent_seq || !g_cfg.coop_role) return;
    ULONGLONG now = GetTickCount64();
    if (g_load_go_ms && now - g_load_go_ms > 5000) return;
    if (now - g_load_send_ms >= 250) { g_load_send_ms = now; coop_load_send(g_load_sent_seq - g_load_base); }
}
uint32_t __stdcall coop_load_gate(uint32_t world)
{
    typedef uint32_t(__stdcall * LoadFn)(uint32_t);
    uint32_t prev = (world >= 0x80000000 && world < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(world + 0x5AE0) : 0;
    if (prev == 1 || prev == 0x37) {   // a load starts
        g_load_seq++;
        g_load_wait_since = 0; g_load_go_ms = 0; g_coop_load_ui = 0;
        if (g_cfg.coop_role) logf("coop: loading: load #%u starts", coop_load_n());
    }
    uint32_t r = ((LoadFn)(uintptr_t)g_orig_load)(world);
    if (!g_cfg.coop_role || g_coop_sock == INVALID_SOCKET) return r;
    if (prev != 0x1C) coop_poll_control();   // the play tick does not run while loading: read the partner here
    coop_load_keepalive();
    uint32_t st = *(volatile uint32_t *)(uintptr_t)(world + 0x5AE0);
    if ((r & 0xFF) && prev != 0x1C && st == 0x1C) {   // this copy just finished loading
        ULONGLONG now = GetTickCount64();
        if (g_cfg.coop_role == 2 && g_coop_hot_join) {   // HOT JOIN: the host is already playing - no barrier; our next load is #1 for both
            g_coop_hot_join = 0;
            g_load_base = g_load_seq; g_peer_load_seq = 0; g_load_sent_seq = 0; g_load_wait_since = 0; g_load_go_ms = now; g_coop_load_ui = 0;
            g_hot_spect = 1;
            logf("coop: HOT JOIN: our level is loaded - the host is already playing (no loading barrier); we SPECTATE until its checkpoint / objective");
            coop_jcu_begin("our hot join load is done");
            return r;
        }
        {   // COOP_LOAD_DELAY=<s> (test): this copy pretends its load took that much longer (a slower PC)
            static int dl = -1; static ULONGLONG first; static uint32_t fseq;
            if (dl < 0) { char e[16] = {0}; dl = GetEnvironmentVariableA("COOP_LOAD_DELAY", e, sizeof e) ? atoi(e) : 0; }
            if (dl > 0) {
                if (fseq != g_load_seq) { fseq = g_load_seq; first = now; logf("coop: loading: test delay %d s (COOP_LOAD_DELAY)", dl); }
                if (now - first < (ULONGLONG)dl * 1000) { *(volatile uint32_t *)(uintptr_t)(world + 0x5AE0) = 0x16; return r & 0xFFFFFF00; }
            }
        }
        if (g_load_sent_seq != g_load_seq) {
            g_load_sent_seq = g_load_seq; g_load_send_ms = 0;
            g_load_wait_since = now;
            logf("coop: loading: load #%u done here - telling the partner%s", coop_load_n(),
                 g_peer_load_seq >= coop_load_n() ? " (it is done too)" : ", waiting for it");
            coop_load_keepalive();
        }
        if (g_peer_load_seq < coop_load_n() && !g_partner_gone && now - g_load_wait_since < 120000) {
            *(volatile uint32_t *)(uintptr_t)(world + 0x5AE0) = 0x16;   // not yet: the last load step again next frame
            g_coop_load_ui = 1;
            return r & 0xFFFFFF00;
        }
        g_coop_load_ui = 0;
        g_load_go_ms = now;
        coop_pawn_list_dump("the level starts");
        logf("coop: loading: load #%u - %s after %.1f s of waiting - the level starts", coop_load_n(),
             g_peer_load_seq >= coop_load_n() ? "both loaded" : g_partner_gone ? "no partner (playing alone)" : "NO WORD FROM THE PARTNER (120 s)", (now - g_load_wait_since) / 1000.0);
    }
    return r;
}

// sk1: the co-op receive loop runs in the play tick - nothing of play runs during a briefing video, so a CLSK sent then
// was never read (both players waited for ever). The skip logic drains the socket itself while a video is up: CLSK
// is taken, anything else dropped (no play state to feed).
void coop_heartbeat_send(void)
{
    static uint64_t hb;
    uint64_t now = GetTickCount64();
    if (!g_cfg.coop_role || g_coop_sock == INVALID_SOCKET || now - hb < 1000) return;
    hb = now;
    uint32_t m = 0x42484C43;   // "CLHB"
    sendto(g_coop_sock, (const char *)&m, 4, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
}
void coop_poll_control()
{
    // two-PC play 20261117 (-27, mission 6): the joiner's PLAY tick stopped for 31 s during the cutscene (a video part -
    // only this poll runs then) -> no heartbeat from it, the host quit after 20 s. The heartbeat goes out from here too.
    coop_heartbeat_send();
    if (g_coop_listens == INVALID_SOCKET) return;
    char buf[2048];
    sockaddr_in from{};
    int fl = sizeof from, r;
    while ((r = recvfrom(g_coop_listens, buf, sizeof buf, 0, (sockaddr *)&from, &fl)) >= 4) {
        fl = sizeof from;
        g_peer_alive_ms = GetTickCount64();
        if (*(const uint32_t *)buf == 0x524C4C43 && r >= 8) coop_load_recv(*(const uint32_t *)(buf + 4));
        if (*(const uint32_t *)buf == 0x54514C43) coop_quit_recv();
        if (*(const uint32_t *)buf == 0x4C524C43) coop_return_recv();   // "CLRL"
        if (*(const uint32_t *)buf == 0x4B534C43) {
            if (!g_coop_peer_skip) logf("coop: skip: the partner wants to skip the cinematic");
            g_coop_peer_skip = 1;
            g_coop_peer_skip_ms = GetTickCount64();
        }
        if (*(const uint32_t *)buf == 0x41534C43 && coop_skip_waiting()) {   // "CLSA" (sk7)
            logf("coop: skip: the partner skipped on both presses - ours completes");
            g_coop_peer_skip = 1;
            g_coop_peer_skip_ms = GetTickCount64();
        }
        if (*(const uint32_t *)buf == 0x54494C43) { g_coop_peer_intro = 1; g_coop_peer_intro_ms = GetTickCount64(); }   // "CLIT"
    }
}
