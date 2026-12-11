// Guards against crashes in game code and the hook installers (render gates, think skip, sprint,
// formation).
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
extern "C" void coop_null_this_log(void)
{
    if (g_ng_hits++ < 10) logf("coop: null guard: FUN_0005bb10 called with a null object (stale target-registry entry) - returned 0");
}
__declspec(naked) void coop_thunk_null_this()
{
    __asm {
        test ecx, ecx
        jz nullthis
        sub esp, 0x3C
        push ebx
        push edi
        jmp dword ptr [g_ng_resume]
    nullthis:
        pushad
        call coop_null_this_log
        popad
        xor eax, eax
        ret 0x28
    }
}
void install_null_guard(void)
{
    uint32_t site = xbe_va(0x0005BB10);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[5] = {0x83, 0xEC, 0x3C, 0x53, 0x57};
    if (memcmp(code, kExpect, 5) != 0) { logf("coop: null guard: 0005bb10 bytes mismatch - not installed"); return; }
    g_ng_resume = site + 5;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_null_this - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: null guard installed at FUN_0005bb10 (null object -> return 0)");
}
// DEAD-TARGET GUARD (two-PC play 20261118, -39, Level_04: JOINER AV at 0x189EFA, read of 0). FUN_00189e40 (called from
// FUN_001a2f30, ESI = an AI object, ESI+0x48 = its link) looks up its link's target in the target registry (link
// +0x2A8 -> R+0xFB0 + idx*0xC); for a soldier-state target (+0xCA8 = 0x1D..0x1F) it reads [target body +0x29C] and
// then a byte through it (+0x29C = the body's WEAPON; -42: a puppet that lost its weapon). Here an ALLY's AI (per-copy on the joiner) still targeted puppet 801e4c60, killed by the
// kill sync 0.2 s earlier, whose +0x29C was already 0. The guard: a null target body or a null +0x29C takes the
// function's own "nothing to do" exit (0x189F14: pop edi; ret - only the +0x6C write is skipped).
// Displaced: 8B 91 9C 02 00 00 (mov edx, [ecx+0x29c]) at 0x189EF4, re-executed.
volatile uint32_t g_tg_resume, g_tg_exit, g_tg_hits;
extern "C" void coop_target_guard_log(void)
{
    if (g_tg_hits++ < 10) logf("coop: dead-target guard: an AI's target body has no weapon (+0x29C = 0) - skipped");
}
__declspec(naked) void coop_thunk_target_guard()
{
    __asm {
        test ecx, ecx
        jz dead
        mov edx, dword ptr [ecx + 0x29C]
        test edx, edx
        jz dead
        jmp dword ptr [g_tg_resume]
    dead:
        pushad
        call coop_target_guard_log
        popad
        jmp dword ptr [g_tg_exit]
    }
}
void install_target_guard(void)
{
    uint32_t site = xbe_va(0x00189EF4);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[8] = {0x8B, 0x91, 0x9C, 0x02, 0x00, 0x00, 0x8A, 0x02};
    if (memcmp(code, kExpect, 8) != 0) { logf("coop: dead-target guard: 00189ef4 bytes mismatch - not installed"); return; }
    g_tg_resume = site + 6;
    g_tg_exit = xbe_va(0x00189F14);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_target_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: dead-target guard installed at 0x189EF4 (FUN_00189e40)");
}
// DYING-WEAPON GUARD (two-PC play 20261118, -42, Level_04: JOINER AV at 0x1DA294, write of 0xD8). FUN_001da240 = the
// body's "start dying" (life +0x384 = 1; from FUN_00205640 in the death path) clears [its weapon (+0x29C) +0xD8]
// without a null test. Puppet 801e48a0 had lost its weapon on the joiner's copy (its own drop removed by the drop sync
// 50 ms before; the dead-target guard caught 3 AI reads of the same null +0x29C), then the host's kill arrived ->
// crash. The guard: a null weapon skips that one store. Displaced: 89 99 D8 00 00 00 (mov [ecx+0xd8], ebx), re-executed.
volatile uint32_t g_dwg_resume, g_dwg_hits;
extern "C" void coop_dying_guard_log(void)
{
    if (g_dwg_hits++ < 10) logf("coop: dying-weapon guard: a body started dying without a weapon (+0x29C = 0) - the weapon store skipped");
}
__declspec(naked) void coop_thunk_dying_guard()
{
    __asm {
        test ecx, ecx
        jz noweap
        mov dword ptr [ecx + 0xD8], ebx
        jmp dword ptr [g_dwg_resume]
    noweap:
        pushad
        call coop_dying_guard_log
        popad
        jmp dword ptr [g_dwg_resume]
    }
}
void install_dying_guard(void)
{
    uint32_t site = xbe_va(0x001DA294);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x89, 0x99, 0xD8, 0x00, 0x00, 0x00};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: dying-weapon guard: 001da294 bytes mismatch - not installed"); return; }
    g_dwg_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_dying_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: dying-weapon guard installed at 0x1DA294 (FUN_001da240)");
}
// PUPPET BRAIN OFF (joiner; vb1/vb2 + every earlier joiner AI crash: 0x1af1a3, 0x1a7f58, 0x194bfb,
// 0x19d700/0x19d747, 0x5bb17 all sit under FUN_001e5ef0 = the per-enemy AI update, EAX = the brain
// (class object), body = [EAX+0x8C]). A puppet's body reads OUR private link ([body+0x324], native
// memory), not this brain, so the brain's output is unused - it only left side effects (local
// grenades, stale target-registry reads, null weapons). On the joiner the update is skipped while
// the body's link is a private one; coop_enemy_tick restores the class link before a host-ordered
// kill, so the death still runs through the brain. Env COOP_PUPPET_BRAIN=1 = keep the brain running.
// Displaced (10 bytes): 53 57 8B F8 8B 87 8C 00 00 00 (push ebx; push edi; mov edi,eax; mov eax,[edi+0x8C]).
volatile uint32_t g_pb_resume, g_pb_eax, g_pb_skip, g_pb_count;
int g_pb_keep = -1;
extern "C" void coop_lookup_guard_note(void)
{
    if ((g_lg_hits++ % 600) == 0) logf("coop: lookup guard: a behaviour test got no object (the level part it refers to is gone) - false (%u so far)", g_lg_hits);
}
__declspec(naked) void coop_thunk_lookup_guard()
{
    __asm {
        cmp eax, 0x10000
        jb nobj
        push ebx
        mov ebx, dword ptr [esp + 8]
        jmp dword ptr [g_lg_resume]
    nobj:
        pushad
        call coop_lookup_guard_note
        popad
        xor eax, eax
        ret 0xC
    }
}
void install_lookup_guard(void)
{
    uint32_t site = xbe_va(0x0018BF30);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[5] = {0x53, 0x8B, 0x5C, 0x24, 0x08};
    if (memcmp(code, kExpect, 5) != 0) { logf("coop: lookup guard: 0018bf30 bytes mismatch - not installed"); return; }
    g_lg_resume = site + 5;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_lookup_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: lookup guard installed at FUN_0018bf30 (a missing level object -> false)");
}

