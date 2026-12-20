// Mid-mission saves: the last checkpoint is kept in a file; CONTINUE LAST GAME starts its mission there (checkpoints.cpp).
#pragma once

void install_checkpoints();
void checkpoints_continue();              // PCContinue (CONTINUE LAST GAME on the main menu)
void checkpoints_page(const char *page);  // each front-end page change (input/bindings.cpp): a completed mission drops it
void checkpoints_drop(const char *why);   // the kept checkpoint goes (RESTART MISSION, fe/calls.cpp)
// HOT JOINING (co-op): the HOST keeps its latest checkpoint of the running mission in memory (no file); a joiner who joins
// the running game gets it and starts the mission there (fe/coop_menu.cpp)
#include <cstddef>
#include <cstdint>
#include <vector>
bool checkpoints_coop_pack(std::vector<uint8_t> &out);           // host: the snapshot of the running mission; false = none yet
bool checkpoints_coop_use(const uint8_t *data, size_t n);        // joiner: the next mission start begins at this snapshot
void checkpoints_coop_continue(const uint8_t *data, size_t n);   // joiner: the host's CONTINUE - restart at its checkpoint if ours differs
void checkpoints_coop_present(int index);                        // joiner: we were playing when the host reached this checkpoint
