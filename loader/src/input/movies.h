// Skip any movie with A, START or Enter, also ones the game would not let you skip yet (input/movies.cpp).
#pragma once

#include <cstdint>

// Once per pad poll on the game thread, with the Xbox pad state the game gets and whether Enter is held.
void movies_poll(uint16_t buttons, const uint8_t analog[8], bool enter);
bool movie_playing(); // a movie that does not loop is playing (the menus' backgrounds loop)
bool movies_playing();
int movies_state();                       // co-op: the movie player's state (+0x1A8; 0x1C playing, 0x37 idle), -1 = no player
void movies_stop(const char *why);        // co-op: the game's stop request (+0x1B9) on the movie that plays (any state but idle) // a movie plays (briefings, cinematics)
const char *movies_name(); // the playing movie's file name ("" when none)