// ACTION GUARD - REMOVED (owner 20261117: "each version undraws more elements from the game, remove the action guard
// entirely"). Its hook on FUN_001B7440 SILENTLY skipped every level action whose target lay outside 0x80000000-
// 0x84000000 - and the level's unit array is relocated into OUR heap (the clone slot, "new array 03xxxxxx"), so the
// actions on those units (props / terrain shown, activated) never ran. The crashes it was for (#21 / #23 / #28: an action
// on a body whose part data was recycled) are unguarded again. FUN_001B7440 runs as the game's own code.
// play 20261112_183200 + id2 (joiner AV 0x1904ad, both right after a host-ordered kill): FUN_00190470
// (a behaviour test, cdecl-style plain RET, bool in AL; arg = node) reads
// [[[node+4]+0x14]+0x20] = the enemy BODY and then body+0x324 with no null check; the body pointer
// is already cleared while the dying enemy's behaviour still runs. Guard: a null link in that chain
// -> return false. Displaced: 55 8B EC 83 E4 F0.
volatile uint32_t g_bg_resume, g_bg_arg, g_bg_skip, g_bg_hits;
extern "C" void coop_body_guard_check(void)
{
    g_bg_skip = 0;
    uint32_t n = g_bg_arg, a = 0, b = 0, c = 0;
    if (n < 0x10000 || !coop_safe_copy(&a, n + 4, 4) || a < 0x10000 || !coop_safe_copy(&b, a + 0x14, 4) || b < 0x10000 ||
        !coop_safe_copy(&c, b + 0x20, 4) || c < 0x10000) {
        g_bg_skip = 1;
        if (g_bg_hits++ < 10) logf("coop: body guard: FUN_00190470 node %08x has no body (%08x -> %08x -> %08x) - returned false", n, a, b, c);
    }
}
__declspec(naked) void coop_thunk_body_guard()
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 0x24]
        mov dword ptr [g_bg_arg], eax
        call coop_body_guard_check
        popad
        cmp dword ptr [g_bg_skip], 0
        jne nobody
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_bg_resume]
    nobody:
        xor eax, eax
        ret
    }
}
void install_body_guard(void)
{
    uint32_t site = xbe_va(0x00190470);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: body guard: 00190470 bytes mismatch - not installed"); return; }
    g_bg_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_body_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: body guard installed at FUN_00190470 (no body -> false)");
}
// CLONE RETIRE GUARD (owner play 20261112_205905: "joiner is invisible to the host after a while").
// The clone is built by piggybacking on the level's natural spawn #4, so the level treats it as one of
// its own actors: at 93.4 s the game retired it - FUN_001da240 (EAX = body; life state +0x384 = 1, brain
// swapped), then life 2 a second later; its brain went back on the free list (the "clone's private brain
// was reused" lines of sp5-sp7 were this) and the dead body stopped drawing. The clone belongs to the
// other player: the game never retires it. Entry 53 56 57 8B F8 (push ebx/esi/edi; mov edi,eax) re-run.
volatile uint32_t g_rt_resume, g_rt_eax, g_rt_skip, g_rt_hits;
extern "C" void coop_retire_check(void)
{
    g_rt_skip = ((g_p10_gdst && g_rt_eax == g_p10_gdst) || coop_is_self(g_rt_eax)) ? 1 : 0;
    if (g_rt_skip && g_rt_hits++ < 20) logf("coop: clone guard: the game tried to RETIRE the clone %08x (FUN_001da240) - blocked", g_rt_eax);
}
__declspec(naked) void coop_thunk_retire()
{
    __asm {
        pushad
        mov dword ptr [g_rt_eax], eax
        call coop_retire_check
        popad
        cmp dword ptr [g_rt_skip], 0
        jne noretire
        push ebx
        push esi
        push edi
        mov edi, eax
        jmp dword ptr [g_rt_resume]
    noretire:
        ret
    }
}
void install_retire_guard(void)
{
    uint32_t site = xbe_va(0x001DA240);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[5] = {0x53, 0x56, 0x57, 0x8B, 0xF8};
    if (memcmp(code, kExpect, 5) != 0) { logf("coop: clone guard: 001da240 bytes mismatch - not installed"); return; }
    g_rt_resume = site + 5;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_retire - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: clone guard installed at FUN_001da240 (the game never retires the clone)");
}
// CLONE DEATH GUARD: every death variant ends in FUN_002055f0 (EDI = body: a death controller from a
// pool goes on +0x324, then FUN_001da240 life 1; no controller -> life 2 directly). Their entries,
// with the body register and the return size:
//   FUN_002056a0 ECX ret      (from 0x1e6886)      FUN_002057d0 ECX ret 0x10 (from the generic dmg 0x1df9d0)
//   FUN_002059a0 ECX ret 0x10 (debris 0x1dfd4e)    FUN_00205b20 ECX ret 4    (0x1df7f3)
//   FUN_00205c60 [esp+8] ret 0x18 (0x1dfbf0, 0x1e79aa) - the 2nd stack argument (EBX is the attacker at 0x1dfbf0)
// For the clone each one returns at once (the clone belongs to the other player; its health and death
// live there). Displaced entry bytes re-executed.
volatile uint32_t g_dg_body, g_dg_skip, g_dg_hits, g_dg_which;
volatile uint32_t g_dg_resume[5];
extern "C" void coop_death_guard_check(void)
{
    g_dg_skip = ((g_p10_gdst && g_dg_body == g_p10_gdst) || coop_is_self(g_dg_body)) ? 1 : 0;
    static const char *nm[5] = {"FUN_002056a0", "FUN_002057d0", "FUN_002059a0", "FUN_00205b20", "FUN_00205c60"};
    if (g_dg_skip && g_dg_hits++ < 30) logf("coop: clone guard: the game started a DEATH on the clone %08x (%s) - blocked", g_dg_body, nm[g_dg_which]);
    // play 20261113_204611 ("some enemies die from falling while they shouldn't", near the end): the LANDING
    // death FUN_001df630 -> hp = 0 -> FUN_00205b20 (0x1df7f3) runs on the joiner's puppets too - their
    // position is driven by the host's packets (a > 2 m correction snaps), which the game can take for a
    // hard landing. 801e5020 / 801e53e0 / 801e57a0 were already dead here when the host's ended. A puppet
    // the host has not ordered dead (not "killing") keeps living: the death is blocked and its hp restored.
    if (!g_dg_skip && g_dg_which == 3 && g_cfg.coop_role == 2 && g_dg_body) {
        bool pup = false, killing = false;
        for (int i = 0; i < g_pl_n; i++) if (g_pl[i].body == g_dg_body && g_pl[i].link) pup = true;
        for (int i = 0; i < g_enid_n; i++) if (g_enid[i].live && g_enid[i].body == g_dg_body && g_enid[i].killing) killing = true;
        if (pup && !killing) {
            g_dg_skip = 1;
            float hp = 100.0f;
            for (int i = 0; i < g_en_host_n; i++) if (coop_host_to_local(g_en_host[i].body) == g_dg_body && g_en_host[i].hp > 0.0f) hp = g_en_host[i].hp;
            *(volatile float *)(uintptr_t)(g_dg_body + 0x2F0) = hp;
            static int fl;
            if (fl++ < 30) logf("coop: fall guard: puppet %08x took a LANDING death here (the host's enemy lives) - blocked, hp back to %.0f", g_dg_body, hp);
        }
    }
}
__declspec(naked) void coop_thunk_death0()   // FUN_002056a0: 53 56 57 8B F9 ; ret
{
    __asm {
        pushad
        mov dword ptr [g_dg_body], ecx
        mov dword ptr [g_dg_which], 0
        call coop_death_guard_check
        popad
        cmp dword ptr [g_dg_skip], 0
        jne skip0
        push ebx
        push esi
        push edi
        mov edi, ecx
        jmp dword ptr [g_dg_resume + 0]
    skip0:
        ret
    }
}
#define COOP_DEATH_THUNK(NAME, IDX, REG, RETN) \
__declspec(naked) void NAME() \
{ \
    __asm pushad \
    __asm mov dword ptr [g_dg_body], REG \
    __asm mov dword ptr [g_dg_which], IDX \
    __asm call coop_death_guard_check \
    __asm popad \
    __asm cmp dword ptr [g_dg_skip], 0 \
    __asm jne skipit \
    __asm push ebp \
    __asm mov ebp, esp \
    __asm and esp, 0xFFFFFFF0 \
    __asm jmp dword ptr [g_dg_resume + IDX * 4] \
    __asm skipit: \
    __asm ret RETN \
}
COOP_DEATH_THUNK(coop_thunk_death1, 1, ecx, 0x10)
COOP_DEATH_THUNK(coop_thunk_death2, 2, ecx, 0x10)
COOP_DEATH_THUNK(coop_thunk_death3, 3, ecx, 4)
// FUN_00205c60's dying body is its 2nd STACK argument ([ebp+0xC]: "mov ebx, [ebp+0xC]" at 0x205c6a), not EBX. At the enemy melee
// site 0x1dfbf0 EBX holds the ATTACKER - owner (two-PC play 20261201 on -141): "melee doesn't work quite well ... it wasn't dead
// for the host": the joiner's melee (applied on the host with the clone as attacker) took the enemy to hp 0, the guard read the
// clone in EBX and blocked the enemy's death ("started a DEATH on the clone ... FUN_00205c60 - blocked" at that moment); it fought
// on at hp 0. The victim is read at [esp + 8] on entry (+32 after pushad).
__declspec(naked) void coop_thunk_death4()
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 40]
        mov dword ptr [g_dg_body], eax
        mov dword ptr [g_dg_which], 4
        call coop_death_guard_check
        popad
        cmp dword ptr [g_dg_skip], 0
        jne skip4
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_dg_resume + 16]
    skip4:
        ret 0x18
    }
}
void install_death_guard(void)
{
    struct { uint32_t va; void *thunk; int len; uint8_t expect[6]; } site[5] = {
        {0x002056A0, (void *)coop_thunk_death0, 5, {0x53, 0x56, 0x57, 0x8B, 0xF9, 0}},
        {0x002057D0, (void *)coop_thunk_death1, 6, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0}},
        {0x002059A0, (void *)coop_thunk_death2, 6, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0}},
        {0x00205B20, (void *)coop_thunk_death3, 6, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0}},
        {0x00205C60, (void *)coop_thunk_death4, 6, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0}},
    };
    int ok = 0;
    for (int i = 0; i < 5; i++) {
        uint32_t a = xbe_va(site[i].va);
        auto *code = (uint8_t *)(uintptr_t)a;
        if (memcmp(code, site[i].expect, site[i].len) != 0) { logf("coop: clone guard: %08x bytes mismatch - not installed", site[i].va); continue; }
        g_dg_resume[i] = a + site[i].len;
        code[0] = 0xE9;
        int32_t rel = (int32_t)((uintptr_t)site[i].thunk - (a + 5));
        memcpy(code + 1, &rel, 4);
        if (site[i].len == 6) code[5] = 0x90;
        ok++;
    }
    logf("coop: clone guard: %d / 5 death variants guarded (the clone never dies on this copy)", ok);
}
// THE REAL CAUSE of "joiner is invisible to the host after a while": when a new enemy needs a pawn
// slot and all are full, FUN_001e6860 / FUN_001e68b0 / FUN_001da240 ask FUN_001c4a90 (EDX = the slot
// list: [+0] mode, [+4] count, [+0xC] array) for a VICTIM and kill it to free the slot. Mode 0 takes
// the first entry; the scored mode can pick allies - the far-away clone got recycled. Wrapper: when
// the picker returns the clone, the clone's entry is blanked for one more pick and put back.
// Displaced: 8B 02 (mov eax,[edx]) F3 0F 10 35 4C 5D 29 00 (movss xmm6,[0x295d4c]) = 10 bytes.
volatile uint32_t g_pk_resume, g_pk_edx, g_pk_ecx, g_pk_slot, g_pk_hits, g_pk_body;
__declspec(naked) void coop_pick_orig()
{
    __asm {
        mov eax, dword ptr [edx]
        movss xmm6, dword ptr ds:[0x00295D4C]
        jmp dword ptr [g_pk_resume]
    }
}
volatile uint32_t g_pk_last;
extern "C" void coop_pick_log(void)
{
    static int n;
    uint32_t mode = 0, cnt = 0; coop_safe_copy(&mode, g_pk_edx, 4); coop_safe_copy(&cnt, g_pk_edx + 4, 4);
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    if (mgr >= 0x80000000 && g_pk_edx == mgr + 0x79B0 && n++ < 60)   // log only the RECYCLE picks (active list full), not allocations
        logf("coop: pawn recycle: slots full (%u) - the game picked %08x to free one%s", cnt, g_pk_last, g_pk_last && g_pk_last == g_p10_gdst ? " = the clone" : "");
    (void)mode;
}
extern "C" void coop_pick_blank(void)
{
    g_pk_slot = 0;
    uint32_t L = g_pk_edx, cnt = 0, arr = 0;
    if (L < 0x10000 || !coop_safe_copy(&cnt, L + 4, 4) || !coop_safe_copy(&arr, L + 0xC, 4) || arr < 0x10000 || cnt > 64) return;
    for (uint32_t i = 0; i < cnt; i++)
        if (*(volatile uint32_t *)(uintptr_t)(arr + 4 * i) == g_pk_last) { g_pk_slot = arr + 4 * i; g_pk_body = g_pk_last; *(volatile uint32_t *)(uintptr_t)g_pk_slot = 0; break; }
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    bool free_pool = mgr >= 0x80000000 && L == mgr + 0x79A0;
    if (g_pk_hits++ < 20) logf("coop: clone guard: the game picked the %s %08x from %s %08x - %s", g_pk_last == g_p10_gdst ? "CLONE" : "SELF MODEL", g_pk_last,
                               free_pool ? "the FREE body pool" : "the ACTIVE pawn list (slots full: recycle)", L,
                               free_pool ? "removed from the pool, another body taken" : "another victim picked instead");
}
extern "C" void coop_pick_restore(void)
{
    // cg7: mode 0 lists are the FREE pawn-body pool (list 801eb2a0, 32 entries; a spawn takes the first
    // non-zero entry and clears it). The clone's body kept reappearing there (10 / 18 times in 215 s) and
    // the next spawn would re-initialise it as a new enemy = the clone vanished. In a free pool the entry
    // stays cleared (the body is in use); in a scored victim list it goes back.
    // by LIST, not mode: mgr+0x79A0 = the FREE body pool (the factory FUN_001df340 takes a body from it)
    // -> the clone's entry stays cleared; mgr+0x79B0 = the ACTIVE pawn list (FUN_001e6860 / FUN_001df340
    // pick a victim to kill when all 16 slots are full) -> the clone's entry goes back
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    bool free_pool = mgr >= 0x80000000 && g_pk_edx == mgr + 0x79A0;
    if (g_pk_slot && !free_pool) *(volatile uint32_t *)(uintptr_t)g_pk_slot = g_pk_body;
    g_pk_slot = 0;
}
__declspec(naked) void coop_thunk_pick()
{
    __asm {
        mov dword ptr [g_pk_edx], edx
        mov dword ptr [g_pk_ecx], ecx
        call coop_pick_orig
        mov dword ptr [g_pk_last], eax
        pushad
        call coop_pick_log
        popad
        mov eax, dword ptr [g_pk_last]
        test eax, eax
        je pickdone
        cmp eax, dword ptr [g_p10_gdst]
        je pickguard
        cmp eax, dword ptr [g_coop_self_body]
        jne pickdone
    pickguard:
        pushad
        call coop_pick_blank
        popad
        mov edx, dword ptr [g_pk_edx]
        mov ecx, dword ptr [g_pk_ecx]
        call coop_pick_orig
        push eax
        pushad
        call coop_pick_restore
        popad
        pop eax
    pickdone:
        ret
    }
}
void install_pick_guard(void)
{
    uint32_t site = xbe_va(0x001C4A90);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[10] = {0x8B, 0x02, 0xF3, 0x0F, 0x10, 0x35, 0x4C, 0x5D, 0x29, 0x00};
    if (memcmp(code, kExpect, 10) != 0) { logf("coop: clone guard: 001c4a90 bytes mismatch - picker not wrapped"); return; }
    g_pk_resume = site + 10;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_pick - (site + 5));
    memcpy(code + 1, &rel, 4);
    memset(code + 5, 0x90, 5);
    logf("coop: clone guard: pawn-recycle picker FUN_001c4a90 wrapped (never picks the clone)");
}
// AMMO-CHECK GUARD (play 20261113_195507 joiner crash 529.6 s, AV 0x199629): the AI behaviour
// FUN_00199600 ("clip empty -> reload", ESI = behaviour, [ESI+4] = brain) reads
// [[[brain+0x8C]+0x29C]+0xF4]+0x18 with no checks; enemy 801e66a0's weapon 80b97350 had no ammo object.
// Entry 8B 46 04 83 EC 0C re-executed; a missing body / weapon / ammo -> the behaviour returns at once.
volatile uint32_t g_ag_resume, g_ag_esi, g_ag_skip;
extern "C" void coop_ammo_guard_check(void)
{
    g_ag_skip = 0;
    uint32_t br = 0, body = 0, w = 0, am = 0;
    bool ok = coop_safe_copy(&br, g_ag_esi + 4, 4) && br && coop_safe_copy(&body, br + 0x8C, 4) && body &&
              coop_safe_copy(&w, body + 0x29C, 4) && w >= 0x80000000 && w < 0x84000000 &&
              coop_safe_copy(&am, w + 0xF4, 4) && am >= 0x80000000 && am < 0x84000000;
    if (!ok) {
        g_ag_skip = 1;
        static int n;
        if (n++ < 20) logf("coop: ammo guard: AI ammo check on body %08x skipped (weapon %08x ammo %08x missing)", body, w, am);
    }
}
__declspec(naked) void coop_thunk_ammo_guard()
{
    __asm {
        pushad
        mov dword ptr [g_ag_esi], esi
        call coop_ammo_guard_check
        popad
        cmp dword ptr [g_ag_skip], 0
        jne skipag
        mov eax, dword ptr [esi + 4]
        sub esp, 0xC
        jmp dword ptr [g_ag_resume]
    skipag:
        ret
    }
}
// REGISTRY LEAK FOUND (play 20261113_202414, the "registry dump"): the joiner's registry held ~25 TYPE-1
// entries of just two level logic objects (81a98c70 / 81a98cd0, vt 0028eff8 - scripted target points),
// each registered again and again. FUN_001c1ec0 (EAX = the logic object): it finds a pawn (FUN_001b9db0)
// and, for a brain in mode +0x90 == 1, registers ITSELF as a type-1 target via FUN_00188070 (EDX = mask
// R+0xFA8, stack = object, RET 4) and keeps the index at +0x30 - overwriting it each time, so every repeat
// call leaks the previous entry (only +0x30 is ever unregistered). The call at 0x1c1eef goes through
// coop_thunk_reg_once: an object that still owns a valid type-1 entry (+0x30 in range, bit set, type 1,
// entry object = itself) gets that index back instead of a new entry. Both roles.
volatile uint32_t g_ro_obj, g_ro_idx, g_ro_fn;
uint32_t g_ro_hits;
extern "C" void coop_reg_once_check(void)
{
    g_ro_idx = 0xFFFFFFFF;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988, o = g_ro_obj, idx = 0xFFFFFFFF, mask = 0, e3[3] = {0, 0, 0};
    if (!coop_safe_copy(&idx, o + 0x30, 4) || idx >= 32 || !coop_safe_copy(&mask, R + 0xFA8, 4) || !(mask & (1u << idx))) return;
    if (!coop_safe_copy(e3, R + 0xFB0 + idx * 0xC, 12) || e3[0] != 1 || e3[1] != o) return;
    g_ro_idx = idx;
    if (g_ro_hits++ < 20 || (g_ro_hits % 200) == 0) logf("coop: registry: logic object %08x already registered (entry %u) - repeat registration refused (%u so far)", o, idx, g_ro_hits);
}
__declspec(naked) void coop_thunk_reg_once()
{
    __asm {
        push eax
        mov eax, dword ptr [esp + 8]
        mov dword ptr [g_ro_obj], eax
        pop eax
        pushad
        call coop_reg_once_check
        popad
        cmp dword ptr [g_ro_idx], 0xFFFFFFFF
        je fresh
        mov eax, dword ptr [g_ro_idx]
        ret 4
    fresh:
        jmp dword ptr [g_ro_fn]
    }
}
void install_reg_once(void)
{
    uint32_t site = xbe_va(0x001C1EEF), fn = xbe_va(0x00188070);
    auto *c = (uint8_t *)(uintptr_t)site;
    int32_t cur = 0; memcpy(&cur, c + 1, 4);
    if (c[0] != 0xE8 || site + 5 + cur != fn) { logf("coop: registry: 001c1eef is not a call to FUN_00188070 - not installed"); return; }
    g_ro_fn = fn;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_reg_once - (site + 5));
    memcpy(c + 1, &rel, 4);
    logf("coop: registry: one-entry-per-object guard installed at 0x1c1eef (FUN_001c1ec0)");
}
__declspec(naked) void coop_thunk_agent_list()
{
    __asm {
        test eax, eax
        jz empty
        cmp dword ptr [eax + 4], ecx
        je found
        jmp dword ptr [g_al_next]
    found:
        jmp dword ptr [g_al_found]
    empty:
        inc dword ptr [g_al_hits]
        jmp dword ptr [g_al_exit]
    }
}
void install_agent_list_guard(void)
{
    uint32_t a = xbe_va(0x00195E61); auto *c = (uint8_t *)(uintptr_t)a;
    static const uint8_t k[5] = {0x39, 0x48, 0x04, 0x74, 0x0E};
    if (memcmp(c, k, 5) != 0) { logf("coop: agent list guard: 00195e61 mismatch - not installed"); return; }
    g_al_found = xbe_va(0x00195E74); g_al_next = xbe_va(0x00195E66); g_al_exit = xbe_va(0x00195E87);
    c[0] = 0xE9; int32_t rel = (int32_t)((uintptr_t)coop_thunk_agent_list - (a + 5)); memcpy(c + 1, &rel, 4);
    logf("coop: agent list guard installed at 0x195e61 (an empty agent list at unload is skipped)");
}
void install_ammo_guard(void)
{
    uint32_t site = xbe_va(0x00199600);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x8B, 0x46, 0x04, 0x83, 0xEC, 0x0C};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: ammo guard: 00199600 bytes mismatch - not installed"); return; }
    g_ag_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_ammo_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: ammo guard installed at FUN_00199600");
}
// TARGET-PICK GUARD (owner two-PC play 20261121: "both players crashed when the host chose to continue game on the
// mission failed screen"): both copies, 1 s after ContinueMission, AV 0x194bfb (null [weapon] read) - the body was the
// partner's CLONE (801e39a0), which came back from the restart without a weapon ("weapon guard: agent 8014f220 body
// 801e39a0 has no weapon/ammo"); the re-arm in the weapon guard only knows enemy puppets. FUN_0019f860 (fastcall ECX =
// the agent's target-pick record, +0xA4 = the agent) calls FUN_00194be0 first, which reads [[agent+0x8C]+0x29C] (the
// body's weapon) unchecked. A body with no weapon now skips the target pick (nothing to aim with) until it is armed.
volatile uint32_t g_tsel_resume, g_tsel_skip, g_tsel_ecx, g_tsel_hits;
extern "C" void coop_tsel_check(void)
{
    g_tsel_skip = 0;
    uint32_t rec = g_tsel_ecx;
    if (rec < 0x80000000 || rec >= 0x84000000) return;
    uint32_t ag = *(volatile uint32_t *)(uintptr_t)(rec + 0xA4);
    uint32_t body = (ag >= 0x80000000 && ag < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(ag + 0x8C) : 0;
    uint32_t w = (body >= 0x80000000 && body < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(body + 0x29C) : 0;
    if (body >= 0x80000000 && body < 0x84000000 && (w < 0x80000000 || w >= 0x84000000)) {
        g_tsel_skip = 1;
        if (g_tsel_hits++ < 10) logf("coop: target-pick guard: agent %08x body %08x%s has no weapon - target pick skipped", ag, body, body == g_p10_gdst ? " (the CLONE)" : "");
    }
}
__declspec(naked) void coop_thunk_tsel()   // FUN_0019f860 entry: 55 8B EC 83 E4 F0 re-executed
{
    __asm {
        pushad
        mov dword ptr [g_tsel_ecx], ecx
        call coop_tsel_check
        popad
        cmp dword ptr [g_tsel_skip], 0
        jne skipt
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [g_tsel_resume]
    skipt:
        ret
    }
}
void install_tsel_guard(void)
{
    uint32_t site = xbe_va(0x0019F860);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: target-pick guard: 0019f860 bytes mismatch - not installed"); return; }
    g_tsel_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_tsel - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: target-pick guard installed at FUN_0019f860 (a body with no weapon skips the target pick)");
}
void install_weapon_guard(void)
{
    install_tsel_guard();
    uint32_t site = xbe_va(0x001AF190);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x8B, 0x87, 0xAC, 0x03, 0x00, 0x00};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: weapon guard: 001af190 bytes mismatch - not installed"); return; }
    g_wg_resume = site + 6;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_weapon_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: weapon guard installed at FUN_001af190 (null weapon/ammo -> skip)");
}
void install_clone_shield(void)
{
    struct { uint32_t va; volatile uint32_t *resume; volatile uint32_t *victim; void *thunk; const char *name; } sites[3] = {
        { 0x001DF830, &g_xd_resume, &g_xd_victim, (void *)coop_thunk_generic_damage,  "generic FUN_001df830" },
        { 0x001DFA90, &g_sd_resume, &g_sd_victim, (void *)coop_thunk_stealth_damage, "stealth FUN_001dfa90" },
        { 0x001DFC30, &g_pd24_resume, &g_pd24_victim, (void *)coop_thunk_debris_damage, "debris FUN_001dfc30" },
    };
    for (int i = 0; i < 3; i++) {
        uint32_t site = xbe_va(sites[i].va);
        auto *code = (uint8_t *)(uintptr_t)site;
        static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
        if (memcmp(code, kExpect, 6) != 0) { logf("coop: clone shield: %08x bytes mismatch", sites[i].va); continue; }
        *sites[i].resume = site + 6;
        code[0] = 0xE9;
        int32_t rel = (int32_t)((uintptr_t)sites[i].thunk - (site + 5));
        memcpy(code + 1, &rel, 4);
        code[5] = 0x90;
        logf("coop: clone shield: %s hooked (damage on the clone is skipped)", sites[i].name);
    }
}
volatile uint32_t g_pd_fn, g_pd_this, g_pd_vec, g_pd_part, g_pd_p5, g_pd_p6, g_pd_att, g_pd_esp;
volatile float g_pd_dmg;
extern "C" void coop_on_as_set(void)
{
    const volatile uint32_t *a = (const volatile uint32_t *)(uintptr_t)g_as_args;   // [0] ret [1] path [2] value
    const char *path = (const char *)(uintptr_t)a[1], *val = (const char *)(uintptr_t)a[2];
    if ((uintptr_t)path < 0x10000 || (uintptr_t)val < 0x10000) return;
    static std::vector<std::string> seen;
    if (seen.size() >= 400) return;
    char pb[96], vb[64];
    strncpy(pb, path, sizeof pb - 1); pb[sizeof pb - 1] = 0;
    strncpy(vb, val, sizeof vb - 1); vb[sizeof vb - 1] = 0;
    for (const std::string &x : seen) if (x == pb) return;
    seen.push_back(pb);
    logf("coop: AS set '%s' = '%s' (caller %08x)", pb, vb, a[0]);
}
__declspec(naked) void coop_thunk_as_set()
{
    __asm {
        pushad
        lea eax, [esp + 0x20]
        mov dword ptr [g_as_args], eax
        call coop_on_as_set
        popad
        push ecx                              // displaced: 51
        push ebx                              // displaced: 53
        push esi                              // displaced: 56
        mov esi, dword ptr ds:[0x002F4310]    // displaced: 8B 35 10 43 2F 00
        jmp dword ptr [g_as_resume]           // 0x101799
    }
}
void install_as_log(void)
{
    uint32_t site = xbe_va(0x00101790);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[9] = {0x51, 0x53, 0x56, 0x8B, 0x35, 0x10, 0x43, 0x2F, 0x00};
    if (memcmp(code, kExpect, 9) != 0) { logf("coop: 00101790 bytes mismatch; no AS log"); return; }
    g_as_resume = site + 9;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_as_set - (site + 5));
    memcpy(code + 1, &rel, 4);
    for (int i = 5; i < 9; i++) code[i] = 0x90;
    logf("coop: AS set-variable logger installed at FUN_00101790");
}

