// MODERN AIM: the pad's look stick turns the view like a current console shooter (input/padlook.cpp).
#pragma once

#include <cstdint>

// Once per pad poll, after every input source is merged (input/xinput.cpp). With g_cfg.modern_aim on and the player in
// play, the look stick becomes this frame's view angles (added to the mouse angle) and its axes are zeroed so the game's
// own stick path sees a centred stick. look: the player may turn (not downed, not a hot join spectator).
void padlook_poll(int16_t &lx, int16_t &ly, int16_t &rx, int16_t &ry, bool look);
// The CO-OP options' MODERN AIM level (black.ini modern_aim): 0 OFF, 1 LOW, 2 MED, 3 HIGH; saved, logged, live from the
// next poll. padlook_name: the level as the row shows it.
void padlook_set(int level);
const char *padlook_name();
