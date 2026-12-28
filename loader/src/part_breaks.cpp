// A crash of the game itself (mission 7, the change to part 3: ACCESS_VIOLATION at 0x1683F1, about one run in three).
//
// An explosion breaks far panes a little later than near ones: FUN_00168FE0 puts such a break in a ring of 32 at
// [0x2D1990] + 0x53EA0 (pane +0x10F00, its record +0x10F80, bit number +0x11080, seconds left +0x110C0; pane 0 = free),
// and FUN_001690D0 carries it out when its time is up, clearing a bit through [record + 8]. Pane and record lie in the
// memory of a level part. When a part is given up (FUN_001EB6B0) FUN_001EB1F0 clears the game's other lists of what lies
// in that part's memory region (slot + 0x28 = its number, regions at 0x2D12F4, 0x24 bytes each: start, end), but not this
// ring, which only a level load empties. A break still waiting then wrote through whatever the next part's file had put there.
//
// So the ring gets the same treatment at the same moment. Breaks of the other part stay: the game has marked their panes
// as breaking, and a pane whose break is lost can not be broken by an explosion any more.
// BLACK_PART_BREAKS=0 (tests): the game's own behaviour.
#include "part_breaks.h"

#include "common.h"
#include "xbe.h"

#include <cstdlib>
#include <cstring>

extern "C" {
uint32_t g_pb_stop;   // FUN_001EB1F0
void __cdecl pb_part_given_up(uint32_t slot);
}

namespace {

constexpr uint32_t kSite = 0x001EB6D7;      // in FUN_001EB6B0: call FUN_001EB1F0(slot), slot also in ebp
constexpr uint32_t kStop = 0x001EB1F0;
constexpr uint32_t kWorld = 0x002D1990;
constexpr uint32_t kRegions = 0x002D12F4;
constexpr uint32_t kRegionCount = 24;       // the game's own searches end at 0x2D1658
constexpr uint32_t kRing = 0x53EA0, kPane = 0x10F00, kRecord = 0x10F80;

uint32_t &at(uint32_t a) { return *(uint32_t *)(uintptr_t)a; }

__declspec(naked) void pb_thunk()
{
    __asm {
        push dword ptr [esp + 4]
        call dword ptr [g_pb_stop]      // ret 4
        pushad
        push ebp
        call pb_part_given_up
        add esp, 4
        popad
        ret 4
    }
}

} // namespace

extern "C" void __cdecl pb_part_given_up(uint32_t slot)
{
    const uint32_t world = at(xbe_va(kWorld)), region = at(slot + 0x28);
    if (!world || region >= kRegionCount) return;
    const uint32_t start = at(xbe_va(kRegions) + region * 0x24), end = at(xbe_va(kRegions) + region * 0x24 + 4);
    uint32_t dropped = 0, kept = 0;
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t &pane = at(world + kRing + kPane + i * 4);
        const uint32_t record = at(world + kRing + kRecord + i * 4);
        if (!pane) continue;
        if ((pane >= start && pane < end) || (record >= start && record < end)) pane = 0, dropped++;
        else kept++;
    }
    if (dropped || kept)
        logf("part breaks: level part %d given up (region %u, %08x..%08x): %u waiting break(s) dropped with it, %u of the other part kept",
             (int)at(slot + 8), region, start, end, dropped, kept);
}

void install_part_breaks_patch()
{
    if (const char *e = getenv("BLACK_PART_BREAKS")) if (!atoi(e)) { logf("part breaks: off"); return; }
    uint8_t *site = (uint8_t *)(uintptr_t)xbe_va(kSite);
    int32_t rel;
    memcpy(&rel, site + 1, 4);
    if (site[0] != 0xE8 || (uint32_t)(uintptr_t)site + 5 + rel != xbe_va(kStop)) {
        logf("part breaks: the call at 0x%08x does not match this build - not installed", xbe_va(kSite));
        return;
    }
    g_pb_stop = xbe_va(kStop);
    const int32_t nrel = (int32_t)((uintptr_t)pb_thunk - ((uintptr_t)site + 5));
    memcpy(site + 1, &nrel, 4);
    logf("part breaks: installed");
}