// ---- RENDER PASS GATES (owner: hide the HUD and the weapon viewmodel while downed).
// dbg154 (--debug-frame 4320, Naszran): frame driver FUN_0020bbc0 = scene FUN_001ee820,
// UI layers FUN_0013c050(0/1), FUN_00121e60 (fades), HUD FUN_00129340 (one of five
// layouts via FUN_000da4b0 = draws 466-473, the last ones), FUN_001732a0. In the scene,
// the late pass FUN_00178c80 flushes model batches through FUN_00178c20 (17 model
// draws after the world - the viewmodel candidate). Each gated CALL site is re-pointed
// to a stub: skip (plain RET; all three are RET-only, caller-clean) when the gate is
// set, else JMP to the original. --hide-test stages the gates to identify the passes.
volatile uint32_t g_gate_hud, g_gate_vm, g_gate_ui;
volatile uint32_t g_orig_hud, g_orig_vm, g_orig_ui, g_orig_hudmov;
// sp159: the HUD stayed - in gameplay FUN_0020ba30 takes the [0x29D9A0] != 0 branch and
// draws the HUD movie directly: CALL FUN_000da4b0 at 0x20BA8B (push arg; RET 0x4 -> the
// skip stub must pop it too).
__declspec(naked) void coop_gate_hudmov() { __asm { cmp dword ptr [g_gate_hud], 0
                                                  jne skip
                                                  jmp dword ptr [g_orig_hudmov]
                                                skip:
                                                  ret 4 } }
