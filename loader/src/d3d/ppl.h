// Per-pixel lighting prototype (BLACK_PPL=1 or black.ini "ppl = 1"; off by default and then a no-op).
// Lightmapped level geometry gets an extra per-pixel light pass inside its translated pixel shader:
// a face normal from screen-space derivatives of the object-space position, bumped by a height map
// taken from the diffuse texture's luminance (4 taps, central differences), Lambert + Blinn-Phong
// from camera-relative lights (the player's muzzle flash; BLACK_PPL=2 adds a dim head lamp).
#pragma once

#include <d3d9.h>

#include <cstdint>
#include <string>

namespace xd3d {

struct VertexShader;

int ppl_level();                              // 0 OFF, 1 LOW, 2 MED, 3 HIGH (+ lamp glints, sun glint), 4 ULTRA (+ soft and screen-space shadows), 5 ULTRA + a head lamp (tests)
bool ppl_high();                              // LIGHTING HIGH: the lamps' / bulbs' / halos' glints and the sun's
float ppl_floor_below();                      // the height of the floor under the camera (none: -1e6)
bool ppl_ultra();                             // LIGHTING ULTRA (shader model 3): soft shadow edges, characters and props cast shadows (screen space)
bool ppl_ultra_shader();                      // ULTRA's lit shader in use (BLACK_PPL_ULTRA_SHADER=0, tests: HIGH's)
bool ppl_world_vs(const VertexShader *vs);    // lightmapped level geometry: v0 FLOAT3 + v9 + v10, no normal
                                              // (also lit: the first-person gun and arms, g_fov_viewmodel)
bool ppl_begin_draw(const VertexShader *vs, bool has_ps); // this draw gets the light pass (sets the flag the PS key reads)
void ppl_cancel();
bool ppl_this_draw();
void ppl_upload(IDirect3DDevice9 *d);         // pixel shader c24..c29 for this draw
void ppl_upload_vs(IDirect3DDevice9 *d);
void ppl_frame_prepare(const VertexShader *vs); // once a frame, before a draw applies its state: world lights + shadow cube
bool ppl_world_rows(float rows[3][4], float inv[2]);
void ppl_capture_camera(const VertexShader *vs);   // LIGHTING off: keep the frame's world -> clip rows (the co-op PARTNER tag)
bool ppl_world_to_view(const float X[3], float v[3]);   // a world point -> the view space the shaders' TEXCOORD4 holds (body blood); false = no camera
bool ppl_inv_proj(float *inv_p00, float *inv_p11);      // 1 / P00, 1 / P11 of the frame's camera (c201)
bool ppl_camera_eye(float eye[3]);                       // the frame's camera position (world)
bool ppl_world_to_picture(const float X[3], float out[2]);   // a world point -> fractions of the picture; false = behind / no rows
bool ppl_draw_in_world_space();
bool ppl_draw_model_to_world(float m[3][4]); // a draw in its own space (a prop): its model -> world rows (this frame's pinned camera only)
const char *ppl_ps_bake();                               // the painted light's shadow edges given to the sun's map, pixel shader text after the textures are read
const char *ppl_ps_bake_test();                          // tests: BLACK_PPL_NOBAKE / BLACK_PPL_SUNFIT, pixel shader text after the textures are read
// ppl_shadow.cpp
void ppl_capture(const VertexShader *vs, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv,
                 uint32_t stride_bytes, uint64_t key);
bool ppl_capture_done(const VertexShader *vs, uint32_t count, uint64_t key, int *pos = nullptr); // ppl_capture needs no vertices from this draw
void ppl_prop_capture(const VertexShader *vs, uint32_t xprim, const uint16_t *idx, uint32_t count, uint32_t first, const float *conv,
                      uint32_t stride_bytes, uint64_t key); // only ppl_capture's prop part (a geometry-cache draw: the level part is done)
bool ppl_shadow_render(const float wpos[3], const float vpos[3], float reach);
// ppl_water.cpp: the game's water (flat translucent sheets) gets its own pixel shader - ripples, Fresnel, glints, the lights'
// reflections; ULTRA: the scene reflected, soft shores
void ppl_water_pre(const VertexShader *vs, uint64_t key);                // before the draw's state: ULTRA frame + depth copies
void ppl_water_learn(const VertexShader *vs, const float *verts, uint32_t stride_bytes, uint32_t n, uint64_t key, uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base); // after conversion
IDirect3DPixelShader9 *ppl_water_shader(const VertexShader *vs, uint64_t key); // a known water draw: its pixel shader (else null)
void ppl_water_upload(IDirect3DDevice9 *d);                             // its constants and textures (after the shader is bound)
void ppl_water_release();
void ppl_water_frame(float vw[3][4], float lights[16][4], int *nl, float inv[2]); // ppl.cpp: view -> world rows, 8 lights (view), 1 / P00, 1 / P11
void ppl_view_up_and_sun(float up[4], float sun[4]);                    // ppl.cpp
bool ppl_shadow_bind(IDirect3DDevice9 *d, const float wpos[3]);
void ppl_release_targets();
bool ppl_shadow_has(const float wpos[3]); // the big cube holds this light
bool ppl_lamp_cube(int i, const float wpos[3], float reach, bool probe = true); // the lights' cubes (v13z): kept, re-rendered when the level grows; probe: the sealed test
bool ppl_lamp_cube_sealed(int i); // its light sits inside an object (a surface within 0.8 m in 60 % of directions)
void ppl_lamp_cube_bind(IDirect3DDevice9 *d, int stage, int i); // sampler 6 + stage <- pool cube i (-1: none)
uint32_t ppl_lamp_hard_res();                                    // v15f: the lamp's sharp cube, a face (BLACK_PPL_ENVRES; < 64: none)
bool ppl_lamp_hard_cube(const float wpos[3], float reach);       // rendered / kept for the lamp; false: not ready (the pool cube serves)
void ppl_lamp_hard_cube_bind(IDirect3DDevice9 *d);               // sampler 6 <- it
// ULTRA's screen-space shadows: the scene's depth as view depth in metres, copied before the game clears it (device.cpp
// D3DDevice_Clear); the lit pixel shader traces each light's ray through it (the last capture, reprojected)
void ppl_depth_scene(IDirect3DSurface9 *ds);                         // the depth surface this frame's world draws use
void ppl_depth_capture(IDirect3DSurface9 *ds, IDirect3DTexture9 *intz); // before a depth clear: copied if it is the scene's
IDirect3DTexture9 *ppl_depth_tex(float rows[3][4]);                  // the last capture (nullptr: none) and its frame's world -> clip x / y / w rows
bool ppl_depth_params(float rows[3][4], float ab[2]);                // ppl.cpp: this frame's world -> clip x / y / w rows, depth = A + B / w
// ppl_mask.cpp: ULTRA's screen-space shadows and the tested lights' wall tests / level shadows, done once a frame into a
// half-size mask (0: r world light, g the lamps' share taken, b slot lights, a depth; 1, 2: wall tests 0-7; 3: r wall
// test 8, g the level shadow); the lit pixel shader reads it instead (BLACK_PPL_SSMASK=0: traces and taps as before)
constexpr int kMaskLamps = 10; // ULTRA's tested lights (with the mask: all 10)
struct PplMaskIn {
    float sun[4];                          // world, toward the world light; w: 1 traced
    float lp[kMaskLamps][4];               // tested lights' cubes: world position, reach (0: none)
    float lb[kMaskLamps];                  // their brightness x fade (0: not a lamp)
    float lr[kMaskLamps];                  // their lights' reach
    float st[4][4];                        // the slot lights' maps: where drawn from, tile (-1: not drawn yet, -2: no test)
    float lt[kMaskLamps];                  // their shadow-atlas tiles (-1: none)
    IDirect3DBaseTexture9 *cube[kMaskLamps];
    float sl[4][4];                        // slot lights that light: world position, reach (0: none)
    float sw[4];                           // their brightness
    float soft, glint_fr, env_share, env_len; // the lamps' size, a far glint's reach / reach, ENVSHADOW, ENVLEN
    float ss_len, ss_thick, lampsh, hard;
    int steps;
    IDirect3DTexture9 *cl = nullptr, *atlas = nullptr; // stage 2: the clustered lights' texture and the shadow atlas (every lamp's level shadow)
    float cl_consts[4] = {};                          // P00, P11, the depth slice's scale and bias
    IDirect3DTexture9 *propmap = nullptr;             // the settled props' (kSunProps): they cast, the level only keeps the sun out
    float pm[3][4] = {};
    bool sunonly = false, swap = false;               // LIGHTING MED / HIGH: the sun's part alone, one target; swap: the painted shadows give way to the sun's here
    float mv[8][4] = {};                              // the soldiers near: middle, radius (0: none) - the sun's ray counts hits on them only
    IDirect3DTexture9 *sunmap = nullptr;              // ppl_sun_map (mission 6's sun), nullptr: none
    float sm[3][4] = {};                              // world -> its u, v, depth
};
int ppl_ss_steps();
void ppl_mask_prepare();  // from the menu on: the mask's / the water's shader built beside the game
void ppl_water_prepare();
bool ppl_mask_on();
bool ppl_sun_pass();      // MED / HIGH (shader model 3): the light pass reads the sun's part of the mask (sampler 15)
bool ppl_sun_pass_now();  // ... and that is the LIGHTING in use
void ppl_mask_build(const PplMaskIn &in);                          // ppl_frame_prepare, after the lights and cubes
IDirect3DTexture9 *ppl_mask_tex(float rows[3][4], float size[4], IDirect3DTexture9 *more[3]); // this frame's (nullptr: none)
void ppl_mask_release();
// ppl_shadow.cpp: the lamps' shadow atlas (stage 2): an octahedral tile (512 x 512) of an 8192 x 8192 R16F texture per lamp,
// drawn once, again when its reach's geometry changes; -1: none yet (at most 2 drawn a frame). fade: 0-1 as it comes in
constexpr int kAtlasPerRow = 16, kAtlasTilePx = 512;
// tile_reach: the reach it was drawn for; eye: a brief light (gunfire, spark, explosion), place: where its map was drawn from.
// -1: not drawn yet (this frame's share is spent), -2: no maps at all
int ppl_atlas_tile(const float wpos[3], float reach, float *fade, float *tile_reach, const float *eye = nullptr, float *place = nullptr, bool own = false); // own: the player's muzzle flash
IDirect3DTexture9 *ppl_atlas_tex();
// ppl_shadow.cpp: the level seen from a far light (dir: world, toward it) around the eye; rows: world -> u, v, depth 0-1 (R32F)
constexpr int kSunMapPx = 2048; // (in the mask's and the water's shader text too)
enum { kSunLow, kSunWorld, kSunProps }; // mission 6's, on the horizon: the level and settled props; the other missions': the level alone, the settled props alone
IDirect3DTexture9 *ppl_sun_map(const float eye[3], const float dir[3], float rows[3][4], int kind);
void ppl_sun_disc(float disc[4]); // mission 6's sun from the camera: half its width, its top (tangents), brightness; 0: none
IDirect3DTexture9 *ppl_sun_map_now(float rows[3][4]); // this frame's, nullptr: none
IDirect3DBaseTexture9 *ppl_lamp_cube_tex(int i);                  // ppl_shadow.cpp: pool cube i (nullptr: none)
IDirect3DBaseTexture9 *ppl_lamp_hard_cube_tex();                  // ppl_shadow.cpp: the lamp's sharp cube (ppl_lamp_hard_cube_bind's)
// samplers 4-15 and pixel constants c23+ / vertex constants c201+ (the lighting's own): sent only when they change
void ppl_stage_bind(IDirect3DDevice9 *d, int stage, IDirect3DBaseTexture9 *t, int mode); // mode 1 point, 2 linear + clamp
void ppl_forget_sent(); // with forget_sent_state (draw.cpp): everything is sent again by the next draw
// ppl_bake.cpp: the level's painted light maps, sharpened
bool ppl_bake_on();
void ppl_bake_lost(IDirect3DBaseTexture9 *t);  // released or filled again (texture.cpp)
IDirect3DBaseTexture9 *ppl_baked(IDirect3DBaseTexture9 *t);
void ppl_bake_learn(const VertexShader *vs, const float *conv, uint32_t stride_floats, uint32_t n, uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base, uint64_t mesh);
bool ppl_bake_wants(const VertexShader *vs, uint32_t prim, uint64_t mesh);
void ppl_bake_pass();
void ppl_bake_release();
void ppl_ps_const_lost(int reg);  // another part wrote this pixel constant: ours goes out again
void ppl_shader_changed(bool ps); // a pixel (vertex) shader was bound: its literals overwrote constants - ours go out again
// the game's glows (lamp halos, fires) as lights: every programmable draw's converted vertices / immediate vertices
void ppl_draw_tris(uint32_t prim, const uint16_t *idx, uint32_t count, uint32_t base); // the next capture's triangles
void ppl_glow_capture(const VertexShader *vs, const float *conv, uint32_t stride_bytes, uint32_t n);
void ppl_glow_sprites(const float *pos, uint32_t pos_stride, const float *col, uint32_t col_stride, uint32_t n);
void ppl_glow_immediate(const VertexShader *vs, const float *verts, uint32_t n); // 16 float4 slots per vertex      // vertex shader c201: 1/P00, 1/P11 (clip -> view space)
void ppl_install();                           // startup: the explosion hook (world lights)
void ppl_sun_sample(const VertexShader *vs); // the world light: the characters' irradiance direction (each draw)
void ppl_probe(const VertexShader *vs);       // BLACK_PPL_PROBE=1: log the game's own point-light registers

// HLSL pieces for nv2a_psh.cpp
bool ppl_ps_bump(uint32_t tex_modes);   // a stage bump-maps: c19-c22 are the game's
const char *ppl_ps_decls(int mode);    // 0 base, 1: world lights 4-5 in c19-c22, 2: ps_3_0 - lights 4-12 in c32-c49, fog c50
const char *ppl_ps_epilogue(int mode);
bool ppl_sm3_on();                     // BLACK_PPL_SM3 (default on): lit draws as a vs_3_0 / ps_3_0 pair
int ppl_max_slots();
constexpr int kSm3Extra = 61;          // the ps_3_0 light pass: the world lights past the 4 slots (pplL3 29 + pplL4 4 + pplL5 8 + pplL6 8 + pplL7 8 + pplL8 4: build_sm3)
constexpr int kClExtra = 509;          // the clustered light pass (LIGHTING ULTRA with the shadow mask): every world light past the slots, from a texture
constexpr int kVl = 3 + kClExtra;      // the world lights picked a frame at most (g_vl)
bool ppl_clustered();                  // that pass in use: the lights in a texture with per-region lists (BLACK_PPL_CLUSTER=0: the 61 constant places)
void ppl_cluster_release();
constexpr int kFlatExtra = 25;         // ppl_sm3_flat: the world lights past the 4 slots in the unrolled light pass (was 8)
int ppl_flat_extra();                  // that count (BLACK_PPL_FLAT_LIGHTS: a test, 0-29)
extern int g_ppl_low_n; // LIGHTING LOW: the lights this lit draw's shader has room for (2 or 6)
std::string ppl_low_epilogue(int lights, bool extra); // LIGHTING LOW's light pass
std::string ppl_sm3_flat(const std::string &lit); // the ps_3_0 light pass for Wine's compiler (no loops, no texCUBElod)
extern bool g_ppl_flat;                // the light passes are in that form (pshader.cpp): ppl_max_slots picks 3 + kFlatExtra
bool ppl_med();                       // the CO-OP page's LIGHTING is MED (2) or more                   // world-light slots this frame (12 with shader model 3, else 5)
extern bool g_ppl_ps_sm3;
extern bool g_ppl_sm3_want;            // this draw may take the ps_3_0 light pass (draw.cpp: its vs_3_0 build exists)             // the bound pixel shader is the ps_3_0 light pass (pshader.cpp) // reads `res`, t0, I.tc0, I.tc4

} // namespace xd3d

