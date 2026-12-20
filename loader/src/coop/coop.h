// Co-op module (LAN): additive hooks on top of the loader. See coop.cpp for the plan and facts.
#pragma once
#include <cstdint>
extern volatile int g_partner_gone;
void coop_start_alone();                  // coop/coop_session.cpp: the host starts a mission with nobody in the lobby (plays alone)
const char *coop_room_code();
extern volatile int g_coop_hot_join;      // coop_session.cpp: JOINER, joining a running game - set until our level is loaded
void coop_hot_accept(uint32_t ip);
void coop_journal_mark();
extern volatile int g_hot_spect;          // coop_session.cpp: JOINER, spectating after a hot join until the host's checkpoint / objective
bool coop_peer_spectating();              // coop_session.cpp: HOST, the hot joiner still spectates (its CLHS is fresh)
void coop_hot_go(const char *why);        // coop_session.cpp: HOST, a checkpoint / a completed objective - the spectator joins                 // coop/coop_level.cpp: HOST, a checkpoint was kept (checkpoints.cpp) - the hot catch-up's objectives start after it        // coop/coop.cpp: HOST, a hot joiner got the snapshot - it becomes our partner   // fe/coop_menu.cpp: this session's lobby code ("" = none, e.g. a command-line session)   // coop_session.cpp: the host plays on alone (the partner left mid-level)

#include <cstdint>

// Install every co-op hook (player bridge, capture hooks, marker sockets, clone pilot).
void install_coop_module();
// the CO-OP lobby starts a mission: configure co-op at run time (role 1 host / 2 joiner, the peer's IPv4 in network order)
void coop_activate(int role, uint32_t peer_ip);
// the shared cinematic skip: tell the partner we pressed skip; the partner's press (CLSK) and when it came
void coop_send_skip();
void coop_poll_control();   // during a briefing video: read the partner's CLSK (the play tick does not run)
// SESSION END (day 15): reason 0 = we left (CLQT to the partner), 1 = the partner left, 2 = the connection was lost.
// Co-op goes off on this copy, the menus go to the title with a message.
void coop_session_end(int reason);
void coop_return_recv();             // RETURN TO LOBBY (coop_session.cpp): the partner's CLRL
void coop_return_reset();            // a new mission
void coop_return_to_lobby(int partner);
void coop_deactivate(const char *why);   // co-op off, no message to the partner (the host went back from mission select)
bool coop_mission_starting();   // the briefing / a cutscene movie, the load, the loading barrier
void coop_menu_control_step();       // the front end's poll: the partner's CLRL / CLQT outside the play tick
void coop_on_exit();         // the process is closing: tell the partner (CLQT)
bool coop_in_mission();      // the game's current mode is the mission (the play receive loop owns the co-op socket)
extern volatile uint32_t g_coop_peer_skip;
extern volatile uint64_t g_coop_peer_skip_ms;

// Joiner perception (coop_joiner_perception.cpp): the host's enemies notice and engage the joiner's clone.
void coop_jp_install(void);
void coop_jp_frame(uint32_t clone_body);
bool coop_game_paused(void);   // co-op no-pause: the in-level pause menu is open

// Route B: the marker overlay's draw helpers (device.cpp D3DDevice_Swap_after_compose).
// coop_marker_screen fills out[] with fractions of the picture rect, false when the
// marker is off (stale packet, off camera). g_coop_marker_on: the listening flag.
bool coop_marker_screen(float out[2]);
extern volatile uint32_t g_coop_marker_on;
extern volatile uint32_t g_coop_peer_downed; // the PEER is downed (their state packets carry the flag) -> the survivor's HUD cue
extern uint64_t g_coop_host_ms;              // tick count of the last received peer state packet (staleness checks)

// Generic world-to-screen projection through the guest camera; plus the pilot clone's
// dot state (set by coop_level_post when --coop-clone lands a clone).
bool coop_project_point(const float world[3], float out[2]);
// THE PARTNER TAG (owner 20261207: "use the objectives button to show the other player with an icon on top of his head
// that says Partner; while we hold the button it always shows, released it fades out after 3 seconds"): input/xinput.cpp
// passes the Show objectives action each pad poll, d3d/device.cpp draws the tag over the partner clone's head.
void coop_partner_tag_input(bool held);
float coop_partner_tag_alpha();                 // 0 = hidden, 1 = full
bool coop_partner_tag_point(float out[3]);      // the partner clone's head (world); false = no clone / stale partner
extern volatile float g_coop_clone_pos[3];
// COOP_GUN_MARK=1 diagnostics: world points of the clone's hand, measured muzzle, wanted aim
// point, chest (x,y,z each) - drawn as boxes by D3DDevice_Swap_after_compose
extern volatile float g_gunmark[12];
extern volatile int g_gunmark_on;
extern volatile float g_gunmodel[30];   // [0..3] hand, muzzle, want, chest; [4..9] hand +- 0.5 * bone-24 rows r0 r1 r2   // the same points in the clone's MODEL space (bone space)
extern volatile float g_clone_mvp[16];  // the clone body draw's c10..c13 (model -> clip rows), captured in draw.cpp
extern volatile int g_clone_mvp_ok;
extern volatile uint32_t g_coop_skin_mark;
extern volatile uint32_t g_coop_clone_on;
extern volatile uint32_t g_coop_skin_mark;   // skin hook -> draw.cpp (--helmet-scan): the clone's body draw is next