__declspec(naked) void coop_gate_hud() { __asm { cmp dword ptr [g_gate_hud], 0
                                               jne skip
                                               jmp dword ptr [g_orig_hud]
                                             skip:
                                               ret } }
// The gate takes the first-person list call (0x1EE97C) before fov.cpp can: it marks the list's draws itself
// (g_fov_viewmodel), so the gun keeps the game's FOV and co-op SPRINT can lower it (sprint test 20261115: the flag was
// never set in co-op - "fov: the first-person list call at 0x001ee97c does not match").
extern "C" volatile uint8_t g_fov_viewmodel;
__declspec(naked) void coop_gate_vm()  { __asm { cmp dword ptr [g_gate_vm], 0
                                               jne skip
                                               mov byte ptr [g_fov_viewmodel], 1
                                               call dword ptr [g_orig_vm]
                                               mov byte ptr [g_fov_viewmodel], 0
                                             skip:
                                               ret } }
volatile uint32_t g_orig_vm2;   // the other first-person list call (0x1EEB2B: after the effects pass, FUN_001EE820)
__declspec(naked) void coop_gate_vm2() { __asm { cmp dword ptr [g_gate_vm], 0
                                               jne skip
                                               mov byte ptr [g_fov_viewmodel], 1
                                               call dword ptr [g_orig_vm2]
                                               mov byte ptr [g_fov_viewmodel], 0
                                             skip:
                                               ret } }
// hide156 verdict: FUN_00129340 is NOT the gameplay HUD (it stayed), FUN_00178c20 is
// the post-effects flush (sun glare/haze vanished, gun stayed), skipping the UI layers
// FUN_0013c050 drops the game into its "disc problem" screen -> those gates are gone.
// HUD = the Flash levels the game itself shows at level start (_level1/_level2, caller
// 0x13bfc6) -> hidden with the game's own set-variable call. Viewmodel candidate =
// FUN_00177000 (draws 405-412), called at 0x1EEA2A in FUN_001ee820's 2-entry loop over
// world+0x49D0 + i*0x880 (flag +0x38, model +0x6B8), EAX = element, plain RET.
volatile uint32_t g_asv_path, g_asv_val, g_asv_fn;
__declspec(naked) void coop_thunk_as_setvar()
{
    __asm {
        pushad
        push dword ptr [g_asv_val]
        push dword ptr [g_asv_path]
        call dword ptr [g_asv_fn]           // FUN_00101790 (cdecl)
        add esp, 8
        popad
        ret
    }
}

