// Blood (blood.cpp): wall and floor splatters behind hit characters, the red hit puff, blood painted on hit bodies, and the
// game's bullet holes kept longer and made further out. VIOLENCE in CO-OP OPTIONS.
#pragma once

#include <cstdint>

void install_blood_patch();
// Body blood (blood.cpp "BLOOD ON BODIES"): decals in the soldier mesh's rest pose (register 0 before skinning).
// BloodPoint: centre, side axes divided by the decal's width, normal (toward the shooter) - rest pose space.
struct BloodPoint { float p[4], t[4], b[4], n[4]; };
// a skinned draw's soldier: eye_model = the camera's position in the draw's model space (c10-c13); 0 = none hit
uint32_t blood_match(uint32_t frame, const float eye_model[3], uint32_t mesh);
// this frame's pick, if it is `body`'s: the shot's line (point, direction) in the body's model space
int blood_pick_begin(uint32_t frame, uint32_t body, int tiles[8], float pm[8][3], float dm[8][3]);   // how many (up to 8 a frame)
int blood_pick_tiles();   // the tiles in use (last frame's picks, read before this frame's first skinned draw)
// last frame's pick read back: px[y][x] = rest pose xyz, w = slot + 1 (0 nothing); 9 x 9, 2 cm a pixel, the shot's line
// through 4,4; slot_mesh = each slot's vertex data
void blood_pick_result(int tile, bool drawn, const float px[9][9][4], const uint32_t *slot_mesh, int nslots);
// the blood mask of `body` on `mesh` (0-31; -1 none), made (create, the least recently drawn reused; *fresh = to clear) on demand
int blood_mask(uint32_t frame, uint32_t body, uint32_t mesh, bool create, bool *fresh);
// the picked hits of `body` on `mesh` still to bake into its mask (taken)
int blood_bake_take(uint32_t body, uint32_t mesh, BloodPoint *pts, float *U, int max);
// the blood sheet (the bulletholes texture, row 7 = the splatter tiles) for the shaders' sampler 3; null when not loaded
void *blood_sheet_resource();
// any body decal (or the BODYTEST switch): LIGHTING off still captures the camera for them
bool blood_body_any();
// RAGDOLL / DEATH SMEARS (blood.cpp): whether `body` (a dying soldier, his smears not over) wants its bones this frame; a
// skinned draw of his hands them in (its bone palette, c60 on: 3 rows a bone, model space); blood_frame_end at the frame
// swap reads the game's pawn list for new deaths and tests the bones against the world
bool blood_wants_bones(uint32_t body);
void blood_body_bones(uint32_t frame, uint32_t body, const float (*pal)[4], int nbones);
void blood_frame_end();