void coop_update_gates(void)
{
    {   // co-op messages through the game's hint box (game font)
        const char *want = nullptr;
        if (g_coop_downed) want = "You are down - waiting for your partner to revive you";
        else if (g_coop_peer_downed && g_coop_host_ms && GetTickCount64() - g_coop_host_ms <= 400)
            want = "Your partner is down - press X to revive";
        if (g_cfg.msg_test && (GetTickCount64() - g_coop_t0) >= 72000) want = "Your partner is down - press X to revive";
        // msg165-168: the hint box runs its states but builds no text geometry (+0x84 stays
        // 0, nothing visible) -> only the --msg-test probe drives it until that is solved;
        // the downed banner stays on the ColorFill fallback.
        if (!g_cfg.msg_test) want = nullptr;
        coop_hint_tick(want);
    }
    uint32_t hide = g_coop_downed || g_hot_spect;   // + the hot join spectator
    if (g_cfg.hide_test) hide = (GetTickCount64() - g_coop_t0) >= 70000;
    static uint32_t last;
    if (hide != last) { last = hide; logf("coop: downed view: HUD + viewmodel %s", hide ? "HIDDEN" : "shown"); }
    g_gate_hud = hide;
    g_gate_vm = hide;
}
// chain: the call may already go to another port patch (fov.cpp's first-person thunk takes 0x1EE97C at start-up);
// then that patch becomes our "original". Two-PC play 20261115 #3 ("the host was downed and could see his weapon in
// spectator mode"): a LOBBY session activates co-op after fov.cpp, the viewmodel gate was skipped ("mismatch") and
// the downed view never hid the gun. Command-line test runs install co-op first, so they never showed it.
void repoint_call(uint32_t site_va, uint32_t target_va, void *stub, volatile uint32_t *orig, const char *name, bool chain )
{
    uint32_t a = xbe_va(site_va);
    auto *code = (uint8_t *)(uintptr_t)a;
    int32_t rel; memcpy(&rel, code + 1, 4);
    uint32_t cur = a + 5 + rel;
    if (code[0] == 0xE8 && cur == (uint32_t)(uintptr_t)stub) { logf("coop: gate %s: call %08x already gated", name, site_va); return; }
    if (code[0] != 0xE8 || (cur != xbe_va(target_va) && !chain)) { logf("coop: gate %s: call %08x mismatch; skipped", name, site_va); return; }
    if (cur != xbe_va(target_va)) logf("coop: gate %s: call %08x already goes to a port patch (%08x) - chained after the gate", name, site_va, cur);
    *orig = cur;
    int32_t nrel = (int32_t)((uintptr_t)stub - (a + 5));
    memcpy(code + 1, &nrel, 4);
    logf("coop: gate %s: call %08x -> %08x gated", name, site_va, target_va);
}
void install_render_gates(void)
{
    // three callers (only 0x20B7CC shows in the decompile; the XBE scan found 0x20C972 and 0x20CE5B - the mission path)
    repoint_call(0x0020B7CC, 0x001EDC90, (void *)coop_load_gate, &g_orig_load, "level load (co-op loading barrier)");
    repoint_call(0x0020C972, 0x001EDC90, (void *)coop_load_gate, &g_orig_load, "level load 2 (co-op loading barrier)");
    repoint_call(0x0020CE5B, 0x001EDC90, (void *)coop_load_gate, &g_orig_load, "level load 3 (co-op loading barrier)");
    repoint_call(0x001EE97C, 0x00176F60, (void *)coop_gate_vm, &g_orig_vm, "viewmodel", true);
    repoint_call(0x001EEB2B, 0x00176F60, (void *)coop_gate_vm2, &g_orig_vm2, "viewmodel 2", true);
    repoint_call(0x00129EB2, 0x00113BF0, (void *)coop_thunk_hinttext, &g_orig_hinttext, "hint box text (co-op messages)");
    // dbg161 (10-deep callers): the gameplay HUD = FUN_0020bbc0 (0x20BC04) -> UI layers
    // FUN_0013c050(0) -> FUN_0013bc30 -> CALL FUN_000da4b0 at 0x13C02A (RET 4). Only that
    // draw call is gated - skipping the whole layer pass broke the UI logic (hide156).
    repoint_call(0x0013C02A, 0x000DA4B0, (void *)coop_gate_hudmov, &g_orig_hudmov, "HUD movie (UI layer draw)");
    repoint_call(0x0020BA8B, 0x000DA4B0, (void *)coop_gate_hudmov, &g_orig_hudmov, "HUD movie (gameplay driver)");
    repoint_call(0x0020BAA5, 0x00129340, (void *)coop_gate_hud, &g_orig_hud, "HUD layouts (gameplay driver)");
    repoint_call(0x0020BC21, 0x00129340, (void *)coop_gate_hud, &g_orig_hud, "HUD (other driver)");
}

void install_downed_hook(void)
{
    uint32_t site = xbe_va(0x001ED990);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, 6) != 0) { logf("coop: 001ed990 bytes mismatch; downed off"); return; }
    g_pdh_resume = (volatile void *)(site + 6);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_player_guard - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90;
    logf("coop: downed hook installed at FUN_001ed990 (killing blows clamp to hp 1)");
}

void install_pellet_hook(void)
{
    uint32_t a = xbe_va(0x001DC008);
    auto *code = (uint8_t *)(uintptr_t)a;
    int32_t rel; memcpy(&rel, code + 1, 4);
    g_pel_fn = xbe_va(0x001CEF40);
    if (code[0] != 0xE8 || a + 5 + rel != g_pel_fn) { logf("coop: pellet call 001dc008 mismatch; no hit sync"); return; }
    int32_t nrel = (int32_t)((uintptr_t)coop_thunk_pellet - (a + 5));
    memcpy(code + 1, &nrel, 4);
    logf("coop: hit sync: pellet call 001dc008 re-pointed (FUN_001cef40 wrapper)");
}

void install_skin_hook(void)
{
    uint32_t site = xbe_va(0x0016F420);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp(code, kExpect, sizeof kExpect) != 0) {
        logf("coop: 0016f420 bytes mismatch; no skin hook");
        return;
    }
    g_skin_resume = (volatile void *)(uintptr_t)(site + 6);
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_skin - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: skin hook installed at FUN_0016f420 (resume +6)");
}

// Pilot 12: entry hook on FUN_001ce1f0 ("55 8B EC 83 E4", resume 001ce1f5 = the
// AND ESP,-16). On entry: EAX = the body, [esp] = the caller return address,
// [esp+4] = the world arg. Capture all three, log, then run the displaced
// prologue and resume the original body.
__declspec(naked) void coop_thunk_regcap()
{
    __asm {
        mov dword ptr [g_regcap_body], eax
        mov eax, [esp]
        mov dword ptr [g_regcap_ret], eax
        mov eax, [esp+4]
        mov dword ptr [g_regcap_world], eax
        mov eax, dword ptr [g_regcap_body]
        pushfd
        pushad
        push ecx
        call coop_log_registration
        add esp, 4
        popad
        popfd
        push ebp
        mov ebp, esp
        and esp, 0FFFFFFF0h
        jmp dword ptr [g_regcap_resume]
    }
}

__declspec(naked) void spawn_thunk()
{
    __asm {
        movups dword ptr [g_spawn_xmm], xmm0
        mov dword ptr [g_spawn_edi], edi
        lea eax, [esp + 4]
        mov dword ptr [g_spawn_args], eax
        pushad
        push dword ptr [g_spawn_args]
        push offset g_spawn_xmm
        push dword ptr [g_spawn_edi]
        call coop_log_spawn
        add esp, 12
        popad
        movups xmm0, dword ptr [g_spawn_xmm]
        mov eax, dword ptr [edi + 0x79b4]
        mov ecx, dword ptr [edi + 0x79b8]
        jmp dword ptr [g_spawn_resume]
    }
}

__declspec(naked) void interp_thunk()
{
    __asm {
        pushad
        lea edx, [esp + 36]                 // the interpreter call's arg1 (the stream ptr)
        push edx
        push edi                            // the caller's record context (FUN_001eb440 set it)
        call coop_journal_stream
        add esp, 8
        popad
        push ebp                            // original prologue (13 bytes, re-run inline)
        mov ebp, esp
        and esp, 0FFFFFFF0h
        sub esp, 1F8h
        jmp dword ptr [g_interp_out]
    }
}

// FORMATION GUARD (level survey 20261114: missions 4 / 5 crashed ~1 s in on BOTH copies, AV 0x1A0086). FUN_001A01A0
// (an AI action, EAX = the action, +0x140 = its brain) follows the brain's formation when the body's team manager
// (*0x2D1988 + 0x22C40 + team * 4) is active (+0x20 - in missions 4 / 5 team 0 follows the player) and the brain has a
// formation (+0x1EF0): FUN_001A0050(brain + 0x1EC0) reads [[brain + 0x1ED0] + 0xC4]. The formation (FUN_0018FC10) left
// OUR hand-built brains (the clone, the self model) - and once a natural squad mate behind them - without the body to
// follow (+0x1ED0 = 0). The guard gives such a brain its own body to follow (brain +0x8C) before the action runs; the
// game's code then runs unchanged. Every other brain has its link and passes untouched.
volatile uint32_t g_fg_out;
extern "C" void __cdecl coop_formation_guard(uint32_t action)
{
    if (action < 0x80000000 || action >= 0x84000000) return;
    uint32_t brain = *(volatile uint32_t *)(uintptr_t)(action + 0x140);
    if (brain < 0x80000000 || brain >= 0x84000000) return;
    if (*(volatile uint32_t *)(uintptr_t)(brain + 0x1EF0) == 0 || *(volatile uint32_t *)(uintptr_t)(brain + 0x1ED0) != 0) return;
    uint32_t body = *(volatile uint32_t *)(uintptr_t)(brain + 0x8C);
    if (body < 0x80000000 || body >= 0x84000000) return;
    *(volatile uint32_t *)(uintptr_t)(brain + 0x1ED0) = body;
    static uint32_t n;
    if (n++ < 20) logf("coop: formation guard: brain %08x (body %08x) had a formation %08x with nothing to follow - follows itself",
                       brain, body, *(volatile uint32_t *)(uintptr_t)(brain + 0x1EF0));
}
// FORMATION LEAVE MIRROR (two-PC play 20261210 on -189, joiner crash 0x1955a1 in FUN_001954E0: [[leader+0x324]+0x41] with
// the formation leader's +0x324 = 0). The game's formation owners: a spawner (interface vt 0x28EBFC: join FUN_001A1760 /
// leave FUN_001A17C0, formation at this + 0x50) and a team / squad (vt 0x28CBF0: join FUN_001A1820 / leave FUN_001A1930,
// formation [this + 0x90]). A formation: +0x10 leader body, +0x20 16-bit agent mask (agent index = brain +0x1F04);
// FUN_0018FC10 recomputes it from the REAL agents (R + 0x2B00 + i * 0x1FE0) - with no member left the leader is NOT
// touched. A soldier leaves its spawner's formation when its top AI state ends (FUN_0018B060, a membership component
// inside the brain: +4 owner, +8 brain) - alive (combat starts) or at its death (FUN_001CC980).
// CAUSE (local trace form_f2, mission 1, copies x2): on the joiner a puppet's body runs on our PRIVATE copy of its brain,
// so that state change called the leave with the PRIVATE copy (its +8 is rebased): the formation dropped the original's
// bit, but the REAL agent kept +0x1EF0 = the formation - and the real agent's brain step (FUN_001954E0, the think is
// skipped, this step is not) still reads [formation + 0x10]. The ENEMY MULTIPLIERS copy from the same spawner became the
// only member and the leader; when it died, the mask went to 0 and the leader stayed the dead copy -> despawned
// (+0x324 = 0) -> the original's step crashed (play: original 801e57a0 / copy 801e9760, killed 2 s before the crash; the
// host's leave runs on the real agent: 91.872 "agent 8013f320" vs the joiner's 92.147 "agent 0ef32890").
// FIX: a leave called with one of our private copies applies the leave's own agent-side reset (+0x1ED0, +0x1EE0..+0x1EEC,
// +0x1EF0, +0x1EC8) to the real agent too, when that agent still points at the formation being left - the same state the
// host has. COOP_FORM_MIRROR=0 = off. Diagnostic: COOP_FORM_TRACE=1 logs every join / leave with its caller and
// coop_form_watch every formation whose leader / mask changes.
volatile uint32_t g_ft_on = 0xFFFFFFFF, g_ft_out[4];
static bool coop_ft_on(void)
{
    if (g_ft_on == 0xFFFFFFFF) { char e[8] = {0}; g_ft_on = GetEnvironmentVariableA("COOP_FORM_TRACE", e, sizeof e) && e[0] == '1'; }
    return g_ft_on == 1;
}
static uint32_t ft_rd(uint32_t a) { uint32_t v = 0; if (a >= 0x80000000 && a < 0x84000000) coop_safe_copy(&v, a, 4); return v; }
static uint32_t ft_rdh(uint32_t a) { uint32_t v = 0; if (a >= 0x10000) coop_safe_copy(&v, a, 4); return v; }   // heap too (private copies)
extern "C" void __cdecl coop_form_trace(uint32_t kind, uint32_t self, uint32_t agent, uint32_t ret)
{
    static const char *nm[4] = {"spawner JOIN", "spawner LEAVE", "team JOIN", "team LEAVE"};
    uint32_t f = kind < 2 ? self + 0x50 : ft_rd(self + 0x90);
    uint32_t mask = ft_rd(f + 0x20) & 0xFFFF, lead = ft_rd(f + 0x10), body = ft_rdh(agent + 0x8C), idx = ft_rdh(agent + 0x1F04);
    if (coop_ft_on()) {
        static uint32_t n;
        if (n++ < 400) logf("coop: form trace: %s owner %08x formation %08x | agent %08x idx %u body %08x | before: leader %08x (link %08x life %u) mask %04x | caller %08x",
                            nm[kind & 3], self, f, agent, idx, body, lead, ft_rd(lead + 0x324), ft_rd(lead + 0x384), mask, ret);
    }
    if (!(kind & 1) || !g_cfg.coop_role || !f) return;   // the mirror: leaves only
    if (agent >= 0x80000000 && agent < 0x84000000) return;   // a real agent: the game's own call does it all
    static int mir = -1;
    if (mir < 0) { char e[8] = {0}; mir = !(GetEnvironmentVariableA("COOP_FORM_MIRROR", e, sizeof e) && e[0] == '0'); logf("coop: formation leave mirror %s", mir ? "ON" : "OFF (COOP_FORM_MIRROR=0)"); }
    if (!mir) return;
    uint32_t orig = 0;
    for (int i = 0; i < 128 && !orig; i++) if (g_pl_all[i].link == agent) orig = g_pl_all[i].orig;
    if (orig < 0x80000000 || orig >= 0x84000000) return;   // not one of our private copies
    if (ft_rd(orig + 0x1F04) != idx || ft_rd(orig + 0x1EF0) != f) return;   // another slot, or the real agent is not in this formation
    volatile uint32_t *a = (volatile uint32_t *)(uintptr_t)orig, *z = (volatile uint32_t *)(uintptr_t)0x2F4570;
    a[0x1ED0 / 4] = 0;
    a[0x1EE0 / 4] = z[0]; a[0x1EE4 / 4] = z[1]; a[0x1EE8 / 4] = z[2]; a[0x1EEC / 4] = z[3];
    a[0x1EF0 / 4] = 0;
    a[0x1EC8 / 4] = 0xFFFFFFFF;
    static uint32_t nl;
    if (nl++ < 40) logf("coop: formation: %s of formation %08x through our private copy %08x - its real agent %08x (body %08x) leaves too (the host's leave runs on the real agent; leader %08x, mask %04x)",
                        kind < 2 ? "spawner leave" : "team leave", f, agent, orig, body, lead, mask);
}
#define FT_THUNK(K) __declspec(naked) void coop_thunk_ft##K() { __asm { pushad } __asm { push dword ptr [esp + 32] } \
    __asm { push dword ptr [esp + 40] } __asm { push ecx } __asm { push K } __asm { call coop_form_trace } __asm { add esp, 16 } \
    __asm { popad } __asm { push ebp } __asm { mov ebp, esp } __asm { and esp, 0FFFFFFF0h } __asm { jmp dword ptr [g_ft_out + K * 4] } }
FT_THUNK(0) FT_THUNK(1) FT_THUNK(2) FT_THUNK(3)
void install_form_trace(void)
{
    static bool done;
    if (done) return;
    done = true;
    const uint32_t at[4] = {0x001A1760, 0x001A17C0, 0x001A1820, 0x001A1930};
    void (*th[4])() = {coop_thunk_ft0, coop_thunk_ft1, coop_thunk_ft2, coop_thunk_ft3};
    const uint8_t expect[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    for (int k = 0; k < 4; k++) {
        if (!(k & 1) && !coop_ft_on()) continue;   // the joins: only for the trace; the leaves carry the mirror
        uint32_t site = xbe_va(at[k]); auto *code = (uint8_t *)(uintptr_t)site;
        if (memcmp(code, expect, 6) != 0) { logf("coop: formation hooks: bytes differ at %08x - not hooked", at[k]); continue; }
        g_ft_out[k] = site + 6;
        int32_t rel = (int32_t)((uintptr_t)th[k] - (site + 5));
        code[0] = 0xE9; memcpy(code + 1, &rel, 4); code[5] = 0x90;
    }
    logf("coop: formation leave hooks installed at FUN_001A17C0 / FUN_001A1930 (private-copy leave mirror)%s", coop_ft_on() ? " + form trace (joins, leader watch)" : "");
}
void coop_form_watch(void)
{
    if (!coop_ft_on()) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)0x2D1988;
    if (R < 0x80000000 || R >= 0x84000000) return;
    static uint32_t seen_f[32], seen_l[32], seen_m[32]; static int seen_n;
    static uint32_t last_R; if (R != last_R) { last_R = R; seen_n = 0; }
    uint32_t fs[16]; int nf = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t f = ft_rd(R + 0x2B00 + i * 0x1FE0 + 0x1EF0);
        if (!f) continue;
        bool have = false; for (int k = 0; k < nf; k++) if (fs[k] == f) have = true;
        if (!have) fs[nf++] = f;
    }
    {   // the crash's state: an agent whose brain still names a formation it is not a member of (logged once per agent + formation)
        static uint32_t seen[16]; static uint32_t nn;
        for (int i = 0; i < 16; i++) {
            uint32_t a = R + 0x2B00 + i * 0x1FE0, f = ft_rd(a + 0x1EF0);
            if (!f || (ft_rd(f + 0x20) >> i & 1)) { if (!f) seen[i] = 0; continue; }
            if (seen[i] == f) continue;
            seen[i] = f;
            uint32_t L = ft_rd(f + 0x10);
            if (nn++ < 60) logf("coop: form watch: STALE - agent %08x (body %08x) names formation %08x but is not in its mask %04x | leader %08x (link %08x life %u weapon %08x)",
                                a, ft_rd(a + 0x8C), f, ft_rd(f + 0x20) & 0xFFFF, L, ft_rd(L + 0x324), ft_rd(L + 0x384), ft_rd(L + 0x29C));
        }
    }
    static uint32_t nl;
    for (int k = 0; k < nf; k++) {
        uint32_t f = fs[k], lead = ft_rd(f + 0x10), mask = ft_rd(f + 0x20) & 0xFFFF;
        int s = -1; for (int j = 0; j < seen_n; j++) if (seen_f[j] == f) s = j;
        if (s >= 0 && seen_l[s] == lead && seen_m[s] == mask) continue;
        if (s < 0) { if (seen_n >= 32) continue; s = seen_n++; seen_f[s] = f; }
        seen_l[s] = lead; seen_m[s] = mask;
        char mem[200]; int p = 0; mem[0] = 0;
        for (int i = 0; i < 16 && p < 180; i++) if (mask >> i & 1) {
            uint32_t a = R + 0x2B00 + i * 0x1FE0, b = ft_rd(a + 0x8C);
            p += sprintf_s(mem + p, sizeof mem - p, " %d:%08x(f %08x life %u)", i, b, ft_rd(a + 0x1EF0), ft_rd(b + 0x384));
        }
        if (nl++ < 600) logf("coop: form watch: formation %08x leader %08x (link %08x life %u weapon %08x) mask %04x | members%s",
                             f, lead, ft_rd(lead + 0x324), ft_rd(lead + 0x384), ft_rd(lead + 0x29C), mask, mem);
    }
}
__declspec(naked) void coop_thunk_formation()
{
    __asm {
        pushad
        push eax
        call coop_formation_guard
        add esp, 4
        popad
        push ebp                            // the displaced prologue (9 bytes), re-run
        mov ebp, esp
        and esp, 0FFFFFFF0h
        sub esp, 14h
        jmp dword ptr [g_fg_out]
    }
}
// OUR BODIES DO NOT THINK (owner 20261114: "don't share the clone's brain - give the clone its own class and functions,
// independent, borrowing nothing from other entities"). The clone and the self model are built with brains from the
// game's AI pool (own spawn), so the game's AI ran them like soldiers: squad formations (missions 4 / 5 crash), AI
// actions on a brain with no orders (0x19D493). FUN_001E5EF0 (per-brain update, EAX = brain) keeps its movement /
// animation / weapon parts; its THINK step FUN_00195A00 (action dispatch: FUN_0018D840, FUN_00195980, the current
// action's vt+8) is skipped for our own brains - their pose, aim and fire come from the partner (our code). The
// prologue 51 56 8B F0 + E8 (call FUN_0018D840, relative) is re-run with the call made absolute. Env COOP_CLONE_THINK=1
// = they think again (the old behaviour).
volatile uint32_t g_think_out, g_think_call, g_think_skip;
extern "C" uint32_t __cdecl coop_brain_is_own(uint32_t brain, uint32_t edi)
{
    {   // which object arrives here (first calls): EAX = the action owner, EDI = the brain of FUN_001E5EF0
        static uint32_t dl;
        if (dl++ < 6) logf("coop: think step: eax %08x edi %08x (our brains %08x %08x)", brain, edi, g_own_brains[0], g_own_brains[1]);
    }
    static int think = -1;
    if (think < 0) { char e[8] = {0}; think = GetEnvironmentVariableA("COOP_CLONE_THINK", e, sizeof e) && e[0] == '1'; }
    if (think) return 0;
    if (g_cfg.coop_role == 2 && edi >= 0x80000000 && edi < 0x84000000) {
        // realcp2 (joiner AV 0x19D493 in the think step of a dying puppet, after a checkpoint move made the host despawn
        // the joiner's enemies): a puppet's real class link is put back for its kill and the brain - which never thought
        // while privatized - ran its AI. On the joiner every brain that drove a puppet this level is host-driven: it
        // never runs the think step (its movement / animation / death still update).
        for (int i = 0; i < 128; i++)
            if (g_pl_all[i].orig == edi) {
                static uint32_t pn;
                if (pn++ < 6) logf("coop: brain %08x drove a PUPPET here - its AI think step is skipped (the host drives it)", edi);
                return 1;
            }
    }
    for (int i = 0; i < g_own_brains_n; i++)
        if ((brain - g_own_brains[i]) < 0x1FE0 || (edi - g_own_brains[i]) < 0x1FE0) {   // inside one of our brain slots
            static uint32_t n;
            if (n++ < 4) logf("coop: brain %08x is one of OURS - its AI think step is skipped (the partner drives it)", brain);
            return 1;
        }
    return 0;
}
// THE CLONE AS A PLAYER FOR THE ENEMY AI (owner 20261201, "Yes, try it"; the rule "never flip the clone's kind" bent for the
// ENEMY think only). Measured on -143 (matched local runs, the rider is the target): enemies on the joiner looked > 35 deg
// off him 20% in sight / 46% out of sight vs 9% / 25% on the host, firing 6% vs 9.5% unseen. The AI branches on
// "target +0xC4 == 2" (a player) in 31 places (0x1a0050: a player's position from a stored record, 0x1a7b12: the "player"
// byte of a threat, 0x1a25a9 / 0x1a2d7a: a player's +0x2E0 ...); the clone is kind 1, so the joiner always took the NPC
// branch. Now, while an ENEMY brain (its body's team +0x39C differs from our player's) runs its think step FUN_00195A00 on
// the HOST, the clone's +0xC4 reads 2; it is put back the moment that think returns, so squadmates, the squad roster code
// and everything else keep seeing kind 1. COOP_CLONE_AS_PLAYER=0 = off.
volatile uint32_t g_cap_on = 0xFFFFFFFF, g_cap_body, g_cap_old, g_cap_set, g_cap_n;
// ...and in the ROSTER (owner 20261201 on -144: "one shotgunner only attacked when the host came beside him, as if enemies
// spawn with only the host as target"): the game's own "who is near / who can I see" logic during an enemy's turn walks the
// squad roster (registry + 0x22974: slots 0..2 squadmates, 3 our player - FUN_001ad440 sight, FUN_0018cdf0 nearness, used
// by the combat and spawner code). The clone is never there. During an ENEMY think it now sits in a FREE slot (0..2), taken
// out the moment the think returns - squad code never sees it. COOP_CLONE_ROSTER=0 = off.
volatile uint32_t g_cap_ros = 0xFFFFFFFF, g_cap_slot = 0xFFFFFFFF, g_cap_rn, g_cap_full;
extern "C" void coop_think_pre(uint32_t owner, uint32_t brain_edi)
{
    g_cap_set = 0;
    // FUN_00195A00 gets the action owner in EAX and the BRAIN in EDI (the think-skip notes): the brain is EDI's whose +0x8C
    // is a pawn body, else EAX's (the first try read EAX only and never matched an enemy)
    uint32_t brain = 0;
    for (int t = 0; t < 2 && !brain; t++) {
        uint32_t cand = t == 0 ? brain_edi : owner, bb = 0, vt = 0;
        if (cand >= 0x80000000 && cand < 0x84000000 && coop_safe_copy(&bb, cand + 0x8C, 4) && bb >= 0x80000000 && bb < 0x84000000 &&
            coop_safe_copy(&vt, bb, 4) && vt == 0x0028C1E8) brain = cand;
    }
    if (g_cap_on == 0xFFFFFFFF) { char e[8] = {0}; g_cap_on = !(GetEnvironmentVariableA("COOP_CLONE_AS_PLAYER", e, sizeof e) && e[0] == '0'); }
    if (!g_cap_on || g_cfg.coop_role != 1 || g_partner_gone || coop_peer_spectating()) return;   // playing alone: the parked clone is nobody's target
    uint32_t c = g_p10_gdst;
    if (c < 0x80000000 || c >= 0x84000000 || brain < 0x80000000 || brain >= 0x84000000) return;
    uint32_t body = 0, R = *(volatile uint32_t *)(uintptr_t)0x002D1988, me = 0, kind = 0, life = 1;
    if (!coop_safe_copy(&body, brain + 0x8C, 4) || body < 0x80000000 || body >= 0x84000000 || body == c) return;
    if (!coop_safe_copy(&me, R + 0x22980, 4) || me < 0x80000000 || me >= 0x84000000) return;
    uint32_t bt = 0, mt = 1;
    if (!coop_safe_copy(&bt, body + 0x39C, 4) || !coop_safe_copy(&mt, me + 0x39C, 4) || bt == mt) return;   // not an enemy
    if (!coop_safe_copy(&kind, c + 0xC4, 4) || kind != 1 || !coop_safe_copy(&life, c + 0x384, 4) || life != 0) return;
    g_cap_body = c; g_cap_old = kind; g_cap_set = 1;
    *(volatile uint32_t *)(uintptr_t)(c + 0xC4) = 2;
    if (g_cap_ros == 0xFFFFFFFF) { char e[8] = {0}; g_cap_ros = !(GetEnvironmentVariableA("COOP_CLONE_ROSTER", e, sizeof e) && e[0] == '0'); }
    g_cap_slot = 0xFFFFFFFF;
    if (g_cap_ros) {
        volatile uint32_t *ros = (volatile uint32_t *)(uintptr_t)(R + 0x22974);
        bool there = false;
        for (int k = 0; k < 4; k++) if (ros[k] == c) there = true;
        for (int k = 0; k < 3 && !there && g_cap_slot == 0xFFFFFFFF; k++) if (ros[k] == 0) { ros[k] = c; g_cap_slot = (uint32_t)k; }
        if (g_cap_slot != 0xFFFFFFFF && g_cap_rn++ == 0) logf("coop: clone as player: the clone %08x sits in roster slot %u during each enemy think", c, g_cap_slot);
        if (g_cap_slot == 0xFFFFFFFF && !there && g_cap_full++ == 0)
            logf("coop: clone as player: no free roster slot (%08x %08x %08x %08x) - the clone stays out of the roster", ros[0], ros[1], ros[2], ros[3]);
    }
    if (g_cap_n++ == 0) logf("coop: clone as player: the enemy think steps see the clone %08x as a PLAYER (kind 1 -> 2 during each enemy think)", c);
}
extern "C" void coop_think_post(void)
{
    if (g_cap_set) {
        *(volatile uint32_t *)(uintptr_t)(g_cap_body + 0xC4) = g_cap_old; g_cap_set = 0;
        if (g_cap_slot < 3) {
            uint32_t R = *(volatile uint32_t *)(uintptr_t)0x002D1988;
            if (R >= 0x80000000 && R < 0x84000000) {
                volatile uint32_t *ros = (volatile uint32_t *)(uintptr_t)(R + 0x22974);
                if (ros[g_cap_slot] == g_cap_body) ros[g_cap_slot] = 0;
            }
            g_cap_slot = 0xFFFFFFFF;
        }
    }
}
__declspec(naked) void coop_think_orig()   // FUN_00195A00 with its displaced prologue; its own RET returns to our caller
{
    __asm {
        push ecx                            // the displaced prologue, re-run
        push esi
        mov esi, eax
        call dword ptr [g_think_call]       // was: call FUN_0018D840 (relative)
        jmp dword ptr [g_think_out]
    }
}
__declspec(naked) void coop_thunk_think()
{
    __asm {
        pushad
        push edi
        push eax
        call coop_brain_is_own
        mov dword ptr [g_think_skip], eax
        add esp, 8
        popad
        cmp dword ptr [g_think_skip], 0
        jne skip
        pushad
        push edi
        push eax
        call coop_think_pre
        add esp, 8
        popad
        call coop_think_orig                // the think runs as a subroutine: the clone's kind is restored after it
        pushad
        call coop_think_post
        popad
        ret
    skip:
        ret
    }
}
void install_think_skip()
{
    static bool done;
    if (done) return;
    const uint8_t expect[9] = {0x51, 0x56, 0x8B, 0xF0, 0xE8, 0x37, 0x7E, 0xFF, 0xFF};
    uint32_t site = xbe_va(0x00195A00);
    auto *code = (uint8_t *)(uintptr_t)site;
    if (memcmp(code, expect, sizeof expect) != 0) { logf("coop: think skip NOT installed (bytes differ at FUN_00195A00)"); return; }
    done = true;
    g_think_call = xbe_va(0x0018D840);
    g_think_out = site + sizeof expect;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_think - (site + 5));
    code[0] = 0xE9; memcpy(code + 1, &rel, 4);
    for (int i = 5; i < 9; i++) code[i] = 0x90;
    logf("coop: think skip installed at FUN_00195A00 (our own bodies' brains do not think)");
}
// REAL CHECKPOINTS (playtest 20261114 #7, owner: "the teleport rule is applied to some part-streamer event, not to the
// real checkpoint"). The game's "checkpoint reached" popup is the localized string C9ABBCB2 (MainUS.bin entry 488, the
// id comes from the level data). Every localized text goes through FUN_001F3A80 (stdcall, arg = the string id; ECX =
// the loc manager) - a lookup of C9ABBCB2 while playing = the game shows that popup on THIS copy = our player reached a
// real checkpoint. Hook: the 5-byte entry A0 0E 3B 2F 00 (mov al, [0x2F3B0E]) re-run.
volatile uint32_t g_loc_out;
// (g_cp_popup_ms: declared with the forward declarations)
extern "C" void __cdecl coop_loc_lookup(uint32_t id)
{
    if (!g_cfg.coop_role) return;
    uint64_t now = GetTickCount64();
    if (id == 0xC9ABBCB2) {
        static uint64_t last;
        if (now - last > 3000) {   // one popup = a few lookups
            logf("coop: checkpoint: the game shows CHECKPOINT REACHED here (string C9ABBCB2)");
            g_cp_popup_ms = now;
        }
        last = now;
        return;
    }
    static uint32_t seen[64]; static int nseen;   // probe: other ids looked up in play (first 64 distinct)
    if (nseen >= 64) return;
    for (int i = 0; i < nseen; i++) if (seen[i] == id) return;
    seen[nseen++] = id;
    logf("coop: loc lookup: string %08x", id);
}
__declspec(naked) void coop_thunk_loc()
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 0x24]     // the string id (stdcall arg 1, above the return address)
        push eax
        call coop_loc_lookup
        add esp, 4
        popad
        mov al, byte ptr ds:[0x002F3B0E]    // the displaced entry, re-run
        jmp dword ptr [g_loc_out]
    }
}
void install_loc_probe()
{
    static bool done;
    if (done) return;
    const uint8_t expect[5] = {0xA0, 0x0E, 0x3B, 0x2F, 0x00};
    uint32_t site = xbe_va(0x001F3A80);
    auto *code = (uint8_t *)(uintptr_t)site;
    if (memcmp(code, expect, sizeof expect) != 0) { logf("coop: checkpoint probe NOT installed (bytes differ at FUN_001F3A80)"); return; }
    done = true;
    g_loc_out = site + sizeof expect;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_loc - (site + 5));
    code[0] = 0xE9; memcpy(code + 1, &rel, 4);
    logf("coop: checkpoint probe installed at FUN_001F3A80 (string lookups)");
}
// CO-OP SPRINT (owner 20261115). The player's movement = FUN_001CC490(forward, strafe) (stdcall, RET 8; ESI = the player
// controller), called once per player update at 0x1ECFBC: speeds 6.0 forward / strafe, 5.5 back, capped at 4.5 (crouch
// 3.0 / 2.0, aiming 3.25); it leaves the world velocity at controller +0x60..+0x6C and the speed at +0x20 (the walk
// bob runs on it). The call goes through coop_thunk_move: the game's function, then - while our player sprints - the
// velocity and the speed times COOP_SPRINT_MUL (1.3; was 1.6). The accumulated local velocity (+0xF0..) is untouched, so nothing
// compounds and the stop is immediate.
volatile int g_coop_sprint_allowed;
volatile int g_coop_sprinting;
volatile float g_coop_sprint_blend;
volatile uint32_t g_move_fn;
extern "C" void __cdecl coop_sprint_scale(uint32_t ctrl)
{
    {   // COOP_FIRE_PROBE=1 (test, Glock report 20261115): our weapon per player update while the trigger is held
        static int probe = -1;
        if (probe < 0) { char e[8] = {0}; probe = GetEnvironmentVariableA("COOP_FIRE_PROBE", e, sizeof e) && e[0] == '1'; }
        if (probe && ctrl >= 0x80000000 && ctrl < 0x84000000) {
            uint32_t body = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
            uint32_t W = (body >= 0x80000000 && body < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(body + 0x278 + 0x28) : 0;
            if (W >= 0x80000000 && W < 0x84000000) {
                int st = *(volatile int *)(uintptr_t)(W + 0xD8), trig = *(volatile uint8_t *)(uintptr_t)(W + 0x105), clip = -1;
                uint32_t cp = *(volatile uint32_t *)(uintptr_t)(W + 0xF4);
                if (cp >= 0x80000000 && cp < 0x84000000) clip = *(volatile int16_t *)(uintptr_t)(cp + 0x18);
                static int lst = -9, lclip = -9, ltrig = -9;
                if (st == 1 || st != lst || clip != lclip)
                    logf("coop: fire probe: frame %u trig %d state %d clip %d | W+DC %.3f W+E0 %.3f W+E4 %.3f W+E8 %.3f inv+DC %.3f W+D8..: %08x %08x %08x %08x", (uint32_t)g_frame_count.load(), trig, st, clip,
                         *(volatile float *)(uintptr_t)(W + 0xDC), *(volatile float *)(uintptr_t)(W + 0xE0), *(volatile float *)(uintptr_t)(W + 0xE4), *(volatile float *)(uintptr_t)(W + 0xE8),
                         *(volatile float *)(uintptr_t)(body + 0x278 + 0xDC), *(volatile uint32_t *)(uintptr_t)(W + 0xD8), *(volatile uint32_t *)(uintptr_t)(W + 0xDC), *(volatile uint32_t *)(uintptr_t)(W + 0xFC), *(volatile uint32_t *)(uintptr_t)(W + 0x100));
                lst = st; lclip = clip; ltrig = trig;
            }
        }
    }
    if (!g_coop_sprinting || ctrl != g_coop_last_ctrl || ctrl < 0x80000000 || ctrl >= 0x84000000) return;
    static float mul = -1.0f;
    if (mul < 0.0f) { char e[16] = {0}; mul = GetEnvironmentVariableA("COOP_SPRINT_MUL", e, sizeof e) ? (float)atof(e) : 1.3f; if (!(mul > 0.5f && mul < 4.0f)) mul = 1.3f; }   // owner 20261115: 1.6 -> 1.3
    volatile float *v = (volatile float *)(uintptr_t)(ctrl + 0x60);
    for (int i = 0; i < 4; i++) v[i] *= mul;
    *(volatile float *)(uintptr_t)(ctrl + 0x20) *= mul;
}
__declspec(naked) void coop_thunk_move()
{
    __asm {
        push dword ptr [esp + 8]            // strafe (the caller's 2nd arg)
        push dword ptr [esp + 8]            // forward (the caller's 1st arg, now 8 above)
        call dword ptr [g_move_fn]          // FUN_001CC490 (RET 8: takes our two pushes)
        pushad
        push esi                            // the player controller
        call coop_sprint_scale
        add esp, 4
        popad
        ret 8                               // the caller's two args
    }
}
void install_sprint()
{
    static bool done;
    if (done) return;
    {   // COOP_SPRINT=1 (tests without the lobby): sprint allowed
        char e[8] = {0};
        if (GetEnvironmentVariableA("COOP_SPRINT", e, sizeof e) && e[0] == '1') g_coop_sprint_allowed = 1;
    }
    uint32_t site = xbe_va(0x001ECFBC);
    auto *code = (uint8_t *)(uintptr_t)site;
    int32_t rel0; memcpy(&rel0, code + 1, 4);
    if (code[0] != 0xE8 || site + 5 + rel0 != xbe_va(0x001CC490)) { logf("coop: sprint NOT installed (the movement call at 0x1ECFBC differs)"); return; }
    done = true;
    g_move_fn = xbe_va(0x001CC490);
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_move - (site + 5));
    memcpy(code + 1, &rel, 4);
    logf("coop: sprint installed (the movement call at 0x1ECFBC; allowed %d)", g_coop_sprint_allowed);
}
void install_formation_guard()
{
    static bool done;
    if (done) return;
    const uint8_t expect[9] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x14};
    uint32_t site = xbe_va(0x001A01A0);
    auto *code = (uint8_t *)(uintptr_t)site;
    if (memcmp(code, expect, sizeof expect) != 0) { logf("coop: formation guard NOT installed (bytes differ at FUN_001A01A0)"); return; }
    done = true;
    g_fg_out = site + sizeof expect;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_formation - (site + 5));
    code[0] = 0xE9; memcpy(code + 1, &rel, 4);
    for (int i = 5; i < 9; i++) code[i] = 0x90;
    logf("coop: formation guard installed at FUN_001A01A0");
}

__declspec(naked) void level_thunk()
{
    __asm {
        mov eax, [esp + 4]
        pushad
        push eax
        call coop_log_level_arg
        add esp, 4
        mov eax, [esp + 0x1C]               // the level-part object again (pushad's saved EAX): a callee may reuse its
        push eax                            // argument slot, so each call gets its own push (20261130: the old shared
        call coop_level_prepare             // push crashed the level load once coop_log_level_arg grew)
        add esp, 4
        popad
        push ebp
        mov ebp, [esp + 8]
        jmp dword ptr [g_level_out]
    }
}

__declspec(naked) void level_loop_thunk()
{
    __asm {
        mov eax, [ebp + 0x34]
        xor edi, edi
        pushad
        push ebp
        call coop_level_tail_read
        add esp, 4
        popad
        jmp dword ptr [g_loop_out]
    }
}

// Stage 2 pilot helper thunks: replicate the loader loop's own register state at the
// moment it queues and registers each unit (loop body disasm 1EB4D0-1EB542):
//   queue:    esi = unit, ebx = *0x2D45D4 (world), edx = [unit] (vtable), ecx = -1,
//             eax = 8, then push 0 / push unit / push q (q = *0x2D45F4) and call
//             FUN_000e0820.
//   register: same esi/ebx/edx kept, eax = unit, push ebx (world), call FUN_001ce1f0.
__declspec(naked) void stage2_queue_loop()
{
    __asm {
        pushad
        mov esi, dword ptr [g_s2_a1]        // unit
        mov ebx, dword ptr [g_s2_a3]        // world value
        mov edx, dword ptr [g_s2_a4]        // vtable = [unit]
        mov ecx, -1
        mov eax, 8
        push 0
        push esi
        mov eax, dword ptr [g_s2_a2]        // q
        push eax
        call dword ptr [g_s2_fn]            // (q, unit, 0), stdcall; frees its args
        popad
        retn
    }
}

__declspec(naked) void stage2_wreg()
{
    __asm {
        pushad
        mov esi, dword ptr [g_s2_a1]        // unit
        mov ebx, dword ptr [g_s2_a3]        // world value
        mov edx, dword ptr [g_s2_a4]        // vtable
        mov eax, esi
        push ebx
        call dword ptr [g_s2_fn]            // stdcall (world); frees its arg
        popad
        retn
    }
}

// Pilot 11: FUN_001ce1f0 world-register (the spawn driver's tail call at 0x1df42f:
// MOV EAX,EBP; PUSH world; CALL 001ce1f0; the callee is stdcall RET 0x4 — verified
// in the disasm tail 001ce25f). Pushes the body onto the world tick list
// ([world+0x5CB4] head; body+0xB0 next; body+0x54 self; body+0x34 list insert).
__declspec(naked) void coop_thunk_wreg()
{
    __asm {
        pushad
        mov eax, dword ptr [g_wreg_body]
        mov ecx, dword ptr [g_wreg_world]
        push ecx
        mov eax, dword ptr [g_wreg_body]
        call dword ptr [g_wreg_fn]          // stdcall RET 0x4: cleans the pushed arg
        popad
        retn
    }
}
