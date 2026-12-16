// The partner's model (the clone): placing and driving it, its aim, hold poses and bends, the recorded
// motions (shotgun fire, reload, weapon switch), weapon sync and the partner's gun sounds.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
void coop_pilot10_try(void)
{
    // Pilot 13f: the factory call chains at the natural spawn #4 ENTRY (inside
    // coop_log_pawn_def - the freshest def links). This per-frame hook only
    // reports the armed state once; the observer + LAN drive use g_p10_gdst.
    if (g_coop_clone && g_p13_on && !g_p10_tries) {
        g_p10_tries = 1;
        logf("coop: p13f: armed - the chained factory call fires at spawn #4 entry");
    }
}

// Pawn body layout (aimdump1 scan, 71 dumps of 5 seats; same basis family as the
// player object): +0x70 / +0x80 / +0x90 = BODY pose rows L / U / F (yaw only, y=0
// on L and F), +0xA0 = feet; +0xD0 / +0xE0 / +0xF0 = LOOK basis L / U / F (F carries
// the PITCH, y down to -0.45), +0x100 = eye; +0x110..+0x14F = animated root 4x4.
// Conventions verified on the samples: L = (Fz, 0, -Fx) / |..|, U = F x L.
float dot3(const float *a, const float *b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
void rd3(uint32_t a, float *o) { for (int k = 0; k < 3; k++) o[k] = *(volatile float *)(uintptr_t)(a + 4 * k); }
void wr3(uint32_t a, const float *v) { for (int k = 0; k < 3; k++) *(volatile float *)(uintptr_t)(a + 4 * k) = v[k]; }

// Milestone 2: stand the adopted factory body at (bx,by,bz) = feet on the floor.
// fwd (optional, the controlling player's view forward incl. pitch): sets the body
// FACING (pose rows, horizontal) and the AIM look basis (+0xD0..+0xF0, pitched).
// The animated root block (+0x110..+0x14F) is taken from the nearest natural pawn
// RELATIVE to that donor's body frame and re-applied in ours, so the rendered body
// faces our way (not the donor's). Returns the donor (0 = none found).
uint32_t g_last_donor;   // diagnostics: the donor of the last coop_place_body
uint32_t coop_place_body(uint32_t body, float bx, float by, float bz, const float *fwd )
{
    if (fwd) {
        float F[3] = {fwd[0], fwd[1], fwd[2]};
        float fl = sqrtf(dot3(F, F));
        float hl = sqrtf(F[0] * F[0] + F[2] * F[2]);
        if (fl > 1e-3f && hl > 1e-3f) {
            F[0] /= fl; F[1] /= fl; F[2] /= fl;
            float Fh[3] = {fwd[0] / hl, 0.0f, fwd[2] / hl};     // horizontal forward
            float L[3] = {Fh[2], 0.0f, -Fh[0]};                 // horizontal left
            float Uw[3] = {0.0f, 1.0f, 0.0f};
            // body pose: yaw only
            wr3(body + 0x70, L); wr3(body + 0x80, Uw); wr3(body + 0x90, Fh);
            // look/aim basis: pitched forward, U = F x L
            float U[3] = {F[1] * L[2] - F[2] * L[1], F[2] * L[0] - F[0] * L[2], F[0] * L[1] - F[1] * L[0]};
            wr3(body + 0xD0, L); wr3(body + 0xE0, U); wr3(body + 0xF0, F);
        }
    }
    // SPEED-SPIKE fix: the game's speed = (+0xA0 - +0x190)/dt inside the pawn tick, with
    // +0x190 snapshotted at tick start. A correction landing between that snapshot and
    // the measurement counted as movement (+0x2DC spikes to ~40 m/s at walk onset).
    // Shift +0x190 by the same delta so our corrections never read as velocity (a
    // between-ticks correction is unaffected: +0x190 is re-snapshotted next tick).
    {
        float ox = *(volatile float *)(uintptr_t)(body + 0xA0);
        float oy = *(volatile float *)(uintptr_t)(body + 0xA4);
        float oz = *(volatile float *)(uintptr_t)(body + 0xA8);
        *(volatile float *)(uintptr_t)(body + 0x190) += bx - ox;
        *(volatile float *)(uintptr_t)(body + 0x194) += by - oy;
        *(volatile float *)(uintptr_t)(body + 0x198) += bz - oz;
    }
    *(volatile float *)(uintptr_t)(body + 0xA0) = bx;
    *(volatile float *)(uintptr_t)(body + 0xA4) = by;
    *(volatile float *)(uintptr_t)(body + 0xA8) = bz;
    uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
    uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
    // prefer the nearest SAME-floor pawn; fall back to the nearest on any floor
    // (m2a: the host walked to y 4.4 where no natural pawn stands -> no donor ->
    // stale render block). The root shift below carries the ~1.3 m root height.
    uint32_t donor = 0, any = 0; float bestd = 1e30f, besta = 1e30f;
    if (arr >= 0x80000000 && arr < 0x84000000) {
        for (int i = 0; i < 16; i++) {
            uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + i * 4);
            if (b < 0x80000000 || b >= 0x84000000 || b == body) continue;
            const volatile float *a = (const volatile float *)(uintptr_t)(b + 0xA0);
            float dx = a[0] - bx, dz = a[2] - bz, d = dx * dx + dz * dz;
            if (d < besta) { besta = d; any = b; }
            if (fabsf(a[1] - by) > 1.0f) continue;          // same floor
            if (d < bestd) { bestd = d; donor = b; }
        }
    }
    if (!donor) donor = any;
    g_last_donor = donor;
    if (donor) {
        // donor body frame Bd (rows L,U,F) and ours Bo; row-vector convention:
        // local = world . Bd^T, world' = local . Bo (Bd orthonormal)
        float Bd[3][3], Bo[3][3], dfeet[3];
        for (int r = 0; r < 3; r++) { rd3(donor + 0x70 + 0x10 * r, Bd[r]); rd3(body + 0x70 + 0x10 * r, Bo[r]); }
        rd3(donor + 0xA0, dfeet);
        float blk[16];
        memcpy(blk, (const void *)(uintptr_t)(donor + 0x110), 0x40);   // keeps the w lanes
        for (int i = 0; i < 4; i++) {
            float v[3] = {blk[4 * i], blk[4 * i + 1], blk[4 * i + 2]};
            if (i == 3) { v[0] -= dfeet[0]; v[1] -= dfeet[1]; v[2] -= dfeet[2]; }  // root offset
            float loc[3] = {dot3(v, Bd[0]), dot3(v, Bd[1]), dot3(v, Bd[2])};
            for (int k = 0; k < 3; k++)
                blk[4 * i + k] = loc[0] * Bo[0][k] + loc[1] * Bo[1][k] + loc[2] * Bo[2][k];
        }
        blk[12] += bx; blk[13] += by; blk[14] += bz;
        // play 20261114_083833 (host crash 0x69955 in the collision SAT FUN_00071cc0, garbage axis count): the
        // donor's root carried a NaN in a w lane (+0x14C); the game's SSE math multiplies that lane, and NaN
        // poisons the result. Junk w lanes are normal (finite); a non-finite one becomes 0 here.
        for (int i = 0; i < 16; i++) if (!std::isfinite(blk[i])) blk[i] = 0.0f;
        if (!std::isfinite(blk[12]) || !std::isfinite(blk[13]) || !std::isfinite(blk[14])) { blk[12] = bx; blk[13] = by + 1.2f; blk[14] = bz; }
        memcpy((void *)(uintptr_t)(body + 0x110), blk, 0x40);
    }
    g_coop_clone_pos[0] = bx; g_coop_clone_pos[1] = by; g_coop_clone_pos[2] = bz;
    return donor;
}

// THE OUT POSE (owner 20261207: "maybe we can put the downed player self model in ragdoll once he is out" -> "there is
// [a death animation] when you melee an enemy unseen"). A death is a ragdoll followed by a despawn - a body that has to get
// up again cannot die. The stealth-kill death's clip is an animation, though: COOP_STEALTH_KILL_AT (sk2) killed an enemy
// from behind through its own +0x48 and it played bd41c9df (offered death styles 3 / 4 / 0); on a live clone it plays
// ~1.75 s and then holds its last frame (da1). So an OUT player's model plays that clip once and holds it: the partner's
// clone on their partner's screen (peer downed 2), our self model on ours (g_coop_bled). While posed: the clone's own clip
// calls are dropped (g_an_clone_lock), no aim / twist bends, no stance, and NO clip events (coop_anim_event_call: the clip
// drops the weapon - da2 crashed the host 3 s in, the clone's AI reading the missing gun at 0x18e382). Back up -> the
// clip the clone's graph asked for last. COOP_OUT_POSE=0 = off (the crouch, as before).
volatile uint32_t g_out_pose_body[2];
float g_out_pose_off[2][2];
static uint32_t g_out_gun[2][2];
static uint32_t g_out_mode[2][2];
// THE FACING (owner 20261207: "the rotation of the fall is wrong, it starts almost 180 rotated from where the model is
// facing"): the clip's body faces its own way. The hips' facing (bone 1 row 0, model space) is read from the crouch just
// before the clip starts and from the clip's first bone pass; the model's facing (+0x10) turns by the difference.
// state: 0 none, 1 crouch read (waiting for the clip's pass), 2 difference measured, 3 applied.
static float g_out_yaw0[2];
static volatile float g_out_face_d[2];
static volatile int g_out_face_state[2];
static float bone_yaw(uint32_t a50, int b)
{
    float r0[3] = {0, 0, 0};
    if (a50 < 0x80000000 || a50 >= 0x84000000 || !coop_safe_copy(r0, a50 + 64 * b, 12)) return 1000.0f;
    if (fabsf(r0[0]) + fabsf(r0[2]) < 1e-3f) return 1000.0f;
    return 57.2957795f * atan2f(r0[0], r0[2]);
}
// THE CROSSFADE (owner 20261207, "Start / transition" needs work): the game's own fade from the crouch into the clip lasts a
// few frames and the facing turn lands at once - the model popped. The crouch's bones are kept at the start (model space)
// and for COOP_OUT_POSE_BLEND ms (500) every bone goes from them to the clip (smoothstep; positions mixed, axes mixed and
// re-orthonormalised); once the model has turned, the kept crouch is turned back by the same angle about the hips, so it
// stays where it was in the world.
static float g_out_crouch[2][25][16];
static volatile int g_out_crouch_ok[2];
static uint64_t g_out_start_ms[2];
static volatile float g_out_relax_w[2];   // the arms' relax weight (0 -> 1 over the second half of the fall), coop_out_relax_arms        // the anim controller's mode {address, old value} - put back at the end         // the hidden gun: {attachment (body +0x258), its model (+0x0C)} - put back at the end            // the hips' horizontal offset taken off the feet while posed (x, z)
volatile uint32_t g_out_pose_blk[2];   // their anim blocks: the self model's own clip calls are dropped while posed (o3: the game
                                       // asked it for 138bc554, then the idle, 0.5 s into the death)
static bool out_pose_on()
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_OUT_POSE", e, sizeof e) && e[0] == '0'); }
    return on != 0;
}
// rs1: the restart ended the clone's pose and the same frame posed it again - the partner's packets still said "out" (they
// were sent before the joiner's restart). For 3 s after a restart no pose starts (coop_restart_reset).
volatile uint64_t g_out_pose_block_until;
bool coop_out_pose(uint32_t body, int which)
{
    static const uint32_t kOutClip = 0xBD41C9DFu;   // the stealth-kill death
    if (!out_pose_on() || body < 0x80000000 || body >= 0x84000000) return false;
    if (g_out_pose_body[which] != body && GetTickCount64() < g_out_pose_block_until) return false;   // just restarted
    uint32_t blk = coop_anim_blk(body);
    if (!blk) return false;
    if (which == 0) g_an_clone_lock = blk;           // (the partner clip stage lets go of it when the partner is down)
    // THE CLIP TIME IS OURS while posed (owner 20261207: "transition the animation from the crouch to the last half of the
    // frames of the death animation"). A single jump of the game's clip time was fragile (the game then stopped advancing it
    // at 104.98 / 120 / 128.87 / 188.95; j120 froze the model half standing), so every call writes the time itself:
    // t0 + 50 per second (the game's pace), held at tEnd. The start (coop_an_now) keeps the crouch in the fade-out history:
    // it blends into the fall. The clip is 107 long (anim +0x1C): times past it showed its last frame, lying with both arms
    // up ("the upper body is still in aiming pose"); a real victim never shows that frame - the game hands it to the ragdoll
    // (death style 8) ~3.4 s in (sk3). The scan (COOP_OUT_POSE_SCAN) held t 94 / 104 / 106 lying on the side, arms down;
    // t 80 / 88 arms up. t 88 -> 105 then dropped the model to the floor in ~0.3 s ("is it normal that i dont see an
    // animation"); with our driven time the kneel / fall / landing are ~t 45-90 (o17). So: t 45 -> 95 at 35 per second
    // (~1.4 s), held; the arms lowered by coop_out_relax_arms. Owner 20261207: "start the death animation with an earlier
    // frame" -> t 30. COOP_OUT_POSE_T0 / _TEND / _RATE to try others.
    static float t0 = -1.0f, tend = -1.0f, rate = 35.0f;
    if (t0 < 0.0f) {
        char e[16] = {0};
        t0 = GetEnvironmentVariableA("COOP_OUT_POSE_T0", e, sizeof e) ? (float)atof(e) : 30.0f;
        if (!(t0 >= 0.0f)) t0 = 0.0f;
        char f[16] = {0};
        tend = GetEnvironmentVariableA("COOP_OUT_POSE_TEND", f, sizeof f) ? (float)atof(f) : 95.0f;
        char r[16] = {0};
        rate = GetEnvironmentVariableA("COOP_OUT_POSE_RATE", r, sizeof r) ? (float)atof(r) : 35.0f;
        if (!(rate > 0.0f)) rate = 35.0f;
        if (!(tend >= t0)) tend = t0;
    }
    static uint64_t since[2];
    if (g_out_pose_body[which] != body) {
        g_out_pose_body[which] = body;
        g_out_pose_blk[which] = blk;
        {   uint32_t a50 = 0; coop_safe_copy(&a50, blk + 0x50, 4);   // the crouch's hips, before the clip's first pass
            g_out_yaw0[which] = bone_yaw(a50, 1); g_out_face_d[which] = 0.0f;
            g_out_face_state[which] = g_out_yaw0[which] < 999.0f ? 1 : 0;
            g_out_crouch_ok[which] = a50 >= 0x80000000 && a50 < 0x84000000 && coop_safe_copy(g_out_crouch[which], a50, sizeof g_out_crouch[which]);
            g_out_start_ms[which] = GetTickCount64(); }
        g_an_replay = 1; coop_an_now(blk, kOutClip); g_an_replay = 0;
        since[which] = GetTickCount64();
        {   // the GUN (owner 20261207: "he retains the gun's pose during the death animation"): a dying soldier drops it (the
            // clip event we skip), so the posed model held a pistol up by its head. Its model goes away for the pose
            // ([body+0x258]+0x0C = the drawn gun; 0 = none, a state the soldier ctor allows) and comes back at the end.
            uint32_t att = 0, mdl = 0;
            g_out_gun[which][0] = g_out_gun[which][1] = 0;
            if (coop_safe_copy(&att, body + 0x258, 4) && att >= 0x80000000 && att < 0x84000000 && coop_safe_copy(&mdl, att + 0x0C, 4) && mdl) {
                g_out_gun[which][0] = att; g_out_gun[which][1] = mdl;
                *(volatile uint32_t *)(uintptr_t)(att + 0x0C) = 0;
            }
            logf("coop: out pose: %s's gun %s (attachment %08x model %08x)", which ? "our self model" : "the clone", g_out_gun[which][0] ? "hidden" : "not found",
                 att, mdl);
        }
        {   // the AIM POSE (owner 20261207: "the upper body is still in aiming pose even with the gun gone"): the soldier graph
            // layers its weapon / aim pose over the clip while the body lives. A death (FUN_002055f0) sets the anim
            // controller's mode [[body+0xB4]+0x34]+0x18 = 7 before it swaps the link; the same mode while posed, the old
            // value back at the end - TRIED (o12, 4 -> 7): no visible change (the raised arms were the clip's last frame),
            // so it is off; COOP_OUT_POSE_MODE=<n> sets it (-1 = leave it).
            static int mode = -2;
            if (mode == -2) { char e[16] = {0}; mode = GetEnvironmentVariableA("COOP_OUT_POSE_MODE", e, sizeof e) ? atoi(e) : -1; }   // o12: 7 changed nothing seen - off
            uint32_t b4 = 0, c34 = 0, old = 0;
            g_out_mode[which][0] = 0;
            uint32_t me = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
            uint32_t mb4 = 0, mc34 = 0;   // never our own player's controller (a shared one would mark US dead)
            if (me >= 0x80000000 && me < 0x84000000 && coop_safe_copy(&mb4, me + 0xB4, 4) && mb4 >= 0x80000000 && mb4 < 0x84000000) coop_safe_copy(&mc34, mb4 + 0x34, 4);
            if (mode >= 0 && coop_safe_copy(&b4, body + 0xB4, 4) && b4 >= 0x80000000 && b4 < 0x84000000 && coop_safe_copy(&c34, b4 + 0x34, 4) &&
                c34 >= 0x80000000 && c34 < 0x84000000 && c34 != mc34 && b4 != mb4 && coop_safe_copy(&old, c34 + 0x18, 4)) {
                g_out_mode[which][0] = c34 + 0x18; g_out_mode[which][1] = old;
                *(volatile uint32_t *)(uintptr_t)(c34 + 0x18) = (uint32_t)mode;
            }
            logf("coop: out pose: %s's anim mode %s (+B4 %08x +34 %08x: %u -> %d)", which ? "our self model" : "the clone",
                 g_out_mode[which][0] ? "set" : "not found", b4, c34, old, mode);
        }
        logf("coop: out pose: %s %08x plays the stealth-kill death %08x from t %.0f to %.0f and holds there",
             which ? "our self model" : "the partner's clone", body, kOutClip, t0, tend);
    }
    uint64_t now = GetTickCount64();
    if (g_out_face_state[which] == 2) {   // turn the model so the clip's first frame faces like the crouch
        if (which == 0) {
            uint32_t o = 0;
            if (coop_safe_copy(&o, body + 0x324, 4) && o >= 0x80000000 && o < 0x84000000)
                *(volatile float *)(uintptr_t)(o + 0x10) = *(volatile float *)(uintptr_t)(o + 0x10) + g_out_face_d[0];
        }
        g_out_face_state[which] = 3;
        logf("coop: out pose: %s turned %.0f deg so the fall starts facing like the crouch", which ? "our self model" : "the clone", g_out_face_d[which]);
    }
    {   static int relax = -1; if (relax < 0) { char e[8] = {0}; relax = !(GetEnvironmentVariableA("COOP_OUT_POSE_ARMS", e, sizeof e) && e[0] == '0'); }
        // the arms go down over the second half of the fall (the body lands at tEnd), not while kneeling
        float fall_ms = (tend - t0) / rate * 1000.0f, el = (float)(now - since[which]);
        float w = fall_ms > 1.0f ? (el - 0.5f * fall_ms) / (0.5f * fall_ms) : 1.0f;
        g_out_relax_w[which] = relax ? (w > 1.0f ? 1.0f : w < 0.0f ? 0.0f : w) : 0.0f; }
    uint32_t ch = 0; coop_safe_copy(&ch, blk + 0x10, 4);
    if (ch == kOutClip) {
        float t = t0 + (float)(now - since[which]) * rate / 1000.0f;
        if (t > tend) t = tend;
        {   // COOP_OUT_POSE_SCAN="t1,t2,..." (test): after 1 s, hold each time 1.5 s (find the frame to keep)
            static int ns = -1; static float sc[16];
            if (ns < 0) { ns = 0; char e[200] = {0}; if (GetEnvironmentVariableA("COOP_OUT_POSE_SCAN", e, sizeof e)) for (char *q = strtok(e, ","); q && ns < 16; q = strtok(nullptr, ",")) sc[ns++] = (float)atof(q); }
            uint64_t el = now - since[which];
            if (ns && el >= 1000) {
                int k = (int)((el - 1000) / 1500); if (k >= ns) k = ns - 1;
                static int lk[2] = {-1, -1};
                if (k != lk[which]) { lk[which] = k; logf("coop: out pose scan: %s holds t %.1f", which ? "self" : "clone", sc[k]); }
                t = sc[k];
            }
        }
        *(volatile float *)(uintptr_t)(blk + 0x14) = t;
        *(volatile float *)(uintptr_t)(blk + 0x18) = t;
    }
    // KEEP THE BODY ON THE SPOT (o5: started at t 140 the clip's hips carried the stagger's metres with them - the clone slid
    // behind the table into the wall, the self model's root moved 2.6 m). The bones live in the BODY's frame (pose rows L U F
    // at +0x70 / +0x80 / +0x90, origin the feet +0xA0 - the draw's model matrix; o7 moved the root block +0x140 instead and
    // the model vanished: culled). So the hips' horizontal offset (bone 1 row T, model space) is taken off the feet: the
    // clone's here (after the drive placed it this frame), the self model's in its feet hold (g_out_pose_off).
    // COOP_OUT_POSE_HOLD=0 = off.
    static int hold = -1;
    if (hold < 0) { char e[8] = {0}; hold = !(GetEnvironmentVariableA("COOP_OUT_POSE_HOLD", e, sizeof e) && e[0] == '0'); }
    float shift = 0.0f;
    g_out_pose_off[which][0] = g_out_pose_off[which][1] = 0.0f;
    if (hold) {
        uint32_t a50 = 0; coop_safe_copy(&a50, blk + 0x50, 4);
        float hip[3] = {0, 0, 0}, L[4] = {}, F[4] = {};
        if (a50 >= 0x80000000 && a50 < 0x84000000 && coop_safe_copy(hip, a50 + 64 + 48, 12) && coop_safe_copy(L, body + 0x70, 16) &&
            coop_safe_copy(F, body + 0x90, 16)) {
            float cx = -(hip[0] * L[0] + hip[2] * F[0]), cz = -(hip[0] * L[2] + hip[2] * F[2]);
            shift = sqrtf(cx * cx + cz * cz);
            if (std::isfinite(shift) && shift < 6.0f) {
                g_out_pose_off[which][0] = cx; g_out_pose_off[which][1] = cz;
                if (which == 0) {
                    volatile float *ft = (volatile float *)(uintptr_t)(body + 0xA0), *sn = (volatile float *)(uintptr_t)(body + 0x190);
                    ft[0] += cx; ft[2] += cz; sn[0] += cx; sn[2] += cz;
                }
                // THE CULL POINT (owner 20261207 playtest: "limbs disappeared when too close", the lying partner only): the game
                // culls a model by its root block's position (+0x140; o7 moved only that and the model vanished), which stays at
                // the model's origin - ~3 m from the body once the feet are shifted. From afar both were in view; up close the
                // origin fell out of the view and the body was culled (out_near, 102 s). The root's position goes on the hips.
                float U[4] = {}, ft2[3] = {0, 0, 0};
                if (coop_safe_copy(U, body + 0x80, 16) && coop_safe_copy(ft2, body + 0xA0, 12)) {
                    if (which == 1) { ft2[0] += cx; ft2[2] += cz; }   // the self model's feet move in its own hold, later this frame
                    float hw[3];
                    for (int k = 0; k < 3; k++) hw[k] = ft2[k] + hip[0] * L[k] + hip[1] * U[k] + hip[2] * F[k];
                    if (std::isfinite(hw[0]) && std::isfinite(hw[1]) && std::isfinite(hw[2]))
                        for (int k = 0; k < 3; k++) *(volatile float *)(uintptr_t)(body + 0x140 + 4 * k) = hw[k];
                }
            }
        }
    }
    {   // COOP_OUT_POSE_DUMP=1 (test): the bone translations (model space) at the start (the crouch) and 2 s in (held)
        static int dump = -1; if (dump < 0) { char e[8] = {0}; dump = GetEnvironmentVariableA("COOP_OUT_POSE_DUMP", e, sizeof e) && e[0] == '1'; }
        static int done[2][2];
        uint64_t el = now - since[which];
        int k = el < 100 ? 0 : el > 2000 ? 1 : -1;
        if (dump && k >= 0 && !done[which][k]) {
            done[which][k] = 1;
            uint32_t a50 = 0; coop_safe_copy(&a50, blk + 0x50, 4);
            for (int i = 0; a50 >= 0x80000000 && a50 < 0x84000000 && i < 40; i++) {
                float m[16] = {}; coop_safe_copy(m, a50 + 64 * i, 64);
                logf("coop: out pose dump %s %s bone %2d T %+.3f %+.3f %+.3f | r0 %+.2f %+.2f %+.2f | r1 %+.2f %+.2f %+.2f", which ? "self" : "clone",
                     k ? "held" : "start", i, m[12], m[13], m[14], m[0], m[1], m[2], m[4], m[5], m[6]);
            }
        }
    }
    {   // the clip over the first 2 s (the fall)
        static uint64_t lt[2];
        if (now - since[which] < 2000 && now - lt[which] >= 250) {
            lt[which] = now;
            float ct = 0; coop_safe_copy(&ct, blk + 0x14, 4);
            logf("coop: out pose: %s +%.2f s clip %08x t %.2f | hips shifted %.2f m back over the spot", which ? "self" : "clone", (now - since[which]) / 1000.0f, ch, ct, shift);
        }
    }
    return true;
}
extern volatile uint32_t g_clone_graph_hash;
// A NEW LEVEL / RESTART while posed (two-PC play 20261207 on -175: "the joiner was dead and upon restarting the map, his legs
// are gone and his upper body is on the floor"): the host's level prepare cleared the pose 0.4 s after the restart, before
// the clone's drive ran its end - the clip lock stayed on the (reused) anim block and the rebuilt clone held the death clip's
// slump. coop_restart_reset now ends both poses while the bodies still live; this is the level prepare's safe part: no
// writes to the old bodies, only our state (the lock let go if it is the pose's).
void coop_out_pose_forget(void)
{
    for (int w = 0; w < 2; w++) {
        if (g_out_pose_body[w]) logf("coop: out pose: %s %08x forgotten by a new level / restart", w ? "our self model" : "the partner's clone", g_out_pose_body[w]);
        if (w == 0 && g_out_pose_blk[0] && g_an_clone_lock == g_out_pose_blk[0]) g_an_clone_lock = 0;
        g_out_pose_body[w] = 0; g_out_pose_blk[w] = 0;
        g_out_gun[w][0] = g_out_gun[w][1] = 0; g_out_mode[w][0] = 0;
        g_out_face_state[w] = 0; g_out_face_d[w] = 0.0f; g_out_crouch_ok[w] = 0; g_out_relax_w[w] = 0.0f;
        g_out_pose_off[w][0] = g_out_pose_off[w][1] = 0.0f;
    }
}
void coop_out_pose_end(int which)
{
    uint32_t b = g_out_pose_body[which];
    if (!b) return;
    g_out_pose_body[which] = 0;
    g_out_pose_blk[which] = 0;
    g_out_face_state[which] = 0; g_out_face_d[which] = 0.0f;
    if (uint32_t a = g_out_mode[which][0]) {    // the anim mode back
        *(volatile uint32_t *)(uintptr_t)a = g_out_mode[which][1];
        g_out_mode[which][0] = 0;
    }
    if (uint32_t att = g_out_gun[which][0]) {   // the gun back (unless the game put another one there meanwhile)
        uint32_t cur = 0, now_att = 0;
        if (coop_safe_copy(&now_att, b + 0x258, 4) && now_att == att && coop_safe_copy(&cur, att + 0x0C, 4) && cur == 0)
            *(volatile uint32_t *)(uintptr_t)(att + 0x0C) = g_out_gun[which][1];
        g_out_gun[which][0] = g_out_gun[which][1] = 0;
    }
    uint32_t blk = coop_anim_blk(b);
    uint32_t g = which == 0 && g_clone_graph_hash ? g_clone_graph_hash : 0xBAC47AA3u;   // the graph's last request / the idle
    if (blk) { g_an_replay = 1; coop_an_now(blk, g); g_an_replay = 0; }
    if (which == 0 && blk && g_an_clone_lock == blk) g_an_clone_lock = 0;
    logf("coop: out pose: %s %08x is back (plays %08x)", which ? "our self model" : "the partner's clone", b, g);
}

// Upper-body AIM. FUN_001dfd90 (per-tick, every pawn and the player) rebuilds the
// look basis +0xD0..+0x10F from the LINK OBJECT at [body+0x324]: yaw = [o+0x18]
// (deg; FUN_00014fe0 = sin/cos Y-rotation), pitch = [o+0x1C] (deg; FUN_00016260).
// Writers 0x1dff82 / 0x1dffb6 (watch, run 56). Same units as the player controller
// (+0x18 / +0x1C) = the packet's yaw/pitch. Guard: never write a link object that
// a natural pawn shares (it would steer that NPC too).
// aim57: the link objects ARE the 4 character-class objects (8014f220 / 8014d240 /
// 8014b260 / 80149280, 0x1FE0 apart = the factory's a1 roster); ours shared spawn
// #4's class object with natural #4 -> give our body a PRIVATE copy (self-pointers
// rebased, +0x8C back-pointer -> our body) and drive yaw/pitch there.
int g_shot_rays_only = 1;   // the clone fires only from received rays (set by the fire block; COOP_CLONE_TRIGGER=1 clears it)
float g_aim_pt[3];   // COOP_AIM_AT=x,y,z (test pilot point)
uint32_t g_unit_arr, g_unit_cnt;       // this level's unit array (our swapped-in copy) - a unit's INDEX is the same on both copies
volatile uint32_t g_coop_trig_latch;   // the peer's trigger was down in some packet since the last frame
uint32_t g_clone_w[64];                // the weapon objects we made for the clone, by type (reset per level)
uint32_t g_aim_link;   // our private link object (0 = not made yet)
uint32_t g_aim_shared_checked, g_aim_shared_with;   // coop_aim_body's first-look state (reset per level)
uint32_t g_aim_link_src;   // the class object it was copied from (the AI keeps writing that one)
// A private link is a FROZEN copy: fields the AI keeps updating on the class object go
// stale. +0xD8 = the voice-line index FUN_0017d130 uses as table[link+0xD8] (pain/death
// barks from the pawn tick); a stale copy held a pointer -> wild read (dn144 crash).
// Each frame: take the class object's current value when it is a sane small index,
// else 0 (a valid table entry).
void link_sync_voice(uint32_t priv, uint32_t src)
{
    if (!priv) return;
    int v = (src >= 0x80000000 && src < 0x84000000) ? *(volatile int *)(uintptr_t)(src + 0xD8) : 0;
    *(volatile int *)(uintptr_t)(priv + 0xD8) = (v >= 0 && v < 64) ? v : 0;
}
uint32_t coop_make_private_link(uint32_t body, uint32_t src)
{
    const uint32_t SZ = 0x1FE0;
    uint32_t cp = (uint32_t)(uintptr_t)_aligned_malloc(SZ, 16);
    if (!cp) return 0;
    memcpy((void *)(uintptr_t)cp, (const void *)(uintptr_t)src, SZ);
    int reb = 0;
    for (uint32_t off = 0; off < SZ; off += 4) {
        uint32_t v = *(volatile uint32_t *)(uintptr_t)(cp + off);
        if (v >= src && v < src + SZ) { *(volatile uint32_t *)(uintptr_t)(cp + off) = cp + (v - src); reb++; }
    }
    uint32_t back = *(volatile uint32_t *)(uintptr_t)(cp + 0x8C);
    if (back >= 0x801E3900 && back < 0x801EB900) *(volatile uint32_t *)(uintptr_t)(cp + 0x8C) = body;
    *(volatile uint32_t *)(uintptr_t)(body + 0x324) = cp;
    logf("coop: aim: PRIVATE link %08x <- class %08x (0x%x B, %d self-ptrs rebased, +8C was %08x)",
         cp, src, SZ, reb, back);
    {   // RE (the agent slots): the class object's vtable, AddRef (+4) / Release (+8), and its first dwords
        uint32_t vt = *(volatile uint32_t *)(uintptr_t)src, w[8] = {0};
        coop_safe_copy(w, src, 32);
        uint32_t f4 = 0, f8 = 0;
        if (vt >= 0x10000 && vt < 0x84000000) { coop_safe_copy(&f4, vt + 4, 4); coop_safe_copy(&f8, vt + 8, 4); }
        logf("coop: agent RE: class %08x vt %08x AddRef %08x Release %08x | %08x %08x %08x %08x %08x %08x %08x %08x | +88 %u +90 %u +1F04 %d",
             src, vt, f4, f8, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], *(volatile uint8_t *)(uintptr_t)(src + 0x88),
             *(volatile uint32_t *)(uintptr_t)(src + 0x90), *(volatile int32_t *)(uintptr_t)(src + 0x1F04));
    }
    if (body == g_p10_gdst) {   // ISOLATION survey: pointers the clone still SHARES with the donor's class
        char buf[1600]; int o = snprintf(buf, sizeof buf, "coop: clone isolation: shared pointers in the private link:");
        int n = 0;
        for (uint32_t off = 0; off < SZ && o < 1540; off += 4) {
            uint32_t v = *(volatile uint32_t *)(uintptr_t)(cp + off);
            if (v < 0x80000000 || v >= 0x84000000 || v == body) continue;
            o += snprintf(buf + o, sizeof buf - o, " +%X=%08x", off, v); n++;
        }
        logf("%s (%d)", buf, n);
        // which body owns each shared object? scan the donor body (back-pointer +0x8C) and
        // the clone body for the same value (or an object that contains it, within 0x200)
        uint32_t donor = back;
        for (uint32_t off = 0; off < SZ; off += 4) {
            uint32_t v = *(volatile uint32_t *)(uintptr_t)(cp + off);
            if (v < 0x80000000 || v >= 0x84000000 || v == body) continue;
            char who[200]; int wo = 0;
            for (int pass = 0; pass < 2; pass++) {
                uint32_t bb = pass ? body : donor;
                if (bb < 0x80000000 || bb >= 0x84000000) continue;
                for (uint32_t f = 0; f < 0x400; f += 4) {
                    uint32_t fv = *(volatile uint32_t *)(uintptr_t)(bb + f);
                    if (fv >= 0x80000000 && fv < 0x84000000 && v >= fv && v < fv + 0x200 && wo < 170)
                        wo += snprintf(who + wo, sizeof who - wo, " %s+%X%s", pass ? "CLONE" : "donor", f, v == fv ? "" : "(inside)");
                }
            }
            if (wo) logf("coop: clone isolation: +%X=%08x owned by%s", off, v, who);
        }
        // ISOLATE (owner: "have the clone with its own class, animation node and behaviour
        // tree to prevent conflict"): give the clone PRIVATE copies of the dynamic objects its
        // AI copy shares with the donor's live AI - nav path nodes +0xA4..+0x11C (the donor's
        // brain reallocates them: dangling otherwise), the 0x80Bxxxxx state objects and the
        // brain/group record. Each copy = [v - 0x200, v + 0x600) so negative and positive
        // offsets stay inside our own memory. Static data (0x8145xxxx assets), the clone's own
        // body and the factory donor body (+0xCE8) stay shared. Env COOP_CLONE_ISOLATE=0 = off.
        char e[8] = {0};
        bool iso = !(GetEnvironmentVariableA("COOP_CLONE_ISOLATE", e, sizeof e) && e[0] == '0');
        if (iso) {
            struct Map { uint32_t from, to; } map[64]; int nm = 0, nrep = 0;
            for (uint32_t off = 0; off < SZ; off += 4) {
                bool pick = (off >= 0xA4 && off <= 0x11C) || off == 0x910 || off == 0x970 || off == 0x9E0 ||
                            off == 0xD20 || off == 0xD8C || off == 0x1EF0 || off == 0x1FA0;
                if (!pick) continue;
                volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)(cp + off);
                uint32_t v = *slot;
                if (v < 0x80000000 || v >= 0x84000000) continue;
                uint32_t to = 0;
                for (int k = 0; k < nm; k++) if (map[k].from == v) to = map[k].to;
                if (!to && nm < 64) {
                    uint8_t *mem = (uint8_t *)_aligned_malloc(0x800, 16);
                    if (!mem) continue;
                    if (!coop_safe_copy(mem, v - 0x200, 0x800)) { _aligned_free(mem); continue; }
                    to = (uint32_t)(uintptr_t)mem + 0x200;
                    map[nm++] = {v, to};
                }
                if (to) { *slot = to; nrep++; }
            }
            logf("coop: clone isolation: %d shared pointers repointed to %d private copies", nrep, nm);
        }
    }
    return cp;
}

void coop_aim_body(uint32_t body, float yaw, float pitch)
{
    if (g_aim_link) {   // private link already installed: just drive it
        uint32_t o = g_aim_link;
        if (*(volatile uint32_t *)(uintptr_t)(body + 0x324) != o) {
            static int relinks;
            if (relinks++ < 5) logf("coop: aim: body +324 changed to %08x - relinking", *(volatile uint32_t *)(uintptr_t)(body + 0x324));
            *(volatile uint32_t *)(uintptr_t)(body + 0x324) = o;
        }
        float py = *(volatile float *)(uintptr_t)(o + 0x18), pp = *(volatile float *)(uintptr_t)(o + 0x1C);
        // +0x10 = BODY FACING yaw (FUN_001f08d0: FUN_00014d80([o+0x10]*deg2rad) ->
        // FUN_001ce6c0 sets the drawn transform); +0x18/+0x1C = look yaw/pitch
        // (FUN_001dfd90). The AI keeps +0x10 = +0x18 (0x1d2d2e); our frozen
        // private copy needs it written or the body never turns (aim60).
        // owner: "the clone movement still tied to the other player viewport" ->
        // +0x10 (BODY facing) is NOT the view any more: coop_loco_body sets it from
        // the movement direction (held when idle). Only look yaw/pitch = view here.
        // DOWNED POSE (owner: "a death animation when a player is downed, restored when respawned"): BLACK's
        // deaths are ragdolls (no animation call during a death, da1/da2), which a player who gets up again
        // cannot use. While the partner this clone stands for is downed, the clone CROUCHES (+0x40 -> body
        // +0x3A1, the anim input "crouching") and hangs its head (aim pitch 70 deg = the anim input
        // "aim_pitch" + our spine bend); the respawn (peer downed -> 0) gives the drive back.
        static int downed_pose;
        extern volatile uint32_t g_coop_peer_downed;
        extern volatile uint32_t g_coop_peer_anim; extern volatile uint64_t g_coop_peer_anim_ms;
        if (g_coop_peer_downed == 2 && coop_out_pose(body, 0)) {   // OUT: the stealth-kill death, held (no stance, no head-down)
            pitch = 0.0f;
            *(volatile uint8_t *)(uintptr_t)(o + 0x40) = 0;
            *(volatile uint8_t *)(uintptr_t)(body + 0x3A1) = 0;
        } else if (g_coop_peer_downed) {
            pitch = coop_downed_pitch();
            *(volatile uint8_t *)(uintptr_t)(o + 0x40) = 1;
            // sm3: the anim input "crouching" reads BODY +0x3A1; the copy from link +0x40 is the AI's job and
            // a private link has no AI -> write the body byte too (the self model stood upright without it)
            *(volatile uint8_t *)(uintptr_t)(body + 0x3A1) = 1;
            if (!downed_pose) { downed_pose = 1; logf("coop: downed pose: the partner is down - their clone %08x slumps (crouch, head down)", body); }
        } else {
            // play 20261114_100655 ("the host sees the joiner always in crouch mode"): the private link is a FROZEN
            // copy of the donor's class object - copied while that soldier crouched, +0x40 stayed 1 and the pawn
            // tick (FUN_001f08d0) copies it into body +0x3A1 every frame. The player we stand for never crouches
            // on its own here (the packet has no crouch): standing unless downed, every frame.
            if (*(volatile uint8_t *)(uintptr_t)(o + 0x40) || *(volatile uint8_t *)(uintptr_t)(body + 0x3A1)) {
                static int cl;
                if (cl++ < 5 && !downed_pose) logf("coop: clone %08x was crouching (link +0x40 %u, body +0x3A1 %u - a frozen donor state) - standing it up",
                                                   body, *(volatile uint8_t *)(uintptr_t)(o + 0x40), *(volatile uint8_t *)(uintptr_t)(body + 0x3A1));
            }
            // owner 20261120: the clone crouches when its player crouches (packet anim bit 8; the soldier graph plays its
            // own crouch idle / crouch walk from the anim input "crouching"). COOP_CROUCH_SYNC=0 = off (always standing).
            uint8_t cr = 0;
            {   static int cs = -1; if (cs < 0) { char e[8] = {0}; cs = !(GetEnvironmentVariableA("COOP_CROUCH_SYNC", e, sizeof e) && e[0] == '0'); }
                bool fresh = g_coop_peer_anim_ms && GetTickCount64() - g_coop_peer_anim_ms < 500;
                cr = cs && fresh && (g_coop_peer_anim & 8u) ? 1 : 0;
                static uint8_t lastcr; static int crl;
                if (cr != lastcr && crl < 100) { crl++; logf("coop: crouch sync: the partner %s - clone %08x %s", cr ? "crouches" : "stands up", body, cr ? "crouches" : "stands"); }
                lastcr = cr; }
            *(volatile uint8_t *)(uintptr_t)(o + 0x40) = cr;
            *(volatile uint8_t *)(uintptr_t)(body + 0x3A1) = cr;
            if (downed_pose) {
                downed_pose = 0;
                logf("coop: downed pose: the partner is back - clone %08x restored", body);
            }
            coop_out_pose_end(0);
        }
        { extern volatile float g_aim_pitch_deg, g_aim_yaw_deg; g_aim_pitch_deg = pitch; g_aim_yaw_deg = yaw; }   // skeleton bend input
        {   // TEST COOP_TEST_LOOK_OFS=<yaw>,<pitch> (deg): the partner's look offset from what the packet says (local tests of the
            // aim layer: a route ghost always looks where it moves)
            static int lo = -1; static float loy, lop;
            if (lo < 0) { char e[32] = {0}; lo = GetEnvironmentVariableA("COOP_TEST_LOOK_OFS", e, sizeof e) && sscanf(e, "%f,%f", &loy, &lop) == 2; }
            if (lo) { yaw += loy; pitch += lop; }
        }
        extern volatile int g_clone_sprint_run;
        {   // SPRINT LOOK (owner 20261202 on -149: "the run animation is working when a player is very far, but when close the
            // upper body twists"): the game's own AIM LAYER turns the soldier's upper body toward the link's look yaw and tilts
            // it with the look pitch, and it only runs near the camera (-149 logs: the hand jumps between places at 16 - 18 m in
            // every sprint that crosses that range). A sprinting partner may look up to 60 deg off the run and down at the
            // ground, so the soldiers' run got a turned, hunched torso up close. While the run clip carries the upper body the
            // model looks where it runs: look yaw = body facing, pitch 0 (the packet's aim is back the frame the sprint ends).
            // COOP_SPRINT_LOOK=0 = off.
            static int sl = -1; if (sl < 0) { char e[8] = {0}; sl = !(GetEnvironmentVariableA("COOP_SPRINT_LOOK", e, sizeof e) && e[0] == '0'); }
            if (sl && g_clone_sprint_run) { yaw = *(volatile float *)(uintptr_t)(o + 0x10); pitch = 0.0f; }
        }
        // the OUT pose (owner 20261207: "he retains the gun's pose during the death animation"): the game's own AIM LAYER
        // turns / raises the upper body toward the link's look on top of any clip, and the out partner's packets still carry
        // their spectator camera's look. A real dying soldier's link is swapped for the death-pose object; ours keeps the
        // private link, so its aim inputs go neutral: look = body facing, aim bearing 0 (+0x14 = +0x10), pitch 0.
        if (g_out_pose_body[0] && g_out_pose_body[0] == body) {
            yaw = *(volatile float *)(uintptr_t)(o + 0x10); pitch = 0.0f;
            *(volatile float *)(uintptr_t)(o + 0x14) = yaw;
        }
        *(volatile float *)(uintptr_t)(o + 0x18) = yaw;
        *(volatile float *)(uintptr_t)(o + 0x1C) = pitch;
        static uint32_t an;
        if ((an++ % 120) == 0)
            logf("coop: aim: private %08x write yaw %.1f pitch %.1f (found %.1f %.1f) | look F %.2f %.2f %.2f",
                 o, yaw, pitch, py, pp, *(volatile float *)(uintptr_t)(body + 0xF0),
                 *(volatile float *)(uintptr_t)(body + 0xF4), *(volatile float *)(uintptr_t)(body + 0xF8));
        return;
    }
    uint32_t o = *(volatile uint32_t *)(uintptr_t)(body + 0x324);
    uint32_t &shared_checked = g_aim_shared_checked, &shared_with = g_aim_shared_with;
    if (!shared_checked && o >= 0x80000000 && o < 0x84000000) {
        shared_checked = 1;
        uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980;
        uint32_t arr = (mgr >= 0x80000000 && mgr < 0x84000000)
            ? *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC) : 0;
        if (arr >= 0x80000000 && arr < 0x84000000)
            for (int i = 0; i < 16; i++) {
                uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + i * 4);
                if (b < 0x80000000 || b >= 0x84000000 || b == body) continue;
                uint32_t bo = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
                logf("coop: aim: pawn[%d] %08x link %08x yaw %.1f pitch %.1f", i, b, bo,
                     (bo >= 0x80000000 && bo < 0x84000000) ? *(volatile float *)(uintptr_t)(bo + 0x18) : 0.0f,
                     (bo >= 0x80000000 && bo < 0x84000000) ? *(volatile float *)(uintptr_t)(bo + 0x1C) : 0.0f);
                if (bo == o) shared_with = b;
            }
        logf("coop: aim: OURS %08x link %08x yaw %.1f pitch %.1f -> %s", body, o,
             *(volatile float *)(uintptr_t)(o + 0x18), *(volatile float *)(uintptr_t)(o + 0x1C),
             shared_with ? "SHARED with a natural pawn -> making a private copy" : "private - driving yaw/pitch");
        // play 20261112 (Veblensk, first co-op run of that level): on the JOINER the donor's class link
        // was not shared with a live pawn at this first check -> no private copy -> g_aim_link stayed
        // 0 for the whole session, and everything gated on it was off: clone aim / fire / weapon,
        // shot catch-up, explosion replay, our grenade tracking and the ENTIRE enemy sync tick.
        // The clone always gets its private link now (a class object is shared sooner or later).
        g_aim_link_src = o; g_aim_link = coop_make_private_link(body, o);
        if (body == g_p10_gdst) coop_free_class_slot(body, o, g_aim_link, "the clone");
        if (g_aim_link) return;
        logf("coop: aim: private link could not be made for %08x (class %08x) - driving the class link", body, o);
    }
    if (shared_with || o < 0x80000000 || o >= 0x84000000) return;
    float py = *(volatile float *)(uintptr_t)(o + 0x18), pp = *(volatile float *)(uintptr_t)(o + 0x1C);
    *(volatile float *)(uintptr_t)(o + 0x18) = yaw;    // look only; body facing = movement (coop_loco_body)
    *(volatile float *)(uintptr_t)(o + 0x1C) = pitch;
    static uint32_t an;
    if ((an++ % 120) == 0)
        logf("coop: aim: link %08x write yaw %.1f pitch %.1f (found %.1f %.1f) | look F now %.2f %.2f %.2f",
             o, yaw, pitch, py, pp, *(volatile float *)(uintptr_t)(body + 0xF0),
             *(volatile float *)(uintptr_t)(body + 0xF4), *(volatile float *)(uintptr_t)(body + 0xF8));
}

// LOCOMOTION (owner request: idle at 0 velocity, run anim speed = player speed).
// Link-object fields (cls66 dump of the live class object while natural #4 walks):
// +0x20 = desired speed (0 / 1.55 m/s), +0x84 = current speed (ramps 0..1.55),
// +0x60/+0x64/+0x68 and +0x70/+0x74/+0x78 = move direction (unit x/z). FUN_001f08d0
// feeds +0x60 * +0x20 * dt into physics only when body+0x3A7 == 0 (we set it), so
// these drive the ANIMATION without moving the body; position stays ours.
// Our private copy was snapshotted mid-walk (+0x20 = 1.55) = frozen walk state.

void vel_update(VelTrack &v, float x, float z)
{
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    if (v.ok) {
        float dt = (float)(now.QuadPart - v.t.QuadPart) / (float)f.QuadPart;
        if (dt > 0.004f && dt < 0.5f) {
            float ix = (x - v.x) / dt, iz = (z - v.z) / dt;
            if (ix * ix + iz * iz > 400.0f) { ix = 0; iz = 0; }   // teleport / respawn guard (>20 m/s)
            const float a = 0.25f;                                // EMA smoothing
            v.vx += a * (ix - v.vx); v.vz += a * (iz - v.vz);
        } else if (dt <= 0.004f) return;                          // same frame: keep the old sample
    }
    v.t = now; v.x = x; v.z = z; v.ok = 1;
}
// CLONE INTERPOLATION (owner 20261115: "the joiner might need animation interpolation for the host's clone, it is a bit
// jittering"). The clone stood on the partner's LATEST packet each frame: at 60 fps some frames brought no packet (the
// clone stopped) and some brought two (it jumped), and the walk animation follows the body's own per-frame movement
// (FUN_001DFD90: (+0xA0 - +0x190) / dt), so it stuttered too. Now each packet carries the sender's clock (tms, QPC ms);
// the receiver keeps the last 32 snapshots and shows the partner COOP_INTERP_MS (80; 50 since 20261118) in the past, blended between the
// two snapshots around that moment (position, yaw on the short arc, pitch); a late packet is extrapolated at most 100 ms;
// a jump over 4 m (respawn, checkpoint move) snaps. Clock offset = the smallest (local - sender) of the buffer.
double coop_qpc_ms()
{
    // ms since this process first asked. itpd: the raw counter in ms (~2.7e8) lost its fraction in 32-ms steps - D3D9
    // puts the game thread's x87 FPU in single precision, so doubles are computed as floats there; the interpolated time
    // then stood still every other frame. Small numbers keep sub-ms steps (< 1e6 ms for a long session).
    static LARGE_INTEGER base, f;
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    if (!base.QuadPart) { base = c; QueryPerformanceFrequency(&f); }
    return (double)((c.QuadPart - base.QuadPart) * 1000 / f.QuadPart) + (double)((c.QuadPart - base.QuadPart) * 1000 % f.QuadPart) / (double)f.QuadPart;
}

Snap g_snap[32]; uint32_t g_snap_w;
void coop_snap_push(double st, const float pos[3], float yaw, float pitch)
{
    if (!(st > 0.0)) return;
    // REJOIN (owner two-PC play 20261120: the joiner saw the host frozen at its spot from the first session after the
    // host restarted its game and joined again): the sender's clock starts again at 0 in a new process, so every new
    // snapshot looked older than the last one and was thrown away. A clock more than 3 s back = a new sender: start over.
    if (g_snap_w && st < g_snap[(g_snap_w - 1) & 31].st - 3000.0) {
        logf("coop: partner position: the partner's clock went back %.1f s (its game restarted) - snapshots start over",
             (g_snap[(g_snap_w - 1) & 31].st - st) / 1000.0);
        g_snap_w = 0;
    }
    if (g_snap_w && st <= g_snap[(g_snap_w - 1) & 31].st) return;   // old / repeated packet (UDP order)
    if (g_snap_w) {   // itpr1: the sender's state changes at the game's 30 Hz but its packets go out more often - an
                      // unchanged copy made every other snapshot pair still (86 of 180 frames standing); skip it (but
                      // keep one every 100 ms so a standing partner stays current)
        const Snap &l = g_snap[(g_snap_w - 1) & 31];
        if (l.x == pos[0] && l.y == pos[1] && l.z == pos[2] && l.yaw == yaw && l.pitch == pitch && st - l.st < 100.0) return;
    }
    Snap &n = g_snap[g_snap_w & 31];
    n.st = st; n.lt = coop_qpc_ms(); n.x = pos[0]; n.y = pos[1]; n.z = pos[2]; n.yaw = yaw; n.pitch = pitch;
    g_snap_w++;
}
float coop_lerp_deg(float a, float b, float t)
{
    float d = fmodf(b - a + 540.0f, 360.0f) - 180.0f;
    return a + d * t;
}
// The partner's state at moment rt (the sender's clock) from the snapshot buffer: x y z yaw pitch.
void coop_snap_sample(double rt, float out[5])
{
    uint32_t n = g_snap_w < 32 ? g_snap_w : 32;
    const Snap *a = nullptr, *b = nullptr;
    for (uint32_t i = 0; i + 1 < n; i++) {
        const Snap &q1 = g_snap[(g_snap_w - 1 - i) & 31], &q0 = g_snap[(g_snap_w - 2 - i) & 31];
        if (q0.st <= rt && rt <= q1.st) { a = &q0; b = &q1; break; }
    }
    float t;
    if (!a) {
        const Snap &q1 = g_snap[(g_snap_w - 1) & 31], &q0 = g_snap[(g_snap_w - 2) & 31];
        if (rt < g_snap[(g_snap_w - n) & 31].st) { a = b = &g_snap[(g_snap_w - n) & 31]; t = 0.0f; }   // older than the buffer
        else {                                                                                           // newer: extrapolate a little
            a = &q0; b = &q1;
            double span = q1.st - q0.st;
            t = span > 1.0 ? (float)(((std::min)(rt, q1.st + 100.0) - q0.st) / span) : 1.0f;
        }
    } else {
        double span = b->st - a->st;
        t = span > 1.0 ? (float)((rt - a->st) / span) : 1.0f;
    }
    float dx = b->x - a->x, dy = b->y - a->y, dz = b->z - a->z;
    if (dx * dx + dy * dy + dz * dz > 16.0f || b->st - a->st > 300.0) t = t < 0.5f ? 0.0f : 1.0f;   // a jump / a gap: snap
    out[0] = a->x + dx * t; out[1] = a->y + dy * t; out[2] = a->z + dz * t;
    out[3] = coop_lerp_deg(a->yaw, b->yaw, t);
    out[4] = a->pitch + (b->pitch - a->pitch) * t;
}
// out: x y z yaw pitch; vel: the partner's velocity (x, z) over the last 100 ms of the shown motion. false = no usable
// history (use the raw packet). strf1 (owner: "strafing left no longer turns the legs to the movement"): the velocity of
// the single snapshot pair alternated 0.6 / 3.2 m/s (the sender's state moves at 30 Hz, its packets come at 60) and
// dipped under the legs' 0.15 m/s idle threshold -> the legs swung back to the aim. Over 100 ms it is steady.
// SMALLER DELAY (owner 20261118: "the joiner lags a bit on the host side"): the partner was shown 80 ms in the past,
// on top of the network and the sender's 30-Hz game tick - about 0.4 m behind a running player, 0.6 m sprinting. The
// sender's state changes every 33 ms (snapshots every ~33 ms), so 50 ms keeps one snapshot of margin; a late one is
// extrapolated (up to 100 ms) as before. "coop: interp health" every 30 s: the share of frames that had to extrapolate
// and the headroom (newest snapshot - shown moment) percentiles, to tune COOP_INTERP_MS.
void coop_interp_health(double head, float delay, bool moving)
{
    static uint32_t frames, extra, bins[41]; static double worst = 0; static uint64_t last;
    if (!moving) return;   // -42: a standing partner sends one snapshot per 100 ms (coop_snap_push) - not a late packet
    frames++;
    if (head < 0) { extra++; if (head < worst) worst = head; }
    int bi = head < 0 ? 0 : (int)(head / 5.0) + 1; if (bi > 40) bi = 40; bins[bi]++;
    uint64_t now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 30000 || frames < 100) return;
    auto pct = [&](double q) { uint32_t need = (uint32_t)(frames * q), acc = 0; for (int i = 0; i <= 40; i++) { acc += bins[i]; if (acc > need) return i == 0 ? -1 : (i - 1) * 5; } return 200; };
    static int lines;
    if (lines++ < 120)
        logf("coop: interp health (%s, partner moving): delay %.0f ms, %u frames, %.1f%% extrapolated (worst %.0f ms past the newest snapshot), headroom p5 %d / p50 %d ms",
             g_cfg.coop_role == 1 ? "HOST" : "JOINER", delay, frames, 100.0 * extra / frames, -worst, pct(0.05), pct(0.5));
    frames = extra = 0; worst = 0; memset(bins, 0, sizeof bins); last = now;
}
bool coop_interp_remote(float out[5], float vel[2])
{
    static int mode = -1; static float delay = 25.0f;   // -43: at 50 ms the headroom was p5 40-45 ms, 0 % extrapolated
    if (mode < 0) {
        char e[16] = {0};
        mode = !(GetEnvironmentVariableA("COOP_INTERP", e, sizeof e) && e[0] == '0');
        if (GetEnvironmentVariableA("COOP_INTERP_MS", e, sizeof e)) delay = (float)atof(e);
        logf("coop: clone interpolation %s (%.0f ms behind)", mode ? "ON" : "OFF", delay);
    }
    uint32_t n = g_snap_w < 32 ? g_snap_w : 32;
    if (!mode || n < 2) return false;
    double off = 1e300;
    for (uint32_t i = 0; i < n; i++) { const Snap &q = g_snap[(g_snap_w - 1 - i) & 31]; if (q.lt - q.st < off) off = q.lt - q.st; }
    double rt = coop_qpc_ms() - off - delay;   // the moment to show, on the sender's clock
    {
        const Snap &q1 = g_snap[(g_snap_w - 1) & 31], &q0 = g_snap[(g_snap_w - 2) & 31];
        float mx = q1.x - q0.x, mz = q1.z - q0.z;
        coop_interp_health(q1.st - rt, delay, mx * mx + mz * mz > 0.0004f && q1.st - q0.st < 90.0);
    }
    coop_snap_sample(rt, out);
    float back[5];
    coop_snap_sample(rt - 100.0, back);
    float dx = out[0] - back[0], dz = out[2] - back[2];
    bool jump = dx * dx + dz * dz > 16.0f;
    vel[0] = jump ? 0.0f : dx * 10.0f;   // per second (100 ms)
    vel[1] = jump ? 0.0f : dz * 10.0f;
    return true;
}
// loco67 result: idle OK, but writing +0x20/+0x84 does NOT play the walk cycle - the
// anim uses the game's own speed: FUN_001dfd90 computes (+0xA0 - +0x190)/dt into
// +0x1B0 and +0x2D8/+0x2DC, and FUN_001f08d0 sets +0x190 = +0xA0 at tick START. Our
// position writes land between ticks -> in-tick displacement 0 -> idle always.
// So: after a 2 s settle (the spawn fall-impact window), CLEAR +0x3A7 so the game's
// physics moves the body by +0x60 * +0x20 * dt INSIDE the tick (= real speed for the
// anim); our per-frame feet write remains the drift correction.
uint32_t coop_anim_blk(uint32_t body);
void coop_clone_clip(uint32_t body, int cls, bool moving);
void coop_reload_donor_step(void);
int coop_clone_clips_on(void);
extern volatile uint32_t g_coop_peer_anim; extern volatile uint64_t g_coop_peer_anim_ms; extern volatile int g_clone_anim_free;
void coop_loco_body(uint32_t body, float vx, float vz)
{
    uint32_t o = g_aim_link;              // only our PRIVATE link (never a shared class object)
    if (!o) return;
    static uint32_t calls;
    // loco68: physics on -> the game's own speed matched ours (+2D8 3.94 = 3.94), but
    // the clone DIED 1 s later (health 0, speed spike 37..62) in FUN_001df630's
    // landing/fall check. FUN_001dfd90 runs that check only if +0x3A3 != 0, and with
    // +0x3A3 == 0 it zeroes the vertical velocity +0x2E4 every tick. So: +0x3A3 = 0
    // (no gravity, no fall death - we own the height) and +0x3A7 = 0 (horizontal
    // physics step = real in-tick motion for the walk cycle). Re-asserted per frame.
    if (++calls >= 120) {
        *(volatile uint8_t *)(uintptr_t)(body + 0x3A3) = 0;
        *(volatile uint8_t *)(uintptr_t)(body + 0x3A7) = 0;
        if (calls == 120)
            logf("coop: loco: physics ENABLED on %08x (+3A7 = 0, +3A3 = 0 no gravity/fall) - health %.1f", body,
                 *(volatile float *)(uintptr_t)(body + 0x2F0));
        static int deadlog;
        if (*(volatile float *)(uintptr_t)(body + 0x2F0) <= 0.0f && deadlog++ < 3)
            logf("coop: loco: WARNING clone health %.1f (dead)", *(volatile float *)(uintptr_t)(body + 0x2F0));
    }
    // the OUT pose: the lying body keeps its facing (o12: it turned with the out partner's spectator look - the legs follow
    // the aim when it is > 70 deg off), no clips of ours
    if (g_out_pose_body[0] && g_out_pose_body[0] == body) return;
    float sp = sqrtf(vx * vx + vz * vz);
    float dx = 0, dz = 0;
    // owner (20261115, screenshot): "the clone's legs are always facing to the clone's right instead of forward" - a
    // standing partner read 0.16-0.19 m/s (drift in the smoothed positions), just over the old 0.15 dead zone, so the
    // legs followed that drift's direction (e.g. move -107, aim -30). Walking is 3-4.5 m/s: moving from 0.6, standing
    // again below 0.35 (hysteresis).
    static bool moving;
    moving = moving ? sp >= 0.35f : sp >= 0.6f;
    if (!moving) sp = 0.0f;               // dead zone = idle
    else { dx = vx / sp; dz = vz / sp; }
    { extern volatile int g_clone_idle; g_clone_idle = sp == 0.0f; }
    // BODY facing (+0x10, FUN_001f08d0 -> drawn transform) = MOVEMENT direction, held
    // when idle; independent of the viewport (look yaw/pitch stay in coop_aim_body).
    // Yaw convention from the samples: F = (sin yaw, 0, cos yaw) -> yaw = atan2(x, z).
    static float body_yaw = 1000.0f;      // 1000 = not set yet: start from the current value
    if (body_yaw > 999.0f) body_yaw = *(volatile float *)(uintptr_t)(o + 0x18);
    int clip_cls = 0;
    bool back = false;   // a backpedal: the legs on the aim, moving away from it -> the walk cycle in reverse
    {   // the partner-model clips: reload > sprint > backward / sideways (the forward walk and idle stay the graph's)
        bool fresh = g_coop_peer_anim_ms && GetTickCount64() - g_coop_peer_anim_ms < 500;
        uint32_t bits = fresh ? g_coop_peer_anim : 0;
        {   // COOP_TEST_PEER_SPRINT=1 (test, the watching copy): the partner counts as sprinting whenever it moves (a route ghost
            // moves without the stick, so its own sprint never starts)
            // =2: on and off in turns of 3 s (sprint starts and ends to watch)
            static int tps = -1; if (tps < 0) { char e[8] = {0}; tps = GetEnvironmentVariableA("COOP_TEST_PEER_SPRINT", e, sizeof e) ? atoi(e) : 0; }
            if (tps == 1 && sp > 0.0f) bits |= 1;
            if (tps == 2 && sp > 0.0f && ((GetTickCount64() / 3000) & 1)) bits |= 1;
        }
        { static int rc = -1; if (rc < 0) { char e[16] = {0}; rc = GetEnvironmentVariableA("COOP_RELOAD_CLIP", e, sizeof e) && e[0] && e[0] != '0'; }
          g_clone_anim_free = (bits & 2) && rc && coop_clone_clips_on() ? 1 : 0; }   // only with a reload clip set
        float rel_mv = 999.0f;   // the move vs the aim (deg), 999 = not moving
        if (bits & 2) clip_cls = 5;
        else if (sp > 0.0f) {
            float aimy = *(volatile float *)(uintptr_t)(o + 0x18), mvy = 57.2957795f * atan2f(dx, dz), rel = mvy - aimy;
            while (rel > 180.0f) rel -= 360.0f;
            while (rel < -180.0f) rel += 360.0f;
            if (bits & 1) clip_cls = fabsf(rel) <= 60.0f ? 4 : 0;
            else if (fabsf(rel) >= 130.0f) clip_cls = 1;
            else if (fabsf(rel) > 50.0f) clip_cls = rel > 0 ? 2 : 3;
            rel_mv = rel;
        }
        // SPRINT UPPER BODY (owner 20261201: "add upper body animation for the sprint ... some enemies have an upper body
        // run animation, we can use that one"): the legs already run the soldiers' run cycle (d9143dd0 - long strides, the
        // gun low, the arms swinging - clip survey 2), but the hold pose and the aim bend overwrote its upper body every
        // frame. While the partner SPRINTS forward (within 60 deg of its aim) both are suspended: the whole model runs.
        // COOP_SPRINT_UPPER=0 = off.
        static int su = -1;
        if (su < 0) { char e[8] = {0}; su = !(GetEnvironmentVariableA("COOP_SPRINT_UPPER", e, sizeof e) && e[0] == '0'); }
        static bool su_was;
        bool su_now = su && (bits & 1) && !(bits & 2) && fabsf(rel_mv) <= 60.0f;
        {   // SPRINT BLEND (owner 20261202 on -150: "at the beginning of the sprint it starts with the body twisted but transitions to
            // the sprint animation afterwards; can we do a transition between the aiming pose and sprinting"): the hold pose / aim
            // bend used to drop on the sprint's first frame, so the game's own 0.3-s clip fade showed the walk clip's raw BLADED
            // upper body (the gun 0.5 m to the side, -150 local: easing in over 18 frames) - the twist - and it snapped back on the
            // last. g_hold_lin runs 1 -> 0 over COOP_SPRINT_BLEND_MS (400) when the sprint starts and back when it ends; the bend
            // lays the held pose on with weight 1 - (1 - g_hold_lin)^2 (coop_bend_array): the run comes in slowly at first (the
            // game's fade is mostly done before it counts) and the aim pose comes back quickly. The upper body goes to the run
            // clip at 0. -151 waited 300 ms before blending (owner: "the sprint animation is delayed now") - no wait any more.
            // At the end the run clip keeps the legs AND the sprint look until the held pose is whole again (the tail; owner on
            // -151: "the body twists when we stop sprinting" - the real look came back at once and the game's aim layer turned
            // the running torso), then the walk clip and the real look return under a full aim pose.
            static int bms = -1; if (bms < 0) { char e[16] = {0}; bms = GetEnvironmentVariableA("COOP_SPRINT_BLEND_MS", e, sizeof e) ? atoi(e) : 400; }
            static uint64_t bt; uint64_t nb = GetTickCount64(); float bdt = bt ? (float)(nb - bt) / 1000.0f : 0.0f; bt = nb; if (bdt > 0.1f) bdt = 0.1f;
            float step = bms > 0 ? bdt * 1000.0f / (float)bms : 1.0f;
            extern volatile float g_hold_lin;
            if (su_now) { g_hold_lin -= step; if (g_hold_lin < 0.0f) g_hold_lin = 0.0f; }
            else { g_hold_lin += step; if (g_hold_lin > 1.0f) g_hold_lin = 1.0f; }
            static bool tail; if (su_now) tail = true; else if (g_hold_lin >= 1.0f || (bits & 2)) tail = false;   // at most COOP_SPRINT_BLEND_MS
            if (tail && !su_now && clip_cls != 5) clip_cls = 4;   // the run clip until the aim pose is back
            if (su_now && g_hold_lin <= 0.0f) g_clone_anim_free = 1;
            extern volatile int g_clone_sprint_run; g_clone_sprint_run = tail ? 1 : 0;   // the sprint look through the tail
        }
        if (su_now != su_was) { static int sl; if (sl++ < 80) logf("coop: sprint upper: the partner %s - their model's upper body %s", su_now ? "sprints" : "stops sprinting", su_now ? "runs (hold pose off)" : "aims again"); }
        su_was = su_now;
    }
    if (sp > 0.0f && coop_clone_clips_on() && (clip_cls == 1 || clip_cls == 2 || clip_cls == 3)) {
        // backward / sideways: the legs stay on the AIM (minus the held pose's blade, so the gun lands on the aim) and
        // the soldier's own back / side clip carries the motion
        extern volatile int g_hold_ok; extern volatile float g_hold_blade;
        body_yaw = *(volatile float *)(uintptr_t)(o + 0x18) - (g_hold_ok ? g_hold_blade : 0.0f);
        while (body_yaw > 180.0f) body_yaw -= 360.0f;
        while (body_yaw < -180.0f) body_yaw += 360.0f;
    } else if (sp > 0.0f) {
        body_yaw = 57.2957795f * atan2f(dx, dz);
        // play219: while moving the legs followed the walk direction and the spine twist
        // (clamp +-80) could not reach an aim far off it (strafe / backpedal / looking
        // around). Default (COOP_STRAFE=0 = off): when the walk is > 60 deg off the aim, face the AIM
        // and let the move direction (+0x60) drive the locomotion.
        static int strafe = -1;
        if (strafe < 0) { char e[8] = {0}; strafe = !(GetEnvironmentVariableA("COOP_STRAFE", e, sizeof e) && e[0] == '0'); }   // default ON
        if (strafe) {
            float aim = *(volatile float *)(uintptr_t)(o + 0x18), dd = aim - body_yaw;
            while (dd > 180.0f) dd -= 360.0f;
            while (dd < -180.0f) dd += 360.0f;
            // owner (day 14, first mission): "the model doesn't go sideways when a player is strafing, the legs keep
            // pointing where the player aims". Legs follow the MOVE up to COOP_STRAFE_DEG (default 135 - sf3: a "strafe" moved 116 deg off the aim; a sideways
            // strafe turns the legs, the upper body keeps the aim within the spine twist); only a backpedal
            // beyond that keeps the legs on the aim. Was 60.
            static float lim = -1.0f;
            if (lim < 0.0f) { char e[16] = {0}; lim = GetEnvironmentVariableA("COOP_STRAFE_DEG", e, sizeof e) ? (float)atof(e) : 135.0f; }
            if (fabsf(dd) > lim) { body_yaw = aim; back = true; }
            // owner (play 20261114_151810, all weapons): "strafing to the right rotates the upper body of the clone
            // while it should stay on his player aim". The spine twist the bend asks = (aim - legs) - blade (the held
            // pose's gun yaw, ~-20, the Naszran SMG -78), capped at 90: legs on a sideways move asked 110 one way
            // (and up to 155 on a diagonal) and the upper body stopped short. Keep the legs as close to the move as
            // the twist allows: |aim - legs - blade| <= COOP_TWIST_ROOM (default 85, under the 90 cap).
            extern volatile int g_hold_ok; extern volatile float g_hold_blade;
            static float room = -1.0f;
            if (room < 0.0f) { char e[16] = {0}; room = GetEnvironmentVariableA("COOP_TWIST_ROOM", e, sizeof e) ? (float)atof(e) : 112.0f; }   // was 85 (under the old 90 cap)
            if (g_hold_ok && room > 0.0f) {
                float need = aim - body_yaw - g_hold_blade;
                while (need > 180.0f) need -= 360.0f;
                while (need < -180.0f) need += 360.0f;
                if (need > room) body_yaw += need - room;
                else if (need < -room) body_yaw += need + room;
                while (body_yaw > 180.0f) body_yaw -= 360.0f;
                while (body_yaw < -180.0f) body_yaw += 360.0f;
            }
        }
    }
    coop_clone_clip(body, clip_cls, sp > 0.0f);
    {   // REVERSE WALK (owner 20261120: "make the clone's backward animation using the walk animation in reverse"). The
        // anim block's clip time +0x14 (= +0x18) counts frames up (~1 per tick, never wrapped by the game: the sampler
        // loops it by the clip length, blk +0x1C = 40 for the walk d90d3c24, 82 for the idle). While backpedalling we take the
        // game's step dt (now - what we wrote) and write now - 2*dt, so the sampled time runs DOWN by dt per tick.
        // COOP_REVERSE_WALK=0 = off.
        static int rw = -1; if (rw < 0) { char e[8] = {0}; rw = !(GetEnvironmentVariableA("COOP_REVERSE_WALK", e, sizeof e) && e[0] == '0'); }
        static float wrote = -1.0f; static uint32_t wclip; static int rl; static bool was;
        uint32_t blk = rw && back && sp > 0.0f ? coop_anim_blk(body) : 0;
        uint32_t clip = 0, asset = 0; float t = 0.0f, len = 0.0f;
        if (blk && coop_safe_copy(&asset, blk + 0x0C, 4) && coop_safe_copy(&clip, blk + 0x10, 4) && coop_safe_copy(&t, blk + 0x14, 4) &&
            coop_safe_copy(&len, blk + 0x1C, 4) && len >= 4.0f && len < 2000.0f && t == t) {
            float dt = (wrote >= 0.0f && clip == wclip) ? t - wrote : 1.0f;
            if (dt < 0.0f || dt > 4.0f) dt = 1.0f;
            float nt = t - 2.0f * dt;
            while (nt < len) nt += 16.0f * len;          // stay positive (whole loops keep the phase)
            while (nt > 64.0f * len) nt -= 32.0f * len;
            *(volatile float *)(uintptr_t)(blk + 0x14) = nt;
            *(volatile float *)(uintptr_t)(blk + 0x18) = nt;
            wrote = nt; wclip = clip;
            if (!was && rl < 60) { rl++; logf("coop: reverse walk: the partner backpedals - clip %08x (len %.0f) on clone %08x runs backward (t %.2f)", clip, len, body, t); }
            was = true;
        } else {
            if (was && rl < 60) { rl++; logf("coop: reverse walk: off again (clone %08x)", body); }
            was = false; wrote = -1.0f;
        }
    }
    {   // COOP_ANIMT_PROBE=1 (diagnostics): the clone's anim block clip timer, every frame while moving (300 lines)
        static int pr = -1; if (pr < 0) { char e[8] = {0}; pr = GetEnvironmentVariableA("COOP_ANIMT_PROBE", e, sizeof e) && e[0] == '1'; }
        static int pl;
        uint32_t blk = pr ? coop_anim_blk(body) : 0;
        if (blk && sp > 0.0f && pl < 300) {
            uint32_t f[8] = {0}; coop_safe_copy(f, blk + 0x08, 32);
            float *ff = (float *)f;
            if (pl++ == 0) { uint32_t a[16] = {0}; if (f[1] >= 0x80000000 && f[1] < 0x84000000) coop_safe_copy(a, f[1], 64);
                logf("coop: animt: clip asset %08x: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x", f[1],
                     a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]); }
            LARGE_INTEGER q, fq; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&fq);
            logf("coop: animt: t %.3f blk %08x +08 %08x +0C %08x +10 %08x +14 %.4f +18 %.4f +1C %08x (%.4f) +20 %.4f +24 %.4f | speed %.2f clip_cls %d",
                 (double)q.QuadPart / fq.QuadPart, blk, f[0], f[1], f[2], ff[3], ff[4], f[5], ff[5], ff[6], ff[7], sp, clip_cls);
        }
    }
    coop_reload_donor_step();   // the partner's reload: the clone's upper body from the donor
    if (sp > 0.0f) {   // legs probe (every 0.5 s while moving): move direction, aim, legs, speed
        static uint64_t lt; static uint32_t ln;
        uint64_t nw = GetTickCount64();
        if (nw - lt >= 500 && ln < 200) { lt = nw; ln++; logf("coop: legs: move %.1f aim %.1f legs %.1f speed %.2f (v %.2f %.2f)", 57.2957795f * atan2f(dx, dz), *(volatile float *)(uintptr_t)(o + 0x18), body_yaw, sp, vx, vz); }
    }
    // --p13-face (solo visual checks only): while idle, keep the body on the (reversed)
    // look yaw so the clone faces the camera and its weapon is in view
    else if (g_cfg.p13_face) {
        // COOP_FACE_OFS=<deg> (diagnostics): stand side-on to the camera instead of facing it
        static float fofs = 1000.0f;
        if (fofs > 999.0f) { char e[16] = {0}; fofs = GetEnvironmentVariableA("COOP_FACE_OFS", e, sizeof e) ? (float)atof(e) : 0.0f; }
        body_yaw = *(volatile float *)(uintptr_t)(o + 0x18) + fofs;
    }
    else {
        // TURN IN PLACE (owner: "his legs need to rotate after a certain upper body
        // rotation angle"; aim173: the joiner turned ~80 deg standing still, the legs kept
        // the old walk heading and the spine twist hit its clamp). Idle: once the aim is
        // more than 60 deg off the legs, the legs turn toward the aim at 240 deg/s until
        // they line up, then hold again (small aim moves stay upper-body only).
        static bool turning;
        static LARGE_INTEGER last;
        LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
        float dt = last.QuadPart ? (float)(now.QuadPart - last.QuadPart) / (float)fq.QuadPart : 0.0f;
        if (dt > 0.1f) dt = 0.1f;
        // dry188/189: the soldier's aim pose is BLADED - with the legs on the aim the gun
        // points ~70-90 deg to the right. So the legs follow the twist the gun still NEEDS
        // (g_need_twist from the bend, closed loop) rather than the raw aim: the legs turn
        // until the gun is on the aim with ~0 spine twist (the stance the AI soldiers use).
        // play213: a closed loop on the measured twist oscillated for the whole session (the
        // anim root lags the commanded legs). Open loop instead: legs target = aim - the slow
        // blade average (so the bladed gun lands on the aim), compared with the COMMANDED
        // legs; hysteresis 50 deg on / 8 deg off.
        // iso216/217: the blade is NOT a constant - the game's own aim layer turns the upper
        // body toward the look yaw, so the gun's angle to the legs follows the legs and any
        // target built from it chases itself (blade -80 .. -13 at a fixed aim). Stable rule:
        // the legs face the AIM itself once it is > 70 deg off; stop within 10 deg. The aim
        // layer + the spine bend place the gun.
        float aim = *(volatile float *)(uintptr_t)(o + 0x18);
        // with the HOLD pose the gun's angle to the body is a constant (no anim feedback):
        // legs = aim - that blade puts the gun on the aim with ~0 spine twist
        extern volatile int g_hold_ok; extern volatile float g_hold_blade;
        float target = g_hold_ok ? aim - g_hold_blade : aim;
        float d = target - body_yaw;
        while (d > 180.0f) d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        if (!turning && fabsf(d) > (g_hold_ok ? 45.0f : 70.0f)) {
            turning = true;
            logf("coop: loco: turn in place: aim %.1f, legs %.1f", aim, body_yaw);
        }
        if (turning) {
            float step = 240.0f * dt;
            if (fabsf(d) <= 10.0f) turning = false;
            else body_yaw += d > 0 ? (fabsf(d) < step ? fabsf(d) : step) : -(fabsf(d) < step ? fabsf(d) : step);
            while (body_yaw > 180.0f) body_yaw -= 360.0f;
            while (body_yaw < -180.0f) body_yaw += 360.0f;
        }
        last = now;
    }
    *(volatile float *)(uintptr_t)(o + 0x10) = body_yaw;
    float pre20 = *(volatile float *)(uintptr_t)(o + 0x20), pre84 = *(volatile float *)(uintptr_t)(o + 0x84);
    *(volatile float *)(uintptr_t)(o + 0x20) = sp;
    *(volatile float *)(uintptr_t)(o + 0x84) = sp;
    *(volatile float *)(uintptr_t)(o + 0x60) = dx; *(volatile float *)(uintptr_t)(o + 0x64) = 0.0f;
    *(volatile float *)(uintptr_t)(o + 0x68) = dz;
    *(volatile float *)(uintptr_t)(o + 0x70) = dx; *(volatile float *)(uintptr_t)(o + 0x74) = 0.0f;
    *(volatile float *)(uintptr_t)(o + 0x78) = dz;
    {   // STRAFE RE (owner: "add a strafing animation to the clones - right now it's only the forward animation"):
        // the anim input "player_direction" (FUN_00180350 -> FUN_001d2020) = the angle between link +0x70 (move)
        // and the body forward row +0x90, cached at link +0x80. COOP_STRAFE_LOG=1: clip / direction / speed.
        static int sl = -1, bear = -1; static uint32_t fr;
        if (sl < 0) { char e[8] = {0}; sl = GetEnvironmentVariableA("COOP_STRAFE_LOG", e, sizeof e) && e[0] == '1'; }
        if (bear < 0) { char e[8] = {0}; bear = GetEnvironmentVariableA("COOP_STRAFE_BEAR", e, sizeof e) && e[0] == '1'; }
        if (bear && !(g_out_pose_body[0] && g_out_pose_body[0] == body)) *(volatile float *)(uintptr_t)(o + 0x14) = *(volatile float *)(uintptr_t)(o + 0x18);   // aim yaw -> "aim_bearing" = +0x10 - +0x14
        static int dumped;   // COOP_STRAFE_LOG=1: dump the clone's clip table once (the hash tree FUN_00094160 searches)
        if (sl && !dumped) {
            uint32_t blk = coop_anim_blk(body), holder = 0, root = 0;
            if (blk) coop_safe_copy(&holder, blk + 4, 4);
            if (holder >= 0x80000000 && holder < 0x84000000) coop_safe_copy(&root, holder, 4);
            if (root >= 0x80000000 && root < 0x84000000) {
                dumped = 1;
                uint32_t stack[256]; int sp2 = 0, n = 0; stack[sp2++] = root;
                while (sp2 > 0 && n < 600) {
                    uint32_t nd = stack[--sp2], l = 0, r = 0, key = 0, val = 0;
                    if (!coop_safe_copy(&l, nd + 8, 4) || !coop_safe_copy(&r, nd + 0xC, 4)) continue;
                    coop_safe_copy(&key, nd + 0x10, 4); coop_safe_copy(&val, nd + 0x14, 4);
                    uint32_t a8[8] = {0}; float f8[8] = {0};
                    if (val >= 0x80000000 && val < 0x84000000) { coop_safe_copy(a8, val, 32); memcpy(f8, a8, 32); }
                    logf("coop: clip table: #%d hash %08x asset %08x | %08x %08x %08x %08x %08x %08x %08x %08x | f %.2f %.2f %.2f %.2f",
                         n, key, val, a8[0], a8[1], a8[2], a8[3], a8[4], a8[5], a8[6], a8[7], f8[2], f8[3], f8[4], f8[5]);
                    n++;
                    if (l >= 0x80000000 && l < 0x84000000 && sp2 < 255) stack[sp2++] = l;
                    if (r >= 0x80000000 && r < 0x84000000 && sp2 < 255) stack[sp2++] = r;
                }
                logf("coop: clip table: %d clips for %08x (anim block %08x)", n, body, blk);
            }
        }
        if (sl && (fr++ % 15) == 0) {
            uint32_t blk = coop_anim_blk(body), h = 0; float t = 0;
            if (blk) { coop_safe_copy(&h, blk + 0x10, 4); coop_safe_copy(&t, blk + 0x14, 4); }
            logf("coop: strafe log: clip %08x t %.1f | move %.2f %.2f speed %.2f | facing %.1f (+10 %.1f) aim %.1f (+14 %.1f) | player_direction (+80) %.2f | +2D8 %.2f",
                 h, t, dx, dz, sp, body_yaw, *(volatile float *)(uintptr_t)(o + 0x10), *(volatile float *)(uintptr_t)(o + 0x18), *(volatile float *)(uintptr_t)(o + 0x14), *(volatile float *)(uintptr_t)(o + 0x80),
                 *(volatile float *)(uintptr_t)(body + 0x2D8));
        }
    }
    static uint32_t ln;
    if ((ln++ % 60) == 0)
        logf("coop: loco: speed %.2f m/s dir %.2f %.2f (found +20 %.2f +84 %.2f) | game speed +2D8 %.2f +2DC %.2f | health %.1f +3A7 %u",
             sp, dx, dz, pre20, pre84, *(volatile float *)(uintptr_t)(body + 0x2D8),
             *(volatile float *)(uintptr_t)(body + 0x2DC), *(volatile float *)(uintptr_t)(body + 0x2F0),
             *(volatile uint8_t *)(uintptr_t)(body + 0x3A7));
}

// SKELETON ARM AIM, step 1: map the clone's skeleton. Anim instance A = [body+0x328];
// bone matrices B = [A+0x30], 0x40 per bone (FUN_001c6060: render root = B+0x40 =
// bone 1, world space). Logs each bone's translation relative to the feet + its X row
// until a bone stops looking like a sane world matrix. Called a few times per run.
void coop_log_skeleton(uint32_t body, const char *tag)
{
    uint32_t A = *(volatile uint32_t *)(uintptr_t)(body + 0x328);
    if (A < 0x80000000 || A >= 0x84000000) { logf("coop: skel[%s]: no anim instance (%08x)", tag, A); return; }
    uint32_t B = *(volatile uint32_t *)(uintptr_t)(A + 0x30);
    uint32_t D = *(volatile uint32_t *)(uintptr_t)(A + 0x50);
    const volatile float *feet = (const volatile float *)(uintptr_t)(body + 0xA0);
    logf("coop: skel[%s]: body %08x A %08x bones %08x desc %08x (desc+38 %d) feet %.2f %.2f %.2f",
         tag, body, A, B, D, (D >= 0x80000000 && D < 0x84000000) ? *(volatile int *)(uintptr_t)(D + 0x38) : -999,
         feet[0], feet[1], feet[2]);
    // skel73: [A+0x30] holds only the root pair (bone 0 local, bone 1 world); bone 2 is
    // not a matrix -> the skeleton palette lives elsewhere. Dump A and its desc raw.
    for (int o = 0; o < 0x100; o += 0x10) {
        const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(A + o);
        const volatile float *f = (const volatile float *)(uintptr_t)(A + o);
        logf("coop: skel[%s]: A+%03x %08x %08x %08x %08x | %g %g %g %g", tag, o, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
    }
    if (D >= 0x80000000 && D < 0x84000000)
        for (int o = 0; o < 0x80; o += 0x10) {
            const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(D + o);
            logf("coop: skel[%s]: D+%03x %08x %08x %08x %08x", tag, o, w[0], w[1], w[2], w[3]);
        }
    // skel74: A+0x30..+0x40 = FIVE frame records (0xA0 stride, local 4x4 at +0,
    // world 4x4 at +0x40?); A+0x54 = a 0x9D0-byte block ending at record 0 = the skin
    // palette candidate (~39 bones). Log the 5 records, then walk the palette.
    for (int k = 0; k < 5; k++) {
        uint32_t R = *(volatile uint32_t *)(uintptr_t)(A + 0x30 + 4 * k);
        if (R < 0x80000000 || R >= 0x84000000) continue;
        const volatile float *r = (const volatile float *)(uintptr_t)R;
        logf("coop: skel[%s]: rec%d %08x local t %+.2f %+.2f %+.2f | +40 t-feet %+.2f %+.2f %+.2f | X %+.2f %+.2f %+.2f",
             tag, k, R, r[12], r[13], r[14], r[28] - feet[0], r[29] - feet[1], r[30] - feet[2], r[0], r[1], r[2]);
        // recprobe: the gun is a separate rigid object - the records' extra 0x20 bytes
        // (+0x80..+0x9F) may hold the model / frame link it draws
        const volatile uint32_t *x = (const volatile uint32_t *)(uintptr_t)(R + 0x80);
        logf("coop: skel[%s]: rec%d +80 %08x %08x %08x %08x %08x %08x %08x %08x", tag, k, x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
    }
    {   // the clone's current weapon object: tail fields (model / attachment candidates)
        uint32_t W = *(volatile uint32_t *)(uintptr_t)(body + 0x278 + 0x28);
        if (W >= 0x80000000 && W < 0x84000000)
            for (int o = 0xE0; o < 0x110; o += 0x10) {
                const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(W + o);
                logf("coop: skel[%s]: W %08x +%03x %08x %08x %08x %08x", tag, W, o, w[0], w[1], w[2], w[3]);
            }
        // gun hunt round 3: the WEAPON TABLE entries (W+0xE8 = [*0x2D12D0]+4 + type*0x20)
        // and their +8 block (W+0xEC) for SMG 8 and shotgun 13 - model handle candidates
        {   // round 3 fix: [mgr+4] is the weapon POOL; read each weapon's OWN links
            // (W+0xE8 type entry, W+0xEC its block): clone SMG vs the PLAYER's shotgun
            uint32_t pobjw = (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000)
                ? *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C) : 0;
            uint32_t parr = (pobjw >= 0x80000000 && pobjw < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(pobjw + 0x298) : 0;
            uint32_t Ws[2] = {W, (parr >= 0x80000000 && parr < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(parr + 4) : 0};
            const char *nm[2] = {"cloneSMG", "playerSlot1"};
            for (int k = 0; k < 2; k++) {
                uint32_t Wk = Ws[k];
                if (Wk < 0x80000000 || Wk >= 0x84000000) continue;
                uint32_t e = *(volatile uint32_t *)(uintptr_t)(Wk + 0xE8), s = *(volatile uint32_t *)(uintptr_t)(Wk + 0xEC);
                logf("coop: skel[%s]: wtab %s W %08x type %d entry %08x blk %08x", tag, nm[k], Wk,
                     (int)*(volatile uint8_t *)(uintptr_t)Wk, e, s);
                if (e >= 0x80000000 && e < 0x84000000) {
                    const volatile uint32_t *q = (const volatile uint32_t *)(uintptr_t)e;
                    logf("coop: skel[%s]: wtab %s entry: %08x %08x %08x %08x %08x %08x %08x %08x", tag, nm[k],
                         q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
                }
                if (s >= 0x80000000 && s < 0x84000000)
                    for (int o = 0; o < 0xE0; o += 0x20) {
                        const volatile uint32_t *q = (const volatile uint32_t *)(uintptr_t)(s + o);
                        logf("coop: skel[%s]: wtab %s blk +%03x %08x %08x %08x %08x %08x %08x %08x %08x", tag, nm[k], o,
                             q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
                    }
            }
        }
        // gun hunt round 2: the render instance at body+0x34C (sits right before the
        // clone's skin records) and the weapon object's head
        uint32_t RI = *(volatile uint32_t *)(uintptr_t)(body + 0x34C);
        if (RI >= 0x80000000 && RI < 0x84000000)
            for (int o = 0; o < 0xC0; o += 0x10) {
                const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(RI + o);
                logf("coop: skel[%s]: RI %08x +%03x %08x %08x %08x %08x", tag, RI, o, w[0], w[1], w[2], w[3]);
            }
        if (W >= 0x80000000 && W < 0x84000000)
            for (int o = 0; o < 0xE0; o += 0x10) {
                const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(W + o);
                logf("coop: skel[%s]: Whead %08x +%03x %08x %08x %08x %08x", tag, W, o, w[0], w[1], w[2], w[3]);
            }
        logf("coop: skel[%s]: body +29C %08x +2A0 %08x +348 %08x +34C %08x", tag,
             *(volatile uint32_t *)(uintptr_t)(body + 0x29C), *(volatile uint32_t *)(uintptr_t)(body + 0x2A0),
             *(volatile uint32_t *)(uintptr_t)(body + 0x348), *(volatile uint32_t *)(uintptr_t)(body + 0x34C));
    }
    B = *(volatile uint32_t *)(uintptr_t)(A + 0x54);   // walk the palette candidate below
    if (B < 0x10000 || B >= 0x84000000) return;
    // skel75: the block starts with zeros (not a plain 0x40 palette) -> raw dump once
    static int rawdone;
    if (!rawdone) {
        rawdone = 1;
        for (int o = 0; o < 0x9D0; o += 0x10) {
            const volatile float *f = (const volatile float *)(uintptr_t)(B + o);
            const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(B + o);
            logf("coop: skelraw +%03x %08x %08x %08x %08x | %+.3f %+.3f %+.3f %+.3f", o, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
        }
    }
    for (int i = 0; i < 80; i++) {
        const volatile float *m = (const volatile float *)(uintptr_t)(B + i * 0x40);
        // skel71: bone matrices are MODEL space (bone 0 t = (-0.1, 1.15, 0.2), hip
        // height) - log raw translations, not feet-relative
        // skel72: bone 0 = local, bone 1 = WORLD (feet + 1.15 up = the render root) ->
        // accept either space; print feet-relative for world bones, raw for local
        float tx = m[12], ty = m[13], tz = m[14];
        float r0 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
        bool loc = fabsf(tx) < 5.0f && fabsf(ty) < 5.0f && fabsf(tz) < 5.0f;
        bool wld = fabsf(tx - feet[0]) < 5.0f && fabsf(ty - feet[1]) < 5.0f && fabsf(tz - feet[2]) < 5.0f;
        bool sane = r0 > 0.5f && r0 < 1.5f && (loc || wld);
        if (!sane) { logf("coop: skel[%s]: bone %d not sane (r0 %.2f t %.1f %.1f %.1f) - stop", tag, i, r0, tx, ty, tz); break; }
        if (wld && !loc) { tx -= feet[0]; ty -= feet[1]; tz -= feet[2]; }
        logf("coop: skel[%s]: bone %2d %s dt %+5.2f %+5.2f %+5.2f  X %+.2f %+.2f %+.2f  Y %+.2f %+.2f %+.2f",
             tag, i, (wld && !loc) ? "W" : "L", tx, ty, tz, m[0], m[1], m[2], m[4], m[5], m[6]);
    }
}

// SKELETON ARM AIM, step 2 (experiment, --aim-test <deg>): the anim instance's frame
// records (A+0x30..+0x40, 0xA0 stride: local 4x4 at +0, world 4x4 at +0x40). rec1 is
// a clean rotation frame at chest/neck height (1.56 m). Rotate rec1's WORLD rows about
// the body's left axis (pose row +0x70) by <deg> each frame: if the drawn torso bends,
// the upper body is skinned off rec1 and the real pitch can drive it.
void rot_about(float *v, const float *k, float c, float s)
{   // Rodrigues: v' = v c + (k x v) s + k (k.v)(1-c), |k| = 1
    float kv = k[0] * v[0] + k[1] * v[1] + k[2] * v[2];
    float cx = k[1] * v[2] - k[2] * v[1], cy = k[2] * v[0] - k[0] * v[2], cz = k[0] * v[1] - k[1] * v[0];
    float r[3] = {v[0] * c + cx * s + k[0] * kv * (1 - c), v[1] * c + cy * s + k[1] * kv * (1 - c), v[2] * c + cz * s + k[2] * kv * (1 - c)};
    v[0] = r[0]; v[1] = r[1]; v[2] = r[2];
}
void coop_aim_test_rec1(uint32_t body, float deg, int rec)
{
    uint32_t A = *(volatile uint32_t *)(uintptr_t)(body + 0x328);
    if (A < 0x80000000 || A >= 0x84000000) return;
    uint32_t R = *(volatile uint32_t *)(uintptr_t)(A + 0x30 + 4 * rec);
    if (R < 0x80000000 || R >= 0x84000000) return;
    float L[3]; rd3(body + 0x70, L);
    float ll = sqrtf(dot3(L, L)); if (ll < 1e-3f) return;
    L[0] /= ll; L[1] /= ll; L[2] /= ll;
    float a = deg * 0.0174532925f, c = cosf(a), s = sinf(a);
    for (int r = 0; r < 3; r++) {
        float v[3]; rd3(R + 0x40 + 0x10 * r, v);
        rot_about(v, L, c, s);
        wr3(R + 0x40 + 0x10 * r, v);
    }
    static uint32_t n;
    if ((n++ % 120) == 0) logf("coop: aimtest: rec%d %08x world rows rotated %.0f deg about L %.2f %.2f %.2f", rec, R, deg, L[0], L[1], L[2]);
}
__declspec(naked) void coop_thunk_wfactory()
{
    __asm {
        pushad
        mov edi, dword ptr ds:[0x002D12D0]
        mov ecx, edi
        mov esi, dword ptr [g_wf_inv]
        push 0
        push dword ptr [g_wf_type]
        push dword ptr [g_wf_body]
        call dword ptr [g_wf_fn]            // RET 0x0C: callee cleans
        mov dword ptr [g_wf_out], eax
        popad
        ret
    }
}
void coop_thunk_equip();
__declspec(naked) void coop_thunk_equip()
{
    __asm {
        pushad
        mov ecx, dword ptr [g_eq_inv]
        mov edx, dword ptr [g_eq_w]
        call dword ptr [g_eq_fn]
        popad
        ret
    }
}
int weapon_type(uint32_t W) { return (W >= 0x80000000 && W < 0x84000000) ? *(volatile uint8_t *)(uintptr_t)W : -1; }
// The weapon's definition hash (type entry W+0xE8: [0] lo, [4] hi) - the same gun has the same hash in every mission,
// while the type NUMBERS change per mission (the magnum is type 11 on mission 7).
static bool weapon_hash(uint32_t W, uint32_t h[2])
{
    uint32_t ent = 0;
    return weapon_type(W) >= 0 && coop_safe_copy(&ent, W + 0xE8, 4) && ent >= 0x80000000 && ent < 0x84000000 && coop_safe_copy(h, ent, 8);
}
// A HANDGUN by its gun: the enemy pistol "bg1_pst" (544614b7_182c0000), the magnum "0801_bg1_mgn" (54461439_10fd0000)
// and the Glock (54461357_79860000). Owner 20261215 (mission 7): the magnum, type 11 there, took the RIFLE pose from the
// old number list (0 / 13 / 14 = the mission 1 / 4 / Naszran numbers), kept for a handgun not named here.
bool coop_is_handgun(uint32_t W)
{
    static const uint32_t kHand[][2] = {{0x182C0000, 0x544614B7}, {0x10FD0000, 0x54461439}, {0x79860000, 0x54461357}};
    uint32_t h[2];
    if (weapon_hash(W, h))
        for (auto &k : kHand) if (h[0] == k[0] && h[1] == k[1]) return true;
    int wt = weapon_type(W);
    return wt == 0 || wt == 13 || wt == 14;
}
// DRAWN GUN: the soldier ctor (FUN_001da4f0 line 190) calls FUN_001c5cd0(hashLo, hashHi)
// with EBX = body, stdcall RET 8: hash' = FUN_000c09f0(weapon hash, 0x48000000_e69a1dd7)
// -> asset FUN_001f83e0(*0x2D45D8, hash') -> [body+0x258]+0x0C = the gun MODEL, +0x1A
// forced >= 1, body+0x3A5 = 1, +0x3AC = 0 ("AI gun model not found" on a miss). The
// weapon hash = the type entry W+0xE8 [0] lo / [4] hi (same order FUN_00014090 compares).
volatile uint32_t g_gm_body, g_gm_lo, g_gm_hi, g_gm_fn;
void coop_thunk_gunmodel();
__declspec(naked) void coop_thunk_gunmodel()
{
    __asm {
        pushad
        mov ebx, dword ptr [g_gm_body]
        push dword ptr [g_gm_hi]
        push dword ptr [g_gm_lo]
        call dword ptr [g_gm_fn]            // RET 8: callee cleans
        popad
        ret
    }
}
void coop_clone_gunmodel(uint32_t body, uint32_t W)
{
    if (weapon_type(W) < 0) return;
    uint32_t ent = *(volatile uint32_t *)(uintptr_t)(W + 0xE8);
    if (ent < 0x10000 || ent >= 0x84000000) return;
    uint32_t att = *(volatile uint32_t *)(uintptr_t)(body + 0x258);
    if (att < 0x80000000 || att >= 0x84000000) { logf("coop: gun model: body+0x258 = %08x (no attachment)", att); return; }
    uint32_t before = *(volatile uint32_t *)(uintptr_t)(att + 0x0C);
    if (!g_gm_fn) g_gm_fn = xbe_va(0x001C5CD0);
    g_gm_body = body;
    g_gm_lo = *(volatile uint32_t *)(uintptr_t)ent;
    g_gm_hi = *(volatile uint32_t *)(uintptr_t)(ent + 4);
    coop_thunk_gunmodel();
    logf("coop: gun model: type %d hash %08x_%08x -> [+258]+0C %08x -> %08x (+1A %u, +3A5 %u)",
         weapon_type(W), g_gm_hi, g_gm_lo, before, *(volatile uint32_t *)(uintptr_t)(att + 0x0C),
         *(volatile uint8_t *)(uintptr_t)(att + 0x1A), *(volatile uint8_t *)(uintptr_t)(body + 0x3A5));
}
// Make the clone carry + equip a weapon of type `want` (equip if owned, else create it
// into slot 1 once per type, then equip). Called every frame; cheap when already equal.
   // d3d/device.cpp: taken at the next Swap into the --screenshot folder
// WATCH CAM (test; owner 20261129: "Record SMG enemies", "mission 4 is a good candidate"). COOP_WATCH_ENEMY=<weapon type> on
// the DOWNED joiner: the spectator camera watches the enemy holding that weapon type nearest the host, from COOP_WATCH_DIST
// (2.4) m in front of it (toward the host it fights), 0.6 m to the side, eye at 1.4 m. When its magazine drops to half or less,
// a screenshot every 100 ms until 1.5 s after the refill (max 12 s, 8 bursts): rl<burst>_<ms into the burst>.png.
volatile int g_watch_host_on;   // COOP_WATCH_HOST: the host's camera is on the watched enemy (the route waits)
void coop_clone_weapon(uint32_t body, int want)
{
    // play (Naszran): the owner's switch went to weapon TYPE 0 (15-round clip) and the clone
    // never changed - type 0 was rejected as "no weapon". No weapon is -1 (weapon_type).
    {   // COOP_CLONE_WTYPE=<n> (calibration): force the clone's weapon type (face-on aim sweeps per weapon)
        static int fw = -2;
        if (fw == -2) { char e[8] = {0}; fw = GetEnvironmentVariableA("COOP_CLONE_WTYPE", e, sizeof e) ? atoi(e) : -1; }
        if (fw >= 0) want = fw;
    }
    {   // COOP_FAKE_SWITCH=<ms>:<type> (test): from <ms> after the first call on, the clone wants weapon <type> (a gun change)
        static int fs_ms = -2, fs_t = -1; static uint64_t fs_t0;
        if (fs_ms == -2) { char e[24] = {0}; fs_ms = -1; if (GetEnvironmentVariableA("COOP_FAKE_SWITCH", e, sizeof e) && sscanf(e, "%d:%d", &fs_ms, &fs_t) != 2) fs_ms = -1; fs_t0 = GetTickCount64(); }
        if (fs_ms >= 0 && GetTickCount64() - fs_t0 >= (uint64_t)fs_ms) want = fs_t;
    }
    if (want < 0 || want > 63 || body < 0x80000000 || body >= 0x84000000) return;
    uint32_t inv = body + 0x278;
    // owner (two-PC play 20261129 on -125): "the weapon switch animation is right, add a 0.5s delay between gun model change".
    // A gun change on the same body (more than 3 s old, holding a gun, not downed) starts the switch swing NOW and equips the
    // new gun COOP_SWITCH_DELAY_MS later (default 500; 0 = at once, the swing then starts on the weapon object's change).
    static uint32_t sw_body; static int sw_want = -1; static uint64_t sw_ms, sw_body_ms;
    uint64_t sw_now = GetTickCount64();
    if (body != sw_body) { sw_body = body; sw_want = -1; sw_body_ms = sw_now; }
    int cur = weapon_type(*(volatile uint32_t *)(uintptr_t)(inv + 0x28));
    if (cur == want) { sw_want = -1; return; }
    {
        static int dly = -1;
        if (dly < 0) { char e[12] = {0}; dly = GetEnvironmentVariableA("COOP_SWITCH_DELAY_MS", e, sizeof e) ? atoi(e) : 500; if (dly < 0) dly = 0; }
        extern volatile uint32_t g_coop_peer_downed;
        if (dly > 0 && cur >= 0 && sw_now - sw_body_ms > 3000 && !g_coop_peer_downed) {
            if (sw_want != want) { sw_want = want; sw_ms = sw_now; coop_switch_anim_start(cur, want); return; }
            if (sw_now - sw_ms < (uint64_t)dly) return;
        }
    }
    uint32_t arr = *(volatile uint32_t *)(uintptr_t)(body + 0x298);
    if (arr < 0x80000000 || arr >= 0x84000000) return;
    if (!g_eq_fn) { g_eq_fn = xbe_va(0x001C2690); g_wf_fn = xbe_va(0x001CEE10); }
    for (int i = 0; i < 2; i++) {
        uint32_t Wi = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
        if (weapon_type(Wi) == want) {
            g_eq_inv = inv; g_eq_w = Wi; coop_thunk_equip();
            logf("coop: weapon sync: clone EQUIPPED slot %d type %d (W %08x)", i, want, Wi);
            coop_clone_gunmodel(body, Wi);
            return;
        }
    }
    // owner (play 20261112): "sometimes it's not the right muzzle of the weapon he has equipped". Every
    // created weapon goes into slot 1 and replaces the previous one, and each type was created only
    // once -> after a third weapon, switching BACK to an earlier type found it in no slot and did
    // nothing (the clone kept the last gun and its flash). The objects we made stay alive: put the
    // remembered one back into slot 1 and equip it.
    if (g_clone_w[want] && weapon_type(g_clone_w[want]) == want) {
        uint32_t Wk = g_clone_w[want];
        *(volatile uint32_t *)(uintptr_t)(arr + 4) = Wk;
        g_eq_inv = inv; g_eq_w = Wk; coop_thunk_equip();
        logf("coop: weapon sync: clone RE-EQUIPPED its earlier type %d (W %08x) into slot 1", want, Wk);
        coop_clone_gunmodel(body, Wk);
        return;
    }
    static uint64_t tried_ms[64];               // a failed create is retried at most once per 2 s
    uint64_t nowms = GetTickCount64();
    if (tried_ms[want] && nowms - tried_ms[want] < 2000) return;
    tried_ms[want] = nowms;
    g_wf_body = body; g_wf_type = (uint32_t)want; g_wf_inv = inv; g_wf_out = 0;
    coop_thunk_wfactory();
    uint32_t Wn = g_wf_out;
    logf("coop: weapon sync: factory(type %d) -> W %08x (first byte %d)", want, Wn, weapon_type(Wn));
    if (weapon_type(Wn) != want) return;
    *(volatile uint32_t *)(uintptr_t)(arr + 4) = Wn;                         // slot 1
    g_clone_w[want] = Wn;
    if (*(volatile int8_t *)(uintptr_t)(inv + 0x42) < 2) *(volatile int8_t *)(uintptr_t)(inv + 0x42) = 2;
    *(volatile uint8_t *)(uintptr_t)(Wn + 0x108) = *(volatile uint8_t *)(uintptr_t)(body + 0x40F);
    g_eq_inv = inv; g_eq_w = Wn; coop_thunk_equip();
    logf("coop: weapon sync: clone GOT + EQUIPPED type %d into slot 1 (W %08x)", want, Wn);
    coop_clone_gunmodel(body, Wn);
}

// ALLY (owner: "the clone must be taken as an ally instead of an enemy"). team113
// pawn dump: body+0x39C = TEAM id - deck squadmates 0, dock enemies 1, and the clone 1
// (enemy spawn path: the stream spawn sets ent+0x39C = 1). A dozen AI routines test
// hostility as a+0x39C != b+0x39C (FUN_00186e30, 0018cbc0, 00191590, 00195120, ...).
// The clone takes the local PLAYER's team, re-asserted every frame.
void coop_clone_team(uint32_t body, uint32_t pobj)
{
    if (body < 0x80000000 || body >= 0x84000000 || pobj < 0x80000000 || pobj >= 0x84000000) return;
    // a puppet: its real health lives on the other machine; enemies here may now shoot
    // it (team 0 is hostile to them) -> immortal like the deck squadmates (FLT_MAX)
    float hpnow = *(volatile float *)(uintptr_t)(body + 0x2F0);
    if (hpnow < 1.0e30f) {
        // dn144: the clone's hp was HARD-ZEROED mid-frame (a class-kill style write,
        // not a decrement from FLT_MAX) and the game's death processing crashed on
        // the private link's garbage voice index (FUN_0017d130 table[link+0xD8]).
        // Log the drop moment so the writer can be identified.
        static int drops;
        static uint64_t last;
        if (drops++ < 12 || GetTickCount64() - last > 5000) {
            last = GetTickCount64();
            logf("coop: ally: WARNING clone %08x hp dropped to %g (restoring FLT_MAX)", body, hpnow);
        }
    }
    *(volatile float *)(uintptr_t)(body + 0x2F0) = 3.4028235e38f;
    // (review: a per-frame "+0x384 = 0 alive" write lived here - a dn145 attempt that did
    // not stop the crash; the clone shield did. Removed: forcing the life state can
    // fight real engine states such as 2 = despawn / 4 = scripted.)
    uint32_t want = *(volatile uint32_t *)(uintptr_t)(pobj + 0x39C);
    uint32_t cur = *(volatile uint32_t *)(uintptr_t)(body + 0x39C);
    if (cur == want) return;
    *(volatile uint32_t *)(uintptr_t)(body + 0x39C) = want;
    static int n;
    if (n++ < 4) logf("coop: ally: clone %08x team +0x39C %u -> %u (the player's team)", body, cur, want);
}

// ---- DOWNED (day 6): --coop-downed. The owner design: nobody dies in co-op. ----
// A killing blow clamps to hp 1 (DOWNED, the death branch never runs, no frozen
// death screen); the downed player's input is muted (read_pad) and the spectator
// drive in coop_on_player_update parks their pawn beside the surviving player and
// copies their look; the survivor presses X -> "CLRS" -> respawn at their feet.
// Symmetric on both instances and it covers the joiner's RELAYED hits too (they
// enter the player through FUN_001ed990, the same function this hook guards).
volatile uint32_t g_coop_downed = 0;      // this instance's player is downed
volatile uint32_t g_coop_peer_downed = 0; // the peer is downed (our X can respawn them)
float g_downed_pos[3]; int g_downed_pos_ok;   // where we went down (our body stays there on the peer's screen)
float g_downed_yaw;                                   // our view yaw when we went down (the self model faces it)
// The player's full health, learned from the live player object (the highest value
// seen on the current player object; 1200 at mission start on Normal) instead of a
// hardcoded constant - the respawn restores this. Reset when the player object changes.
float g_player_max_hp = 0.0f;
uint32_t g_player_max_obj = 0;
uint32_t coop_anim_blk(uint32_t body)
{
    uint32_t A = 0, blk = 0;
    if (!coop_safe_copy(&A, body + 0x328, 4) || A < 0x80000000 || A >= 0x84000000) return 0;
    if (!coop_safe_copy(&blk, A + 0x54, 4) || blk < 0x80000000 || blk >= 0x84000000) return 0;
    return blk;
}
// ANIM FINDER (owner 20261118: "add a sprinting animation when a player sprints, a reload animation for guns, the
// shotgun cocking animation the enemy shotgunners have after a player fires his shotgun" + "a reverse animation when a
// player is moving backward"). The soldier clips carry no names, only hashes - this logs (HOST, log only) every enemy
// animation call with what that soldier does at that moment, to pick the hashes to play on the partner's model:
// its weapon type (inventory body+0x278 -> +0x44) and weapon state (W = [inv+0x28], W+0xD8: 1 fire, 4 reload ...),
// its ground speed (body +0x2D8) and the angle between its motion and its facing (body forward row +0x90; ~180 =
// moving backward). "coop: anim find: ..." 2500 lines. COOP_ANIM_FIND=0 = off.
void coop_anim_find_log(uint32_t body, uint32_t hash, uint32_t which)
{
    static int on = -1, n;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_ANIM_FIND", e, sizeof e) && e[0] == '0'); }
    if (!on || n >= 2500) return;
    uint32_t inv = body + 0x278, wtype = 0xFF, W = 0, wst = 0xFF, cp = 0; int16_t clip = -1; float spd = 0, F[3] = {0, 0, 0}, p[3] = {0, 0, 0};
    if (coop_safe_copy(&W, inv + 0x28, 4) && W >= 0x80000000 && W < 0x84000000) {   // -46: inv+0x44 read 0 for all - the type is W's first byte
        uint8_t t8 = 0xFF; coop_safe_copy(&t8, W, 1); wtype = t8;
        coop_safe_copy(&wst, W + 0xD8, 4);
        if (coop_safe_copy(&cp, W + 0xF4, 4) && cp >= 0x80000000 && cp < 0x84000000) coop_safe_copy(&clip, cp + 0x18, 2);   // the magazine
    }
    coop_safe_copy(&spd, body + 0x2D8, 4); coop_safe_copy(F, body + 0x90, 12); coop_safe_copy(p, body + 0xA0, 12);
    static uint32_t lb[16]; static float lp[16][3]; static uint64_t lt[16];
    int k = -1; for (int i = 0; i < 16; i++) if (lb[i] == body) { k = i; break; }
    if (k < 0) { static int rr; k = rr++ & 15; lb[k] = body; lt[k] = 0; }
    uint64_t now = GetTickCount64();
    float ang = -1, mv = 0;
    if (lt[k] && now - lt[k] < 1500) {
        float dx = p[0] - lp[k][0], dz = p[2] - lp[k][2]; mv = sqrtf(dx * dx + dz * dz);
        float fl = sqrtf(F[0] * F[0] + F[2] * F[2]);
        if (mv > 0.05f && fl > 0.1f) { float c = (dx * F[0] + dz * F[2]) / (mv * fl); c = c > 1 ? 1 : c < -1 ? -1 : c; ang = 57.2957795f * acosf(c); }
    }
    lp[k][0] = p[0]; lp[k][1] = p[1]; lp[k][2] = p[2]; lt[k] = now;
    n++;
    logf("coop: anim find: %08x plays %08x via %s | weapon type %u state %u clip %d | speed %.2f moved %.2f m, %.0f deg off facing",
         body, hash, which ? "now" : "blend", wtype & 0xFF, wst, (int)clip, spd, mv, ang);
}
volatile uint32_t g_clone_graph_hash, g_clone_graph_ms;   // the clip the clone's own graph asked for last (and when)
extern "C" void coop_anim_check(void)
{
    g_an_skip = 0;
    uint32_t blk = g_an_blk;
    if (g_cfg.coop_role == 1) {
        for (int i = 0; i < g_an_hn; i++) if (g_an_hblk[i] == blk) {
            if (g_an_out_n < 64) {
                AnimEv &e = g_an_out[g_an_out_n++];
                e.body = g_an_hbody[i]; e.hash = g_an_hash; e.seq = ++g_an_seq;
                e.which = (uint8_t)g_an_which; e.a3 = (uint8_t)g_an_a3; e.a4 = (uint8_t)g_an_a4; e.pad = 0;
            }
            g_an_stats[0]++;
            coop_anim_find_log(g_an_hbody[i], g_an_hash, g_an_which);   // the clip hunt (log only)
            {   // COOP_DEATH_ANIM_LOG=1: the animations an enemy gets while dying (the downed pose source)
                static int dl = -1; if (dl < 0) { char e[8] = {0}; dl = GetEnvironmentVariableA("COOP_DEATH_ANIM_LOG", e, sizeof e) && e[0] == '1'; }
                float hp = 1; uint32_t life = 0; coop_safe_copy(&hp, g_an_hbody[i] + 0x2F0, 4); coop_safe_copy(&life, g_an_hbody[i] + 0x384, 4);
                static int n;
                uint8_t cr = 0; coop_safe_copy(&cr, g_an_hbody[i] + 0x3A1, 1);
                if (dl && n++ < 3000) logf("coop: death anim: enemy %08x (hp %.1f life %u crouch %u) plays %08x via %s (a3 %u a4 %u)", g_an_hbody[i], hp, life, cr, g_an_hash, g_an_which ? "FUN_00091e70" : "FUN_00091e00", g_an_a3, g_an_a4);
            }
            return;
        }
    } else if (g_cfg.coop_role == 2 && !g_an_replay) {
        for (int i = 0; i < g_an_pn; i++) if (g_an_pblk[i] == blk) { g_an_skip = 1; g_an_stats[1]++; return; }
    }
    if (!g_an_replay && blk && blk == coop_clone_anim_block()) {   // the clone's own graph asks for a clip (kept even when dropped below)
        g_clone_graph_hash = g_an_hash; g_clone_graph_ms = (uint32_t)GetTickCount64();
    }
    if (g_an_clone_lock && !g_an_replay && blk == g_an_clone_lock) g_an_skip = 1;   // the clone holds a forced pose (downed)
    if (g_out_pose_blk[1] && !g_an_replay && blk == g_out_pose_blk[1]) g_an_skip = 1;   // the self model holds the OUT pose
    if (g_an_donor_lock && !g_an_replay && blk == g_an_donor_lock) g_an_skip = 1;   // the reload donor plays the reload clip
}
__declspec(naked) void coop_thunk_anim_play()      // FUN_00091e00 entry: 56 8B 74 24 08 re-executed
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 0x24]
        mov dword ptr [g_an_blk], eax
        mov eax, dword ptr [esp + 0x28]
        mov dword ptr [g_an_hash], eax
        movzx eax, byte ptr [esp + 0x2C]
        mov dword ptr [g_an_a3], eax
        movzx eax, byte ptr [esp + 0x30]
        mov dword ptr [g_an_a4], eax
        mov dword ptr [g_an_which], 0
        call coop_anim_check
        popad
        cmp dword ptr [g_an_skip], 0
        jne skipit
        push esi
        mov esi, dword ptr [esp + 8]
        jmp dword ptr [g_an_resume + 0]
    skipit:
        mov al, 1
        ret
    }
}
__declspec(naked) void coop_thunk_anim_now()       // FUN_00091e70 entry: 56 8B 74 24 08 re-executed
{
    __asm {
        pushad
        mov eax, dword ptr [esp + 0x24]
        mov dword ptr [g_an_blk], eax
        mov eax, dword ptr [esp + 0x28]
        mov dword ptr [g_an_hash], eax
        mov dword ptr [g_an_a3], 0
        mov dword ptr [g_an_a4], 0
        mov dword ptr [g_an_which], 1
        call coop_anim_check
        popad
        cmp dword ptr [g_an_skip], 0
        jne skipit2
        push esi
        mov esi, dword ptr [esp + 8]
        jmp dword ptr [g_an_resume + 4]
    skipit2:
        mov al, 1
        ret
    }
}
// ANIM EVENT GUARD (an1 joiner crash 0x180537): an animation carries events (type 2, id 0..9) that
// FUN_00179830 dispatches to the handler table [*0x2D12C8 + 0x948 + id*4] as handler(eax, edx, A),
// A = the anim instance (A+0 = body). Handler FUN_001804a0 reads the BRAIN state of the body
// (link +0x90 == 1 -> object [link + 0x1EA0 + [link+0x1EA8]*4] -> vt+0x18): a puppet's private link
// has index 2 there (out of range) - the host's animation reached a state the puppet's brain never
// did. The call site 0x179882 (FF D1 83 C4 0C = call ecx; add esp, 0xC) goes through
// coop_thunk_anim_event: puppets' events run under SEH; a fault skips that one event.
uint32_t g_an_evfault;
extern "C" void __cdecl coop_anim_event_call(uint32_t fn, uint32_t a, uint32_t b, uint32_t A)
{
    typedef void(__cdecl *ev_fn)(uint32_t, uint32_t, uint32_t);
    uint32_t body = 0;
    if (A >= 0x80000000 && A < 0x84000000) coop_safe_copy(&body, A, 4);
    if (body && (body == g_out_pose_body[0] || body == g_out_pose_body[1])) {   // the OUT pose: the death clip's events stay off
        static int ol;
        if (ol++ < 20) logf("coop: out pose: clip event %08x on %08x skipped (the death clip would drop the weapon)", fn, body);
        return;
    }
    // play 20261113_182730: the same fault on a body the host had just killed and the joiner had just
    // re-spawned (not a puppet yet) -> the bad index is not puppet-only. FUN_001804a0's slot is checked
    // for every body on both roles; on the joiner every event runs under SEH.
    if (fn == xbe_va(0x001804A0) && body >= 0x80000000 && body < 0x84000000) {
        uint32_t link = 0, m = 0, idx = 0, obj = 0;
        coop_safe_copy(&link, body + 0x324, 4);
        if (link && coop_safe_copy(&m, link + 0x90, 4) && m == 1) {
            bool ok = coop_safe_copy(&idx, link + 0x1EA8, 4) && idx < 2 && coop_safe_copy(&obj, link + 0x1EA0 + idx * 4, 4) &&
                      ((obj >= 0x80000000 && obj < 0x84000000) || (obj >= 0x00100000 && obj < 0x10000000));
            if (!ok) {
                if (g_an_evfault++ < 30) logf("coop: anim event guard: body %08x link %08x state slot %u -> %08x is not an object - event %08x skipped", body, link, idx, obj, fn);
                return;
            }
        }
    }
    if (g_cfg.coop_role != 2) { ((ev_fn)(uintptr_t)fn)(a, b, A); return; }
    __try { ((ev_fn)(uintptr_t)fn)(a, b, A); }
    __except (1) {
        if (g_an_evfault++ < 30) logf("coop: anim event guard: puppet %08x event handler %08x faulted (its brain state is not the host's) - event skipped", body, fn);
    }
}
__declspec(naked) void coop_thunk_anim_event()      // replaces call ecx; add esp, 0xC at 0x179882
{
    __asm {
        push dword ptr [esp + 0xC]
        push dword ptr [esp + 0xC]
        push dword ptr [esp + 0xC]
        push ecx
        call coop_anim_event_call
        add esp, 0x10
        ret 0xC
    }
}


// RELOAD, UPPER BODY ONLY (owner 20261118: "try the reload animation but only keeping the upper body bones rig"; the
// survey-4 choice "duck clip, upper body only"). The soldiers have no magazine-change clip; at reload time they play
// 7bfe8a91 (a duck: hunched, the rifle held upright, ~1.7 s). While the partner reloads (packet anim bit 2), OUR parked
// self model (the same soldier rig, hidden) plays that clip as a DONOR (its block locked against its own graph), and
// coop_bend_array copies the donor's upper-body bones onto the partner's clone each frame - re-attached at the clone's
// pelvis, so the clone's legs keep walking - in place of the hold pose and the aim bend, for COOP_RELOAD_MS (1700) or
// until the reload ends. OFF by default (owner 20261119 after the -52 play: "drop the reload animation too for now");
// COOP_RELOAD_UPPER=1 = on; COOP_RELOAD_HASH=<hex> picks the clip.
volatile uint32_t g_an_donor_lock;        // the donor's anim block while it plays the reload for the clone
volatile int g_reload_donor_on;           // coop_bend_array: take the clone's upper body from the donor
volatile uint32_t g_reload_donor_frames;
uint32_t coop_reload_donor_array(uint32_t rb)
{
    uint32_t cblk = g_p10_gdst ? coop_anim_blk(g_p10_gdst) : 0, dblk = g_coop_self_body ? coop_anim_blk(g_coop_self_body) : 0;
    if (!cblk || !dblk) return 0;
    uint32_t c54 = *(volatile uint32_t *)(uintptr_t)(cblk + 0x54);
    uint32_t d = *(volatile uint32_t *)(uintptr_t)(dblk + (rb == c54 ? 0x54 : 0x50));
    return (d >= 0x80000000 && d < 0x84000000) ? d : 0;
}
void coop_reload_donor_step(void)
{
    static int on = -1; static uint32_t hash; static int dur;
    if (on < 0) {
        char e[16] = {0}; on = GetEnvironmentVariableA("COOP_RELOAD_UPPER", e, sizeof e) && e[0] == '1';
        char h[16] = {0}; hash = GetEnvironmentVariableA("COOP_RELOAD_HASH", h, sizeof h) ? strtoul(h, nullptr, 16) : 0x7BFE8A91;
        char m[16] = {0}; dur = GetEnvironmentVariableA("COOP_RELOAD_MS", m, sizeof m) ? atoi(m) : 2500;   // the reload bit ends it sooner
    }
    static bool was; static uint64_t t0; static uint32_t f0;
    static int td = -1; if (td < 0) { char e[8] = {0}; td = GetEnvironmentVariableA("COOP_RELOAD_TEST_DOWNED", e, sizeof e) && e[0] == '1'; }   // test: watch from the downed cam
    uint64_t now = GetTickCount64();
    bool me_dn = g_coop_downed && !td;
    bool fresh = g_coop_peer_anim_ms && now - g_coop_peer_anim_ms < 500;
    bool rl = fresh && (g_coop_peer_anim & 2) && on;
    extern volatile uint32_t g_coop_peer_downed;
    (void)hash;
    if (rl && !was && !g_reload_donor_on && g_p10_gdst && !me_dn && !g_coop_peer_downed) {
        g_reload_donor_on = 1; t0 = now; f0 = g_reload_donor_frames;
        static int ln; if (ln++ < 60) logf("coop: reload: the partner reloads - their model's upper body takes the duck pose");
    }
    if (g_reload_donor_on && (!rl || now - t0 > (uint64_t)dur || me_dn || g_coop_peer_downed)) {
        g_reload_donor_on = 0;
        static int ln2; if (ln2++ < 60) logf("coop: reload: done after %u ms (%u bone writes)", (uint32_t)(now - t0), g_reload_donor_frames - f0);
    }
    was = rl;
}
// PARTNER MODEL CLIPS (owner 20261118: sprint / reload / backward animations on the partner's model; stage 2). The
// clone's own graph has ONE locomotion cycle (d9143dd0, idle bac47aa3) and its upper body is the HOLD POSE. From the
// -46 / -47 clip hunt (NOTES "PARTNER MODEL ANIMATIONS"): the soldiers' 4-direction set bacd7cd9 forward, bacd7cda
// BACKWARD, bacd7cdb / bacd7cdc sideways; RELOAD 7bfe8a91 (the magazine refills right after it, every weapon type);
// a fast run be3ce8a6. The partner's packet now carries anim bits (1 = sprinting, 2 = reloading: its weapon state 4).
// cls: 0 = leave the graph (forward walk / idle), 1 = backward, 2 = sideways right, 3 = sideways left, 4 = sprint,
// 5 = reload. While one of ours plays, the clone's block is locked (g_an_clone_lock: the graph's calls are dropped);
// back to 0 -> the graph's run / idle is put back and the lock released. COOP_CLONE_CLIPS=0 = off,
// COOP_STRAFE_SWAP=1 swaps the two sideways clips, COOP_SPRINT_CLIP=<hex> (0 = the graph's run) picks the sprint clip.
volatile uint32_t g_coop_peer_anim;        // the partner's anim bits (packet field anim)
volatile uint64_t g_coop_peer_anim_ms;
volatile float g_hold_lin = 1.0f;          // the hold pose's weight on the clone (1 = aim pose, 0 = the run clip's upper body; eased at sprint edges)
volatile int g_clone_sprint_run;           // 1 = the partner sprints with the run clip on the whole model (its look follows the run)
volatile int g_clone_anim_free;            // 1 = the clone's upper body follows its animation (the reload): no hold pose / bend
int coop_clone_clips_on(void)
{
    static int on = -1;
    // -49 play (owner: "all the new animations were wrong") + the local clip survey (clips_l0): 7bfe8a91 is a DUCK into
    // cover (enemies reload while ducked), bacd7cdc / be3ce8a6 throw the arms out (a stumble / dodge), be3ce8a7 a low
    // crouch - not walk directions, a sprint or a reload. OFF by default; COOP_CLONE_CLIPS=1 turns it on (experiments).
    // -51 (owner: "keep digging"; clip surveys 2 / 3): d90d3c24 = the soldiers' AIMED COMBAT WALK (short steps, upright,
    // gun raised; d9143dd0 = the graph's run, long strides, gun low) - used for backward / sideways with the legs on the
    // aim. Sprint = the graph's run (no clip); reload = none (soldiers reload by ducking, 7bfe8a91). ON again;
    // COOP_CLONE_CLIPS=0 = off.
    // -52 (owner after the -51 play: "drop the animations except the reload, upper body only"): OFF again
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_CLONE_CLIPS", e, sizeof e) && e[0] == '1'; }
    return on;
}
static float g_sc_hmin[3], g_sc_hmax[3]; static int g_sc_reset = 1;   // DIAG: the sprinting clone's hand range
static float g_sc_prev[25][3], g_sc_move, g_sc_look[2]; static int g_sc_have, g_sc_frames;   // DIAG: bone motion per frame
volatile uint32_t g_sc_bonepass;                                      // DIAG: the clone's bone passes
void coop_clone_clip(uint32_t body, int cls, bool moving)
{
    static uint32_t cur; static int cur_cls; static int swap = -1; static uint32_t sprint_clip = 1; static bool sprint_alone;
    if (swap < 0) {
        char e[16] = {0}; swap = GetEnvironmentVariableA("COOP_STRAFE_SWAP", e, sizeof e) && e[0] == '1';
        // owner 20261201 on -147: "sprint do activate but it's a pose not an animation, we need the enemy sprint animation" -
        // the run graph's upper body is a held pose. The soldiers' RUN is b657d4e0 (owner: "jackpot") - recorded with the arm
        // survey's run trigger (local level_04: the squadmates' 3 - 4.5 m/s run, hands swinging 27 - 50 cm); be3de8e3 is the vault,
        // be3ce8a6 a dodge, bacd7cd9 an idle pose. With the sprint upper body on (COOP_SPRINT_UPPER, default on) it plays on the
        // sprinting partner even with the other movement clips off. COOP_SPRINT_CLIP=<hex> picks another.
        char u[8] = {0}; bool up = !(GetEnvironmentVariableA("COOP_SPRINT_UPPER", u, sizeof u) && u[0] == '0');
        char f[16] = {0}; sprint_clip = GetEnvironmentVariableA("COOP_SPRINT_CLIP", f, sizeof f) ? strtoul(f, nullptr, 16) : (up ? 0xB657D4E0u : 0);
        sprint_alone = up;
    }
    uint32_t blk = coop_anim_blk(body);
    if (!blk) return;
    extern volatile uint32_t g_coop_peer_downed;
    if (g_coop_peer_downed || (!coop_clone_clips_on() && !(cls == 4 && sprint_alone))) cls = 0;
    if (cls == 4 && !sprint_clip) cls = 0;
    static uint32_t reload_clip = 1;
    if (reload_clip == 1) { char e[16] = {0}; reload_clip = GetEnvironmentVariableA("COOP_RELOAD_CLIP", e, sizeof e) ? strtoul(e, nullptr, 16) : 0; }
    // -51: backward / sideways = the aimed combat walk d90d3c24 (bacd7cda/db/dc were dodge / cover moves); reload none
    static const uint32_t hashes[6] = {0, 0xD90D3C24, 0xD90D3C24, 0xD90D3C24, 0, 0};
    if (cls == 5 && !reload_clip) cls = 0;
    uint32_t want = cls == 4 ? sprint_clip : cls == 5 ? reload_clip : hashes[cls];
    {   // COOP_DIR_CLIP=<hex> (test): play this hash for backward / sideways instead (d90d3c24 = the soldiers' aimed walk)
        static uint32_t dirc = 1;
        if (dirc == 1) { char e[16] = {0}; dirc = GetEnvironmentVariableA("COOP_DIR_CLIP", e, sizeof e) ? strtoul(e, nullptr, 16) : 0; }
        if (dirc && cls >= 1 && cls <= 3) want = dirc;
    }
    if (swap && (cls == 2 || cls == 3)) want = hashes[cls == 2 ? 3 : 2];
    if (!want) {
        if (cur) {   // back to the graph: put its own clip back, then let it drive again
            // owner 20261202 on -152: "after finishing sprinting, the model uses another idle animation instead of the default one
            // (the knees more bent)": the fixed pair here (d9143dd0 / idle bac47aa3, an upright idle) is not what the clone's graph
            // plays in combat (idle bac47aa1, walk d90d3c24 - the clip length 82 / 40 in the anim clock notes). Its calls are dropped
            // while our clip holds the block, so the LAST one it asked for (coop_anim_check) is played back; the fixed pair only
            // when it asked nothing since the game started.
            uint32_t g = g_clone_graph_hash ? g_clone_graph_hash : (moving ? 0xD9143DD0 : 0xBAC47AA3);
            { static int gl; if (gl++ < 60) logf("coop: partner clip: back to the graph - plays %08x (%s, asked %.1f s ago)", g, g_clone_graph_hash ? "its last request" : "fixed default",
                                                 g_clone_graph_hash ? (float)((uint32_t)GetTickCount64() - g_clone_graph_ms) / 1000.0f : 0.0f); }
            g_an_replay = 1; coop_an_now(blk, g); g_an_replay = 0;
            g_an_clone_lock = 0; cur = 0; cur_cls = 0;
        }
        return;
    }
    g_an_clone_lock = blk;
    if (want != cur) {
        g_an_replay = 1; coop_an_now(blk, want); g_an_replay = 0;
        static const char *nm[6] = {"graph", "BACKWARD", "SIDEWAYS (right)", "SIDEWAYS (left)", "SPRINT", "RELOAD"};
        static int ln; if (ln++ < 200) logf("coop: partner clip: %s %08x on the clone %08x", nm[cls], want, body);
        cur = want; cur_cls = cls;
    }
    if (cls == 4) {   // the SPRINT clip keeps running: replayed when another clip took the block or its time stopped (a one-shot ended)
        static float last_t = -1.0f; static uint64_t last_adv; static uint64_t lg;
        uint32_t ch = 0; float tt = 0.0f; uint64_t now = GetTickCount64();
        coop_safe_copy(&ch, blk + 0x10, 4); coop_safe_copy(&tt, blk + 0x14, 4);
        if (tt != last_t) { last_t = tt; last_adv = now; }
        {   // DIAG (sprint pose hunt, playtest -149): per frame, the clone's bone 24 position range and how far its 25 bones
            // moved since the previous frame (a frozen model moves 0); summed into the 250-ms line below
            uint32_t ra = 0; float bp[25][3];
            if (coop_safe_copy(&ra, blk + 0x50, 4) && ra >= 0x80000000 && ra < 0x84000000) {
                bool ok = true; for (int b = 0; b < 25 && ok; b++) ok = coop_safe_copy(bp[b], ra + b * 0x40 + 48, 12);
                if (ok) {
                    if (g_sc_reset) { for (int k = 0; k < 3; k++) g_sc_hmin[k] = g_sc_hmax[k] = bp[24][k]; g_sc_reset = 0; g_sc_move = 0.0f; g_sc_frames = 0; }
                    for (int k = 0; k < 3; k++) { if (bp[24][k] < g_sc_hmin[k]) g_sc_hmin[k] = bp[24][k]; if (bp[24][k] > g_sc_hmax[k]) g_sc_hmax[k] = bp[24][k]; }
                    if (g_sc_have) { float m = 0.0f; for (int b = 0; b < 25; b++) { float dx = bp[b][0] - g_sc_prev[b][0], dy = bp[b][1] - g_sc_prev[b][1], dz = bp[b][2] - g_sc_prev[b][2]; m += sqrtf(dx * dx + dy * dy + dz * dz); } g_sc_move += m / 25.0f; g_sc_frames++; }
                    memcpy(g_sc_prev, bp, sizeof bp); g_sc_have = 1;
                }
            }
        }
        bool replay = ch != want || (last_adv && now - last_adv > 300);
        static int sn; if (now - lg >= 250 && sn < 1200) { lg = now; sn++;
            // DIAG (owner 20261202: "it works at a distance but as soon as one player gets close to the other, the animation
            // stops and the model is in a pose" - in mission 1, still sprinting): our player's distance, the speed the clip's
            // tree reads (anim param 4) and its band (slot 2) / band-2 weight (slot 52), the clone's bone passes and how far
            // its bones moved per frame (cm; ~0 = frozen), bone 24's range, the clip time
            float pp[3] = {0, 0, 0}, cp[3] = {0, 0, 0}, d = -1.0f;
            if (g_coop_last_ctrl >= 0x80000000 && g_coop_last_ctrl < 0x84000000) { uint32_t pb = *(volatile uint32_t *)(uintptr_t)(g_coop_last_ctrl + 0x8C); if (pb >= 0x80000000 && pb < 0x84000000 && coop_safe_copy(pp, pb + 0xA0, 12) && coop_safe_copy(cp, body + 0xA0, 12)) d = sqrtf((pp[0] - cp[0]) * (pp[0] - cp[0]) + (pp[2] - cp[2]) * (pp[2] - cp[2])); }
            typedef float (__cdecl *pget_t)(int, uint32_t); pget_t pg = (pget_t)(uintptr_t)xbe_va(0x00095710);
            float sl[2] = {-9.0f, -9.0f}; uint32_t sa = 0; coop_safe_copy(&sa, blk + 0x98C, 4);
            if (sa >= 0x80000000 && sa < 0x84000000) { coop_safe_copy(&sl[0], sa + 2 * 4, 4); coop_safe_copy(&sl[1], sa + 52 * 4, 4); }
            float mv = g_sc_frames ? 100.0f * g_sc_move / (float)g_sc_frames : -1.0f;
            extern volatile uint32_t g_sc_bonepass; static uint32_t lbp; uint32_t nbp = g_sc_bonepass - lbp; lbp = g_sc_bonepass;
            { uint32_t lk = g_aim_link; if (lk >= 0x80000000 && lk < 0x84000000) { float ly = *(volatile float *)(uintptr_t)(lk + 0x18) - *(volatile float *)(uintptr_t)(lk + 0x10); while (ly > 180.0f) ly -= 360.0f; while (ly < -180.0f) ly += 360.0f; g_sc_look[0] = ly; g_sc_look[1] = *(volatile float *)(uintptr_t)(lk + 0x1C); } }
            logf("coop: sprint state: look %+.0f / %+.0f deg | time %.1f%s | our player %.1f m | tree speed %.2f band %.0f w %.2f (body %.2f m/s) | bone passes %u, bones move %.1f cm/frame | b24 y %.2f - %.2f z %.2f - %.2f",
                 g_sc_look[0], g_sc_look[1], tt, replay ? " REPLAYED" : "", d, pg(4, blk), sl[0], sl[1], *(volatile float *)(uintptr_t)(body + 0x2D8), nbp, mv, g_sc_hmin[1], g_sc_hmax[1], g_sc_hmin[2], g_sc_hmax[2]);
            g_sc_reset = 1; }
        if (replay) { g_an_replay = 1; coop_an_now(blk, want); g_an_replay = 0; last_adv = now; last_t = -1.0f;
}
    }
}
void install_anim_sync(void)
{
    char e[8] = {0};
    g_an_on = (GetEnvironmentVariableA("COOP_ANIM_SYNC", e, sizeof e) && e[0] == '0') ? 0 : 1;
    if (!g_an_on) { logf("coop: anim sync: OFF (COOP_ANIM_SYNC=0)"); return; }
    static const uint8_t kEntry[5] = {0x56, 0x8B, 0x74, 0x24, 0x08};
    uint32_t va[2] = {0x00091E00, 0x00091E70}; void *th[2] = {(void *)coop_thunk_anim_play, (void *)coop_thunk_anim_now};
    for (int i = 0; i < 2; i++) if (memcmp((void *)(uintptr_t)xbe_va(va[i]), kEntry, 5) != 0) {
        logf("coop: anim sync: %08x bytes mismatch - not installed", va[i]); g_an_on = 0; return;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t a = xbe_va(va[i]);
        auto *code = (uint8_t *)(uintptr_t)a;
        g_an_resume[i] = a + 5;
        code[0] = 0xE9;
        int32_t rel = (int32_t)((uintptr_t)th[i] - (a + 5));
        memcpy(code + 1, &rel, 4);
    }
    {
        uint32_t a = xbe_va(0x00179882);
        auto *code = (uint8_t *)(uintptr_t)a;
        static const uint8_t kCall[5] = {0xFF, 0xD1, 0x83, 0xC4, 0x0C};
        if (memcmp(code, kCall, 5) == 0) {
            code[0] = 0xE8;
            int32_t rel = (int32_t)((uintptr_t)coop_thunk_anim_event - (a + 5));
            memcpy(code + 1, &rel, 4);
        } else logf("coop: anim event guard: 00179882 bytes mismatch - not installed");
    }
    logf("coop: anim sync installed (FUN_00091e00 / FUN_00091e70: host records, joiner puppets replay; event guard at 0x179882)");
}
bool coop_anim_puppet_live(uint32_t b)
{
    float hp = 0; uint32_t life = 1;
    coop_safe_copy(&hp, b + 0x2F0, 4); coop_safe_copy(&life, b + 0x384, 4);
    return hp > 0.0f && life == 0;
}
// joiner: replay one host animation call on our puppet
void coop_anim_replay(uint32_t hostbody, uint32_t hash, int which, int a3, int a4)
{
    uint32_t b = coop_host_to_puppet(hostbody);   // (see coop_host_to_puppet: a reused host address is not our old puppet)
    if (!b || !coop_anim_puppet_live(b)) { g_an_stats[4]++; return; }
    // play 20261115 #14 (joiner crash 0x988d6 in the replay, a null-node read ~0.6 s after the puppet's
    // own spawn): the host's anim call reached a FRESH puppet whose block's clip tree is not built yet.
    // A body younger than 1.5 s skips the replay (the 2 Hz snapshot corrects it later, the same wait the
    // kill orders use), and the replay itself runs under SEH: a fault skips THIS call.
    uint64_t born = 0;
    for (int q = 0; q < g_enid_n; q++) if (g_enid[q].live && g_enid[q].body == b) born = g_enid[q].ms;
    if (born && GetTickCount64() - born < 1500) { g_an_stats[4]++; return; }
    uint32_t blk = coop_anim_blk(b);
    if (!blk) { g_an_stats[4]++; return; }
    g_an_replay = 1;
    __try {
        if (which == 0) coop_an_play(blk, hash, a3, a4);
        else coop_an_now(blk, hash);
    } __except (1) {
        static int af; if (af++ < 30) logf("coop: anim sync: the replay on puppet %08x (hash %08x) FAULTED - skipped (the session lives)", b, hash);
    }
    g_an_replay = 0;
    g_an_stats[2]++;
}
// COOP_ANIM_TRY="h1,h2,..." (test, either role): from COOP_ANIM_TRY_AT s (default 80), every COOP_ANIM_TRY_MS ms (default 3000)
// play the next hash on the PARTNER's clone (our g_p10_gdst) with its own calls held - to pick a pose by screenshot. The
// clip and its time are logged every 250 ms (does a clip hold its last frame or loop?).
void coop_anim_try(void)
{
    static int n = -1, at = 80, ms = 3000; static uint32_t h[24]; static int cur = -1;
    if (n < 0) {
        n = 0; char e[512] = {0};
        if (GetEnvironmentVariableA("COOP_ANIM_TRY", e, sizeof e)) for (char *t = strtok(e, ","); t && n < 24; t = strtok(nullptr, ",")) h[n++] = strtoul(t, nullptr, 16);
        char v[16] = {0};
        if (GetEnvironmentVariableA("COOP_ANIM_TRY_AT", v, sizeof v)) at = atoi(v);
        if (GetEnvironmentVariableA("COOP_ANIM_TRY_MS", v, sizeof v) && atoi(v) > 0) ms = atoi(v);
    }
    if (!n || !g_cfg.coop_role || !g_coop_t0 || !g_p10_gdst) return;
    int64_t t = (int64_t)(GetTickCount64() - g_coop_t0) - (int64_t)at * 1000;
    if (t < 0) return;
    int k = (int)(t / ms);
    if (k >= n) { if (g_an_clone_lock) { g_an_clone_lock = 0; logf("coop: anim try: done - the clone's own calls again"); } return; }
    uint32_t blk = coop_anim_blk(g_p10_gdst);
    if (!blk) return;
    {   static uint64_t lt;
        uint64_t now = GetTickCount64();
        if (k == cur && now - lt >= 250) {
            lt = now;
            uint32_t ch = 0; float ct = 0; coop_safe_copy(&ch, blk + 0x10, 4); coop_safe_copy(&ct, blk + 0x14, 4);
            logf("coop: anim try #%d: +%.2f s clip %08x t %.3f", k, (t - (int64_t)k * ms) / 1000.0f, ch, ct);
        }
    }
    if (k == cur) return;
    cur = k;
    g_an_clone_lock = blk;
    g_an_replay = 1; coop_an_now(blk, h[k]); g_an_replay = 0;
    logf("coop: anim try #%d: the clone plays %08x (frame %u)", k, h[k], (uint32_t)((GetTickCount64() - g_coop_t0) * 60 / 1000));
}
// every frame (both roles): the block tables; host: send the events + the 2 Hz snapshot
void coop_anim_step(uint32_t obj)
{
    coop_anim_try();
    if (g_an_on != 1 || !g_cfg.coop_role || obj < 0x80000000 || obj >= 0x84000000) return;
    if (g_cfg.coop_role == 1) {
        uint32_t sl[16]; uint32_t ns = enemy_slots(sl);
        g_an_hn = 0;
        for (uint32_t i = 0; i < ns; i++) {
            if (!is_synced_npc(sl[i], obj)) continue;   // enemies and the squad (ally sync)
            uint32_t blk = coop_anim_blk(sl[i]);
            if (blk) { g_an_hblk[g_an_hn] = blk; g_an_hbody[g_an_hn] = sl[i]; g_an_hn++; }
        }
        // events: this frame's + last frame's again (a lost packet still delivers each event once)
        if (g_an_out_n || g_an_prev_n) {
            struct { uint32_t magic, seq, n; AnimEv e[128]; } pk;
            pk.magic = 0x4E414C43; pk.seq = g_an_seq; pk.n = 0;
            for (int i = 0; i < g_an_prev_n; i++) pk.e[pk.n++] = g_an_prev[i];
            for (int i = 0; i < g_an_out_n; i++) pk.e[pk.n++] = g_an_out[i];
            sendto(g_coop_sock, (const char *)&pk, 12 + pk.n * (int)sizeof(AnimEv), 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
            memcpy(g_an_prev, g_an_out, g_an_out_n * sizeof(AnimEv)); g_an_prev_n = g_an_out_n; g_an_out_n = 0;
        }
        static uint32_t sf;
        if ((sf++ % 30) == 7 && g_an_hn) {                          // CLAS snapshot: {body, hash, time}
            struct { uint32_t magic, n; struct { uint32_t body, hash; float t; } e[16]; } sp;
            sp.magic = 0x53414C43; sp.n = 0;
            for (int i = 0; i < g_an_hn; i++) {
                uint32_t h = 0; float t = 0;
                coop_safe_copy(&h, g_an_hblk[i] + 0x10, 4); coop_safe_copy(&t, g_an_hblk[i] + 0x14, 4);
                sp.e[sp.n].body = g_an_hbody[i]; sp.e[sp.n].hash = h; sp.e[sp.n].t = t; sp.n++;
            }
            sendto(g_coop_sock, (const char *)&sp, 8 + sp.n * 12, 0, (const sockaddr *)&g_coop_target, sizeof g_coop_target);
        }
    } else {
        g_an_pn = 0;
        for (int i = 0; i < g_pl_n && g_an_pn < 48; i++) {
            uint32_t b = g_pl[i].body;
            if (!b || !g_pl[i].link || b == g_p10_gdst || !coop_anim_puppet_live(b)) continue;
            {   // owner (two-PC play 20261201 on -141): "enemies sometimes don't sync their walking and running animation
                // causing sliding". A puppet's own clip calls are dropped (the host's are replayed), but the host's replay
                // and snapshot wait until the body is 1.5 s old (a fresh clip tree - play 20261115 #14): a fresh enemy that
                // ran straight from its spawn had NO animation for 1.5 s and slid along the host's path. A puppet younger
                // than 1.5 s keeps its own clips (the game's own calls on its own fresh body) until the host's take over.
                uint64_t born = 0;
                for (int z = 0; z < g_enid_n; z++) if (g_enid[z].live && g_enid[z].body == b) born = g_enid[z].ms;
                if (born && GetTickCount64() - born < 1500) continue;
            }
            uint32_t blk = coop_anim_blk(b);
            if (blk) { g_an_pblk[g_an_pn] = blk; g_an_pbody[g_an_pn] = b; g_an_pn++; }
        }
    }
    static uint64_t lastlog;
    uint64_t now = GetTickCount64();
    if (now - lastlog >= 10000) {
        lastlog = now;
        if (g_cfg.coop_role == 1) logf("coop: anim sync HOST: %u enemy anim calls sent (%d enemies)", g_an_stats[0], g_an_hn);
        else logf("coop: anim sync JOINER: %u puppet-local calls dropped, %u host calls replayed (%u with no puppet here), %u snapshot fixes / %u snapshots (%d puppets)",
                  g_an_stats[1], g_an_stats[2], g_an_stats[4], g_an_stats[3], g_an_stats[5], g_an_pn);
    }
}
void coop_pj_step(void);
void coop_pj_recv(const uint8_t *raw, int len);
void coop_prop_step(void);
void coop_prop_recv(const uint8_t *raw, int len);
// OBJECTIVE SYNC (owner: "sync objectives"). Objectives change ONLY through objective logic nodes (class vt
// 0028EB2C, Veblensk list 8 x17): their action vt+8 FUN_001c2290 (thiscall ECX = node, 1 stack arg, RET 4)
// reads the mode byte [[node+0x20]+0xC]: 0 = ACTIVATE (FUN_001ba770, EDI = world+0x930, objective id pair,
// 1 = show), 1 = PROGRESS (FUN_001ba710, EBX = world+0x930 -> FUN_001ba430 count / state 3 = done ->
// the FE_PRIMARYOBJ_* HUD messages via FUN_0012c1d0 / FUN_0012c250). Logic nodes have the same address on
// both copies. HOST: every node action runs and goes out as "CLOB" (3x, seq); JOINER: its own node actions
// are dropped, the host's are replayed on the same node. Env COOP_OBJ_SYNC=0 = off.
int g_ob_on = -1;
volatile uint32_t g_ob_resume, g_ob_ecx, g_ob_arg, g_ob_skip, g_ob_replay;
uint32_t g_ob_out[16]; int g_ob_out_n; uint32_t g_ob_seq, g_ob_last_in;

ObAct g_ob_hist[16]; uint32_t g_ob_hist_w;   // host: last actions (resent)
uint32_t g_ob_stats[3];   // host actions, joiner local dropped, joiner replayed

// SELF MODEL drive (see g_coop_self_body): every frame. Its own private link (never the class object a
// natural pawn shares: crouch / look writes would steer that enemy too), immortal, our team, no fall
// physics. Downed -> placed at the spot we went down, facing our view then, crouched with the head down
// (the same anim inputs as the partner clone's downed pose); otherwise parked 100 m below the level.
void coop_self_model_step(uint32_t ctrl)
{
    {   // COOP_SELF_RESPAWN_AT=<sec> (test): a downed player respawns at the survivor's feet once, at that time
        static int ra = -2, done;
        if (ra == -2) { char e[16] = {0}; ra = GetEnvironmentVariableA("COOP_SELF_RESPAWN_AT", e, sizeof e) ? atoi(e) : -1; }
        if (ra > 0 && !done && g_coop_downed && g_coop_t0 && GetTickCount64() - g_coop_t0 >= (uint64_t)ra * 1000) {
            done = 1;
            float feet[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
            logf("coop: self model test: forced respawn at %d s", ra);
            coop_respawn_at(feet, g_coop_host_yaw);
        }
    }
    uint32_t b = g_coop_self_body;
    if (!b) return;
    uint32_t vt = 0;
    if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8) {
        logf("coop: self model: body %08x is no pawn any more (vt %08x) - dropped", b, vt);
        g_coop_self_body = 0; return;
    }
    if (!g_self_link) {
        uint32_t src = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (src < 0x80000000 || src >= 0x84000000) return;
        g_self_link_src = src;
        g_self_link = coop_make_private_link(b, src);
        coop_free_class_slot(b, src, g_self_link, "the self model");
        logf("coop: self model: %08x private link %08x (class %08x)", b, g_self_link, src);
        if (!g_self_link) { g_coop_self_body = 0; return; }
    }
    uint32_t o = g_self_link;
    if (*(volatile uint32_t *)(uintptr_t)(b + 0x324) != o) *(volatile uint32_t *)(uintptr_t)(b + 0x324) = o;
    link_sync_voice(o, g_self_link_src);
    *(volatile float *)(uintptr_t)(b + 0x2F0) = 3.4028235e38f;
    *(volatile uint8_t *)(uintptr_t)(b + 0x3A7) = 1;   // no fall physics (sm12: the crouch shows with it on)
    uint32_t po = *(volatile uint32_t *)(uintptr_t)(ctrl + 0x8C);
    if (po >= 0x80000000 && po < 0x84000000)
        *(volatile uint32_t *)(uintptr_t)(b + 0x39C) = *(volatile uint32_t *)(uintptr_t)(po + 0x39C);   // our team
    *(volatile float *)(uintptr_t)(o + 0x20) = 0.0f;   // no walk: desired / current speed 0
    *(volatile float *)(uintptr_t)(o + 0x84) = 0.0f;
    // keep the partner clone's diagnostics globals as they were (coop_place_body writes them)
    float keep[3] = {g_coop_clone_pos[0], g_coop_clone_pos[1], g_coop_clone_pos[2]}; uint32_t kd = g_last_donor;
    bool down = g_coop_downed && g_downed_pos_ok;
    // sm5: coop_place_body copies a DONOR pawn's animated root (+0x110 block) every frame - that root is a
    // standing pelvis (1.2 m above the feet), so our crouch never showed. The self model stands still: the
    // donor root is taken ONCE (the frame it moves), after that the game's own animation owns the root.
    static int placed = -1;   // -1 nowhere, 0 parked, 1 at the downed spot
    static uint32_t placed_body; if (placed_body != b) { placed_body = b; placed = -1; }
    bool out = down && g_coop_bled && coop_out_pose(b, 1);   // OUT: the stealth-kill death, held (coop_out_pose)
    if (!out) coop_out_pose_end(1);
    if (down) {
        float yr = g_downed_yaw * 0.0174532925f;
        float F[3] = {sinf(yr), 0.0f, cosf(yr)};
        if (placed != 1) coop_place_body(b, g_downed_pos[0], g_downed_pos[1], g_downed_pos[2], F);
        placed = 1;
        float fy = g_downed_yaw + (out && g_out_face_state[1] >= 2 ? g_out_face_d[1] : 0.0f);   // OUT: the clip's facing matched
        *(volatile float *)(uintptr_t)(o + 0x10) = fy;   // body facing
        *(volatile float *)(uintptr_t)(o + 0x18) = fy;   // look yaw
        *(volatile float *)(uintptr_t)(o + 0x14) = fy;   // aim yaw (anim "aim_bearing" = +0x10 - +0x14 = 0)
        *(volatile float *)(uintptr_t)(o + 0x1C) = out ? 0.0f : coop_downed_pitch();   // head down (anim "aim_pitch")
        *(volatile uint8_t *)(uintptr_t)(o + 0x40) = out ? 0 : 1;            // crouching (the AI's copy)
        *(volatile uint8_t *)(uintptr_t)(b + 0x3A1) = out ? 0 : 1;           // crouching (what the anim reads)
    } else {
        if (placed != 0) coop_place_body(b, g_self_park[0], g_self_park[1], g_self_park[2], nullptr);
        placed = 0;
        *(volatile uint8_t *)(uintptr_t)(o + 0x40) = 0;
        *(volatile uint8_t *)(uintptr_t)(b + 0x3A1) = 0;
        *(volatile float *)(uintptr_t)(o + 0x1C) = 0.0f;
    }
    if (down && !out) {   // the crouch clip. cr1 (host enemy anim calls with the crouch byte): 138bc553 / 7bfe8a91 are
        // played only on CROUCHED enemies; sm8: 138bc553 hands over to 7bfe8a91 by itself (the move into the
        // crouch, then the crouch loop). Nobody else asks this AI-less body for clips: play the loop when the
        // current clip is neither. (The pawn tick itself copies link +0x40 -> body +0x3A1 and blends the
        // stance, sm11: pelvis 0.83 -> 0.47 m, head 1.31 -> 0.96 m.) Env COOP_SELF_ANIM=<hex>.
        static uint32_t want = 0;
        if (!want) { char e[16] = {0}; want = GetEnvironmentVariableA("COOP_SELF_ANIM", e, sizeof e) ? strtoul(e, nullptr, 16) : 0x7BFE8A91u; }
        uint32_t blk = coop_anim_blk(b), curh = 0;
        if (blk && coop_safe_copy(&curh, blk + 0x10, 4) && curh != want && curh != 0x138BC553u) {
            g_an_replay = 1; coop_an_now(blk, want); g_an_replay = 0;
            static int al;
            if (al++ < 20) logf("coop: self model: clip %08x -> %08x (crouch)", curh, want);
        }
    }
    {   // hold the feet every frame (no fall physics, but keep it exact) - feet only, the root stays the game's
        float P[3];
        memcpy(P, down ? g_downed_pos : g_self_park, sizeof P);
        if (out) { P[0] += g_out_pose_off[1][0]; P[2] += g_out_pose_off[1][1]; }   // the OUT pose: the hips stay over the spot
        volatile float *f = (volatile float *)(uintptr_t)(b + 0xA0), *sn = (volatile float *)(uintptr_t)(b + 0x190);
        for (int k = 0; k < 3; k++) { float d = P[k] - f[k]; f[k] += d; sn[k] += d; }
    }
    {   // the root block is taken once and the game does not rewrite it for this body: keep it finite (a NaN
        // lane crashed the host's collision test, play 20261114_083833)
        volatile float *rt = (volatile float *)(uintptr_t)(b + 0x110);
        int bad = 0;
        for (int i = 0; i < 16; i++) if (!std::isfinite((float)rt[i])) { rt[i] = 0.0f; bad++; }
        if (bad) { static int bl; if (bl++ < 10) logf("coop: self model: %d non-finite lane(s) in the root block cleared", bad); }
    }
    g_coop_clone_pos[0] = keep[0]; g_coop_clone_pos[1] = keep[1]; g_coop_clone_pos[2] = keep[2]; g_last_donor = kd;
    {   // state readback every ~2 s while shown (did the game keep our writes?)
        static uint32_t fr;
        if (down && (fr++ % 120) == 0 && fr < 1200) {
            {   uint32_t bk = coop_anim_blk(b), a50 = 0, a54 = 0; float p50 = 0, p54 = 0, h50 = 0;
                if (bk) { coop_safe_copy(&a50, bk + 0x50, 4); coop_safe_copy(&a54, bk + 0x54, 4); }
                if (a50) { coop_safe_copy(&p50, a50 + 64 + 52, 4); coop_safe_copy(&h50, a50 + 15 * 64 + 52, 4); }
                if (a54) coop_safe_copy(&p54, a54 + 64 + 52, 4);
                logf("coop: self model: bones %08x/%08x pelvis y %.3f / %.3f head y %.3f | 3A2 %u 2E0 %.2f", a50, a54, p50, p54, h50,
                     *(volatile uint8_t *)(uintptr_t)(b + 0x3A2), *(volatile float *)(uintptr_t)(b + 0x2E0)); }
            logf("coop: self model: state %08x clip %08x t %.2f | feet %.2f %.2f %.2f root %.2f %.2f %.2f | 3A1 %u link+40 %u +1C %.0f | life %u hp %g vis %04x",
                 b, coop_anim_blk(b) ? *(volatile uint32_t *)(uintptr_t)(coop_anim_blk(b) + 0x10) : 0,
                 coop_anim_blk(b) ? *(volatile float *)(uintptr_t)(coop_anim_blk(b) + 0x14) : 0.0f, *(volatile float *)(uintptr_t)(b + 0xA0), *(volatile float *)(uintptr_t)(b + 0xA4), *(volatile float *)(uintptr_t)(b + 0xA8),
                 *(volatile float *)(uintptr_t)(b + 0x140), *(volatile float *)(uintptr_t)(b + 0x144), *(volatile float *)(uintptr_t)(b + 0x148),
                 *(volatile uint8_t *)(uintptr_t)(b + 0x3A1), *(volatile uint8_t *)(uintptr_t)(o + 0x40), *(volatile float *)(uintptr_t)(o + 0x1C),
                 *(volatile uint32_t *)(uintptr_t)(b + 0x384), *(volatile float *)(uintptr_t)(b + 0x2F0), *(volatile uint16_t *)(uintptr_t)(b + 0x13C));
        }
    }
    static int was = -1;
    if ((int)down != was) {
        was = (int)down;
        if (down) logf("coop: self model: SHOWN - %08x crouched at %.1f %.1f %.1f facing %.1f (where we went down)",
                       b, g_downed_pos[0], g_downed_pos[1], g_downed_pos[2], g_downed_yaw);
        else logf("coop: self model: parked - %08x at %.1f %.1f %.1f", b, g_self_park[0], g_self_park[1], g_self_park[2]);
    }
}

// play 20261114_100655 ("the joiner sees the host clone's gun flash and fire sound while the host does not
// fire"): 34 clone pellets with NO remote ray (own aim) at 79.3-86.1 s - before the clone drive's first frame
// (86 s; it waits for fresh peer packets). Until then the clone ran on the CLASS object it shares with natural
// pawn #4 (no private link yet) = that soldier's AI aimed and fired it. Now the private link is made on the
// first frame after the clone exists, with the trigger (+0x41) held at 0 until the drive takes over.
void coop_clone_disarm_early(void)
{
    uint32_t b = g_p10_gdst;
    if (!g_p10_done || b < 0x80100000 || b >= 0x84000000) return;
    uint32_t vt = 0;
    if (!coop_safe_copy(&vt, b, 4) || vt != 0x0028C1E8) return;
    if (!g_aim_link) {
        uint32_t o = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
        if (o < 0x80000000 || o >= 0x84000000) return;
        g_aim_shared_checked = 1; g_aim_link_src = o;
        g_aim_link = coop_make_private_link(b, o);
        if (b == g_p10_gdst) coop_free_class_slot(b, o, g_aim_link, "the clone");
        logf("coop: clone %08x disarmed early: private link %08x (class %08x) before the drive - its donor AI no longer fires it", b, g_aim_link, o);
        if (!g_aim_link) return;
    }
    if (*(volatile uint32_t *)(uintptr_t)(b + 0x324) != g_aim_link) *(volatile uint32_t *)(uintptr_t)(b + 0x324) = g_aim_link;
    *(volatile uint8_t *)(uintptr_t)(g_aim_link + 0x41) = 0;   // the drive's fire block owns it once running (it writes 0 too)
}
// ---- Stage 1 bridge body + the marker's receive tick. ----
void coop_pause_gate();
__declspec(naked) void coop_thunk()
{
    __asm {
        pushfd
        pushad
        push ecx
        call coop_on_player_update
        add esp, 4
        popad
        popfd
        cmp dword ptr [g_skip_player], 0
        je run_player
        ret
    run_player:
        push ebp
        mov ebp, esp
        and esp, 0FFFFFFF0h
        jmp dword ptr [g_coop_resume]
    }
}

// Pilot 12b: entry hook on FUN_001df440 - patch site 001df446 (EAX already holds
// the mgr param, [esp+4] = the def), displaced 6 bytes (sub esp,8 / push edi /
// mov edi,eax / pad). Resume 001df44c.
__declspec(naked) void coop_thunk_pawncap()
{
    __asm {
        mov dword ptr [g_pawncap_mgr], eax    // EAX = mgr param (still original here)
        mov dword ptr [g_pawncap_ebp], ebp    // EBP = the requester's (FUN_001af880) frame
        mov eax, [esp+0xC]                    // arg1: the class/def object
        mov dword ptr [g_pawncap_owner], eax
        lea eax, [esp+0xC]
        mov dword ptr [g_pawncap_owner_slot], eax   // where it lives: coop_log_pawn_def may swap it
        mov eax, [esp+0x10]                   // arg2: the spawn request (pos + hashes)
        mov dword ptr [g_pawncap_def], eax
        mov eax, [esp+0x14]                   // arg3: the class context (ESI in body)
        mov dword ptr [g_pawncap_ctx], eax
        pushfd
        pushad
        call coop_log_pawn_def
        popad
        popfd
        mov eax, dword ptr [g_pawncap_mgr]    // restore EAX = mgr for the displaced code
        push edi                              // displaced: push edi; mov edi,eax; xor eax,eax
        mov edi, eax
        xor eax, eax
        jmp dword ptr [g_pawncap_resume]
    }
}

// Pilot 13b: CALL FUN_001df440 (the pawn factory): EAX = mgr; TWO stack args
// (both exits are `pop edi; add esp,8; ret 8` - verified in the XBE bytes):
//   arg1 = the class/def object (captured)
//   arg2 = the spawn request (pos quad at +0x10..0x1c + model hashes)
// There is NO arg3: "ctx" ([esp+0x14] in the capture) is caller stack data, and
// ESI is saved/overwritten by the prologue (not an input). Pushing a third dword
// left the stack 4 B short after RET 8 -> popad shifted -> retn popped saved EAX
// (= a1 = 0x80149280) -> run 39 ILLEGAL_INSTRUCTION at 80149280.
__declspec(naked) void coop_thunk_factory()
{
    __asm {
        pushad
        mov eax, dword ptr [g_fact_def]
        push eax
        mov eax, dword ptr [g_fact_a1]
        push eax
        mov eax, dword ptr [g_fact_mgr]
        call dword ptr [g_fact_fn]
        mov dword ptr [g_fact_out], eax
        popad
        retn
    }
}

// SKELETON ARM AIM, round 4: entry hook on FUN_0016f420 (the skin-palette upload,
// EAX = skin record; prologue 55 8B EC 83 E4 F0 = push ebp / mov ebp,esp / and
// esp,-16, resume at +6). rec+0x08 = bone 4x4 array, rec+0x0C = int bone indices,
// (char)rec+0x18 = bones used. Step 1 = identify the clone's record (log each
// distinct record once with its bones' translations).
volatile uint32_t g_skin_rec;
volatile void *g_skin_resume;
volatile uint32_t g_coop_skin_mark;   // read by d3d/draw.cpp (--helmet-scan); declared in coop.h
volatile float g_aim_pitch_deg;   // last look pitch written to the clone (coop_aim_body)
volatile float g_aim_yaw_deg;     // last look yaw (deg) written to the clone (coop_aim_body)

// skin83 rig map (MODEL space, feet at origin, Y up, faces +Z; 25-bone soldier rig,
// index table 81e3a380): spine 0 root, 1 pelvis .97, 5, 8 (1.18 = PIVOT), 11 chest
// 1.30, 14 neck 1.46, 15/18 head; R arm 17 > 20 > 22 > 24 (hand fwd); L arm 16 > 19 >
// 21 > 23; legs 4-7-10-13 / 3-6-9-12. Bones are ABSOLUTE model-space 4x4s -> each
// upper-body bone rotates rigidly about the pivot; no hierarchy pass needed.
static const int kUpperBones[] = {11, 14, 15, 18, 16, 17, 19, 20, 21, 22, 23, 24};
void coop_bend_upper(uint32_t bones, float pitch_deg)
{
    static uint32_t s_bones;
    static float saved[25][16], bent[25][16];
    float cur[25][16];
    memcpy(cur, (const void *)(uintptr_t)bones, sizeof cur);           // bones 0..24
    if (s_bones != bones || memcmp(cur, bent, sizeof cur) != 0)
        memcpy(saved, cur, sizeof saved);                               // fresh anim pose
    s_bones = bones;
    memcpy(bent, saved, sizeof bent);
    const float *pv = &saved[8][12];                                    // pivot = bone 8 joint
    float a = pitch_deg * 0.0174532925f, c = cosf(a), s = sinf(a);
    const float K[3] = {1.0f, 0.0f, 0.0f};                              // model X = pitch axis
    for (int bi : kUpperBones) {
        float *m = bent[bi];
        for (int r = 0; r < 3; r++) rot_about(m + 4 * r, K, c, s);     // axis rows
        float t[3] = {m[12] - pv[0], m[13] - pv[1], m[14] - pv[2]};
        rot_about(t, K, c, s);
        m[12] = pv[0] + t[0]; m[13] = pv[1] + t[1]; m[14] = pv[2] + t[2];
    }
    memcpy((void *)(uintptr_t)bones, bent, sizeof bent);
}

// Per-array bend with a saved/bent cache: a buffer that still holds our last bent
// output is re-bent from the saved anim pose (never compounds); a fresh anim pose is
// saved first. Every USED bone whose model-space joint is above 1.0 m (spine/chest/
// neck/head/arms/hands; not pelvis/legs) rotates rigidly about model X through (0,1,0).
volatile float g_gun_k1;          // barrel = bone-24 r0 + k1 r1 + k2 r2 (per weapon)
volatile float g_gun_k2;
volatile float g_arm_yaw_model;   // diagnostics: the anim pose's arm direction (model yaw)
volatile float g_gun_pitch_anim;  // diagnostics: the anim pose's gun pitch (deg, +down; 1000 = not measured)
volatile float g_need_twist;            // last spine twist the aim needed (deg, unclamped)
volatile float g_blade_ema;             // slow average of the aim pose's gun yaw relative to the root (deg)
volatile int g_blade_ok;
volatile int g_clone_idle;              // coop_loco_body: the clone stands (the walk cycle swings the gun -> no blade samples)
volatile int g_hold_ok;                 // the clone's upper body is the captured hold pose
volatile float g_hold_blade;            // its gun yaw in model space (constant)
volatile uint64_t g_need_twist_ms;      // when it was measured
extern volatile int g_reload_donor_on; extern volatile uint32_t g_reload_donor_frames;
uint32_t coop_reload_donor_array(uint32_t rb);
// SHOTGUN FIRE MOTION (owner 20261129: "the shotgunner upper body firing animation for the upper body rig of the self
// models each time a player fire any type of shotgun"; "it uses its firing animation to handle the pump as well, it's a
// whole animation"). Recorded with the arm survey on mission 4 (a shotgunner's first shot, local\survey\arm_m4_host.bin):
// at the shot the gun is level; it kicks up, stays up, the pump comes at 0.63 - 0.72 s; the next shot starts from the
// level gun again. clone_sgfire.inc holds bones 14-24 (neck, head, arms, hands) as JOINT ROTATIONS against their
// parent (the 25-bone soldier rig, found from the recording: chest 11 > neck 14; 14 > 15 > 18 head; 14 > 16 > 19 > 21 >
// 23 and 14 > 17 > 20 > 22 > 24 arms), 0 - 0.80 s at 30 a second. Every round of the partner's gun with more than one
// pellet (any shotgun: the round's stats [ctx+0xC] -> [0]) restarts it on the clone; it is laid on AFTER the hold pose
// and the aim bend: each joint of the clone turns by the clip's turn and the bones are rebuilt parent-first from the
// clone's own chest, so every joint stays on its parent (owner screenshot 20261129: the first version moved each bone
// on its own against the chest and the forearm skin tore open at the hands). From 0.80 s it blends back to the aim
// (1.05 s); a shot during it cross-fades into the new one (80 ms).
// COOP_SG_ANIM=0 = off; COOP_SG_ANIM_SCALE=<x> scales it (default 1); COOP_SG_ANIM_ANY=1 (tests) = every round counts.
static const float kSgFire[25][11][4] = {
#include "clone_sgfire.inc"
};
static const int kSgParent[11] = {11, 14, 14, 14, 15, 16, 17, 19, 20, 21, 22};   // parents of bones 14..24
volatile uint64_t g_sg_fire_ms, g_sg_fire_prev_ms;
volatile uint32_t g_sg_fire_n, g_sg_fire_frames;
int coop_sg_env(int which)   // 0 = on, 1 = any round counts
{
    static int on = -1, any = -1;
    if (on < 0) {
        char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_SG_ANIM", e, sizeof e) && e[0] == '0');
        char a[8] = {0}; any = GetEnvironmentVariableA("COOP_SG_ANIM_ANY", a, sizeof a) && a[0] == '1';
    }
    return which ? any : on;
}
void coop_sg_fire_shot(uint64_t now, uint32_t pel)
{
    if (!coop_sg_env(0)) return;
    if (g_sg_fire_ms && now - g_sg_fire_ms < 150) return;   // the other pellets of the same round
    g_sg_fire_prev_ms = (g_sg_fire_ms && now - g_sg_fire_ms < 1050) ? g_sg_fire_ms : 0;
    g_sg_fire_ms = now; g_sg_fire_n++;
    if (g_sg_fire_n <= 20 || (g_sg_fire_n % 200) == 0)
        logf("coop: shotgun anim: the partner fired a %u-pellet round (#%u) - their model plays the shotgunner's fire motion%s",
             pel, g_sg_fire_n, g_sg_fire_prev_ms ? " (cut into the last one)" : "");
}
void sg_q_slerp(const float *a, const float *b0, float t, float *o)
{
    float b[4] = {b0[0], b0[1], b0[2], b0[3]};
    float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (d < 0.0f) { d = -d; for (int i = 0; i < 4; i++) b[i] = -b[i]; }
    float wa, wb;
    if (d > 0.9995f) { wa = 1.0f - t; wb = t; }
    else { float th = acosf(d), sn = sinf(th); wa = sinf((1.0f - t) * th) / sn; wb = sinf(t * th) / sn; }
    float n = 0.0f;
    for (int i = 0; i < 4; i++) { o[i] = wa * a[i] + wb * b[i]; n += o[i] * o[i]; }
    n = n > 1e-12f ? 1.0f / sqrtf(n) : 1.0f;
    for (int i = 0; i < 4; i++) o[i] *= n;
}
// the clip's joint turns at tt seconds (identity outside 0 - 1.05 s), already scaled and faded
void sg_sample(float tt, float scale, float q[11][4])
{
    static const float I[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float T1 = 0.80f, T2 = 1.05f;
    float w = 0.0f, f = 0.0f; int k0 = 0, k1 = 0;
    if (tt >= 0.0f && tt < T2) {
        float x = tt < T1 ? tt * 30.0f : T1 * 30.0f;
        k0 = (int)x; if (k0 > 24) k0 = 24;
        k1 = k0 < 24 ? k0 + 1 : 24; f = x - (float)k0;
        w = 1.0f;
        if (tt > T1) { float u = (tt - T1) / (T2 - T1); w = 1.0f - u * u * (3.0f - 2.0f * u); }
        w *= scale;
    }
    for (int b = 0; b < 11; b++) {
        if (w <= 0.0f) { for (int i = 0; i < 4; i++) q[b][i] = I[i]; continue; }
        float qs[4];
        sg_q_slerp(kSgFire[k0][b], kSgFire[k1][b], f, qs);
        sg_q_slerp(I, qs, w, q[b]);
    }
}
void sg_mul(const float *a, const float *b, float *o)   // o = a * b, AFFINE (row vectors: rows 0-2 axes, row 3 position)
{   // sg_aff: the game's bone matrices keep other data in column 3 ([15] is 0.9 on some bones) - never multiplied in
    float r[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) {
        float v = i == 3 ? b[12 + j] : 0.0f;
        for (int k = 0; k < 3; k++) v += a[i * 4 + k] * b[k * 4 + j];
        r[i * 4 + j] = v;
    }
    r[3] = r[7] = r[11] = 0.0f; r[15] = 1.0f;
    memcpy(o, r, sizeof r);
}
void sg_inv(const float *m, float *o)   // rigid inverse (orthonormal rows)
{
    float r[16] = {m[0], m[4], m[8], 0.0f, m[1], m[5], m[9], 0.0f, m[2], m[6], m[10], 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    for (int j = 0; j < 3; j++) r[12 + j] = -(m[12] * r[j] + m[13] * r[4 + j] + m[14] * r[8 + j]);
    memcpy(o, r, sizeof r);
}
// LEFT HAND UNDER THE RIGHT (owner 20261215: "the right hand is in the right position, we just need to put the left hand
// underneath the right hand"). The handgun pose (kHoldPosePistol, the soldier's two-handed handgun aim) does not support the
// gun hand. After the hold pose and the aim bend, a two-bone reach turns the left upper arm (19) and bends the elbow (21) so
// the left hand (23) sits under the right hand (24): COOP_LH_OFS "down forward side" metres in the right hand's frame (down =
// model up made square to the barrel, the barrel = bone 24's row 0, side + = toward the partner's LEFT; default 0.10 0 -0.10:
// face-on lpa..lpf, side 0 left the left hand and the gun it carries ~0.1 m to the viewer's right of the right hand). The
// elbow keeps its own bend plane.
// COOP_LH_UNDER=0 = off.
volatile int g_lh_handgun;
static void lh_rot_from_to(const float *u, const float *v, float *R)   // R (3x3, column convention: v = R u), unit u / v
{
    float ax[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    float s = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]), c = u[0] * v[0] + u[1] * v[1] + u[2] * v[2];
    if (s < 1e-6f) { for (int i = 0; i < 9; i++) R[i] = (i % 4 == 0) ? 1.0f : 0.0f; return; }
    float x = ax[0] / s, y = ax[1] / s, z = ax[2] / s, t = 1.0f - c;
    float M[9] = {t * x * x + c, t * x * y - s * z, t * x * z + s * y,
                  t * x * y + s * z, t * y * y + c, t * y * z - s * x,
                  t * x * z - s * y, t * y * z + s * x, t * z * z + c};
    memcpy(R, M, sizeof M);
}
static void lh_turn_bone(float *B, const float *R, const float *pivot)   // the bone's axes and position turned by R about pivot
{
    for (int r = 0; r < 3; r++) {
        float a[3] = {B[4 * r], B[4 * r + 1], B[4 * r + 2]};
        for (int k = 0; k < 3; k++) B[4 * r + k] = R[3 * k] * a[0] + R[3 * k + 1] * a[1] + R[3 * k + 2] * a[2];
    }
    float d[3] = {B[12] - pivot[0], B[13] - pivot[1], B[14] - pivot[2]};
    for (int k = 0; k < 3; k++) B[12 + k] = pivot[k] + R[3 * k] * d[0] + R[3 * k + 1] * d[1] + R[3 * k + 2] * d[2];
}
void coop_left_hand_under(float (*bent)[16])
{
    // owner on -233: "you misinterpreted the right and the left ... the change were made considering a player look at the self
    // model looking at us" - the owner's "right hand ... in the right position" is the GUN hand (bone 23: the drawn gun rides it),
    // the hand to put underneath is bone 24 (the one that floated in front of the muzzle). Until -233 bone 23 (and the gun with
    // it) was moved under 24. Now 23 and the gun stay where the handgun pose holds them; 24's arm (20 -> 22 -> 24) reaches so
    // that hand sits under 23. Directions from the bend's aim (g_bend_tw), not from a hand bone. COOP_LH_OFS "down fwd side"
    // (side + = across the aim, model up x aim).
    // owner 20261215 (as seen facing the partner): down 0.04 ("bring it up closer to the hand"), forward 0.03 (0.08 "the hand
    // should go a bit forward ... underneath the arm", then "5cm backward"), side 0.13 toward the viewer's right
    // the support arm's ELBOW (owner, a face-on screenshot with the spot circled: "can we bring the elbows to this level"): the
    // reach's bend plane is pulled from the pose's own toward straight down by COOP_LH_ELBOW (0 = the pose's plane, 1 = down;
    // default 0.5 = the circled spot, beside the vest - 1 hung the upper arm straight down)
    static int on = -1; static float dn = 0.04f, fw = 0.03f, sd = 0.13f, elw = 0.5f;
    if (on < 0) {
        char e[64] = {0};
        on = !(GetEnvironmentVariableA("COOP_LH_UNDER", e, sizeof e) && e[0] == '0');
        if (GetEnvironmentVariableA("COOP_LH_OFS", e, sizeof e)) sscanf(e, "%f %f %f", &dn, &fw, &sd);
        if (GetEnvironmentVariableA("COOP_LH_ELBOW", e, sizeof e)) elw = (float)atof(e);
    }
    if (!on || !g_lh_handgun) return;
    auto pos = [&](int b, float *o) { o[0] = bent[b][12]; o[1] = bent[b][13]; o[2] = bent[b][14]; };
    auto sub = [](const float *a, const float *b, float *o) { for (int k = 0; k < 3; k++) o[k] = a[k] - b[k]; };
    auto len = [](const float *a) { return sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); };
    float S[3], E[3], W[3], H[3], hand_rows[12];
    pos(20, S); pos(22, E); pos(24, W); pos(23, H);
    for (int k = 0; k < 12; k++) hand_rows[k] = bent[24][k];   // the support hand keeps its turn
    float se[3], ew[3]; sub(E, S, se); sub(W, E, ew);
    float a = len(se), b = len(ew);
    if (a < 0.05f || b < 0.05f) return;
    // the target: under the gun hand (23); the aim flat in model space (0 = +Z, + toward +X; 1000 = no aim yet -> +Z)
    float ay = g_bend_tw < 999.0f ? g_bend_tw * 0.0174532925f : 0.0f;
    const float fa[3] = {sinf(ay), 0.0f, cosf(ay)}, up[3] = {0.0f, 1.0f, 0.0f}, lat[3] = {fa[2], 0.0f, -fa[0]};
    float T[3];
    for (int k = 0; k < 3; k++) T[k] = H[k] - dn * up[k] + fw * fa[k] + sd * lat[k];
    float st[3]; sub(T, S, st);
    float d = len(st);
    if (d < 1e-3f) return;
    if (d > (a + b) * 0.999f) { for (int k = 0; k < 3; k++) st[k] *= (a + b) * 0.999f / d; d = (a + b) * 0.999f; for (int k = 0; k < 3; k++) T[k] = S[k] + st[k]; }
    if (d < fabsf(a - b) + 1e-3f) return;
    float dir[3] = {st[0] / d, st[1] / d, st[2] / d};
    float pd = se[0] * dir[0] + se[1] * dir[1] + se[2] * dir[2], pole[3];   // the elbow keeps its bend plane
    for (int k = 0; k < 3; k++) pole[k] = se[k] - pd * dir[k];
    float pl = len(pole);
    if (pl < 1e-4f) return;
    for (int k = 0; k < 3; k++) pole[k] /= pl;
    {   // toward down, square to the shoulder-target line
        float dd = -dir[1], pdn[3] = {-dd * dir[0], -1.0f - dd * dir[1], -dd * dir[2]}, ql = len(pdn);
        if (ql > 1e-4f && elw > 0.0f) {
            for (int k = 0; k < 3; k++) pole[k] = pole[k] * (1.0f - elw) + pdn[k] / ql * elw;
            float nl = len(pole); if (nl > 1e-4f) for (int k = 0; k < 3; k++) pole[k] /= nl;
        }
    }
    float al = (a * a - b * b + d * d) / (2.0f * d), h = sqrtf(fmaxf(a * a - al * al, 0.0f)), E2[3];
    for (int k = 0; k < 3; k++) E2[k] = S[k] + dir[k] * al + pole[k] * h;
    float u[3] = {se[0] / a, se[1] / a, se[2] / a}, v[3] = {(E2[0] - S[0]) / a, (E2[1] - S[1]) / a, (E2[2] - S[2]) / a}, R1[9];
    lh_rot_from_to(u, v, R1);
    lh_turn_bone(bent[20], R1, S); lh_turn_bone(bent[22], R1, S); lh_turn_bone(bent[24], R1, S);
    float E1[3], W1[3]; pos(22, E1); pos(24, W1);
    float u2[3], v2[3], R2[9]; sub(W1, E1, u2); sub(T, E1, v2);
    float l2 = len(u2), m2 = len(v2);
    if (l2 < 1e-4f || m2 < 1e-4f) return;
    for (int k = 0; k < 3; k++) { u2[k] /= l2; v2[k] /= m2; }
    lh_rot_from_to(u2, v2, R2);
    lh_turn_bone(bent[22], R2, E1); lh_turn_bone(bent[24], R2, E1);
    for (int k = 0; k < 12; k++) bent[24][k] = hand_rows[k];
    static uint64_t lt; static int ln;
    if (ln < 20 && GetTickCount64() - lt > 2000) {
        lt = GetTickCount64(); ln++;
        float W2[3]; pos(24, W2); float g[3]; sub(W2, T, g);
        logf("coop: support hand: 24 under the gun hand 23 (offset down %.2f fwd %.2f side %.2f) - reach %.2f of %.2f m, off the target %.3f m",
             dn, fw, sd, d, a + b, len(g));
    }
}
// RIFLE BUTT STRIKE (owner 20261215 on -231: "the shield bash is a bit ridiculous now"; "make the rifle butt one anyway";
// on the first version: "Thrust stock forward"). Procedural, on top of whatever the partner holds (the hold pose, the aim
// bend, the handgun grip):
//  - the upper body (bone 11 and above) LEANS across the aim and TWISTS about bone 11 (wind-up back, strike forward)
//  - the GUN moves as one piece about the midpoint of the hands (23, 24): it tips barrel-up and BACK so the stock points
//    forward, and is pulled back on the wind-up, then lifted and thrust forward on the strike
//  - both arms REACH their hands to the moved grip points (two-bone, like the left hand under the right) and each hand turns
//    with the gun - whichever hand the game draws the gun on, the gun follows, and the other hand stays on it
// Keyframes (s): 0 rest, 0.12 wind-up, 0.24 strike, 0.34 held, 0.62 back on aim (smoothstep between).
// COOP_BUTT="<tip x3> <fwd x3> <up x3> <twist x3> <lean x3> [<roll x3>]" (wind-up / strike / held: deg, m, m, deg, deg, deg).
// ROLL (owner on -233: "the barrel should go on the other side of the head"): the gun turned about the aim axis through the
// hands' midpoint, so the barrel passes on the chosen side of the head (+ toward model up x aim).
static const float kButtT[5] = {0.0f, 0.12f, 0.24f, 0.34f, 0.62f};
static float g_butt[6][5] = {{0.0f, 90.0f, 165.0f, 160.0f, 0.0f},     // gun tip, barrel up and back (deg): 165 = the barrel back over
                                                                       // the shoulder, the stock forward at head height (bs4)
                             {0.0f, -0.10f, 0.25f, 0.22f, 0.0f},      // gun forward (m)
                             {0.0f, 0.10f, 0.28f, 0.25f, 0.0f},       // gun up (m)
                             {0.0f, -15.0f, 10.0f, 8.0f, 0.0f},       // body twist (deg; flipped with the roll, owner on -233)
                             {0.0f, -6.0f, 12.0f, 10.0f, 0.0f},       // body lean (deg)
                             {0.0f, -35.0f, -40.0f, -35.0f, 0.0f}};   // gun roll about the aim (deg): face-on, the barrel rises on the
                                                                       // viewer's RIGHT (owner chose roll_cmp's bottom row, -35 / -40 / -35)
static float butt_key(const float *v, float t)
{
    if (t <= 0.0f || t >= kButtT[4]) return 0.0f;
    int k = 0; while (k < 3 && t > kButtT[k + 1]) k++;
    float u = (t - kButtT[k]) / (kButtT[k + 1] - kButtT[k]); u = u * u * (3.0f - 2.0f * u);
    return v[k] + (v[k + 1] - v[k]) * u;
}
static void butt_axis(const float *a, float deg, float *R)   // R (3x3, column convention) about the unit axis a
{
    float g = deg * 0.0174532925f, c = cosf(g), sn = sinf(g), t = 1.0f - c, x = a[0], y = a[1], z = a[2];
    const float M[9] = {t * x * x + c, t * x * y - sn * z, t * x * z + sn * y,
                        t * x * y + sn * z, t * y * y + c, t * y * z - sn * x,
                        t * x * z - sn * y, t * y * z + sn * x, t * z * z + c};
    memcpy(R, M, sizeof M);
}
// two-bone reach: the upper arm (up) about its joint, then the forearm (lo) about the elbow, so the hand (hd) lands on T;
// the elbow keeps its bend plane; the hand's own turn is the caller's
static void butt_reach(float (*bent)[16], int up, int lo, int hd, const float *T0)
{
    auto pos = [&](int b, float *o) { o[0] = bent[b][12]; o[1] = bent[b][13]; o[2] = bent[b][14]; };
    auto len = [](const float *v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    float S[3], E[3], W[3], T[3] = {T0[0], T0[1], T0[2]}, se[3], ew[3], st[3];
    pos(up, S); pos(lo, E); pos(hd, W);
    for (int k = 0; k < 3; k++) { se[k] = E[k] - S[k]; ew[k] = W[k] - E[k]; st[k] = T[k] - S[k]; }
    float a = len(se), b = len(ew), d = len(st);
    if (a < 0.05f || b < 0.05f || d < 1e-3f) return;
    if (d > (a + b) * 0.999f) { for (int k = 0; k < 3; k++) { st[k] *= (a + b) * 0.999f / d; T[k] = S[k] + st[k]; } d = (a + b) * 0.999f; }
    if (d < fabsf(a - b) + 1e-3f) return;
    float dir[3] = {st[0] / d, st[1] / d, st[2] / d}, pd = se[0] * dir[0] + se[1] * dir[1] + se[2] * dir[2], pole[3];
    for (int k = 0; k < 3; k++) pole[k] = se[k] - pd * dir[k];
    float pl = len(pole); if (pl < 1e-4f) return;
    for (int k = 0; k < 3; k++) pole[k] /= pl;
    float al = (a * a - b * b + d * d) / (2.0f * d), h = sqrtf(fmaxf(a * a - al * al, 0.0f)), E2[3];
    for (int k = 0; k < 3; k++) E2[k] = S[k] + dir[k] * al + pole[k] * h;
    float u[3] = {se[0] / a, se[1] / a, se[2] / a}, v[3] = {(E2[0] - S[0]) / a, (E2[1] - S[1]) / a, (E2[2] - S[2]) / a}, R1[9];
    lh_rot_from_to(u, v, R1);
    lh_turn_bone(bent[up], R1, S); lh_turn_bone(bent[lo], R1, S); lh_turn_bone(bent[hd], R1, S);
    float E1[3], W1[3], u2[3], v2[3], R2[9]; pos(lo, E1); pos(hd, W1);
    for (int k = 0; k < 3; k++) { u2[k] = W1[k] - E1[k]; v2[k] = T[k] - E1[k]; }
    float l2 = len(u2), m2 = len(v2); if (l2 < 1e-4f || m2 < 1e-4f) return;
    for (int k = 0; k < 3; k++) { u2[k] /= l2; v2[k] /= m2; }
    lh_rot_from_to(u2, v2, R2);
    lh_turn_bone(bent[lo], R2, E1); lh_turn_bone(bent[hd], R2, E1);
}
void coop_butt_apply(float (*bent)[16], float t)
{
    static int init;
    if (!init) {
        init = 1; char e[256] = {0};
        if (GetEnvironmentVariableA("COOP_BUTT", e, sizeof e)) {
            float v[18]; int n = 0; const char *q = e;
            while (*q && n < 18) { char *en; float x = strtof(q, &en); if (en == q) break; v[n++] = x; q = en; }
            if (n == 15 || n == 18) for (int r = 0; r < n / 3; r++) for (int k = 0; k < 3; k++) g_butt[r][k + 1] = v[r * 3 + k];
        }
        logf("coop: butt strike: tip %.0f %.0f %.0f deg, fwd %.2f %.2f %.2f m, up %.2f %.2f %.2f m, twist %.0f %.0f %.0f, lean %.0f %.0f %.0f, roll %.0f %.0f %.0f",
             g_butt[0][1], g_butt[0][2], g_butt[0][3], g_butt[1][1], g_butt[1][2], g_butt[1][3], g_butt[2][1], g_butt[2][2], g_butt[2][3],
             g_butt[3][1], g_butt[3][2], g_butt[3][3], g_butt[4][1], g_butt[4][2], g_butt[4][3], g_butt[5][1], g_butt[5][2], g_butt[5][3]);
    }
    float tip = butt_key(g_butt[0], t), fw = butt_key(g_butt[1], t), upm = butt_key(g_butt[2], t), tw = butt_key(g_butt[3], t), ln = butt_key(g_butt[4], t),
          rl = butt_key(g_butt[5], t);
    // the aim, flat, in model space: the bend's own target yaw (g_bend_tw, 0 = model +Z, + toward +X; 1000 = no aim yet ->
    // +Z). Owner play on -232: "the butt swinging is from the side with the barrel of the gun going to the self model left
    // side" - the gun hand's row 0 (v1) is not the barrel in the rifle poses
    float ay = g_bend_tw < 999.0f ? g_bend_tw * 0.0174532925f : 0.0f;
    float f[3] = {sinf(ay), 0.0f, cosf(ay)};
    const float up[3] = {0.0f, 1.0f, 0.0f}, lat[3] = {f[2], 0.0f, -f[0]};   // up x forward
    // 1. the body: lean + twist of the upper body about bone 11 (the arms and the gun ride along)
    static const int kUpper[12] = {11, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
    float R[9], p11[3] = {bent[11][12], bent[11][13], bent[11][14]};
    butt_axis(lat, ln, R); for (int b : kUpper) lh_turn_bone(bent[b], R, p11);
    butt_axis(up, tw, R); for (int b : kUpper) lh_turn_bone(bent[b], R, p11);
    // 2. the gun as one piece: the hands' frames turned about their midpoint (barrel up and back), moved forward / up
    float H[2][16];
    memcpy(H[0], bent[23], 64); memcpy(H[1], bent[24], 64);
    float piv[3], G[9];
    for (int k = 0; k < 3; k++) piv[k] = 0.5f * (H[0][12 + k] + H[1][12 + k]);
    butt_axis(lat, -tip, G);
    float Gr[9]; butt_axis(f, rl, Gr);
    for (int h = 0; h < 2; h++) {
        lh_turn_bone(H[h], G, piv);
        lh_turn_bone(H[h], Gr, piv);
        for (int k = 0; k < 3; k++) H[h][12 + k] += fw * f[k] + upm * up[k];
    }
    // 3. both arms reach their hand to it, then take the hand's turn
    butt_reach(bent, 19, 21, 23, &H[0][12]);
    butt_reach(bent, 20, 22, 24, &H[1][12]);
    for (int h = 0; h < 2; h++) for (int k = 0; k < 12; k++) bent[23 + h][k] = H[h][k];
}
// RECOIL (owner on -234: "add a recoil animation for every shot fired for the self model"). Every round the partner's model
// fires that is not a shotgun's (those have the shotgunner's fire motion) kicks the arms and the gun barrel-up about the
// upper chest (14) and leans the upper body (11) back a little: up in 0.04 s, back on aim by 0.22 s; each round restarts it.
// Handguns flip more than long guns. COOP_RECOIL="<handgun deg> <long gun deg> <lean deg>" (default 10 2 2; 7 4 1.5 barely
// showed in the test frames; owner on -235: "too strong for the long gun reduce it to 2"), 0 = off.
volatile uint64_t g_recoil_ms; volatile int g_recoil_hand; volatile uint32_t g_recoil_n;
static float coop_recoil_cfg(int i)
{
    static int init; static float v[3] = {10.0f, 2.0f, 2.0f};
    if (!init) {
        init = 1; char e[64] = {0};
        if (GetEnvironmentVariableA("COOP_RECOIL", e, sizeof e)) { if (sscanf(e, "%f %f %f", &v[0], &v[1], &v[2]) < 3) v[0] = v[1] = v[2] = 0.0f; }
    }
    return v[i];
}
extern "C" void coop_recoil_shot(uint64_t now, uint32_t W)   // C linkage: declared inside coop_on_pellet (extern "C")
{
    if (coop_recoil_cfg(0) == 0.0f && coop_recoil_cfg(1) == 0.0f) return;
    if (g_recoil_ms && now - g_recoil_ms < 40) return;   // the same round
    g_recoil_ms = now; g_recoil_hand = g_lh_handgun ? 1 : 0; g_recoil_n++;
    if (g_recoil_n <= 10) logf("coop: recoil: the partner fired (#%u, %s) - their model kicks", g_recoil_n, g_recoil_hand ? "handgun" : "long gun");
}
void coop_recoil_apply(float (*bent)[16])
{
    if (!g_recoil_ms) return;
    float t = (float)(GetTickCount64() - g_recoil_ms) / 1000.0f;
    if (t < 0.0f || t >= 0.22f) return;
    float k = t < 0.04f ? t / 0.04f : 1.0f - (t - 0.04f) / 0.18f; k = k * k * (3.0f - 2.0f * k);
    float pitch = (g_recoil_hand ? coop_recoil_cfg(0) : coop_recoil_cfg(1)) * k, lean = coop_recoil_cfg(2) * k;
    float ay = g_bend_tw < 999.0f ? g_bend_tw * 0.0174532925f : 0.0f;
    const float f[3] = {sinf(ay), 0.0f, cosf(ay)}, lat[3] = {f[2], 0.0f, -f[0]};
    static const int kUpper[12] = {11, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
    static const int kArms[8] = {16, 17, 19, 20, 21, 22, 23, 24};
    float R[9], p11[3] = {bent[11][12], bent[11][13], bent[11][14]};
    butt_axis(lat, -lean, R); for (int b : kUpper) lh_turn_bone(bent[b], R, p11);
    float p14[3] = {bent[14][12], bent[14][13], bent[14][14]};
    butt_axis(lat, -pitch, R); for (int b : kArms) lh_turn_bone(bent[b], R, p14);
}
void coop_sg_fire_apply(float (*bent)[16])
{
    if (!coop_sg_env(0) || !g_sg_fire_ms) return;
    static float scale = -1.0f;
    if (scale < 0.0f) {
        char e[16] = {0}; scale = GetEnvironmentVariableA("COOP_SG_ANIM_SCALE", e, sizeof e) ? (float)atof(e) : 1.0f;
        if (!(scale >= 0.0f)) scale = 0.0f;
        if (scale > 2.0f) scale = 2.0f;
    }
    uint64_t now = GetTickCount64();
    float t = (float)(now - g_sg_fire_ms) / 1000.0f;
    if (t >= 1.05f || t < 0.0f) return;
    float q[11][4];
    sg_sample(t, scale, q);
    if (g_sg_fire_prev_ms && t < 0.08f) {   // a shot during the last one: cross-fade from where that one was
        float qp[11][4];
        sg_sample((float)(now - g_sg_fire_prev_ms) / 1000.0f, scale, qp);
        for (int b = 0; b < 11; b++) { float o[4]; sg_q_slerp(qp[b], q[b], t / 0.08f, o); for (int i = 0; i < 4; i++) q[b][i] = o[i]; }
    }
    auto sg_gun_dir = [&](float *pt, float *yw) {   // the gun hand's barrel axis (row 0), model space; + pitch = up
        const float *h = bent[24]; float gh = sqrtf(h[0] * h[0] + h[2] * h[2]);
        *pt = 57.2957795f * atan2f(h[1], gh); *yw = 57.2957795f * atan2f(h[0], h[2]);
    };
    float p0, y0; sg_gun_dir(&p0, &y0);
    // the clone's own joints (each bone against its parent), then rebuilt parent-first: B' = Q * Local * B'(parent)
    float loc[11][16];
    for (int b = 0; b < 11; b++) { float pi[16]; sg_inv(bent[kSgParent[b]], pi); sg_mul(bent[14 + b], pi, loc[b]); }
    for (int b = 0; b < 11; b++) {
        const float x = q[b][0], y = q[b][1], z = q[b][2], w = q[b][3];
        const float Q[16] = {
            1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w), 2.0f * (x * z + y * w), 0.0f,
            2.0f * (x * y + z * w), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w), 0.0f,
            2.0f * (x * z - y * w), 2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y), 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f};
        float tmp[16];
        sg_mul(Q, loc[b], tmp); sg_mul(tmp, bent[kSgParent[b]], tmp);   // the parent is already rebuilt (lower index)
        float *B = bent[14 + b];
        for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) B[i * 4 + j] = tmp[i * 4 + j];   // column 3 stays the game's
    }
    g_sg_fire_frames++;
    {   // log: the first 3 shots, every 0.1 s - the gun's pitch / yaw before -> after, the hands' gap (the pump)
        static uint32_t ln_n; static int ln_k = -1;
        int k = (int)(t * 10.0f);
        if (g_sg_fire_n <= 3 && (g_sg_fire_n != ln_n || k != ln_k)) {
            ln_n = g_sg_fire_n; ln_k = k;
            float p1, y1; sg_gun_dir(&p1, &y1);
            float dx = bent[24][12] - bent[23][12], dy = bent[24][13] - bent[23][13], dz = bent[24][14] - bent[23][14];
            logf("coop: shotgun anim #%u t %.2f: gun pitch %+.0f -> %+.0f, yaw %+.0f -> %+.0f, hands %.0f cm apart", g_sg_fire_n, t, p0, p1, y0, y1,
                 100.0f * sqrtf(dx * dx + dy * dy + dz * dz));
        }
    }
}
// PARTNER RELOAD MOTION (owner 20261129: "the enemy do reload when crouched but you recorded no arm animation, perhaps we
// should just take the upper body animation and work from there"). The reload survey (3.2 s before each magazine refill)
// caught a clean standing reload (mission 4, an SMG soldier): from 0.9 s before the refill the gun drops and turns, the
// left hand goes down to the pouch (-0.65 s), swings up and over (-0.15 s, 1.9 m) while the chest straightens, and all is
// back by +0.45 s. clone_reload.inc = -950 .. +500 ms at 30/s as joint rotations against their parent for the spine and
// upper body (8 < 5, 11 < 8, 14 < 11, 15/16/17 < 14, 18 < 15, 19 < 16, 20 < 17, 21 < 19, 22 < 20, 23 < 21, 24 < 22); the
// pelvis rise of the recording is not taken (the partner's own legs and hips stay). It starts when the partner's reload
// bit (packet anim bit 2) rises, rebuilds the bones parent-first after the hold pose / aim bend (as the shotgun motion),
// fades out over its last 0.15 s. COOP_RELOAD_ANIM=0 = off.
static const float kReloadClip[44][13][4] = {
#include "clone_reload.inc"
};
// SMG RELOAD (owner 20261129 on -125: "the reload animation is still the weapon switch while it should be the smg reload animation
// from the enemy"; "redo the test but on the host side ... the reload animation is probably not synced for the joiner"). The AI
// refills its magazine at the START of its reload, so the earlier windows (before the refill) held the switch-like swing, not the
// reload. Host-side watch (COOP_WATCH_HOST=1, the drained SMG soldier filmed at 3.5 m, 3 s after the refill): the gun comes in
// low against the body and rolls, the left hand goes out to the side (60 cm from the right) for ~1.5 s (the magazine), the
// right hand comes up, then back to aim from ~2.4 s. clone_smgreload.inc = mission 4, soldier 801e62e0 (type 3), -100 .. +2950
// ms (survey/reload7_m4_host.bin ev 1); the last 0.5 s fade back to the aim pose. The reload bit plays it; a gun change plays
// kReloadClip (the swing).
static const float kSmgReload[92][13][4] = {
#include "clone_smgreload.inc"
};
// The clone's chest (14) is turned and pitched unlike the soldier's (its hold pose), so the soldier's arm rotations hung off
// bone 14 put the gun hand above the neck. The clavicles (15, 16, 17) are therefore placed against the PELVIS as the
// soldier's were (clone_smgclav.inc), turned by the clone's own chest yaw against its pelvis (minus the soldier's, kSmgYaw0)
// so the reload follows the upper body's aim; the arm bones below keep the soldier's own local rotations (clone_smgreload.inc).
static const float kSmgClav[92][3][4] = {
#include "clone_smgclav.inc"
};
static const float kSmgYaw0 = -0.06636f;
// SHOTGUN RELOAD + MELEE (owner 20261215: "look for a melee animation for the self model as well as shotgun reload animation
// ... the shielded enemy perform a melee and the shotgunner have a reload animation"). Recorded on mission 4 (route
// owner_m4_2022_full; the host held beside shotgunners and shielded enemies: COOP_ROUTE_HOLD, COOP_MELEE_SURVEY /
// COOP_RELOAD_SURVEY) and generated in the SMG reload's format (scratchpad clip_gen.py):
//  - kSgReload: a shotgunner (type 1, soldier 801e7960) reloading, from its refill (the AI refills at the START): the right
//    hand to the shell pouch (0.1 - 0.65 s), up to the loading port (0.75 - 1.5 s), the pump (1.6 - 2.1 s), back on aim
//    (2.25 s). Frames 9..45 (pouch -> port) LOOP while the partner's reload bit holds, the last 5 of each cycle blended
//    toward the loop's start; then the rest plays out (the pump) and fades. Owner play on -232: "its the pumping action that
//    come first instead of the reloading shell animation" - the first clip (pre-refill frames) was the fire-and-pump rhythm
//    of a shotgunner shooting, with the 0.6 s after the refill (the pouch) at its end.
//  - kMelee: the shielded enemy's bash (its clip d51a6896; the shield soldiers carry weapon type 3 there, crouched behind the
//    shield in d49b58d6): it rises and swings both arms in ~1 s; the partner plays it when its player melees (packet anim
//    bit 0x01000000).
static const float kSgReload[68][13][4] = {
#include "clone_sgreload.inc"
};
static const float kSgReloadClav[68][3][4] = {
#include "clone_sgreload_clav.inc"
};
static const float kSgReloadYaw0 = 0.12024f;
static const int kSgLoopA = 9, kSgLoopB = 45, kSgLoopX = 5;   // the shell loop (frames: the hand at the pouch, the gun up -> at the port) and its cross-fade
static const float kMelee[34][13][4] = {
#include "clone_melee.inc"
};
static const float kMeleeClav[34][3][4] = {
#include "clone_melee_clav.inc"
};
static const float kMeleeYaw0 = -0.26846f;
volatile int g_sg_rl_hold;    // the shotgun reload loops while the partner's reload bit holds
volatile int g_anim_inject;   // COOP_ANIM_INJECT (solo tests) drives the clips: the packet's bits are left alone
volatile float g_sg_rl_cut;   // clip frames skipped by the loop
volatile int g_rl_kind;   // 0 = the switch swing (kReloadClip), 1 = the SMG reload (kSmgReload), 2 = the shotgun reload, 3 = the shield
                          // bash, 4 = the butt strike (procedural, coop_butt_apply)
static int coop_melee_kind(void)   // owner 20261215: the butt strike; COOP_MELEE_CLIP=bash = the shielded enemy's bash
{
    static int k = -1;
    if (k < 0) { char e[16] = {0}; k = (GetEnvironmentVariableA("COOP_MELEE_CLIP", e, sizeof e) && !_stricmp(e, "bash")) ? 3 : 4; }
    return k;
}
static bool coop_w_shotgun(uint32_t W)   // more than one pellet a round ([[W+0xF4]+0xC] -> [0])
{
    uint32_t ctx = 0, st = 0, pel = 1;
    if (W < 0x80000000 || W >= 0x84000000 || !coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000) return false;
    if (!coop_safe_copy(&st, ctx + 0xC, 4) || st < 0x80000000 || st >= 0x84000000 || !coop_safe_copy(&pel, st, 4)) return false;
    return pel > 1 && pel <= 64;
}
static const int kRlBone[13] = {8, 11, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
static const int kRlParent[13] = {5, 8, 11, 14, 14, 14, 15, 16, 17, 19, 20, 21, 22};
volatile uint64_t g_rl_start_ms; volatile uint32_t g_rl_n;
volatile uint64_t g_sw_req_ms;   // the switch swing was started by the delayed gun change (coop_clone_weapon)
void coop_switch_anim_start(int from, int to)
{
    uint64_t now = GetTickCount64();
    g_sw_req_ms = now;
    if (g_rl_start_ms && now - g_rl_start_ms <= 600) return;
    g_rl_start_ms = now; g_rl_n++; g_rl_kind = 0;
    if (g_rl_n <= 20) logf("coop: switch anim: the partner switches weapons (#%u, weapon type %d -> %d) - their model plays the weapon switch motion, the new gun appears 0.5 s in", g_rl_n, from, to);
}
void coop_reload_anim_step(void)   // the partner's reload bit -> start
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_RELOAD_ANIM", e, sizeof e) && e[0] == '0'); }
    if (!on) return;
    extern volatile uint32_t g_coop_peer_anim; extern volatile uint64_t g_coop_peer_anim_ms; extern volatile uint32_t g_coop_peer_downed;
    uint64_t now = GetTickCount64();
    // owner two-PC play 20261129 on -123: "the animation you put is a weapon switch animation, we can use that one for weapon
    // switch" - the survey took a gun change for a refill (the new gun's magazine is fuller). It now plays when the partner's
    // model CHANGES GUN (its weapon object changes; the first gun after a (re)spawn does not count).
    static uint32_t last_W, last_body; static uint64_t body_ms;
    uint32_t c = g_p10_gdst, W = 0;
    if (c >= 0x80000000 && c < 0x84000000) coop_safe_copy(&W, c + 0x278 + 0x28, 4);
    if (c != last_body) { last_body = c; last_W = W; body_ms = now; return; }
    if (W && last_W && W != last_W && now - body_ms > 3000 && !g_coop_peer_downed && (!g_rl_start_ms || now - g_rl_start_ms > 600)
        && (!g_sw_req_ms || now - g_sw_req_ms > 1500)) {   // not when the delayed gun change already started it
        g_rl_start_ms = now; g_rl_n++; g_rl_kind = 0;
        if (g_rl_n <= 20) logf("coop: switch anim: the partner switches weapons (#%u, weapon type %d -> %d) - their model plays the weapon switch motion", g_rl_n, weapon_type(last_W), weapon_type(W));
    }
    if (W) last_W = W;
    // owner (20261129, choosing between the SMG swing and an upper-body crouch for the reload): "SMG swing" - the same motion
    // (the SMG soldiers' real reload) also plays when the partner's reload bit (packet anim bit 2) rises, for every gun
    bool fresh = g_coop_peer_anim_ms && now - g_coop_peer_anim_ms < 500;
    bool rl = fresh && (g_coop_peer_anim & 2) && !g_coop_peer_downed;
    static bool rl_was;
    if (rl && !rl_was && (!g_rl_start_ms || now - g_rl_start_ms > 600)) {
        bool sg = coop_w_shotgun(W);   // owner 20261215: the shotgun gets the shotgunners' shell loading
        g_rl_start_ms = now; g_rl_n++; g_rl_kind = sg ? 2 : 1; g_sg_rl_cut = 0.0f;
        if (g_rl_n <= 20) logf("coop: reload anim: the partner reloads (#%u) - their model plays the enemy %s reload", g_rl_n, sg ? "SHOTGUN (shell loading)" : "SMG");
    }
    rl_was = rl;
    if (!g_anim_inject) g_sg_rl_hold = rl ? 1 : 0;
    // MELEE (owner 20261215): the partner's melee press (packet anim bit 0x01000000, held 300 ms by the sender) -> the
    // shielded enemy's bash, over whatever plays
    bool ml = fresh && (g_coop_peer_anim & 0x01000000u) && !g_coop_peer_downed;
    static bool ml_was; static uint32_t ml_n;
    if (ml && !ml_was && !(g_rl_kind >= 3 && g_rl_start_ms && now - g_rl_start_ms < 500)) {
        g_rl_start_ms = now; g_rl_kind = coop_melee_kind(); ml_n++;
        if (ml_n <= 20) logf("coop: melee anim: the partner melees (#%u) - their model plays the %s", ml_n, g_rl_kind == 4 ? "rifle butt strike" : "shielded enemy's bash");
    }
    ml_was = ml;
}
void coop_reload_apply(float (*bent)[16])
{
    {   // COOP_ANIM_INJECT="m20,m24,r27-30" (solo tests, seconds after the first call here): a melee at each mN, a reload from
        // rA (the reload bit held until rB) - the partner-model clips without a partner's packets
        static int ai = -1, nm, mf[8], rf, nf, ff[16]; static float mt[8], ft[16], r0 = -1.0f, r1 = -1.0f; static uint64_t base;
        if (ai < 0) {
            char e[96] = {0}; ai = 0;
            if (GetEnvironmentVariableA("COOP_ANIM_INJECT", e, sizeof e) && e[0]) {
                ai = 1; g_anim_inject = 1; base = GetTickCount64();
                for (const char *q = e; *q;) {
                    if (*q == 'm' && nm < 8) mt[nm++] = (float)atof(q + 1);
                    else if (*q == 'f' && nf < 16) ft[nf++] = (float)atof(q + 1);   // a round fired (the recoil kick)
                    else if (*q == 'r') sscanf(q + 1, "%f-%f", &r0, &r1);
                    while (*q && *q != ',') q++; if (*q) q++;
                }
                logf("coop: anim inject: %d melee(s), reload %.1f-%.1f s (after %llu ms)", nm, r0, r1, (unsigned long long)base);
            }
        }
        if (ai) {
            uint64_t now = GetTickCount64(); float ts = (float)(now - base) / 1000.0f;
            for (int i = 0; i < nf; i++) if (!ff[i] && ts >= ft[i]) { ff[i] = 1; coop_recoil_shot(now, 0); }
            for (int i = 0; i < nm; i++) if (!mf[i] && ts >= mt[i]) { mf[i] = 1; g_rl_start_ms = now; g_rl_kind = coop_melee_kind(); logf("coop: anim inject: MELEE at %.1f s", ts); }
            if (r0 >= 0.0f && !rf && ts >= r0) {
                uint32_t W = 0; if (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) coop_safe_copy(&W, g_p10_gdst + 0x278 + 0x28, 4);
                rf = 1; g_rl_start_ms = now; g_rl_kind = coop_w_shotgun(W) ? 2 : 1; g_sg_rl_cut = 0.0f;
                logf("coop: anim inject: RELOAD (%s) at %.1f s", g_rl_kind == 2 ? "shotgun" : "SMG", ts);
            }
            g_sg_rl_hold = (r0 >= 0.0f && ts >= r0 && ts < r1) ? 1 : 0;
        }
    }
    if (!g_rl_start_ms) return;
    extern volatile uint32_t g_coop_peer_downed;
    float t = (float)(GetTickCount64() - g_rl_start_ms) / 1000.0f;
    if (g_rl_kind == 4) { if (t >= 0.0f && t < kButtT[4] && !g_coop_peer_downed) coop_butt_apply(bent, t); return; }
    const int kind = g_rl_kind;
    const bool smg = kind >= 1;   // the absolute-arms clips: the SMG reload, the shotgun reload, the melee
    // owner (play on -127): the reload "still feels a bit slow, maybe a shorter duration like 2.2s" - the 3.03 s clip plays
    // in COOP_RELOAD_SEC (default 2.2) seconds; the ease in stays 0.2 s real time
    static float rl_sec = -1.0f;
    if (rl_sec < 0.0f) { char e[16] = {0}; rl_sec = GetEnvironmentVariableA("COOP_RELOAD_SEC", e, sizeof e) ? (float)atof(e) : 2.2f; if (rl_sec < 0.5f) rl_sec = 0.5f; }
    const float treal = t;
    if (kind == 1) t *= (91.0f / 30.0f) / rl_sec;   // clip time
    float sg_xb = -1.0f, sg_u = 0.0f;   // the shell loop's cross-fade: toward clip frame sg_xb by sg_u
    if (kind == 2) {   // the shotgun reload: frames A..B loop while the reload bit holds, then the rest plays out
        const float A = (float)kSgLoopA, B = (float)kSgLoopB, L = B - A, X = (float)kSgLoopX;
        float xx = t * 30.0f;
        if (g_sg_rl_hold && xx >= B && xx < A + 12.0f * L) g_sg_rl_cut = floorf((xx - A) / L) * L;
        float xe = xx - g_sg_rl_cut;
        if (g_sg_rl_hold && xe >= B - X && xe < B) {   // the cycle's end blends into the loop's start (frame A at the wrap)
            float u = (xe - (B - X)) / X; sg_u = u * u * (3.0f - 2.0f * u); sg_xb = A;
        }
        t = xe / 30.0f;
    }
    const int last = kind == 1 ? 91 : kind == 2 ? 67 : kind == 3 ? 33 : 43;
    const float (*clip)[13][4] = kind == 1 ? kSmgReload : kind == 2 ? kSgReload : kind == 3 ? kMelee : kReloadClip;
    const float (*clav)[3][4] = kind == 2 ? kSgReloadClav : kind == 3 ? kMeleeClav : kSmgClav;
    const float yaw0 = kind == 2 ? kSgReloadYaw0 : kind == 3 ? kMeleeYaw0 : kSmgYaw0;
    const float T = (float)last / 30.0f, fade = kind == 1 ? 0.5f : kind == 2 ? 0.4f : kind == 3 ? 0.3f : 0.15f;   // 3.03 s / 2.23 s / 1.1 s / 1.433 s
    if (t < 0.0f || t >= T || g_coop_peer_downed) return;
    float x = t * 30.0f; int k0 = (int)x; if (k0 > last) k0 = last; int k1 = k0 < last ? k0 + 1 : last; float f = x - (float)k0;
    float w = 1.0f; if (t > T - fade) { float u = (t - (T - fade)) / fade; w = 1.0f - u * u * (3.0f - 2.0f * u); }
    const float ein = kind == 3 ? 0.12f : 0.2f;   // the absolute-arm clips ease in (the melee quicker)
    float win = 1.0f; if (smg && treal < ein) { float u = treal / ein; win = u * u * (3.0f - 2.0f * u); }
    static const float I[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    auto rot3 = [](const float *M, float *o) {   // the rotation rows of a bone matrix, normalized
        for (int j = 0; j < 3; j++) {
            float n = sqrtf(M[j * 4] * M[j * 4] + M[j * 4 + 1] * M[j * 4 + 1] + M[j * 4 + 2] * M[j * 4 + 2]); if (n < 1e-6f) n = 1.0f;
            for (int k = 0; k < 3; k++) o[j * 3 + k] = M[j * 4 + k] / n;
        }
    };
    auto q2m = [](const float *q, float *T) {
        const float x = q[0], y = q[1], z = q[2], ww = q[3];
        T[0] = 1.0f - 2.0f * (y * y + z * z); T[1] = 2.0f * (x * y - z * ww); T[2] = 2.0f * (x * z + y * ww);
        T[3] = 2.0f * (x * y + z * ww); T[4] = 1.0f - 2.0f * (x * x + z * z); T[5] = 2.0f * (y * z - x * ww);
        T[6] = 2.0f * (x * z - y * ww); T[7] = 2.0f * (y * z + x * ww); T[8] = 1.0f - 2.0f * (x * x + y * y);
    };
    auto mm3 = [](const float *A, const float *B, float *o) { for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i * 3 + j] = A[i * 3] * B[j] + A[i * 3 + 1] * B[3 + j] + A[i * 3 + 2] * B[6 + j]; };
    auto mt3 = [](const float *A, const float *B, float *o) { for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i * 3 + j] = A[i * 3] * B[j * 3] + A[i * 3 + 1] * B[j * 3 + 1] + A[i * 3 + 2] * B[j * 3 + 2]; };   // A * B^T
    float Ycl[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, R1[9];
    if (smg) {   // the clone's chest yaw against its pelvis, minus the soldier's at t0: the turn the reload follows
        float R14[9], rel[9]; rot3(bent[14], R14); rot3(bent[1], R1); mt3(R14, R1, rel);
        float dl = atan2f(rel[2], rel[0]) - yaw0, cd = cosf(dl), sd = sinf(dl);
        Ycl[0] = cd; Ycl[2] = sd; Ycl[6] = -sd; Ycl[8] = cd;
    }
    float loc[13][16];
    for (int b = 0; b < 13; b++) { float pi[16]; sg_inv(bent[kRlParent[b]], pi); sg_mul(bent[kRlBone[b]], pi, loc[b]); }
    for (int b = 0; b < 13; b++) {
        float qs[4], q[4];
        sg_q_slerp(clip[k0][b], clip[k1][b], f, qs);
        int kb0 = 0, kb1 = 0; float fb = 0.0f;
        if (sg_u > 0.0f) {   // the shell loop's cross-fade
            float xb = sg_xb < 0.0f ? 0.0f : sg_xb; kb0 = (int)xb; if (kb0 > last) kb0 = last; kb1 = kb0 < last ? kb0 + 1 : last; fb = xb - (float)kb0;
            float qb[4], qo[4]; sg_q_slerp(clip[kb0][b], clip[kb1][b], fb, qb); sg_q_slerp(qs, qb, sg_u, qo); memcpy(qs, qo, sizeof qo);
        }
        if (smg && b >= 3) {   // the arms (15..24): the ENEMY's own local rotation T -> the turn from the clone's C: D = T * C^T
            float T[9];
            if (b <= 5) {   // a clavicle: against the pelvis, turned with the chest -> its local target under the (rebuilt) bone 14
                float qc[4], Qc[9], A[9], Tm[9], P14[9];
                sg_q_slerp(clav[k0][b - 3], clav[k1][b - 3], f, qc);
                if (sg_u > 0.0f) { float qb[4], qo[4]; sg_q_slerp(clav[kb0][b - 3], clav[kb1][b - 3], fb, qb); sg_q_slerp(qc, qb, sg_u, qo); memcpy(qc, qo, sizeof qo); }
                q2m(qc, Qc);
                mm3(Qc, Ycl, A); mm3(A, R1, Tm); rot3(bent[14], P14); mt3(Tm, P14, T);
            } else q2m(qs, T);
            float C[9];
            for (int j = 0; j < 3; j++) {
                float n = sqrtf(loc[b][j * 4] * loc[b][j * 4] + loc[b][j * 4 + 1] * loc[b][j * 4 + 1] + loc[b][j * 4 + 2] * loc[b][j * 4 + 2]);
                if (n < 1e-6f) n = 1.0f;
                for (int k = 0; k < 3; k++) C[j * 3 + k] = loc[b][j * 4 + k] / n;
            }
            float D[9];
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) D[i * 3 + j] = T[i * 3] * C[j * 3] + T[i * 3 + 1] * C[j * 3 + 1] + T[i * 3 + 2] * C[j * 3 + 2];
            const float *a = D, *bb = D + 3, *c = D + 6; float tr = a[0] + bb[1] + c[2], qx, qy, qz, qw;
            if (tr > 0.0f) { float s = sqrtf(tr + 1.0f) * 2.0f; qw = 0.25f * s; qx = (c[1] - bb[2]) / s; qy = (a[2] - c[0]) / s; qz = (bb[0] - a[1]) / s; }
            else if (a[0] > bb[1] && a[0] > c[2]) { float s = sqrtf(1.0f + a[0] - bb[1] - c[2]) * 2.0f; qw = (c[1] - bb[2]) / s; qx = 0.25f * s; qy = (a[1] + bb[0]) / s; qz = (a[2] + c[0]) / s; }
            else if (bb[1] > c[2]) { float s = sqrtf(1.0f + bb[1] - a[0] - c[2]) * 2.0f; qw = (a[2] - c[0]) / s; qx = (a[1] + bb[0]) / s; qy = 0.25f * s; qz = (bb[2] + c[1]) / s; }
            else { float s = sqrtf(1.0f + c[2] - a[0] - bb[1]) * 2.0f; qw = (bb[0] - a[1]) / s; qx = (a[2] + c[0]) / s; qy = (bb[2] + c[1]) / s; qz = 0.25f * s; }
            float n = sqrtf(qx * qx + qy * qy + qz * qz + qw * qw); if (n < 1e-6f) n = 1.0f;
            qs[0] = qx / n; qs[1] = qy / n; qs[2] = qz / n; qs[3] = qw / n;
        }
        sg_q_slerp(I, qs, w * win, q);
        const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
        const float Q[16] = {
            1.0f - 2.0f * (qy * qy + qz * qz), 2.0f * (qx * qy - qz * qw), 2.0f * (qx * qz + qy * qw), 0.0f,
            2.0f * (qx * qy + qz * qw), 1.0f - 2.0f * (qx * qx + qz * qz), 2.0f * (qy * qz - qx * qw), 0.0f,
            2.0f * (qx * qz - qy * qw), 2.0f * (qy * qz + qx * qw), 1.0f - 2.0f * (qx * qx + qy * qy), 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f};
        float tmp[16];
        sg_mul(Q, loc[b], tmp); sg_mul(tmp, bent[kRlParent[b]], tmp);   // parents come first in kRlBone
        float *B = bent[kRlBone[b]];
        for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) B[i * 4 + j] = tmp[i * 4 + j];
    }
}
// PARTNER MAGNUM MUZZLE (owner 20261214: "the magnum on the self model, the point of origin of the particle effect of the
// muzzle flare is wrong, it emits far behind the gun barrel"; 20261215: fix it for the partner only). FUN_00176bd0 places
// an NPC's muzzle flash at the gun's frame - the record [[body+0x328]+0x30]+0x40, the frame the drawn gun is drawn with
// (FUN_001c5dc0 / FUN_001c3ce0) - times the weapon's muzzle offset (stats +0x80: pistol 0 0.021 0.215, MP5 0 0.022
// 0.450). The magnum ("0801_bg1_mgn", 54461439_10fd0000, type 11 on mission 7) has 0 0 0 there: its flash comes out of
// the gun model's origin, the back of the revolver. For the PARTNER, a gun listed here whose own offset is zero gets its
// muzzle point (the gun model's frame, measured on the drawn revolver); enemies keep the game's. Hook at 0x176C67 (the
// record pick of slot 0). COOP_MAG_MZ="x y z" replaces the point (tests); COOP_MAG_MZ=0 = off.
// (A 20261214 hook built the frame on hand bone 24 for every gun and put the flashes in the air - removed 20261215.)
static const struct { uint32_t lo, hi; float mz[3]; } kPartnerMuzzle[] = {
    {0x10FD0000, 0x54461439, {0.0f, 0.020f, 0.310f}},   // the magnum: its barrel tip (mag2, mission 7; model bounds z 0.121 + r 0.201)
};
volatile uint32_t g_mz_resume, g_mz_tmp;
__declspec(align(16)) float g_mz_frame[16];
extern "C" uint32_t coop_mz_pick(uint32_t body, uint32_t game)
{
    static int env = -1; static float emz[3];
    if (env < 0) {
        char e[64] = {0}; env = 0;
        if (GetEnvironmentVariableA("COOP_MAG_MZ", e, sizeof e)) env = (e[0] == '0' && !e[1]) ? 2 : (sscanf(e, "%f %f %f", &emz[0], &emz[1], &emz[2]) == 3 ? 1 : 0);
    }
    if (env == 2 || !body || body != g_p10_gdst || game < 0x80000000 || game >= 0x84000000) return 0;
    uint32_t W = *(volatile uint32_t *)(uintptr_t)(body + 0x29C), h[2];
    if (!weapon_hash(W, h)) return 0;
    const float *mz = nullptr;
    for (auto &k : kPartnerMuzzle) if (h[0] == k.lo && h[1] == k.hi) mz = env == 1 ? emz : k.mz;
    if (!mz) return 0;
    int ty = weapon_type(W);
    uint32_t tb = *(volatile uint32_t *)(uintptr_t)0x002D12D0, t0 = 0, tab = 0, st = 0;
    if (!tb || !coop_safe_copy(&t0, tb, 4) || !t0 || !coop_safe_copy(&tab, t0 + 4, 4) || !tab || !coop_safe_copy(&st, tab + ty * 0x20 + 8, 4) ||
        st < 0x80000000 || st >= 0x84000000) return 0;
    const volatile float *of = (const volatile float *)(uintptr_t)(st + 0x80);
    if (of[0] != 0.0f || of[1] != 0.0f || of[2] != 0.0f) return 0;   // the game has a muzzle point for it: its own
    const volatile float *G = (const volatile float *)(uintptr_t)game;
    for (int k = 0; k < 16; k++) g_mz_frame[k] = G[k];
    for (int k = 0; k < 3; k++) g_mz_frame[12 + k] += mz[0] * G[k] + mz[1] * G[4 + k] + mz[2] * G[8 + k];
    static int logged[64];
    if (ty >= 0 && ty < 64 && !logged[ty]) {
        logged[ty] = 1;
        logf("coop: muzzle: the partner's weapon type %d (%08x_%08x) has no muzzle point in the game's data - its flash starts at %.3f %.3f %.3f in the gun's frame",
             ty, h[1], h[0], mz[0], mz[1], mz[2]);
    }
    return (uint32_t)(uintptr_t)g_mz_frame;
}
// 0x176C67: mov eax, [eax+ecx*4+0x30]; add eax, 0x40 (7 bytes) - EAX = the slot's frame record (world), ECX = the slot,
// EDI = the emitting body (0x176C2D); resumes at 0x176C6E (test ecx, ecx - the flags are set again there).
__declspec(naked) void coop_thunk_mz()
{
    __asm {
        mov eax, dword ptr [eax + ecx*4 + 0x30]
        add eax, 0x40
        test ecx, ecx
        jnz mz_done
        pushad
        push eax
        push edi
        call coop_mz_pick
        add esp, 8
        mov dword ptr [g_mz_tmp], eax
        popad
        cmp dword ptr [g_mz_tmp], 0
        je mz_done
        mov eax, dword ptr [g_mz_tmp]
    mz_done:
        jmp dword ptr [g_mz_resume]
    }
}
void install_partner_muzzle(void)
{
    uint32_t site = xbe_va(0x00176C67);
    auto *code = (uint8_t *)(uintptr_t)site;
    static const uint8_t kExpect[7] = {0x8B, 0x44, 0x88, 0x30, 0x83, 0xC0, 0x40};
    if (memcmp(code, kExpect, 7) != 0) { logf("coop: partner muzzle: 00176c67 bytes mismatch - not installed"); return; }
    g_mz_resume = site + 7;
    code[0] = 0xE9;
    int32_t rel = (int32_t)((uintptr_t)coop_thunk_mz - (site + 5));
    memcpy(code + 1, &rel, 4);
    code[5] = 0x90; code[6] = 0x90;
    logf("coop: partner muzzle installed at 00176c67 (a partner gun with no muzzle point in the game's data gets one: the magnum)");
}
bool coop_bend_array(uint32_t rb, uint32_t ix, int nb, float p, float aim_model_yaw )
{
    if (rb < 0x80000000 || rb >= 0x84000000 || ix < 0x80000000 || ix >= 0x84000000 || nb <= 0 || nb > 64) return false;
    if (g_clone_anim_free) return false;   // the partner reloads: the clone's upper body plays the reload clip as it is
    struct Cache { uint32_t arr; int maxb; float saved[65][16], bent[65][16]; };
    static Cache cache[6]; static int ncache;
    Cache *cc = nullptr;
    for (int i = 0; i < ncache; i++) if (cache[i].arr == rb) cc = &cache[i];
    if (!cc && ncache < 6) { cc = &cache[ncache++]; cc->arr = rb; cc->maxb = -1; memset(cc->bent, 0, sizeof cc->bent); }
    if (!cc) {   // a 7th array (the clone rebuilt / re-rigged): recycle the cache
        static int victim; cc = &cache[victim]; victim = (victim + 1) % 6;
        cc->arr = rb; cc->maxb = -1; memset(cc->bent, 0, sizeof cc->bent);
    }
    int maxb = -1;
    for (int i = 0; i < nb; i++) { int b = *(volatile int *)(uintptr_t)(ix + 4 * i); if (b > maxb && b < 64) maxb = b; }
    if (maxb < 0) return false;
    size_t sz = (size_t)(maxb + 1) * 64;
    float cur[65][16];
    memcpy(cur, (const void *)(uintptr_t)rb, sz);
    bool fresh = cc->maxb != maxb || memcmp(cur, cc->bent, sz) != 0;
    if (fresh) memcpy(cc->saved, cur, sz);   // fresh anim pose
    cc->maxb = maxb;
    {   // COOP_REC_POSE=<from s>,<seconds>,<file> (test, 20261118 reload recording): append every FRESH anim pose of the
        // clone's first bone array in that window: {uint32 ms since the window start, int maxb, (maxb+1) x 16 floats}
        static int rec = -1; static float r0, rd; static char rpath[260]; static FILE *rf; static uint32_t rarr;
        if (rec < 0) { char e[300] = {0}; rec = 0; if (GetEnvironmentVariableA("COOP_REC_POSE", e, sizeof e) && sscanf(e, "%f,%f,%259s", &r0, &rd, rpath) == 3) rec = 1; }
        if (rec == 1 && fresh && g_coop_t0 && g_p10_gdst) {
            uint32_t cblk = coop_anim_blk(g_p10_gdst);
            if (cblk && rb == *(volatile uint32_t *)(uintptr_t)(cblk + 0x50)) {
                float ts = (float)(GetTickCount64() - g_coop_t0) / 1000.0f;
                if (ts >= r0 && ts <= r0 + rd) {
                    if (!rf) { rf = fopen(rpath, "wb"); rarr = rb; logf("coop: pose rec: recording the clone's array %08x to %s", rb, rpath); }
                    if (rf) { uint32_t ms = (uint32_t)((ts - r0) * 1000.0f); fwrite(&ms, 4, 1, rf); fwrite(&maxb, 4, 1, rf); fwrite(cur, 64, maxb + 1, rf); }
                } else if (rf && ts > r0 + rd) { fclose(rf); rf = nullptr; rec = 2; logf("coop: pose rec: done"); }
            }
        }
    }
    memcpy(cc->bent, cc->saved, sz);
    // HOLD POSE (owner: "the clone should not have any idle animation at all and just point
    // the gun where the player aims at all times"). Once, capture a steady AIM pose from the
    // clone's own animation (standing, weapon raised + level + extended); from then on every
    // upper-body bone (joint above 1.0 m: spine, chest, neck, head, arms, hands) comes from
    // that capture, re-attached at the CURRENT pelvis (the legs keep their walk/idle cycle).
    // No idle sway is left above the hips, and the gun axis measured below is a constant.
    // Env COOP_CLONE_HOLD=0 = off (the old anim-driven upper body).
    // two-PC play 20261114 (owner screenshot: the clone aiming up, the rifle off the right hand): bones were picked by
    // HEIGHT (joints above 1.0 m = upper body; the pitch pivots 1.00 / 1.18 / 1.30 m by height too). With a rifle held
    // low the right hand / forearm sit near those lines - part of the arm took the hold pose / the bend and part did
    // not, and the hand came off the gun. On the 25-bone soldier rig (skin83 map: 14 neck, 15 / 18 head, arms 16 > 19 >
    // 21 > 23 and 17 > 20 > 22 > 24) bones 14-24 always count as upper body ABOVE every pivot: the arms and the gun move
    // with the chest as one piece.
    auto bend_h = [&](int b, float h) { return (maxb == 24 && b >= 14 && b <= 24 && h < 1.5f) ? 1.5f : h; };
    static float cap[65][16]; static int cap_ok = 0, cap_maxb = -1, hold_env = -1;
    static uint64_t first_ms;
    if (hold_env < 0) { char e[8] = {0}; hold_env = !(GetEnvironmentVariableA("COOP_CLONE_HOLD", e, sizeof e) && e[0] == '0'); }
    if (!first_ms) first_ms = GetTickCount64();
    extern volatile int g_clone_idle; extern volatile int g_hold_ok; extern volatile float g_hold_blade;
    // hp223: the first passing pose held the gun at the hip (hand 1.15 m); the joiner's
    // relaxed host clone never passed at all. Now: SCORE every standing candidate with a
    // forward barrel (higher hand, longer reach, level barrel = better), keep the best,
    // and capture it 6 s after the first candidate - at once if it is already shouldered
    // (hand >= 1.35 m, |pitch| < 8). The pitch bend levels whatever pitch remains.
    {   // COOP_HOLD_DUMP_AT=<sec>: write the clone's CURRENT anim pose (fresh, unheld) at that time
        // as a C initializer, tagged with the equipped weapon type (pistol pose recording)
        static float dump_at = -2.0f;
        if (dump_at < -1.0f) { char e[16] = {0}; dump_at = GetEnvironmentVariableA("COOP_HOLD_DUMP_AT", e, sizeof e) ? (float)atof(e) : -1.0f; }
        static bool dumped = false;
        if (dump_at > 0 && !dumped && g_coop_t0 && (float)(GetTickCount64() - g_coop_t0) / 1000.0f >= dump_at && maxb >= 24) {
            dumped = true;
            uint32_t Wd = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28);
            char fn[64]; snprintf(fn, sizeof fn, "clone_pose_type%d.inc", weapon_type(Wd));
            FILE *df = fopen(fn, "w");
            if (df) {
                fprintf(df, "// clone anim pose at %.1f s, weapon type %d, %d bones\n", dump_at, weapon_type(Wd), maxb + 1);
                for (int b = 0; b <= maxb; b++) {
                    fprintf(df, "{");
                    for (int k = 0; k < 16; k++) fprintf(df, "%.7ff%s", cc->saved[b][k], k < 15 ? "," : "");
                    fprintf(df, "},\n");
                }
                fclose(df);
                logf("coop: pose dump: %s written", fn);
            }
        }
    }
    // nz226 (Naszran): soldiers there never hold an AIMED pose while standing -> the capture
    // fell back to the gun across the chest (reach 0.01, yaw -108) = "not aiming". The rig is
    // the same 25-bone soldier skeleton in every mission, so an aimed pose recorded once
    // (hd227, mission 1: pitch 3.8, hand 1.12, reach 0.53, gun yaw -16.6) is BUILT IN and
    // used from the first frame in any level; the live capture below is only for another
    // rig (or env COOP_HOLD_CAPTURE=1).
    static const float kHoldPose[25][16] = {
#include "clone_holdpose.inc"
    };
    // owner: "does the game have a handgun rig for models? if yes the clone should transfer to
    // it when the player switches to a handgun". pdry/pax (Naszran, weapon type 0): the soldier
    // anim set has a two-handed HANDGUN aim (arms extended, side-on) -> a second built-in
    // pose (pax 78 s, src/coop/clone_holdpose_pistol.inc), picked by the equipped weapon type:
    // handguns (type 0 in Naszran, 13 = the mission-1 pistol) use it, everything else the
    // rifle pose. Switches the moment the clone's weapon type changes.
    static const float kHoldPosePistol[25][16] = {
#include "clone_holdpose_pistol.inc"
    };
    // the Naszran rifle (type 4) gets its OWN native aim pose (rc_70 dry, 74 s) like the handgun
    static const float kHoldPoseRifle4[25][16] = {
#include "clone_holdpose_rifle4.inc"
    };
    // Veblensk weapons (owner play 20261112: "weapon alignment for most weapons"): with the SMG pose
    // the big handgun (type 1) and the AK (type 5) hung at odd angles (wt1_0 / wt5_0) - the hand grip
    // is weapon-specific. Each got its NATIVE aim pose, dumped with the hold off while the clone's own
    // aim layer pointed it at the camera (wn1 / wn5 / wn6, COOP_CLONE_WTYPE + COOP_HOLD_DUMP_AT=74).
    static const float kHoldPoseT1[25][16] = {
#include "clone_holdpose_t1.inc"
    };
    static const float kHoldPoseT5[25][16] = {
#include "clone_holdpose_t5.inc"
    };
    static const float kHoldPoseT6[25][16] = {
#include "clone_holdpose_t6.inc"
    };
    // the Naszran SMG (type 3; owner play 20261114_150609: "his right hand doesn't align with his player aim" - it
    // used the mission-1 SMG pose): its NATIVE aim pose, dumped like the others (wn3_nasz: solo Naszran,
    // COOP_CLONE_WTYPE=3 + COOP_CLONE_HOLD=0 + COOP_HOLD_DUMP_AT=74, both hands on the gun, pointing at the camera)
    static const float kHoldPoseT3[25][16] = {
#include "clone_holdpose_t3.inc"
    };
    static int cap_env = -1;
    if (cap_env < 0) { char e[8] = {0}; cap_env = GetEnvironmentVariableA("COOP_HOLD_CAPTURE", e, sizeof e) && e[0] == '1'; }
    if (hold_env && !cap_env && maxb == 24) {
        uint32_t Wp = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28) : 0;
        int wtp = weapon_type(Wp);
        // a SHOTGUN by its pellets, not its number (owner two-PC play 20261129, mission 6: "the remington shotgun isn't
        // aligned with the arms" - the Remington is weapon type 13 there, which the list below takes for the mission-1
        // pistol, so it got the handgun pose). Weapon numbers change per mission; a round with more than one pellet is a
        // shotgun in any of them -> the shotgun's native pose (T1, the enemies' shotgun grip in missions 0 and 4).
        auto coop_weapon_pellets = [](uint32_t W) -> uint32_t {
            uint32_t ctx = 0, st = 0, pel = 1;
            if (W < 0x80000000 || W >= 0x84000000 || !coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000) return 1;
            if (!coop_safe_copy(&st, ctx + 0xC, 4) || st < 0x80000000 || st >= 0x84000000 || !coop_safe_copy(&pel, st, 4) || pel < 1 || pel > 64) return 1;
            return pel;
        };
        const bool shotgun = coop_weapon_pellets(Wp) > 1;
        bool handgun = !shotgun && coop_is_handgun(Wp);   // by the gun, not its number (the magnum is type 11 on mission 7)
        const float (*want)[16] = handgun ? kHoldPosePistol : (wtp == 4 ? kHoldPoseRifle4 : kHoldPose);
        if (shotgun || wtp == 1) want = kHoldPoseT1; else if (wtp == 5) want = kHoldPoseT5; else if (wtp == 6) want = kHoldPoseT6;
        else if (wtp == 3) want = kHoldPoseT3;
        static const void *cur_pose;
        g_lh_handgun = want == (const float (*)[16])kHoldPosePistol;   // the left hand goes under the right (coop_left_hand_under)
        if (cur_pose != (const void *)want) {
            cur_pose = want;
            memcpy(cap, want, sizeof kHoldPose); cap_maxb = 24; cap_ok = 1;
            // owner (20261115): "strafing to the left still doesn't rotate the legs" - the HANDGUN pose's gun points +54 deg
            // off the body: the twist room let the legs turn only 31 deg on a left strafe (the right side reached 90).
            // De-blade it the same way.
            // owner (20261214, Naszran Foundry, G36): "the legs are turned on the side while they should point forward".
            // The G36 is weapon type 4 there; its native pose holds the barrel +48 deg off the hips (the others within 20),
            // and the legs stand at aim - that blade. Any pose whose BARREL (the axis the bend measures: the right hand's
            // r0 + k1 r1 + k2 r2 plus the face-on yaw offset, per weapon type) is more than 25 deg off is de-bladed.
            const bool axis4 = wtp == 4;   // the same keys as coop_bend_array (k1 -0.263, k2 0.050, +20 deg for type 4)
            auto barrel_yaw = [axis4](const float *h) {
                float k1 = axis4 ? -0.263f : 0.0f, k2 = axis4 ? 0.050f : 0.0f;
                return 57.2957795f * atan2f(h[0] + k1 * h[4] + k2 * h[8], h[2] + k1 * h[6] + k2 * h[10]) + (axis4 ? 20.0f : 0.0f);
            };
            if (fabsf(barrel_yaw(want[24])) > 25.0f) {
                // owner (play 20261114_151810): "strafing to the right rotates the upper body of the clone while it should
                // stay on his player aim". This native pose is BLADED: its gun points -78 deg off the body (the others
                // ~-20). The spine twist = (aim vs legs) - blade, capped at 90: a strafe (legs on the move, aim 90 off)
                // asked up to 168 one way and the upper body stopped short of the aim. Turn the pose's upper body once,
                // the way the runtime twist does (joints above 1.0 m about the vertical line through the pelvis), so its
                // gun points straight ahead (0): a full sideways strafe then needs exactly the 90 cap either way.
                float b0 = barrel_yaw(cap[24]);
                float d = 0.0f - b0, a = d * 0.0174532925f, c = cosf(a), sn = sinf(a), pz = cap[1][14];
                const float Y[3] = {0.0f, 1.0f, 0.0f};
                // DE-BLADE SPREAD (owner two-PC play 20261129 on -105, handgun: "the torso is twisted too much on the right
                // side of the model when it's faced forward, the backpack too much on the left side"): the whole upper body
                // (lower spine 8 and up) was turned in ONE block (-54 deg for the handgun) against hips that stay - the chest
                // and the backpack ended 54 deg off the hips. Now staged up the spine, each stage about the vertical through
                // its own joint (the joints stay together): lower spine 8 20 %, chest 11 40 %, neck 60 %, the arms and the
                // head 100 % as one group about the neck (both hands stay on the gun, the gun still ends straight ahead; owner
                // 20261129: the head points "where they aim" - in the native poses it looks along the gun).
                // COOP_DEBLADE_SPREAD=<f8>,<f11>,<f14> sets the shares, =0 = the old single block.
                static float fsp[3] = {-1.0f, 0.0f, 0.0f};
                if (fsp[0] < 0.0f) {
                    char e[64] = {0}; fsp[0] = 0.2f; fsp[1] = 0.4f; fsp[2] = 0.6f;
                    if (GetEnvironmentVariableA("COOP_DEBLADE_SPREAD", e, sizeof e)) {
                        if (e[0] == '0' && e[1] == 0) fsp[0] = fsp[1] = fsp[2] = 1.0f;
                        else sscanf(e, "%f,%f,%f", &fsp[0], &fsp[1], &fsp[2]);
                    }
                }
                auto turn_set = [&](const int *set, int n, int pivot, float deg) {   // about the vertical through cap[pivot]
                    float aa = deg * 0.0174532925f, cc2 = cosf(aa), ss2 = sinf(aa), px = cap[pivot][12], pzz = cap[pivot][14];
                    for (int k = 0; k < n; k++) {
                        float *m = cap[set[k]];
                        for (int r = 0; r < 3; r++) rot_about(m + 4 * r, Y, cc2, ss2);
                        float t[3] = {m[12] - px, m[13], m[14] - pzz};
                        rot_about(t, Y, cc2, ss2);
                        m[12] = px + t[0]; m[13] = t[1]; m[14] = pzz + t[2];
                    }
                };
                if (fsp[0] >= 1.0f && fsp[1] >= 1.0f && fsp[2] >= 1.0f) {
                    for (int bb = 0; bb <= 24; bb++) {
                        float *m = cap[bb];
                        if (bend_h(bb, want[bb][13]) <= 1.0f || fabsf(want[bb][12]) > 1.5f || fabsf(want[bb][14]) > 1.5f) continue;
                        for (int r = 0; r < 3; r++) rot_about(m + 4 * r, Y, c, sn);
                        float t[3] = {m[12], m[13], m[14] - pz};
                        rot_about(t, Y, c, sn);
                        m[12] = t[0]; m[13] = t[1]; m[14] = pz + t[2];
                    }
                } else {
                    static const int s8[] = {8, 11, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
                    static const int s11[] = {11, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
                    static const int s14[] = {14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
                    static const int sarm[] = {15, 16, 17, 18, 19, 20, 21, 22, 23, 24};   // the head (15, 18) too: it looks where they aim
                    turn_set(s8, 13, 8, d * fsp[0]);
                    turn_set(s11, 12, 11, d * (fsp[1] - fsp[0]));
                    turn_set(s14, 11, 14, d * (fsp[2] - fsp[1]));
                    turn_set(sarm, 10, 14, d * (1.0f - fsp[2]));
                }
                logf("coop: hold pose: type %d pose de-bladed %.1f -> %.1f (upper body turned %.1f; spine shares %.2f / %.2f / %.2f, arms + head 1)",
                     wtp, b0, barrel_yaw(cap[24]), d, fsp[0], fsp[1], fsp[2]);
            }
            g_hold_blade = barrel_yaw(cap[24]); g_hold_ok = 1;
            logf("coop: hold pose = BUILT-IN %s pose for weapon type %d (gun yaw (model) %.1f)", shotgun ? "SHOTGUN (pellets)" : (handgun ? "HANDGUN" : ((wtp == 4 || wtp == 1 || wtp == 3 || wtp == 5 || wtp == 6) ? "native" : "rifle")), wtp, g_hold_blade);
        }
    }
    static float best[65][16]; static float best_score = -1e9f, best_gp, best_h, best_reach, best_yaw;
    static float fb[65][16]; static float fb_score = -1e9f, fb_gp, fb_h, fb_reach, fb_yaw;   // fallback tier
    static uint64_t cand_ms, idle_ms;
    if (hold_env && !cap_ok && maxb >= 24 && g_clone_idle && GetTickCount64() - first_ms > 3000) {
        const float *hr = cc->saved[24], *ch = cc->saved[11];
        float gh = sqrtf(hr[0] * hr[0] + hr[2] * hr[2]);
        float gp = gh > 0.2f ? 57.2957795f * atan2f(-hr[1], gh) : 90.0f;          // barrel pitch, + = down
        float rx = hr[12] - ch[12], rz = hr[14] - ch[14], reach = sqrtf(rx * rx + rz * rz);
        float gy_model = 57.2957795f * atan2f(hr[0], hr[2]);
        // hp224: hand at chest height with NO reach (0.01) and a sideways barrel (-109) =
        // the gun held across the chest. Tier A = an AIMED gun (reach >= 0.25, barrel within
        // 95 deg of the front, |pitch| < 30); tier B (fallback after 12 s idle without any
        // tier A) = any forward barrel.
        if (!idle_ms) idle_ms = GetTickCount64();
        float score = 2.0f * hr[13] + 2.0f * reach - fabsf(gp) / 30.0f;
        if (reach >= 0.25f && fabsf(gy_model) < 95.0f && fabsf(gp) < 30.0f) {
            if (!cand_ms) cand_ms = GetTickCount64();
            if (score > best_score) {
                memcpy(best, cc->saved, sz); best_score = score; best_gp = gp; best_h = hr[13]; best_reach = reach; best_yaw = gy_model;
            }
        } else if (fabsf(gy_model) < 110.0f && fabsf(gp) < 45.0f && score > fb_score) {
            memcpy(fb, cc->saved, sz); fb_score = score; fb_gp = gp; fb_h = hr[13]; fb_reach = reach; fb_yaw = gy_model;
        }
        bool shouldered = cand_ms && best_h >= 1.35f && fabsf(best_gp) < 8.0f;
        bool take_a = cand_ms && (shouldered || GetTickCount64() - cand_ms > 6000);
        bool take_b = !cand_ms && fb_score > -1e8f && GetTickCount64() - idle_ms > 12000;
        if (take_a || take_b) {
            memcpy(cap, take_a ? best : fb, sz); cap_maxb = maxb; cap_ok = 1;
            if (take_a) {   // COOP_HOLD_DUMP=1: write the aimed pose as a C initializer (to embed in the DLL)
                char e[8] = {0};
                if (GetEnvironmentVariableA("COOP_HOLD_DUMP", e, sizeof e) && e[0] == '1') {
                    FILE *df = fopen("clone_holdpose.inc", "w");
                    if (df) {
                        fprintf(df, "// captured %s: gun pitch %.2f hand %.3f reach %.3f yaw %.2f, %d bones\n", "tier A", best_gp, best_h, best_reach, best_yaw, maxb + 1);
                        for (int b = 0; b <= maxb; b++) {
                            fprintf(df, "{");
                            for (int k = 0; k < 16; k++) fprintf(df, "%.7ff%s", best[b][k], k < 15 ? "," : "");
                            fprintf(df, "},\n");
                        }
                        fclose(df);
                        logf("coop: hold pose written to clone_holdpose.inc");
                    }
                }
            }
            g_hold_blade = take_a ? best_yaw : fb_yaw; g_hold_ok = 1;
            logf("coop: hold pose CAPTURED (%s): gun pitch %.1f, hand height %.2f, reach %.2f, gun yaw (model) %.1f",
                 take_a ? (shouldered ? "aimed, shouldered" : "aimed, best of 6 s") : "fallback, no aimed pose in 12 s",
                 take_a ? best_gp : fb_gp, take_a ? best_h : fb_h, take_a ? best_reach : fb_reach, g_hold_blade);
        }
    }
    if (hold_env && cap_ok && cap_maxb == maxb && maxb >= 1) {
        float dx = cc->saved[1][12] - cap[1][12], dy = cc->saved[1][13] - cap[1][13], dz = cc->saved[1][14] - cap[1][14];
        for (int b = 0; b <= maxb; b++) {
            const float *o = cap[b];
            if (bend_h(b, o[13]) <= 1.0f || fabsf(o[12]) > 1.5f || fabsf(o[14]) > 1.5f) continue;   // upper body only
            memcpy(cc->bent[b], cap[b], 64);
            cc->bent[b][12] += dx; cc->bent[b][13] += dy; cc->bent[b][14] += dz;
        }
    }
    if (g_reload_donor_on) {   // the partner reloads: the clone's upper body = the donor's (the duck clip), legs untouched
        // -52: 7bfe8a91 is a STILL pose (recorded with COOP_REC_POSE: no bone moved > 1 cm over 2.2 s) - one recorded frame
        // (the 25-bone soldier rig, model space) replaces the parked donor (a hidden body is never animated: its bones
        // stayed put)
        static const float kDuck[25][16] = {
    {1.00000f, 0.00000f, 0.00000f, 0.00000f, 0.00000f, 1.00000f, 0.00000f, 0.00000f, 0.00000f, 0.00000f, 1.00000f, 0.00000f, 0.00000f, 0.00000f, 0.00000f, 1.00000f},
    {-0.79934f, 0.00000f, -0.60080f, 0.00000f, -0.01815f, 0.99954f, 0.02415f, 0.00000f, 0.60052f, 0.03021f, -0.79898f, 0.00000f, 0.00000f, 0.46527f, -0.01525f, 1.00000f},
    {-0.79934f, 0.00000f, -0.60080f, 0.00000f, -0.01815f, 0.99954f, 0.02415f, 0.00000f, 0.60052f, 0.03021f, -0.79898f, 0.00000f, 0.00000f, 0.46527f, -0.01525f, 0.90662f},
    {-0.60098f, -0.79755f, -0.05192f, 0.00000f, -0.33181f, 0.30811f, -0.89156f, 0.00000f, 0.72707f, -0.51863f, -0.44981f, 0.00000f, -0.09467f, 0.39609f, -0.09000f, 0.90662f},
    {0.11091f, -0.32580f, -0.93886f, 0.00000f, -0.97827f, 0.13045f, -0.16083f, 0.00000f, 0.17488f, 0.93639f, -0.30425f, 0.00000f, 0.09813f, 0.39609f, 0.05491f, 0.90662f},
    {-0.79665f, 0.22516f, -0.56086f, 0.00000f, 0.20613f, 0.97360f, 0.09803f, 0.00000f, 0.56812f, -0.03752f, -0.82203f, 0.00000f, 0.00111f, 0.54535f, -0.01367f, 0.90662f},
    {0.94537f, 0.17257f, -0.27621f, 0.00000f, -0.31827f, 0.30943f, -0.89603f, 0.00000f, -0.06916f, 0.93508f, 0.34745f, 0.00000f, -0.32773f, 0.08849f, -0.10993f, 0.90839f},
    {0.10414f, 0.96741f, 0.23063f, 0.00000f, -0.97681f, 0.14307f, -0.15897f, 0.00000f, -0.18679f, -0.20875f, 0.95988f, 0.00000f, 0.05577f, 0.52285f, 0.41749f, 0.91038f},
    {-0.79905f, 0.12351f, -0.58836f, 0.00000f, -0.04245f, 0.96464f, 0.26013f, 0.00000f, 0.59968f, 0.23286f, -0.76555f, 0.00000f, 0.02774f, 0.67114f, -0.00101f, 0.85681f},
    {0.90044f, -0.21348f, -0.37874f, 0.00000f, -0.38975f, -0.01026f, -0.92080f, 0.00000f, 0.19267f, 0.97684f, -0.09247f, 0.00000f, 0.06786f, 0.14564f, -0.23003f, 0.93079f},
    {-0.08408f, 0.98929f, 0.11895f, 0.00000f, -0.94865f, -0.04295f, -0.31322f, 0.00000f, -0.30476f, -0.13919f, 0.94211f, 0.00000f, 0.00940f, 0.11608f, 0.33274f, 0.80481f},
    {-0.75487f, 0.03001f, -0.65511f, 0.00000f, -0.23650f, 0.91927f, 0.31462f, 0.00000f, 0.61167f, 0.39247f, -0.68684f, 0.00000f, 0.02249f, 0.79052f, 0.03119f, 0.78695f},
    {0.11600f, -0.99054f, -0.07237f, 0.00000f, -0.37114f, 0.02439f, -0.92820f, 0.00000f, 0.92119f, 0.13454f, -0.36481f, 0.00000f, 0.11308f, 0.01084f, -0.24713f, 0.95737f},
    {-0.08408f, 0.98929f, 0.11895f, 0.00000f, -0.94865f, -0.04295f, -0.31322f, 0.00000f, -0.30476f, -0.13919f, 0.94211f, 0.00000f, -0.02285f, 0.02703f, 0.44016f, 0.91602f},
    {-0.67623f, 0.04814f, -0.73505f, 0.00000f, -0.62243f, 0.49630f, 0.60513f, 0.00000f, 0.39394f, 0.86681f, -0.30565f, 0.00000f, -0.01538f, 0.93770f, 0.08156f, 0.70510f},
    {-0.81488f, -0.03192f, -0.57867f, 0.00000f, -0.49438f, 0.55933f, 0.66533f, 0.00000f, 0.30243f, 0.82832f, -0.47157f, 0.00000f, -0.05324f, 0.96789f, 0.11837f, 0.59949f},
    {-0.81736f, -0.20756f, -0.53736f, 0.00000f, -0.53853f, 0.60645f, 0.58492f, 0.00000f, 0.20448f, 0.76755f, -0.60747f, 0.00000f, -0.05631f, 0.87577f, 0.08926f, 0.59949f},
    {-0.40279f, -0.11967f, -0.90738f, 0.00000f, 0.73033f, -0.63951f, -0.23984f, 0.00000f, -0.55158f, -0.75936f, 0.34499f, 0.00000f, -0.03056f, 0.87395f, 0.11725f, 0.59949f},
    {-0.98983f, -0.14187f, 0.00079f, 0.00000f, -0.02329f, 0.15681f, -0.98728f, 0.00000f, 0.13995f, -0.97735f, -0.15852f, 0.00000f, -0.09579f, 1.01603f, 0.17563f, 0.52316f},
    {-0.37557f, -0.82138f, 0.42919f, 0.00000f, -0.88401f, 0.45653f, 0.10009f, 0.00000f, -0.27814f, -0.34185f, -0.89758f, 0.00000f, -0.17747f, 0.93118f, 0.03015f, 0.56210f},
    {0.04345f, 0.59613f, -0.80163f, 0.00000f, -0.81916f, -0.43795f, -0.37011f, 0.00000f, -0.57171f, 0.67280f, 0.46935f, 0.00000f, 0.04825f, 0.93625f, 0.22284f, 0.56202f},
    {0.30478f, 0.40081f, 0.86388f, 0.00000f, -0.88401f, 0.45653f, 0.10009f, 0.00000f, -0.35428f, -0.79426f, 0.49347f, 0.00000f, -0.31018f, 0.65075f, 0.13700f, 0.50981f},
    {0.53403f, -0.34792f, -0.77044f, 0.00000f, -0.81916f, -0.43797f, -0.37009f, 0.00000f, -0.20869f, 0.82883f, -0.51897f, 0.00000f, 0.05517f, 0.71707f, 0.46691f, 0.50378f},
    {-0.58656f, -0.67450f, 0.44811f, 0.00000f, 0.04878f, 0.52287f, 0.85091f, 0.00000f, -0.80833f, 0.52105f, -0.27375f, 0.00000f, -0.22082f, 0.78038f, 0.33508f, 0.57055f},
    {-0.08688f, 0.07915f, 0.99300f, 0.00000f, 0.99199f, 0.09725f, 0.07907f, 0.00000f, -0.09032f, 0.99202f, -0.08699f, 0.00000f, -0.08622f, 0.83473f, 0.64066f, 0.50648f},
        };
        static float dn[65][16];
        if (maxb == 24) {
            memcpy(dn, kDuck, sizeof kDuck);
            float ddx = cc->saved[1][12] - dn[1][12], ddy = cc->saved[1][13] - dn[1][13], ddz = cc->saved[1][14] - dn[1][14];
            for (int b = 0; b <= maxb; b++) {
                const float *o = cc->saved[b];
                if (bend_h(b, o[13]) <= 1.0f || fabsf(o[12]) > 1.5f || fabsf(o[14]) > 1.5f) continue;   // upper body only
                memcpy(cc->bent[b], dn[b], 64);
                cc->bent[b][12] += ddx; cc->bent[b][13] += ddy; cc->bent[b][14] += ddz;
            }
            memcpy((void *)(uintptr_t)rb, cc->bent, sz);
            g_reload_donor_frames++;
            return fresh;
        }
    }
    const bool held = hold_env && cap_ok && cap_maxb == maxb;
    float (*P)[16] = held ? cc->bent : cc->saved;   // the pose the measurements see
    // SPINE-DISTRIBUTED bend (owner: proceed with polish): the angle is split over three
    // spine joints - 40% lower back (1.00 m), 35% mid-spine (1.18 m = bone 8), 25% chest
    // (1.30 m = bone 11). Bones are classified by their ORIGINAL (saved) height; the
    // rotations run TOP-DOWN so each lower joint carries everything above it (a rigid
    // chain: the higher pivots are themselves moved by the lower rotations).
    const float piv_h[3] = {1.30f, 1.18f, 1.00f};   // top-down
    const float piv_w[3] = {0.25f, 0.35f, 0.40f};
    int ub[64]; int nu = 0;                        // unique used bones (dup idx entries)
    for (int i = 0; i < nb && nu < 64; i++) {
        int b = *(volatile int *)(uintptr_t)(ix + 4 * i);
        if (b < 0 || b > maxb) continue;
        bool dup = false;
        for (int j = 0; j < nu; j++) if (ub[j] == b) { dup = true; break; }
        if (!dup) ub[nu++] = b;
    }
    float pz = 0.0f;                               // pivots on the spine line (pelvis z)
    if (maxb >= 1) pz = P[1][14];
    // YAW TWIST (owner: "have the clone look at the camera"; look107: the AI's combat
    // aim layer blades the whole rig ~58 deg off the body facing, so the gun points
    // where the AI aims). Rotate every upper-body bone (joint above 1.0 m) about the
    // VERTICAL spine line (x 0, z pz) by yaw_twist FIRST; the pitch then bends about the
    // twisted model X axis (R_y(twist) X = (cos, 0, -sin)) so it stays in the aim plane.
    // The pivots lie on the twist axis, so they do not move.
    float K[3] = {1.0f, 0.0f, 0.0f};
    // look108: twisting to the ROOT facing was not enough - the aim pose is bladed in
    // model space too (arms point ~60-90 deg off model +Z). Measure the arms in the
    // fresh pose: chest (bone 11) -> midpoint of the hands (23, 24), horizontal, and
    // twist by (wanted model yaw - arm yaw).
    float yaw_twist = 0.0f;
    if (maxb >= 24) {   // GUN AXIS PROBE (clone aim round 2): the hand bones' rows vs the hand->hand line
        static uint32_t gp;
        if ((gp++ % 1800) == 0) {
            const float *R = cc->saved[24], *L = cc->saved[23], *ch = cc->saved[11];
            float hx = L[12] - R[12], hy = L[13] - R[13], hz = L[14] - R[14];
            logf("coop: gunaxis: R24 t %.2f %.2f %.2f r0 %.2f %.2f %.2f r1 %.2f %.2f %.2f r2 %.2f %.2f %.2f | L23 t %.2f %.2f %.2f r0 %.2f %.2f %.2f r1 %.2f %.2f %.2f r2 %.2f %.2f %.2f | R->L %.2f %.2f %.2f | chest t %.2f %.2f %.2f",
                 R[12], R[13], R[14], R[0], R[1], R[2], R[4], R[5], R[6], R[8], R[9], R[10],
                 L[12], L[13], L[14], L[0], L[1], L[2], L[4], L[5], L[6], L[8], L[9], L[10], hx, hy, hz, ch[12], ch[13], ch[14]);
        }
    }
    // CLONE AIM round 2 (owner: "still plays idle animation and doesn't align with the
    // player's aim pitch/yaw"): the chest->hands line is a poor gun proxy - it swings
    // -20..-80 deg with the idle anim (font166 log) and sits ~40 deg off the barrel when
    // the weapon is held across the body. The gun is RIGID on the right hand (bone 24), so
    // measure the barrel from that bone's rotation: gun = 0.98 r0 - 0.19 r1 - 0.05 r2
    // (calibrated in gax170 frame 3780: muzzle on the camera). Both the yaw twist AND the
    // pitch are then CORRECTIONS (wanted - anim's own gun direction), so the gun holds the
    // player's aim whatever the idle/combat animation does with the arms.
    float gun_pitch_anim = 1000.0f;
    if (aim_model_yaw < 999.0f && maxb >= 24) {
        const float *ch = P[11], *hl = P[23], *hr = P[24];
        // axes190 (exact on-screen probes, front view): the drawn barrel runs along r0 of
        // bone 24; the earlier gax170 mix (-0.19 r1) tilted it ~10 deg down
        // play (Naszran Foundry, 2 sessions): pitch AND yaw still off - the barrel axis in the
        // hand depends on the WEAPON model. nzax230/_70 (Naszran rifle, type 4, exact probes):
        // barrel = r0 + 0.485 r1 (~26 deg from r0 toward r1); the mission-1 SMG (type 8,
        // axes190): r0. Per-type table, keyed on the clone's equipped weapon (first byte of
        // W = body+0x278+0x28); env COOP_GUN_K1=<k> overrides the r1 weight (tuning).
        float k1 = 0.0f;
        {
            uint32_t Wc = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28) : 0;
            int wt = weapon_type(Wc);
            // nb_70/_m40/_20 (owner: "the rifle is still off"): three views of the SAME held
            // native rifle pose (no bend), barrel lines read off the frames, triangulated in model
            // space (pair solutions within 1 deg): barrel = r0 - 0.263 r1 + 0.050 r2 for type 4.
            // The old +0.485 (one side view, eyeballed) had the wrong sign; plain r0 was 15 deg off.
            if (wt == 4) k1 = -0.263f;
            g_gun_k1 = k1;
            static float k1_env = -1000.0f;
            if (k1_env < -999.0f) { char e[16] = {0}; k1_env = GetEnvironmentVariableA("COOP_GUN_K1", e, sizeof e) ? (float)atof(e) : -500.0f; }
            if (k1_env > -499.0f) k1 = k1_env;
            static int lwt = -1;
            if (wt != lwt) { lwt = wt; logf("coop: gun axis: clone weapon type %d -> barrel = r0 + %.3f r1", wt, k1); }
        }
        static float k2_env = -1000.0f;
        if (k2_env < -999.0f) { char e[16] = {0}; k2_env = GetEnvironmentVariableA("COOP_GUN_K2", e, sizeof e) ? (float)atof(e) : 0.0f; }
        float k2 = 0.0f;
        { uint32_t Wk = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28) : 0;
          if (weapon_type(Wk) == 4) k2 = 0.050f; }
        if (GetEnvironmentVariableA("COOP_GUN_K2", nullptr, 0)) k2 = k2_env;
        g_gun_k2 = k2;
        float gx = hr[0] + k1 * hr[4] + k2 * hr[8], gy = hr[1] + k1 * hr[5] + k2 * hr[9], gz = hr[2] + k1 * hr[6] + k2 * hr[10];
        float gh = sqrtf(gx * gx + gz * gz);
        float ax = 0.5f * (hl[12] + hr[12]) - ch[12], az = 0.5f * (hl[14] + hr[14]) - ch[14];
        if (gh > 0.2f) { ax = gx; az = gz; gun_pitch_anim = 57.2957795f * atan2f(-gy, gh); }   // +pitch = down
        if (gh > 0.2f) {   // per-weapon barrel PITCH vs the hand's r0 (native poses recorded aiming at the camera, wanted pitch -2.4):
            uint32_t Wq = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28) : 0;
            int wq = weapon_type(Wq);
            (void)wq;   // wv1/wv5/wv6: offsets derived from the dumped poses were WRONG (the dump is the pose BEFORE our bend) - none by default
            static float gpo = 1000.0f;   // COOP_GUN_POFS=<deg> adds to it (calibration)
            if (gpo > 999.0f) { char e[16] = {0}; gpo = GetEnvironmentVariableA("COOP_GUN_POFS", e, sizeof e) ? (float)atof(e) : 0.0f; }
            gun_pitch_anim += gpo;
        }
        if (ax * ax + az * az > 0.01f) {
            float arm = 57.2957795f * atan2f(ax, az);
            {   // FACE-ON yaw correction (owner play 22:44 screenshot: "still off" - the clone facing the
                // viewer, rifle ~45 deg to its side). Side views hide yaw (the old triangulation and the
                // gt_y+-60 check); the face-on sweep yo_* (solo Naszran, --p13-face, aim at the camera)
                // put the rifle straight at the camera at +16..+24, off at 0 / +32 -> +20 for type 4.
                // COOP_GUN_YOFS=<deg> overrides (calibration sweeps).
                static float gyo = 1000.0f;
                if (gyo > 999.0f) { char e[16] = {0}; gyo = GetEnvironmentVariableA("COOP_GUN_YOFS", e, sizeof e) ? (float)atof(e) : -1000.0f; }
                uint32_t Wy = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x278 + 0x28) : 0;
                // types 1 / 5 / 6 (native poses): r0 is the barrel, like the SMG (wv runs: +20.1 / +10.0 pointed them off-target)
                int wy = weapon_type(Wy);
                float yo = wy == 4 ? 20.0f : 0.0f;
                if (gyo > -999.0f) yo = gyo;
                arm += yo;
            }
            g_arm_yaw_model = arm;
            if (held) { extern volatile float g_hold_blade; g_hold_blade = arm; }   // per-weapon axis -> the legs' blade too
            yaw_twist = aim_model_yaw - arm;
            while (yaw_twist > 180.0f) yaw_twist -= 360.0f;
            while (yaw_twist < -180.0f) yaw_twist += 360.0f;
            g_need_twist = yaw_twist;      // unclamped (diagnostics)
            g_need_twist_ms = GetTickCount64();
            {   // play213: the closed loop on g_need_twist oscillated (the anim root lags the
                // commanded legs) -> keep a SLOW average of the pose's blade (gun yaw vs root,
                // independent of where the legs point) and aim the legs at aim - blade
                extern volatile float g_blade_ema; extern volatile int g_blade_ok; extern volatile int g_clone_idle;
                float d = g_clone_idle ? arm - g_blade_ema : 0.0f;
                while (d > 180.0f) d -= 360.0f;
                while (d < -180.0f) d += 360.0f;
                if (!g_blade_ok) { g_blade_ema = arm; g_blade_ok = 1; } else g_blade_ema += 0.01f * d;
                while (g_blade_ema > 180.0f) g_blade_ema -= 360.0f;
                while (g_blade_ema < -180.0f) g_blade_ema += 360.0f;
            }
            // a spine can only twist so far; past ~60 deg the legs turn in place
            // (coop_loco_body), so the twist stays small in play
            // owner (two-PC play 20261129 on -127): "the legs don't follow movement direction totally while strafing to the
            // right". A sideways strafe asks 90 + the pose's blade (-20 for the shotgun / type 5 / SMG poses): 110 one way,
            // over the old 90 cap, so the legs stopped ~25 deg short (the handgun, blade 0, 5 short). COOP_TWIST_CAP (held,
            // default 115) with COOP_TWIST_ROOM (112) under it lets the legs take the whole move.
            static float tcap_h = -1.0f;
            if (tcap_h < 0.0f) { char e[16] = {0}; tcap_h = GetEnvironmentVariableA("COOP_TWIST_CAP", e, sizeof e) ? (float)atof(e) : 115.0f; }
            float tcap = held ? tcap_h : 80.0f;
            if (yaw_twist > tcap) yaw_twist = tcap;
            if (yaw_twist < -tcap) yaw_twist = -tcap;
        }
    }
    {   // COOP_HOLD_NOBEND=1 (calibration): the held pose with NO twist / pitch (a fixed model-space pose)
        static int nb = -1;
        if (nb < 0) { char e[8] = {0}; nb = GetEnvironmentVariableA("COOP_HOLD_NOBEND", e, sizeof e) && e[0] == '1'; }
        if (nb && held) { yaw_twist = 0.0f; aim_model_yaw = 1000.0f; gun_pitch_anim = 1000.0f; p = 0.0f; }
    }
    static float cls[65][16];          // heights for the classification (before any rotation)
    memcpy(cls, P, sz);
    if (yaw_twist != 0.0f) {
        // TWIST SPREAD (owner two-PC play 20261129 on -104: "the self model torso seems to drag different vertex while
        // strafing"): the whole twist (up to 90 deg on a strafe) turned every bone above 1.0 m (lower spine 8 and up) while
        // the spine base (5, 0.90 m) and the hips stayed - the belly skin, shared by 5 and 8, was wrung by the full angle.
        // On the 25-bone soldier rig it is now spread up the spine like the pitch bend: spine base 5 20 %, lower spine 8
        // 50 %, chest 11 80 %, neck / head / arms (14-24) 100 % (the gun still ends on the aim). All turns share the same
        // vertical axis, so each bone simply gets its share. COOP_TWIST_SPREAD=0 = the old single-step twist.
        static int spread = -1;
        if (spread < 0) { char e[8] = {0}; spread = !(GetEnvironmentVariableA("COOP_TWIST_SPREAD", e, sizeof e) && e[0] == '0'); }
        const bool sp = spread && maxb == 24;
        const float Y[3] = {0.0f, 1.0f, 0.0f};
        auto twist_bone = [&](float *m, float frac) {
            float a = yaw_twist * frac * 0.0174532925f, c = cosf(a), s = sinf(a);
            for (int r = 0; r < 3; r++) rot_about(m + 4 * r, Y, c, s);
            float t[3] = {m[12], m[13], m[14] - pz};
            rot_about(t, Y, c, s);
            m[12] = t[0]; m[13] = t[1]; m[14] = pz + t[2];
        };
        for (int j = 0; j < nu; j++) {
            int b = ub[j];
            const float *o = cls[b];
            if (bend_h(b, o[13]) <= 1.0f || fabsf(o[12]) > 1.5f || fabsf(o[14]) > 1.5f) continue;
            twist_bone(cc->bent[b], !sp ? 1.0f : (b == 8 ? 0.5f : (b == 11 ? 0.8f : (b == 5 ? 0.2f : 1.0f))));
        }
        if (sp) {   // the spine base (0.90 m) is below the upper-body line: its share here
            bool used = false;
            for (int j = 0; j < nu; j++) if (ub[j] == 5) used = true;
            const float *o = cls[5];
            if (used && !(bend_h(5, o[13]) > 1.0f) && fabsf(o[12]) <= 1.5f && fabsf(o[14]) <= 1.5f) twist_bone(cc->bent[5], 0.2f);
        }
    }
    if (aim_model_yaw < 999.0f) {
        // pitch axis = horizontal, perpendicular to where the gun now points (model yaw
        // aim_model_yaw): R_y(m) X = (cos m, 0, -sin m); m = 0 keeps the verified K = X.
        // (Set even when the twist is 0 - it used to stay X then.)
        float m = aim_model_yaw * 0.0174532925f;
        K[0] = cosf(m); K[2] = -sinf(m);
    }
    if (gun_pitch_anim < 999.0f) {
        // pitch CORRECTION: the anim's own gun pitch is removed, so the barrel ends at the
        // player's pitch (the idle pose's lowered/raised weapon no longer adds to it)
        // side175/176: a large correction leans the whole torso (sideways when the gun is
        // held across the chest); the game's own aim layer already pitches the gun with
        // the look pitch (dry174: anim gun -19 at look -17, +6 at +11.5), so the
        // correction only trims its lag/error -> capped at +-35
        p -= gun_pitch_anim;
        float cap_p = held ? 70.0f : 35.0f;   // a held AIM pose leans naturally; the anim pose did not
        if (p > cap_p) p = cap_p;
        if (p < -cap_p) p = -cap_p;
    }
    g_gun_pitch_anim = gun_pitch_anim;
    for (int k = 0; k < 3; k++) {
        float a = p * piv_w[k] * 0.0174532925f, c = cosf(a), s = sinf(a);
        const float pv[3] = {0.0f, piv_h[k], pz};
        for (int j = 0; j < nu; j++) {
            int b = ub[j];
            const float *o = cls[b];
            if (bend_h(b, o[13]) <= piv_h[k] || fabsf(o[12]) > 1.5f || fabsf(o[14]) > 1.5f) continue;  // above this joint
            float *m = cc->bent[b];
            for (int r = 0; r < 3; r++) rot_about(m + 4 * r, K, c, s);
            float t[3] = {m[12] - pv[0], m[13] - pv[1], m[14] - pv[2]};
            rot_about(t, K, c, s);
            m[12] = pv[0] + t[0]; m[13] = pv[1] + t[1]; m[14] = pv[2] + t[2];
        }
    }
    // diagnostics: COOP_BEND_DRY=1 measures + logs but leaves the anim pose untouched
    static int dry = -1;
    if (dry < 0) { char e[8] = {0}; dry = GetEnvironmentVariableA("COOP_BEND_DRY", e, sizeof e) && e[0] == '1'; if (dry) logf("coop: bend: DRY (measure only)"); }
    if (dry) { memcpy(cc->bent, cur, sz); return fresh; }   // bent == what the buffer holds -> next anim write re-saves
    // handgun pose: the left hand under the right - BEFORE the clips (owner play on -231: "the handgun pose glitch with the
    // reload and the melee animation ... the right arm is stretched and stays glued to the left hand for every animation":
    // run after them it pulled the arms back together every frame); the clips now start from it and fade back to it
    if (maxb == 24 && held) coop_left_hand_under(cc->bent);
    if (maxb == 24) coop_reload_apply(cc->bent);    // the partner reloads: the enemy reload motion on top of the aim
    if (maxb == 24) coop_sg_fire_apply(cc->bent);   // the partner's shotgun: the shotgunner's fire motion on top of the aim
    if (maxb == 24) coop_recoil_apply(cc->bent);    // every other round: a recoil kick
    if (maxb == 24) {   // log: the final pose's facings (model space, 0 = +Z): hips (3-4), shoulders (19-20), the gun - every 2 s, 60 lines
        static uint64_t fl_ms; static int fl_n;
        uint64_t nowf = GetTickCount64();
        if (fl_n < 60 && nowf - fl_ms >= 2000) {
            fl_ms = nowf; fl_n++;
            auto face = [&](int a, int b) { float dx = cc->bent[b][12] - cc->bent[a][12], dz = cc->bent[b][14] - cc->bent[a][14];
                                            float y = 57.2957795f * atan2f(dx, dz) - 90.0f; while (y > 180.0f) y -= 360.0f; while (y < -180.0f) y += 360.0f; return y; };
            (void)face;
            // the spine / head bones share the pelvis's axes (row 0 across, row 1 up): row 0's yaw against the pelvis's = the turn
            auto ry = [&](int k) { return 57.2957795f * atan2f(cc->bent[k][0], cc->bent[k][2]); };
            auto rel = [&](float y) { while (y > 180.0f) y -= 360.0f; while (y < -180.0f) y += 360.0f; return y; };
            float p0 = ry(1), gy = 57.2957795f * atan2f(cc->bent[24][0], cc->bent[24][2]);
            logf("coop: torso: turned vs the pelvis - spine base %+.0f, lower spine %+.0f, chest %+.0f, neck %+.0f, head %+.0f | pelvis row0 %+.0f, gun %+.0f (model), head vs gun %+.0f",
                 rel(ry(5) - p0), rel(ry(8) - p0), rel(ry(11) - p0), rel(ry(14) - p0), rel(ry(18) - p0), p0, gy, rel(ry(18) - gy));
        }
    }
    {   // SPRINT BLEND: between the aim pose and the run, the held / bent pose is laid on with weight 1 - (1 - g_hold_lin)^2;
        // rotation rows mixed and re-orthonormalised, positions mixed. cc->bent holds what is written (the fresh-pose check).
        float lc = 1.0f - g_hold_lin, w = 1.0f - lc * lc;
        if (w < 0.999f) for (int b = 0; b <= maxb; b++) {
            float *d = cc->bent[b]; const float *o = cc->saved[b];
            for (int k = 0; k < 15; k++) d[k] = o[k] + (d[k] - o[k]) * w;
            float *r0 = d, *r1 = d + 4, *r2 = d + 8;
            float l0 = sqrtf(r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2]); if (l0 > 1e-6f) for (int k = 0; k < 3; k++) r0[k] /= l0;
            float dt = r1[0] * r0[0] + r1[1] * r0[1] + r1[2] * r0[2]; for (int k = 0; k < 3; k++) r1[k] -= dt * r0[k];
            float l1 = sqrtf(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]); if (l1 > 1e-6f) for (int k = 0; k < 3; k++) r1[k] /= l1;
            float s2 = r2[0] * (r0[1] * r1[2] - r0[2] * r1[1]) + r2[1] * (r0[2] * r1[0] - r0[0] * r1[2]) + r2[2] * (r0[0] * r1[1] - r0[1] * r1[0]);
            r2[0] = r0[1] * r1[2] - r0[2] * r1[1]; r2[1] = r0[2] * r1[0] - r0[0] * r1[2]; r2[2] = r0[0] * r1[1] - r0[1] * r1[0];
            if (s2 < 0.0f) for (int k = 0; k < 3; k++) r2[k] = -r2[k];   // keep the original handedness
        }
    }
    memcpy((void *)(uintptr_t)rb, cc->bent, sz);
    return fresh;
}
// clone health (owner: "the clone in the Naszran foundry does not follow his player's aim")
volatile uint32_t g_bend_bp_calls, g_bend_draw_fresh, g_bend_draw_calls;
volatile float g_bend_p, g_bend_tw = 1000.0f;
volatile uint32_t g_clone_ix;   // the clone rig's bone index table (learned in the skin hook)
volatile int g_clone_nb;        // its used-bone count (25 for the soldier rig)
volatile float g_conv_pitch; volatile bool g_conv_ok;   // crosshair-point aim (coop_converged_aim)
// owner two-PC play 20261129 on -108 (aim by look direction only): "the pitch is slightly low, making the pitch a bit higher
// will be better" - the model's gun sits below the eye, so a barrel parallel to the look reads low. COOP_AIM_PITCH_UP=<deg>
// (default 4) raises it (+ pitch = down).
float coop_aim_pitch_up(void)
{
    static float up = -1000.0f;
    if (up < -999.0f) { char e[16] = {0}; up = GetEnvironmentVariableA("COOP_AIM_PITCH_UP", e, sizeof e) ? (float)atof(e) : 5.0f; }   // -109: 4 "still low" -> 8; owner on -234: "slightly lower the self model aim pitch" -> 5
    return up;
}
float coop_bend_pitch(void) { return g_cfg.aim_test_deg != 0.0f ? g_cfg.aim_test_deg : (g_conv_ok ? g_conv_pitch : g_aim_pitch_deg - coop_aim_pitch_up()); }
uint32_t coop_clone_anim_block(void)
{
    uint32_t A = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x328) : 0;
    if (A < 0x80000000 || A >= 0x84000000) return 0;
    uint32_t blk = *(volatile uint32_t *)(uintptr_t)(A + 0x54);
    return (blk >= 0x80000000 && blk < 0x84000000) ? blk : 0;
}

// EARLY BEND (helmet fix): the owner saw the helmet float - it is placed from the head
// bone during the anim update, before the draw-time bend. FUN_00097410 = the character
// bone-hierarchy pass (hw91 read-watch on bone 18: 0x97796/0x9789a + its 4x4 helper
// 0x9c940), called from 0x91ed5 / 0x91ee7. Those two calls are re-pointed to a wrapper:
// run the original, then bend BOTH of the clone's double-buffered arrays ([blk+0x50],
// [blk+0x54]) - the cache makes an unchanged buffer a no-op. Everything downstream
// (attachments, skin upload) then sees the bent pose.
// ARM SURVEY (owner 20261129: "add the upper body rig reload animation from the enemies ... and the shotgunner upper
// body firing animation each time a player fires any type of shotgun"). Earlier clip hunts (NOTES "PARTNER MODEL
// ANIMATIONS") found no reload or pump CLIP: soldiers duck to reload (7bfe8a91, a still pose) and no anim call follows a
// shotgun shot. Before building, measure whether the soldiers' ARMS move at all: each frame after the bone pass, every
// soldier's magazine ([W+0xF4]+0x18) is watched; a drop = a shot, a rise = a reload. For 1.5 s after the event the hand
// bones (23, 24 of the 25-bone rig, model space) are compared with their place at the event; the summary is logged and
// the first shotgun shots / reloads are saved to port\arm_survey.bin ({u32 tag, u32 body, u32 wtype, u32 frame,
// 25 x 16 floats} per frame; tag 1 = shot, 2 = reload) for a possible replay on the partner's upper body. Log only;
// OFF by default (the shotgun clip is recorded: clone_sgfire.inc); COOP_ARM_SURVEY=1 = on.

ArmWin g_arm[16];
// THE OUT POSE'S ARMS (owner 20261207: "the upper body is still in aiming pose" -> "Relax the arms"): the death clip's late
// frames lie on the back with both hands up by the face (o14: the same with our hold pose off; a real victim is a ragdoll
// by then, sk3). After the bone pass of a posed model, each arm - shoulder 19 / 20, elbow 21 / 22, hand 23 / 24 of the 25-bone
// rig (dump: clavicles 16 / 17, chest 11, pelvis 1) - swings as one rigid piece about its shoulder to lie along the body
// toward the hips, a little outward; weight 0 -> 1 over the second half of the fall. Model space bone matrices (rows = axes, row 3 = position).
// A pass the game did not redo (the arrays still hold our result) is skipped - no double turn. COOP_OUT_POSE_ARMS=0 = off.
// turn bones list[] (rows; positions about the pivot, except the pivot bone itself) so that unit vector a points along
// unit vector b, by w of the angle
static void out_turn(float (*m)[16], const float a[3], const float b[3], const float pivot[3], const int *list, int n, int pivot_bone, float w)
{
    float ax[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    float sn = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]), cs = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    if (!(sn > 1e-4f)) return;
    for (int k = 0; k < 3; k++) ax[k] /= sn;
    float ang = atan2f(sn, cs) * w, c = cosf(ang), s1 = sinf(ang), t1 = 1.0f - c;
    float R[3][3] = {{c + t1 * ax[0] * ax[0], t1 * ax[0] * ax[1] - s1 * ax[2], t1 * ax[0] * ax[2] + s1 * ax[1]},
                     {t1 * ax[0] * ax[1] + s1 * ax[2], c + t1 * ax[1] * ax[1], t1 * ax[1] * ax[2] - s1 * ax[0]},
                     {t1 * ax[0] * ax[2] - s1 * ax[1], t1 * ax[1] * ax[2] + s1 * ax[0], c + t1 * ax[2] * ax[2]}};
    auto rot = [&](float *v) { float r[3]; for (int i = 0; i < 3; i++) r[i] = R[i][0] * v[0] + R[i][1] * v[1] + R[i][2] * v[2]; v[0] = r[0]; v[1] = r[1]; v[2] = r[2]; };
    float p0[3] = {pivot[0], pivot[1], pivot[2]};
    for (int i = 0; i < n; i++) {
        int bb = list[i];
        for (int r = 0; r < 3; r++) rot(&m[bb][4 * r]);
        if (bb != pivot_bone) { float d[3] = {m[bb][12] - p0[0], m[bb][13] - p0[1], m[bb][14] - p0[2]}; rot(d); for (int k = 0; k < 3; k++) m[bb][12 + k] = p0[k] + d[k]; }
    }
}
static void out_relax_arm(float (*m)[16], int sh, int el, int ha, float w)
{
    const float *S = &m[sh][12], *C = &m[11][12], *P = &m[1][12];
    float v0[3] = {m[ha][12] - S[0], m[ha][13] - S[1], m[ha][14] - S[2]};
    float down[3] = {P[0] - C[0], P[1] - C[1], P[2] - C[2]};
    float dl = sqrtf(down[0] * down[0] + down[1] * down[1] + down[2] * down[2]), l0 = sqrtf(v0[0] * v0[0] + v0[1] * v0[1] + v0[2] * v0[2]);
    if (!(dl > 1e-3f) || !(l0 > 1e-3f)) return;
    for (int k = 0; k < 3; k++) { down[k] /= dl; v0[k] /= l0; }
    float out[3] = {S[0] - C[0], S[1] - C[1], S[2] - C[2]};
    float od = out[0] * down[0] + out[1] * down[1] + out[2] * down[2];
    for (int k = 0; k < 3; k++) out[k] -= od * down[k];
    float ol = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    float tgt[3];
    for (int k = 0; k < 3; k++) tgt[k] = down[k] + (ol > 1e-3f ? 0.3f * out[k] / ol : 0.0f);
    float tl = sqrtf(tgt[0] * tgt[0] + tgt[1] * tgt[1] + tgt[2] * tgt[2]);
    for (int k = 0; k < 3; k++) tgt[k] /= tl;
    float s0[3] = {S[0], S[1], S[2]};
    const int whole[3] = {sh, el, ha};
    out_turn(m, v0, tgt, s0, whole, 3, sh, w);             // the whole arm along the body
    // then the elbow nearly straight (o15: the clip's sharp bend left the forearm pointing up from the hip): the forearm and
    // hand turn about the elbow to continue the upper arm, 15 % of the bend kept
    float E[3] = {m[el][12], m[el][13], m[el][14]};
    float u[3] = {E[0] - s0[0], E[1] - s0[1], E[2] - s0[2]}, f[3] = {m[ha][12] - E[0], m[ha][13] - E[1], m[ha][14] - E[2]};
    float ul = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (!(ul > 1e-3f) || !(fl > 1e-3f)) return;
    for (int k = 0; k < 3; k++) { u[k] /= ul; f[k] /= fl; }
    const int fore[2] = {el, ha};
    out_turn(m, f, u, E, fore, 2, el, 0.85f * w);
}
static void coop_out_relax_arms(uint32_t blk)
{
    int which = blk == g_out_pose_blk[0] ? 0 : blk == g_out_pose_blk[1] ? 1 : -1;
    if (which < 0 || !blk) return;
    if (g_out_face_state[which] == 1) {   // the clip's first bone pass: its hips' facing vs the crouch's
        uint32_t ch = 0, a50 = 0; coop_safe_copy(&ch, blk + 0x10, 4); coop_safe_copy(&a50, blk + 0x50, 4);
        float y1 = bone_yaw(a50, 1);
        if (ch == 0xBD41C9DFu && y1 < 999.0f) {
            float d = g_out_yaw0[which] - y1;
            while (d > 180.0f) d -= 360.0f;
            while (d < -180.0f) d += 360.0f;
            static int fs = -1; if (fs < 0) { char e[8] = {0}; fs = !(GetEnvironmentVariableA("COOP_OUT_POSE_FACE", e, sizeof e) && e[0] == '0'); }
            g_out_face_d[which] = fs ? d : 0.0f;
            g_out_face_state[which] = 2;
            logf("coop: out pose: hips facing - crouch %.0f, the clip's first frame %.0f (model space) -> turn %.0f", g_out_yaw0[which], y1, g_out_face_d[which]);
        }
    }
    static int blend_ms = -1;
    if (blend_ms < 0) { char e[16] = {0}; blend_ms = GetEnvironmentVariableA("COOP_OUT_POSE_BLEND", e, sizeof e) ? atoi(e) : 500; if (blend_ms < 0) blend_ms = 0; }
    float bw = 1.0f;   // the clip's share
    if (g_out_crouch_ok[which] && blend_ms > 0) {
        float x = (float)(GetTickCount64() - g_out_start_ms[which]) / (float)blend_ms;
        bw = x >= 1.0f ? 1.0f : x <= 0.0f ? 0.0f : x * x * (3.0f - 2.0f * x);
    }
    float w = g_out_relax_w[which];
    if (!(w > 0.0f) && !(bw < 1.0f)) return;
    static float last[2][2][6];   // per model, per array: our last hands (23, 24) - an untouched array still holds them
    uint32_t arr[2] = {0, 0};
    coop_safe_copy(&arr[0], blk + 0x50, 4); coop_safe_copy(&arr[1], blk + 0x54, 4);
    for (int a = 0; a < 2; a++) {
        uint32_t A = arr[a];
        if (A < 0x80000000 || A >= 0x84000000 || (a == 1 && A == arr[0])) continue;
        float (*m)[16] = (float (*)[16])(uintptr_t)A;
        float *L = last[which][a];
        if (m[23][12] == L[0] && m[23][13] == L[1] && m[23][14] == L[2] && m[24][12] == L[3] && m[24][13] == L[4] && m[24][14] == L[5]) continue;
        if (bw < 1.0f) {   // the crossfade from the kept crouch
            // the crouch turned back (o21: with -d the crouch swung ~90 deg sideways during the fade; the model's facing and these
            // model-space yaws turn opposite ways)
            static float sgn = 0.0f; if (sgn == 0.0f) { char e[8] = {0}; sgn = GetEnvironmentVariableA("COOP_OUT_POSE_BACKSIGN", e, sizeof e) ? (float)atof(e) : 1.0f; }
            float a = g_out_face_state[which] >= 3 ? sgn * g_out_face_d[which] * 0.0174532925f : 0.0f;
            float ca = cosf(a), sa = sinf(a);
            const float *c1 = &g_out_crouch[which][1][12];   // about the crouch's hips
            for (int bn = 0; bn < 25; bn++) {
                float c[16]; memcpy(c, g_out_crouch[which][bn], sizeof c);
                for (int r = 0; r < 4; r++) {
                    float x = c[4 * r], z = c[4 * r + 2];
                    if (r == 3) { x -= c1[0]; z -= c1[2]; }
                    float nx = x * ca + z * sa, nz = -x * sa + z * ca;
                    if (r == 3) { nx += c1[0]; nz += c1[2]; }
                    c[4 * r] = nx; c[4 * r + 2] = nz;
                }
                float *d = m[bn];
                for (int k = 0; k < 16; k++) d[k] = c[k] + (d[k] - c[k]) * bw;
                // re-orthonormalise the axes (rows 0, 1; row 2 = row 0 x row 1, keeping its sign)
                float *r0 = d, *r1 = d + 4, *r2 = d + 8;
                float l0 = sqrtf(r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2]);
                if (l0 > 1e-6f) for (int k = 0; k < 3; k++) r0[k] /= l0;
                float dp = r0[0] * r1[0] + r0[1] * r1[1] + r0[2] * r1[2];
                for (int k = 0; k < 3; k++) r1[k] -= dp * r0[k];
                float l1 = sqrtf(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]);
                if (l1 > 1e-6f) for (int k = 0; k < 3; k++) r1[k] /= l1;
                float cx[3] = {r0[1] * r1[2] - r0[2] * r1[1], r0[2] * r1[0] - r0[0] * r1[2], r0[0] * r1[1] - r0[1] * r1[0]};
                float sg = cx[0] * r2[0] + cx[1] * r2[1] + cx[2] * r2[2] < 0.0f ? -1.0f : 1.0f;
                for (int k = 0; k < 3; k++) r2[k] = sg * cx[k];
            }
        }
        if (w > 0.0f) {
            out_relax_arm(m, 19, 21, 23, w);
            out_relax_arm(m, 20, 22, 24, w);
        }
        L[0] = m[23][12]; L[1] = m[23][13]; L[2] = m[23][14]; L[3] = m[24][12]; L[4] = m[24][13]; L[5] = m[24][14];
        static int rl;
        if (rl++ < 6) logf("coop: out pose: arms relaxed on %s (array %08x, weight %.2f) - hands now %.2f / %.2f m off the model floor",
                           which ? "our self model" : "the clone", A, w, m[23][13], m[24][13]);
    }
}
extern "C" void coop_after_bonepass(void)
{
    {   // the OUT pose's arms (a posed model's block = ESI of this pass)
        uint32_t esi_blk = ((const uint32_t *)_AddressOfReturnAddress())[2];
        if (esi_blk && (esi_blk == g_out_pose_blk[0] || esi_blk == g_out_pose_blk[1])) coop_out_relax_arms(esi_blk);
    }
    {   // the clone's bone passes, counted for the "sprint state" log line (a frozen model shows 0)
        uint32_t cb = coop_clone_anim_block();
        uint32_t esi_blk = ((const uint32_t *)_AddressOfReturnAddress())[2];   // pushad above our return address: EDI, ESI (= the block)
        extern volatile uint32_t g_sc_bonepass; if (cb && esi_blk == cb) g_sc_bonepass++;
    }
    coop_reload_survey();
    coop_arm_survey();
    // --rec4-test (drawn-gun hunt): recprobe showed the gun is a separate RIGID object
    // (the body floated, the gun stayed). rec4 (A+0x40; hand height, yawed 90 deg) is the
    // candidate gun frame: lift its WORLD translation (+0x70..+0x78) by 0.5 m right after
    // the bone pass; a saved/bent guard keeps it from accumulating.
    if (g_cfg.rec4_test && g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000) {
        uint32_t A = *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x328);
        uint32_t R4 = (A >= 0x80000000 && A < 0x84000000) ? *(volatile uint32_t *)(uintptr_t)(A + 0x40) : 0;
        if (R4 >= 0x80000000 && R4 < 0x84000000) {
            static float saved_y, bent_y; static int have;
            float cur = *(volatile float *)(uintptr_t)(R4 + 0x74);
            if (!have || cur != bent_y) { saved_y = cur; have = 1; }
            bent_y = saved_y + 0.5f;
            *(volatile float *)(uintptr_t)(R4 + 0x74) = bent_y;
            static uint32_t rn;
            if ((rn++ % 600) == 0) logf("coop: rec4-test: R4 %08x world y %.2f -> %.2f", R4, saved_y, bent_y);
        }
    }
    if (!(g_cfg.skin_bones == 1 && !g_cfg.bend_at_draw)) return;
    uint32_t blk = coop_clone_anim_block();
    if (!blk || !g_clone_ix || g_clone_nb <= 0) return;
    if (g_out_pose_body[0] && g_out_pose_body[0] == g_p10_gdst) return;   // the OUT pose: the death clip alone
    g_bend_bp_calls++;
    float p = coop_bend_pitch();
    // yaw twist = aim yaw - the render root's facing (+0x110 row 2 = model +Z in world;
    // yaw = atan2(x, z), the same convention as the link yaw). Positive = toward model
    // +X (= root row 0, yaw + 90), matching Rodrigues about +Y.
    float tw = 1000.0f, ryaw = 0.0f;                 // 1000 = no twist (aim not live yet)
    if (g_aim_link) {
        // nzfix231 (Naszran): +0x130 is the ROOT BONE's forward (= body x pelvis bone); the
        // Naszran soldier's pelvis is turned 51 deg and tilted 24 deg off the body, so the
        // twist was off by that much. The bones live in the BODY's frame (pose rows
        // +0x70/+0x80/+0x90, the draw's model matrix) -> take the yaw from the body's F row.
        const volatile float *F = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x90);
        if (fabsf(F[0]) + fabsf(F[2]) > 1e-3f) {
            ryaw = 57.2957795f * atan2f(F[0], F[2]);
            static float yofs = 1000.0f;             // diagnostics: COOP_AIM_YAW_OFS=<deg> turns the aim (side-on checks)
            if (yofs > 999.0f) { char e[16] = {0}; yofs = GetEnvironmentVariableA("COOP_AIM_YAW_OFS", e, sizeof e) ? (float)atof(e) : 0.0f; }
            float cy, cp;
            bool conv = coop_converged_aim(&cy, &cp);
            if (conv) g_conv_pitch = cp;
            g_conv_ok = conv;
            tw = (conv ? cy : g_aim_yaw_deg) + yofs - ryaw;        // wanted aim, in MODEL yaw
            while (tw > 180.0f) tw -= 360.0f;
            while (tw < -180.0f) tw += 360.0f;
        }
    }
    g_bend_p = p; g_bend_tw = tw;   // the draw-time safety net re-applies exactly this
    coop_bend_array(*(volatile uint32_t *)(uintptr_t)(blk + 0x50), g_clone_ix, g_clone_nb, p, tw);
    coop_bend_array(*(volatile uint32_t *)(uintptr_t)(blk + 0x54), g_clone_ix, g_clone_nb, p, tw);
    {   // the gun hand in world space (bone 24 through the logic transform: pose rows +0x70, feet +0xA0)
        // -> the origin of the crosshair-point convergence next frame
        uint32_t rbh = *(volatile uint32_t *)(uintptr_t)(blk + 0x50);
        if (rbh >= 0x80000000 && rbh < 0x84000000 && g_clone_nb > 24) {
            const volatile float *h24 = (const volatile float *)(uintptr_t)(rbh + 24 * 0x40);
            const volatile float *P = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x70);
            const volatile float *Fe = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
            for (int k = 0; k < 3; k++) g_hand_world[k] = h24[12] * P[k] + h24[13] * P[4 + k] + h24[14] * P[8 + k] + Fe[k];
            g_hand_ok = 1; g_hand_ms = GetTickCount64();
        }
    }
    {   // COOP_GUN_MARK=1: world points for on-screen markers (ground-truth check of the gun axis)
        static int gm = -1;
        if (gm < 0) { char e[8] = {0}; gm = GetEnvironmentVariableA("COOP_GUN_MARK", e, sizeof e) && e[0] == '1'; }
        uint32_t rb = *(volatile uint32_t *)(uintptr_t)(blk + 0x50);
        if (gm && rb >= 0x80000000 && rb < 0x84000000) {
            const volatile float *R = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x110);   // root rows L U F T
            const volatile float *b24 = (const volatile float *)(uintptr_t)(rb + 24 * 0x40);
            const volatile float *b11 = (const volatile float *)(uintptr_t)(rb + 11 * 0x40);
            // mark179: +0x110 = the ROOT bone's world matrix (origin at the hips, 0.94 m up);
            // model bones have the feet at the origin -> origin = T - 0.94 * U row
            auto w = [&](float x, float y, float z, volatile float *o) {
                for (int k = 0; k < 3; k++) o[k] = x * R[k] + (y - 0.94f) * R[4 + k] + z * R[8 + k] + R[12 + k];
            };
            float gx = b24[0] + g_gun_k1 * b24[4] + g_gun_k2 * b24[8], gy = b24[1] + g_gun_k1 * b24[5] + g_gun_k2 * b24[9],
                  gz = b24[2] + g_gun_k1 * b24[6] + g_gun_k2 * b24[10];   // same axis as the bend
            w(b24[12], b24[13], b24[14], &g_gunmark[0]);
            w(b24[12] + 0.7f * gx, b24[13] + 0.7f * gy, b24[14] + 0.7f * gz, &g_gunmark[3]);
            {   // blue = the same hand through the LOGIC transform (pose rows +0x70 + feet +0xA0)
                const volatile float *P = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x70);
                const volatile float *Fe = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
                for (int k = 0; k < 3; k++) g_gunmark[9 + k] = b24[12] * P[k] + b24[13] * P[4 + k] + b24[14] * P[8 + k] + Fe[k];
            }
            static float yofs2 = 1000.0f;
            if (yofs2 > 999.0f) { char e[16] = {0}; yofs2 = GetEnvironmentVariableA("COOP_AIM_YAW_OFS", e, sizeof e) ? (float)atof(e) : 0.0f; }
            float ay = (tw < 999.0f ? tw + ryaw : g_aim_yaw_deg + yofs2) * 0.0174532925f, ap = p * 0.0174532925f;   // the bend's own target (converged aim in co-op)
            g_gunmark[6] = g_gunmark[0] + 0.7f * sinf(ay) * cosf(ap);
            g_gunmark[7] = g_gunmark[1] - 0.7f * sinf(ap);
            g_gunmark[8] = g_gunmark[2] + 0.7f * cosf(ay) * cosf(ap);
            g_gunmark_on = 1;
            {   // COOP_GUN_CAL=1: log the clone draw's model->clip rows + bone 24 (model space) once a
                // second - with the drawn muzzle/grip pixels read off a frame, solve the barrel axis
                static int cal = -1; static uint64_t lc;
                if (cal < 0) { char e[8] = {0}; cal = GetEnvironmentVariableA("COOP_GUN_CAL", e, sizeof e) && e[0] == '1'; }
                static uint32_t lfr = 0xFFFFFFFF;
                uint32_t fr = g_frame_count.load();
                (void)lc;
                if (cal && g_clone_mvp_ok && (fr % 60) == 59 && fr != lfr) {   // the bone pass of the frame that is captured next
                    lfr = fr;
                    logf("coop: guncal: frame %u mvp %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f | b24 %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f",
                         g_frame_count.load(),
                         g_clone_mvp[0], g_clone_mvp[1], g_clone_mvp[2], g_clone_mvp[3], g_clone_mvp[4], g_clone_mvp[5], g_clone_mvp[6], g_clone_mvp[7],
                         g_clone_mvp[8], g_clone_mvp[9], g_clone_mvp[10], g_clone_mvp[11], g_clone_mvp[12], g_clone_mvp[13], g_clone_mvp[14], g_clone_mvp[15],
                         b24[0], b24[1], b24[2], b24[4], b24[5], b24[6], b24[8], b24[9], b24[10], b24[12], b24[13], b24[14]);
                }
            }
            {   // model-space copies (projected with the clone draw's own model->clip matrix)
                float my = (tw < 999.0f ? tw : 0.0f) * 0.0174532925f, mp = p * 0.0174532925f;
                float hm[3] = {b24[12], b24[13], b24[14]};
                for (int k = 0; k < 3; k++) g_gunmodel[k] = hm[k];
                g_gunmodel[3] = hm[0] + 0.7f * gx; g_gunmodel[4] = hm[1] + 0.7f * gy; g_gunmodel[5] = hm[2] + 0.7f * gz;
                g_gunmodel[6] = hm[0] + 0.7f * sinf(my) * cosf(mp); g_gunmodel[7] = hm[1] - 0.7f * sinf(mp);
                g_gunmodel[8] = hm[2] + 0.7f * cosf(my) * cosf(mp);
                g_gunmodel[9] = b11[12]; g_gunmodel[10] = b11[13]; g_gunmodel[11] = b11[14];
                for (int ax = 0; ax < 3; ax++)       // axis probes: +r0 -r0 +r1 -r1 +r2 -r2
                    for (int sg = 0; sg < 2; sg++)
                        for (int k = 0; k < 3; k++)
                            g_gunmodel[12 + 3 * (2 * ax + sg) + k] = hm[k] + (sg ? -0.5f : 0.5f) * b24[4 * ax + k];
            }
            static uint32_t gml;
            if ((gml++ % 120) == 0) {
                const volatile float *Fe = (const volatile float *)(uintptr_t)(g_p10_gdst + 0xA0);
                const volatile float *P = (const volatile float *)(uintptr_t)(g_p10_gdst + 0x70);
                const volatile float *B0 = (const volatile float *)(uintptr_t)rb;
                logf("coop: gunmark: R110 %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f",
                     R[0], R[1], R[2], R[3], R[4], R[5], R[6], R[7], R[8], R[9], R[10], R[11], R[12], R[13], R[14], R[15]);
                logf("coop: gunmark: pose70 %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f | feet %.2f %.2f %.2f | b24 %.2f %.2f %.2f b0 %.2f %.2f %.2f -> hand %.2f %.2f %.2f",
                     P[0], P[1], P[2], P[4], P[5], P[6], P[8], P[9], P[10], Fe[0], Fe[1], Fe[2], b24[12], b24[13], b24[14],
                     B0[12], B0[13], B0[14], g_gunmark[0], g_gunmark[1], g_gunmark[2]);
            }
        }
    }
    static uint32_t n;
    if ((n++ % 120) == 0) logf("coop: bend EARLY (after bone pass): arrays %08x %08x pitch %.1f | aim yaw %.1f root yaw %.1f -> model aim %.1f, gun (model) %.1f, gun pitch anim %.1f",
                               *(volatile uint32_t *)(uintptr_t)(blk + 0x50), *(volatile uint32_t *)(uintptr_t)(blk + 0x54), p,
                               g_aim_yaw_deg, ryaw, tw, g_arm_yaw_model, g_gun_pitch_anim);
}
volatile uint32_t g_bonepass_fn = 0x00097410, g_bonepass_ret;
void coop_thunk_bonepass();
__declspec(naked) void coop_thunk_bonepass()
{
    __asm {
        pop dword ptr [g_bonepass_ret]      // caller's return address; the stack now = its args
        call dword ptr [g_bonepass_fn]      // the original pass, args/regs untouched
        pushfd
        pushad
        call coop_after_bonepass
        popad                               // EAX = the original return value
        popfd
        push dword ptr [g_bonepass_ret]
        ret
    }
}
void install_bonepass_hook(void)
{
    const uint32_t sites[2] = {0x00091ED5, 0x00091EE7};
    g_bonepass_fn = xbe_va(0x00097410);
    for (uint32_t s : sites) {
        uint32_t a = xbe_va(s);
        auto *code = (uint8_t *)(uintptr_t)a;
        int32_t rel; memcpy(&rel, code + 1, 4);
        if (code[0] != 0xE8 || a + 5 + rel != g_bonepass_fn) { logf("coop: bone-pass call %08x mismatch; skipped", s); continue; }
        int32_t nrel = (int32_t)((uintptr_t)coop_thunk_bonepass - (a + 5));
        memcpy(code + 1, &nrel, 4);
        logf("coop: bone-pass call %08x re-pointed to the early-bend wrapper", s);
    }
}

extern "C" void coop_on_skin(void)
{
    uint32_t rec = g_skin_rec;
    if (rec < 0x10000 || rec >= 0x84000000) return;
    // Skin records are a per-FRAME draw-list pool; bone arrays are per character and the
    // clone's are DOUBLE-BUFFERED ([blk+0x50] / [blk+0x54]). The skin hook now learns the
    // clone rig's index table + count (for the early bend) and bends here only in the
    // old draw-time mode (--bend-at-draw) or for the all-soldier test (--skin-bones ffffffff).
    uint32_t rb = *(volatile uint32_t *)(uintptr_t)(rec + 8);
    int nb = *(volatile int8_t *)(uintptr_t)(rec + 0x18);
    uint32_t ix = *(volatile uint32_t *)(uintptr_t)(rec + 0xC);
    uint32_t blk = coop_clone_anim_block();
    bool is_clone = blk && (rb == *(volatile uint32_t *)(uintptr_t)(blk + 0x50) || rb == *(volatile uint32_t *)(uintptr_t)(blk + 0x54));
    // --rec-probe <0|1> (drawn-gun hunt): each soldier draws TWO skin records on one
    // skeleton (+0x1C zero / non-zero). For the clone's record of the chosen kind, point
    // rec+8 at a private copy of the bones shifted +0.8 m up (records are rebuilt every
    // frame; FUN_0016f420 reads rec+8 right after this hook) -> that mesh floats.
    if (is_clone && g_cfg.rec_probe >= 0) {
        uint32_t k1c = *(volatile uint32_t *)(uintptr_t)(rec + 0x1C);
        if ((g_cfg.rec_probe == 0) == (k1c == 0)) {
            static float shifted[66][16];                   // [0] = the idx -1 matrix
            memcpy(shifted, (const void *)(uintptr_t)(rb - 0x40), sizeof shifted);
            for (int b = 0; b < 66; b++) shifted[b][13] += 0.8f;
            *(volatile uint32_t *)(uintptr_t)(rec + 8) = (uint32_t)(uintptr_t)&shifted[1];
            static uint32_t pn;
            if ((pn++ % 300) == 0) logf("coop: rec-probe: clone rec %08x (+1C %08x) bones shifted +0.8 m", rec, k1c);
        }
    }
    if (is_clone && ix >= 0x80000000 && ix < 0x84000000 && nb > 0 && (ix != g_clone_ix || nb != g_clone_nb)) {
        logf("coop: bend: clone rig %s: idx %08x n %d (was %08x n %d; arrays %08x / %08x)", g_clone_ix ? "CHANGED" : "learned",
             ix, nb, g_clone_ix, g_clone_nb,
             *(volatile uint32_t *)(uintptr_t)(blk + 0x50), *(volatile uint32_t *)(uintptr_t)(blk + 0x54));
        g_clone_ix = ix; g_clone_nb = nb;
    }
    // SAFETY NET: bend the clone's array at draw time as well. A no-op when the bone pass
    // already bent it (same inputs); when the clone was animated through another path
    // (no bone-pass call) the pose arrives fresh here and gets the aim bend anyway.
    if (is_clone && g_cfg.skin_bones == 1 && !g_cfg.bend_at_draw && g_clone_ix && ix == g_clone_ix && !(g_out_pose_body[0] && g_out_pose_body[0] == g_p10_gdst)) {
        g_bend_draw_calls++;
        if (coop_bend_array(rb, ix, nb, coop_bend_pitch(), g_bend_tw)) g_bend_draw_fresh++;
    }
    if ((g_cfg.skin_bones == 0xFFFFFFFFu) || (g_cfg.skin_bones == 1 && g_cfg.bend_at_draw && is_clone) ||
        (g_cfg.skin_bones > 1 && g_cfg.skin_bones != 0xFFFFFFFFu && rb == g_cfg.skin_bones))
        coop_bend_array(rb, ix, nb, coop_bend_pitch());
    // --helmet-scan: mark the clone's body draw for draw.cpp (~60 s, live park)
    if (is_clone) { static uint32_t mk; if (++mk > 900) g_coop_skin_mark = 1; }
    if (is_clone && g_gunmark_on) g_coop_skin_mark = 2;   // COOP_GUN_MARK: capture this draw's model->clip rows
    (void)coop_bend_upper;
    static uint32_t seen[8]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == rec) return;
    if (nseen >= 8) return;
    seen[nseen++] = rec;
    uint32_t bones = *(volatile uint32_t *)(uintptr_t)(rec + 8);
    uint32_t idx = *(volatile uint32_t *)(uintptr_t)(rec + 0xC);
    int n = *(volatile int8_t *)(uintptr_t)(rec + 0x18);
    uint32_t cloneA = (g_p10_gdst >= 0x80000000 && g_p10_gdst < 0x84000000)
        ? *(volatile uint32_t *)(uintptr_t)(g_p10_gdst + 0x328) : 0;
    logf("coop: skin rec %08x: w0 %08x w1 %08x bones %08x idx %08x n %d +10 %08x +14 %08x +1C %08x | clone body %08x A %08x pos %.1f %.1f %.1f",
         rec, *(volatile uint32_t *)(uintptr_t)rec, *(volatile uint32_t *)(uintptr_t)(rec + 4), bones, idx, n,
         *(volatile uint32_t *)(uintptr_t)(rec + 0x10), *(volatile uint32_t *)(uintptr_t)(rec + 0x14),
         *(volatile uint32_t *)(uintptr_t)(rec + 0x1C), g_p10_gdst, cloneA,
         g_coop_clone_pos[0], g_coop_clone_pos[1], g_coop_clone_pos[2]);
    if (bones < 0x10000 || bones >= 0x84000000 || idx < 0x10000 || idx >= 0x84000000 || n <= 0 || n > 64) return;
    for (int i = 0; i < n; i++) {
        int bi = *(volatile int *)(uintptr_t)(idx + 4 * i);
        // skin82: soldier rig index tables start with -1 = the matrix just BEFORE
        // [rec+8] (FUN_0016f420 multiplies by 0x40 unchecked) - valid
        if (bi < -1 || bi > 128) { logf("coop: skin rec %08x: idx[%d] = %d (odd) - stop", rec, i, bi); break; }
        const volatile float *m = (const volatile float *)(uintptr_t)(bones + bi * 0x40);
        logf("coop: skin rec %08x: [%2d] bone %2d t %+8.2f %+8.2f %+8.2f  X %+.2f %+.2f %+.2f  Y %+.2f %+.2f %+.2f",
             rec, i, bi, m[12], m[13], m[14], m[0], m[1], m[2], m[4], m[5], m[6]);
    }
}
void coop_thunk_skin();
__declspec(naked) void coop_thunk_skin()
{
    __asm {
        mov dword ptr [g_skin_rec], eax
        pushfd
        pushad
        call coop_on_skin
        popad
        popfd
        push ebp
        mov ebp, esp
        and esp, 0FFFFFFF0h
        jmp dword ptr [g_skin_resume]
    }
}

// ---- HIT SYNC (owner: "the joiner shares his hits to the host": walls, enemies,
// destructibles). hit114: FUN_001e2b90 never runs for these guns (fire type 0); the
// real shot = FUN_001dbd50(shot ctx) (probe: 23 calls in a 1.5 s burst, only while
// firing; ctx[1] = W, ctx[3] = stats: [0] pellets, [5] range). Per pellet: origin =
// the shooter transform's position, then 0x1DC008 CALL FUN_001cef40(&origin) (EDI =
// &dir, ESI = ctx, DL = player flag, RET 4) adds the spread and writes the unit dir;
// the raycast + damage + impacts follow (player branch FUN_001ca170 / 001db7b0, NPC
// branch FUN_001daff0 / 001d8d50). That CALL is re-pointed to a wrapper: after the
// original, PLAYER pellets are queued for the network (origin + dir) and CLONE pellets
// are overwritten with the next ray received from the other machine, so the clone's
// bullets on this side fly exactly where the remote player's real bullets flew.
volatile uint32_t g_pel_org, g_pel_dir, g_pel_ctx, g_pel_fn;
extern "C" void coop_on_pellet(void);
__declspec(naked) void coop_thunk_pellet()
{
    __asm {
        push dword ptr [esp + 4]            // re-push &origin
        call dword ptr [g_pel_fn]           // FUN_001cef40 (RET 4 pops the copy)
        pushad
        mov eax, dword ptr [esp + 0x20 + 4] // &origin (our caller's arg)
        mov dword ptr [g_pel_org], eax
        mov dword ptr [g_pel_dir], edi
        mov dword ptr [g_pel_ctx], esi
        call coop_on_pellet
        popad
        ret 4
    }
}
// HIT-RATE COUNTER (owner 20261118: "the joiner's enemies fire at the player but sometimes miss more than the host";
// log only, host). Every enemy pellet (the pellet hook) is counted against the shooter's current target (brain +0x2A8
// = registry index, compared with the host player's / the clone's +0x378); every enemy bullet that damages the host
// player (coop_on_player_damage) or the clone (coop_on_pawn_damage) is a hit. Split by the target MOVING (> 1 m/s)
// or STILL at that moment. "coop: hit rate: ..." every 30 s and at the window close. COOP_HITRATE=0 = off.

HrTarget g_hr_t[2];                         // 0 = the host player, 1 = the joiner (the clone)
uint32_t g_hr_shots[2][2], g_hr_hits[2][2]; // [target][moving]
uint32_t g_hr_other; uint64_t g_hr_log_ms; int g_hr_on = -1;
// is this sound loaded on this PC? (both of FUN_00169960's dictionaries)
bool coop_sound_loaded(uint32_t sys, uint32_t lo, uint32_t hi)
{
    if (!lo && !hi) return false;
    uint32_t bl = 0;
    if (!coop_safe_copy(&bl, sys + 0x3450, 4) || bl < 0x80000000 || bl >= 0x84000000) return false;
    if (!g_slk_fn) g_slk_fn = xbe_va(0x00017FC0);
    for (int k = 0; k < 2; k++) {
        uint32_t dict = 0;
        if (!coop_safe_copy(&dict, bl + (k ? 0xC : 0x8), 4) || dict < 0x80000000 || dict >= 0x84000000) continue;
        g_slk_dict = dict; g_slk_lo = lo; g_slk_hi = hi; g_slk_ret = 0;
        coop_thunk_soundlookup();
        if (g_slk_ret) return true;
    }
    return false;
}
bool coop_gun_sounds(uint32_t W, uint32_t out[4])   // {enemy lo, hi, first-person lo, hi}
{
    uint32_t def = 0, d10 = 0;
    if (W < 0x80000000 || W >= 0x84000000 || !coop_safe_copy(&def, W + 0xE8, 4) || def < 0x80000000 || def >= 0x84000000) return false;
    if (!coop_safe_copy(&d10, def + 0x10, 4) || d10 < 0x80000000 || d10 >= 0x84000000) return false;
    return coop_safe_copy(out, d10 + 0x8, 16);
}
uint32_t enemy_slots(uint32_t out[16]);
void coop_partner_fp_sound(uint32_t W, uint32_t owner, uint64_t now)
{
    static int mode = -1;
    // OFF by default (20261129, the sound RE): FUN_00169960 and the def's "+0x8 / +0xC" pair are the MUZZLE EFFECT (records
    // MZ_A_*: flash, smoke), not the shot sound - repointing them took the M60's muzzle flash away (owner on -115).
    if (mode < 0) { char e[8] = {0}; mode = GetEnvironmentVariableA("COOP_PARTNER_FPSOUND", e, sizeof e) ? atoi(e) : 0; }
    if (!mode) return;
    {   // -116 (owner two-PC play 20261129 on -115: "the M60 doesn't use its muzzle flash and sound anymore - the recent sound
        // fix affects other weapons"): the M60 (mission 6 type 10, no enemy carries it) had its enemy sound repointed too,
        // although it sounded before. Only SHOTGUNS (a round of more than one pellet - the Remington) are touched now.
        uint32_t ctx = 0, st = 0, pel = 1;
        if (coop_safe_copy(&ctx, W + 0xF4, 4) && ctx >= 0x80000000 && ctx < 0x84000000 && coop_safe_copy(&st, ctx + 0xC, 4) &&
            st >= 0x80000000 && st < 0x84000000) coop_safe_copy(&pel, st, 4);
        if (!(pel > 1 && pel <= 64)) return;
    }
    static uint64_t last;
    if (last && now - last < 40) return;   // the other pellets of the same round
    last = now;
    uint32_t sys = *(volatile uint32_t *)(uintptr_t)0x2D1990;
    if (sys < 0x80000000 || sys >= 0x84000000) return;
    sys += 0x65690;
    coop_snd_dump(sys);
    uint8_t sil = 0;
    coop_safe_copy(&sil, W + 0x108, 1);
    uint32_t snd[4] = {0, 0, 0, 0};
    if (!coop_gun_sounds(W, snd)) return;
    if (sil && mode != 3) return;   // silenced: the enemies' fire code plays the generic silenced shot (6FFEB760 97319935) for any gun (=3: tests, ignore it)
    int wt = weapon_type(W);
    uint32_t lo = 0, hi = 0; const char *what = nullptr;
    // owner two-PC play 20261129 on -109: still silent, and no line logged - (1) found the Remington's enemy sound loaded.
    // The enemies' sound routine FUN_001db860 (and the player branch of FUN_001dbd50) leave ONE gun out: def hash
    // B8230000 54461524 never plays its shot sound there. For that gun the enemy sound is played here.
    uint32_t defh[2] = {0, 0}, defp = 0;
    if (coop_safe_copy(&defp, W + 0xE8, 4) && defp >= 0x80000000 && defp < 0x84000000) coop_safe_copy(defh, defp, 8);
    const bool npc_mute = defh[0] == 0xB8230000u && defh[1] == 0x54461524u;
    // -110 (owner on -109: still silent; the lookup called the Remington's enemy sound "loaded" - a name the game knows is not
    // a sound it can play). Decided by what is certain to sound instead: (1) an enemy of this level holds this gun ->
    // the game plays it; (2) OUR player holds the same gun -> its first-person sound is in memory on this PC; (3) else the
    // enemy sound of a gun the enemies here carry (a shotgun first) - those are fired all the time, so they are loaded.
    uint32_t ctrl = g_coop_last_ctrl, me = 0, myW = 0, mydef = 0;
    if (ctrl >= 0x10000 && ctrl < 0x84000000) coop_safe_copy(&me, ctrl + 0x8C, 4);
    if (me >= 0x80000000 && me < 0x84000000 && coop_safe_copy(&myW, me + 0x278 + 0x28, 4) && myW >= 0x80000000 && myW < 0x84000000) coop_safe_copy(&mydef, myW + 0xE8, 4);
    const bool same_gun = mydef && mydef == defp;
    static uint32_t key, flo, fhi; static bool fsg; static uint64_t scan_ms, seen;
    if (key != owner) { key = owner; flo = fhi = 0; fsg = false; scan_ms = 0; seen = 0; }
    if (now - scan_ms > 2000) {
        scan_ms = now;
        uint32_t sl[16]; uint32_t n = enemy_slots(sl);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t bb = sl[i], Wb = 0, sb[4];
            if (!bb || bb == owner || coop_is_self(bb) || !coop_safe_copy(&Wb, bb + 0x278 + 0x28, 4) || !coop_gun_sounds(Wb, sb)) continue;
            int t = weapon_type(Wb);
            if (t >= 0 && t < 64) seen |= 1ull << t;
            // -114 (owner on -113: still silent): the first candidate in mission 6 was weapon type 2 = def B8230000 54461524,
            // the ONE gun whose enemy shot sound the game never plays (FUN_001db860 skips it) - the Remington got pointed at
            // a sound nobody plays. That gun never lends its sound.
            uint32_t dpb = 0, dh[2] = {0, 0};
            if (coop_safe_copy(&dpb, Wb + 0xE8, 4) && dpb >= 0x80000000 && dpb < 0x84000000) coop_safe_copy(dh, dpb, 8);
            if (dh[0] == 0xB8230000u && dh[1] == 0x54461524u) continue;
            uint32_t ctx = 0, st = 0, pel = 1;
            if (coop_safe_copy(&ctx, Wb + 0xF4, 4) && ctx >= 0x80000000 && ctx < 0x84000000 && coop_safe_copy(&st, ctx + 0xC, 4) &&
                st >= 0x80000000 && st < 0x84000000) coop_safe_copy(&pel, st, 4);
            bool sg = pel > 1 && pel <= 64;
            if ((sb[0] || sb[1]) && (!flo || (sg && !fsg))) {
                if (flo != sb[0] || fhi != sb[1]) { static uint32_t cl; if (cl++ < 8) logf("coop: partner gun sound: lending candidate - an enemy's weapon type %d (def %08x %08x%s), enemy shot sound %08x %08x", t, dh[0], dh[1], sg ? ", a shotgun" : "", sb[0], sb[1]); }
                flo = sb[0]; fhi = sb[1]; fsg = sg;
            }
        }
    }
    {   static uint32_t dl; static int dl_wt = -1000;
        if (dl < 16 && wt != dl_wt) { dl++; dl_wt = wt;
            logf("coop: partner gun sound: weapon type %d def %08x %08x | enemy sound %08x %08x | first-person %08x %08x | an enemy here holds it: %s, we hold it: %s%s",
                 wt, defh[0], defh[1], snd[0], snd[1], snd[2], snd[3], (wt >= 0 && wt < 64 && ((seen >> wt) & 1)) ? "yes" : "no",
                 same_gun ? "yes" : "no", sil ? " (silenced)" : ""); } }
    (void)npc_mute;
    if (wt >= 0 && wt < 64 && ((seen >> wt) & 1) && !npc_mute) return;   // (1)
    if (same_gun && (snd[2] || snd[3])) { lo = snd[2]; hi = snd[3]; what = "its own first-person"; }   // (2)
    else if (flo) { lo = flo; hi = fhi; what = fsg ? "an enemy shotgun's" : "an enemy gun's"; }       // (3)
    else {
        static uint32_t ln0; if (ln0++ < 6) logf("coop: partner gun sound: weapon type %d - no enemy gun in sight to borrow a sound from yet", wt);
        return;
    }
    // -113 (owner on -112: "the remington still had no sound"; the local test showed our own FUN_00169960 request QUEUED
    // (+0x3458 0 -> 1) yet nothing was heard): we no longer play anything ourselves. The partner's model fires through the
    // enemies' fire code, whose FUN_001db860 plays the gun's ENEMY sound pair ([[W+0xE8]+0x10] +0x8 / +0xC) - and that is
    // heard for every gun an enemy carries. So on this PC the partner's gun's enemy pair is pointed at a sound that is
    // here: our own copy of the gun's first-person pair (2) or an enemy-carried gun's enemy pair (3); the game then plays
    // it the way it plays every enemy shot. Our own copy of the same gun shoots through the player branch (+0x10 / +0x14):
    // unaffected. (The first round may still be silent - the fire code may have played before this pellet.)
    uint32_t d10 = 0, cur[2] = {0, 0};
    if (!coop_safe_copy(&d10, defp + 0x10, 4) || d10 < 0x80000000 || d10 >= 0x84000000 || !coop_safe_copy(cur, d10 + 0x8, 8)) return;
    {   // VOICE WATCH (diagnostics): the sound's record (the lookup FUN_00169960 makes) - coop_voice_watch then looks for a
        // voice slot that takes it in the next 1.5 s (did the game PLAY it, or never ask / drop it)
        extern volatile uint32_t g_vw_rec, g_vw_sys, g_vw_round, g_vw_emit; extern volatile uint64_t g_vw_until;
        if (coop_sound_loaded(sys, lo, hi)) { g_vw_rec = g_slk_ret; g_vw_sys = sys; g_vw_emit = owner; g_vw_until = now + 1500; g_vw_round++; }
    }
    if (mode == 4) {   // tests: our own play call (class 0) instead of the slot
        if (!g_fps_fn) g_fps_fn = xbe_va(0x00169960);
        g_fps_esi = sys; g_fps_lo = lo; g_fps_hi = hi; g_fps_obj = owner;
        coop_thunk_fpsound();
        return;
    }
    if (cur[0] == lo && cur[1] == hi) return;
    *(volatile uint32_t *)(uintptr_t)(d10 + 0x8) = lo;
    *(volatile uint32_t *)(uintptr_t)(d10 + 0xC) = hi;
    static uint32_t ln;
    if (ln++ < 12) logf("coop: partner gun sound: weapon type %d (no enemy here holds it): its enemy shot sound %08x %08x -> %s firing sound %08x %08x (the game plays it)%s",
                        wt, cur[0], cur[1], what, lo, hi, sil ? " (silenced)" : "");
}
// ONE SHOT (local watch, -120): the trigger takes its "time left" from the Remington's stats +0x20 = 1.0 s (an enemy rifle:
// 0.06), so the borrowed rifle definition re-fired every 0.045 s for a whole second - a burst per Remington round. The
// emitter we set up is held to one shot: time left (+0x64) clamped to 0.02 s while it plays (state 3 / 4).
void coop_partner_shot_one(void)
{
    uint32_t em = g_pss_setup_em, stt = 0; float tl = 0.0f;
    if (!em || !coop_safe_copy(&stt, em + 0x5C, 4) || (stt != 3 && stt != 4) || !coop_safe_copy(&tl, em + 0x64, 4)) return;
    if (tl > 0.02f) *(volatile float *)(uintptr_t)(em + 0x64) = 0.02f;
}
void coop_emitter_watch(void)
{
    static uint32_t last[6]; static int nl;
    static int cap = -1; if (cap < 0) { char e[8] = {0}; cap = GetEnvironmentVariableA("COOP_EW_ALL", e, sizeof e) && e[0] == '1' ? 400 : 40; }
    if (!g_ew_em || GetTickCount64() > g_ew_until || nl >= cap) return;
    uint32_t v[6] = {0};   // +0x58 def, +0x5C state, +0x64 time left, +0x68 refire timer, +0x78 (bytes 79 / 7C flags), +0x10 x
    coop_safe_copy(&v[0], g_ew_em + 0x58, 4); coop_safe_copy(&v[1], g_ew_em + 0x5C, 4); coop_safe_copy(&v[2], g_ew_em + 0x64, 4);
    coop_safe_copy(&v[3], g_ew_em + 0x68, 4); coop_safe_copy(&v[4], g_ew_em + 0x78, 4); coop_safe_copy(&v[5], g_ew_em + 0x7C, 4);
    if (!memcmp(v, last, sizeof v)) return;
    memcpy(last, v, sizeof v); nl++;
    float tl, rt; memcpy(&tl, &v[2], 4); memcpy(&rt, &v[3], 4);
    logf("coop: partner shot sound: emitter %08x - def %08x state %u time left %.3f refire %.3f flags79 %02x flag7c %02x",
         g_ew_em, v[0], v[1], tl, rt, (v[4] >> 8) & 0xFF, v[5] & 0xFF);
}
void coop_reload_anim_step(void);
volatile uint32_t g_loop_em; volatile uint64_t g_loop_ms;   // the partner gun's looping emitter and its last round
void coop_partner_shot_restore(void)
{
    coop_reload_anim_step();
    if (g_loop_em) {   // the game (re)starts a looping sound right AFTER the round's pellets: stretch it here, the tick after
        uint64_t nw = GetTickCount64();
        if (nw - g_loop_ms > 150) g_loop_em = 0;
        else {
            static float lmin = -1.0f;
            if (lmin < 0.0f) { char e[16] = {0}; lmin = (GetEnvironmentVariableA("COOP_PARTNER_LOOP_MS", e, sizeof e) ? (float)atof(e) : 200.0f) / 1000.0f; }
            uint32_t em = g_loop_em, stt = 0; float tl = 0.0f; uint8_t fl7c = 0;
            if (coop_safe_copy(&stt, em + 0x5C, 4) && (stt == 3 || stt == 4) && coop_safe_copy(&tl, em + 0x64, 4) && tl < lmin && tl > 0.0f &&
                coop_safe_copy(&fl7c, em + 0x7C, 1)) {
                *(volatile float *)(uintptr_t)(em + 0x64) = lmin;
                g_loop_em = 0;   // once per round
                static uint32_t ll; if (ll++ < 6) logf("coop: partner shot sound: looping sound of emitter %08x kept for %.2f s (was %.3f, state %u)", em, lmin, tl, stt);
            }
        }
    }
    // coop_partner_shot_one();   // owner: "put the real second back to the shotgun" - the Remington keeps its own 1 s
    coop_emitter_watch();
    if (!g_pss_ctx || GetTickCount64() - g_pss_ms < 1) return;
    *(volatile uint32_t *)(uintptr_t)(g_pss_ctx + 0x10) = g_pss_orig;
    g_pss_ctx = 0;
}
volatile uint32_t g_esu_fn, g_esu_em, g_esu_lo, g_esu_hi, g_esu_cls, g_esu_ret;
__declspec(naked) void coop_thunk_emitter_setup()
{
    __asm {
        pushad
        push dword ptr [g_esu_cls]
        push dword ptr [g_esu_hi]
        push dword ptr [g_esu_lo]
        push dword ptr [g_esu_em]
        xor eax, eax                       // the variant pick (FUN_0013d530's fallback index)
        call dword ptr [g_esu_fn]          // FUN_001457c0, RET 0x10
        mov dword ptr [g_esu_ret], eax
        popad
        ret
    }
}
// owner (two-PC play 20261130 on -132): "make the sound waves gun fix work for every levels, in mission 4 the m16 had no
// sound and in mission 1 the glock still had no sound". Local emitter traces (COOP_EW_ALL=1): (1) the M16's definition is a
// LOOPING one (82003a00 'Enemy0_Low'): each partner round starts the loop with 0.059 s to live (stats +0x20) and it is
// stopped 60 ms later - enemies keep it alive by firing steadily, the partner's rounds come in network bursts. (2) mission 1:
// the Glock's emitter set up with the level's pistol definition IS triggered every round (+0x79 = 1) - but no enemy there
// carries a pistol, so its wave (48e00000 a79c7446) is listed in the gun table without its sample being loaded. A loaded
// wave has a row object (class 0028C518, the wave id at +0x10 / +0x14) in memory - coop_wave_loaded looks for it.
bool coop_wave_loaded(uint32_t lo, uint32_t hi)
{
    static uint32_t c_wld, c_lo[48], c_hi[48]; static uint8_t c_ok[48]; static int c_n;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (wld != c_wld) { c_wld = wld; c_n = 0; }
    for (int i = 0; i < c_n; i++) if (c_lo[i] == lo && c_hi[i] == hi) return c_ok[i] != 0;
    bool ok = false;
    static uint8_t b[0x10000];
    for (uint32_t a = 0x80000000u; a < 0x84000000u && !ok; a += 0x10000) {
        if (!coop_safe_copy(b, a, 0x10000)) continue;
        for (int i = 0; i + 32 <= 0x10000; i += 4) {
            const uint32_t *r = (const uint32_t *)(b + i);
            if (r[4] == lo && r[5] == hi && r[2] == 0x0028C518u) { ok = true; break; }
        }
    }
    if (c_n < 48) { c_lo[c_n] = lo; c_hi[c_n] = hi; c_ok[c_n] = ok ? 1 : 0; c_n++; }
    static uint32_t ln;
    if (ln++ < 40) logf("coop: partner shot sound: wave %08x %08x is %s on this level", lo, hi, ok ? "LOADED" : "NOT loaded");
    return ok;
}
// SILENCED SHOTS (owner 20261202 on -153: "the glock sound plays with an explosion echo", then "can we put more silencer sounds
// for all the weapons that can have a silencer"). Each player gun bank (levels/level_NN/fpguns/bg1_xxx.db) has its silenced shot;
// k_file.cpp merges the nine distinct ones into every level's enemy-weapon bank as '<x>S0'. The ids the game gives them (from the
// wave itself, the same on every level) were read from the loaded-wave table (COOP_WAVE_LIST=1, mission 1: the row after a
// wave's id holds its descriptor - checked on GlockE0 / GlockS0 / Pstl0, which the dsound play log confirmed). The partner's
// packet carries its gun's bank (anim bits 16..23 = index here + 1, from the bank the game opened last - k_file.cpp).
static const struct { const char *bank; uint32_t lo, hi; } kFpSil[] = {
    {"bg1_ak1", 0x3B000000u, 0x4F214465u}, {"bg1_ak5", 0x3B000000u, 0x4F214465u},   // AkS0 (the first row of the table: its id sits before the row list)
    {"bg1_as5", 0x1FE00000u, 0x504B0343u}, {"bg1_asr", 0x1FE00000u, 0x504B0343u},   // AsrS0
    {"bg1_bns", 0x17E00000u, 0x92230520u}, {"bg1_m16", 0x17E00000u, 0x92230520u}, {"bg1_m45", 0x17E00000u, 0x92230520u},   // M16S0
    {"bg1_gk1", 0x6B0B8000u, 0x722FC8E4u}, {"bg1_gk5", 0x6B0B8000u, 0x722FC8E4u},   // GlockS0
    {"bg1_mc5", 0xDFE00000u, 0xB81B3BD5u}, {"bg1_mp5", 0xDFE00000u, 0xB81B3BD5u}, {"bg1_sm3", 0xDFE00000u, 0xB81B3BD5u},   // Sm3S0
    {"bg1_mp1", 0x4FE00000u, 0x959C6EDEu},   // Mp1S0
    {"bg1_p90", 0x27E00000u, 0xA4BDCDBDu}, {"bg1_p95", 0x27E00000u, 0xA4BDCDBDu},   // P90S0
    {"bg1_ps5", 0x6FE00000u, 0xA79C9DFFu}, {"bg1_pst", 0x6FE00000u, 0xA79C9DFFu},   // PstS0
    {"bg1_sm5", 0xE7E00000u, 0xB8275746u}, {"bg1_smg", 0xE7E00000u, 0xB8275746u}};  // SmgS0
// our gun's bank for the packet: index + 1, 0 = none / not one with a silenced shot. Owner's -154 log: the partner held the Glock
// while the packet said AK - the game had opened the AK's bank (a gun picked up, not in hand). The bank now follows the gun IN
// HAND (weapon +0xE8 definition hash): the known hashes (the level gun tables), else learned - a bank opened within 3 s after
// a switch to a new gun is that gun's; else the bank opened last if it came after the switch.
static const struct { uint32_t lo, hi; const char *bank; } kGunBank[] = {
    {0x97C60000u, 0x54461272u, "bg1_ak1"}, {0xD7970000u, 0x5446127Au, "bg1_asr"}, {0x3DB80000u, 0x54461523u, "bg1_sm5"},
    {0x80DB8000u, 0x54461523u, "bg1_smg"}, {0x1FFA0000u, 0x54461441u, "bg1_mp1"}, {0x31830000u, 0x54461523u, "bg1_sm3"},
    {0x182C0000u, 0x544614B7u, "bg1_pst"}, {0x79860000u, 0x54461357u, "bg1_gk1"}};
int coop_fp_bank_index(uint32_t W)
{
    extern volatile char g_coop_fp_bank[16]; extern volatile uint32_t g_coop_fp_bank_seq;
    auto idx_of = [](const char *nm) { for (int i = 0; i < (int)(sizeof kFpSil / sizeof kFpSil[0]); i++) if (!strcmp(nm, kFpSil[i].bank)) return i + 1; return 0; };
    uint32_t h[2] = {0, 0}, ent = 0;
    if (W >= 0x80000000 && W < 0x84000000 && coop_safe_copy(&ent, W + 0xE8, 4) && ent >= 0x80000000 && ent < 0x84000000) coop_safe_copy(h, ent, 8);
    static uint32_t cur[2], seq_at_switch; static uint64_t switch_ms;
    static struct { uint32_t lo, hi; char bank[16]; } learned[16]; static int nlearned;
    uint64_t now = GetTickCount64();
    if (h[0] != cur[0] || h[1] != cur[1]) { cur[0] = h[0]; cur[1] = h[1]; switch_ms = now; seq_at_switch = g_coop_fp_bank_seq; }
    char last[16]; memcpy(last, (const void *)g_coop_fp_bank, 16); last[15] = 0;
    for (const auto &k : kGunBank) if (k.lo == h[0] && k.hi == h[1]) return idx_of(k.bank);
    for (int i = 0; i < nlearned; i++) if (learned[i].lo == h[0] && learned[i].hi == h[1]) return idx_of(learned[i].bank);
    if (g_coop_fp_bank_seq != seq_at_switch && (h[0] | h[1])) {   // a bank opened since the switch to this gun
        if (now - switch_ms < 3000 && nlearned < 16) {
            learned[nlearned].lo = h[0]; learned[nlearned].hi = h[1]; memcpy(learned[nlearned].bank, last, 16); nlearned++;
            logf("coop: silenced shots: our gun %08x %08x uses the bank %s (learned)", h[0], h[1], last);
        }
        return idx_of(last);
    }
    return 0;
}
__declspec(align(16)) static uint8_t g_gk_def[16][0xB0];   // private emitter definitions of the partner's one-shot sounds (the emitter points here)
static bool coop_is_gk_def(uint32_t d) { return d >= (uint32_t)(uintptr_t)&g_gk_def[0][0] && d < (uint32_t)(uintptr_t)&g_gk_def[16][0]; }
static bool coop_is_sil_wave(uint32_t lo, uint32_t hi)
{
    for (const auto &k : kFpSil) if (k.lo == lo && k.hi == hi) return true;
    return false;
}
volatile uint64_t g_pss_round_ms;   // the last partner round (the test list below steps on it)
// the silenced shot for the partner's gun W (its bank from the packet; the Glock by its definition when the packet has none)
static bool coop_peer_sil_wave(uint32_t W, uint32_t sw[2], const char **bank)
{
    static uint32_t idx_kept;
    if (g_coop_peer_anim_ms && GetTickCount64() - g_coop_peer_anim_ms < 500) idx_kept = (g_coop_peer_anim >> 16) & 0xFF;
    uint32_t idx = idx_kept;
    {   // COOP_TEST_PEER_FPBANK=<bank>[,<bank>...] (test): the partner's bank, the next one of the list on each partner round
        static int tl = -1; static char list[256]; static int pos = -1; static uint64_t last_round;
        if (tl < 0) { tl = GetEnvironmentVariableA("COOP_TEST_PEER_FPBANK", list, sizeof list) ? 1 : 0; }
        if (tl) {
            if (g_pss_round_ms != last_round) { last_round = g_pss_round_ms; pos++; }
            int n = 1; for (const char *c = list; *c; c++) if (*c == ',') n++;
            const char *pick = list; for (int k = 0; k < (pos < 0 ? 0 : pos) % n; k++) pick = strchr(pick, ',') + 1;
            char nm[16] = {0}; for (int k = 0; k < 15 && pick[k] && pick[k] != ','; k++) nm[k] = pick[k];
            idx = 0; for (int i = 0; i < (int)(sizeof kFpSil / sizeof kFpSil[0]); i++) if (!strcmp(nm, kFpSil[i].bank)) idx = i + 1;
        }
    }
    if (idx >= 1 && idx <= sizeof kFpSil / sizeof kFpSil[0]) { sw[0] = kFpSil[idx - 1].lo; sw[1] = kFpSil[idx - 1].hi; if (bank) *bank = kFpSil[idx - 1].bank; return true; }
    uint32_t gd = 0, gh[2] = {0, 0};
    if (coop_safe_copy(&gd, W + 0xE8, 4) && gd >= 0x80000000 && gd < 0x84000000 && coop_safe_copy(gh, gd, 8) && gh[0] == 0x79860000u && gh[1] == 0x54461357u) {
        sw[0] = 0x6B0B8000u; sw[1] = 0x722FC8E4u; if (bank) *bank = "bg1_gk1 (by its definition)"; return true;
    }
    return false;
}
void coop_partner_shot_sound(uint32_t ctx, uint32_t W)
{
    g_pss_round_ms = GetTickCount64();
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_PARTNER_SHOT_SOUND", e, sizeof e) && e[0] == '0'); }
    if (!on) return;
    uint32_t em = 0, def = 1;
    if (!coop_safe_copy(&em, ctx + 0x10, 4) || em < 0x80000000 || em >= 0x84000000 || !coop_safe_copy(&def, em + 0x58, 4)) return;
    { uint32_t ctx_c = 0, st = 0, pel = 1;   // watch a shotgun's emitter after each round
      (void)ctx_c; if (coop_safe_copy(&st, ctx + 0xC, 4) && st >= 0x80000000 && st < 0x84000000) coop_safe_copy(&pel, st, 4);
      static int ewall = -1; if (ewall < 0) { char e[8] = {0}; ewall = GetEnvironmentVariableA("COOP_EW_ALL", e, sizeof e) && e[0] == '1'; }
      if ((pel > 1 && pel <= 64) || ewall) {   // COOP_EW_ALL=1 (diagnostics): every partner gun's emitter after each round
          g_ew_em = em; g_ew_until = GetTickCount64() + 600;
          if (ewall) { static uint32_t rn; uint8_t sil = 0; coop_safe_copy(&sil, W + 0x108, 1);
              uint32_t st = 0, s20 = 0; if (coop_safe_copy(&st, ctx + 0xC, 4) && st >= 0x80000000 && st < 0x84000000) coop_safe_copy(&s20, st + 0x20, 4);
              float f20; memcpy(&f20, &s20, 4);
              if (rn++ < 60) logf("coop: partner round: weapon type %d emitter %08x def %08x silenced %u stats+0x20 %.3f", weapon_type(W), em, def, sil, f20); }
      } }
    if ((def >= 0x80000000 && def < 0x84000000) || coop_is_gk_def(def)) {   // the game's definition or our private copy
        // a LOOPING definition (automatic fire): the round's loop lives at least COOP_PARTNER_LOOP_MS (200) - steady fire
        // plays as one loop, a lone round as a short burst (the game set state 3 / time left = stats +0x20 just before)
        uint8_t looping = 0;
        if (coop_safe_copy(&looping, def + 0xAC, 1) && looping) { g_loop_em = em; g_loop_ms = GetTickCount64(); }   // stretched next tick
        // its definition's sound NOT LOADED on this level (mission 1: a handgun whose own entry is the enemy pistol, no enemy
        // there carries one): set it up again from a loaded one - once per emitter, while it is idle (the setup allocates
        // fresh voice handles; the old ones stay allocated)
        uint32_t dw[2] = {0, 0}, st2 = 0;
        static uint32_t redone[16]; static uint32_t redone_wld; static int nredone;
        uint32_t wld0 = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
        if (wld0 != redone_wld) { redone_wld = wld0; nredone = 0; }
        bool done_before = false; for (int i = 0; i < nredone; i++) if (redone[i] == em) done_before = true;
        {   // SILENCED SHOT (see kFpSil): a silenced partner gun plays its silenced shot; when the silencer comes off (or the gun
            // changes) the emitter goes back to the normal sound. Set up again while it is idle; at most 32 per level.
            static int gks_n; static uint32_t gks_wld; if (gks_wld != wld0) { gks_wld = wld0; gks_n = 0; }
            uint8_t sil = 0; coop_safe_copy(&sil, W + 0x108, 1);
            uint32_t sw[2] = {0, 0}, cw[2] = {0, 0}; const char *bk = "";
            bool want_s = sil && coop_peer_sil_wave(W, sw, &bk) && coop_wave_loaded(sw[0], sw[1]);
            coop_safe_copy(cw, def + 0x18, 8);
            bool redo = want_s ? (cw[0] != sw[0] || cw[1] != sw[1]) : coop_is_sil_wave(cw[0], cw[1]);
            if (redo) {
                if (!coop_safe_copy(&st2, em + 0x5C, 4) || st2 != 2 || gks_n >= 32) return;
                gks_n++;
                logf("coop: partner shot sound: the partner's weapon type %d is %s - emitter %08x set up again with %s%s", weapon_type(W), sil ? "SILENCED" : "not silenced", em,
                     want_s ? "the silenced shot of " : "its normal sound", want_s ? bk : "");
                goto setup;
            }
        }
        if (done_before || !coop_safe_copy(dw, def + 0x18, 8) || !(dw[0] | dw[1]) || coop_wave_loaded(dw[0], dw[1]) ||
            !coop_safe_copy(&st2, em + 0x5C, 4) || st2 != 2 || nredone >= 16) return;
        redone[nredone++] = em;
        logf("coop: partner shot sound: weapon type %d's emitter %08x plays a sound NOT loaded on this level (wave %08x %08x) - setting it up again", weapon_type(W), em, dw[0], dw[1]);
    }
    else if (def) return;
    {
    static uint32_t tried_em; static uint64_t tried_ms;
    uint64_t now = GetTickCount64();
    if (tried_em == em && now - tried_ms < 3000) return;   // one try per emitter every 3 s (no enemy gun to copy from yet)
    tried_em = em; tried_ms = now;
    }
setup:
    uint32_t me = *(volatile uint32_t *)(uintptr_t)(W + 0xF0);
    // -120 (owner: "we won't settle for a rifle sound, we need a shotgun sound, look at the last mission's table"): the last
    // mission's gun table lists the Remington (ffae0000 544614fc, "0801_bg1_rm1") and the enemy shotgun (bc278000 5446151e,
    // "bg1_shg") with ONE single-shot definition each ('Enemy0_None', 1 layer, not looping) playing the SAME wave
    // 23e00000 b778e77a - the shotgun blast. Mission 6's table keeps that enemy-shotgun definition (82003A00, the wave is
    // loaded there) although no enemy carries a shotgun. So only SHOTGUNS are set up here, with the table entry whose
    // definition plays that wave (the Remington's own entry first, then the enemy shotgun's); no other sound is used.
    // owner (20261129): "can we also put the sound waves for the Glock and Rocket Launcher". The Glock (type 14, def
    // 79860000 54461357, a player gun) has an empty emitter too and no entry in the levels' tables seen (missions 1 / 4):
    // HANDGUNS (types 0 / 13 / 14) take their own table entry, else the level's enemy pistol ("bg1_pst", a single shot).
    // The rocket launcher's emitter is set up by the game (its def is the enemies' "bg1_rpg") - see the sniper fire below.
    // -133: ANY gun with an empty emitter, from any table entry whose sound is LOADED on this level: its own entry first
    // (+100), then the same kind (shotgun wave / "_pst" / "_rpg", +50), then the same firing style (looping for automatic
    // guns = stats +0x20 under 0.2 s, +10). Never the sniper's (its shot sound is never played for NPCs), a shotgun blast for
    // a non-shotgun or a rocket for a non-rocket launcher.
    int cat = 0;   // 1 shotgun, 2 handgun, 3 rocket launcher, 0 other
    bool autofire = false;
    { uint32_t st = 0, pel = 1, s20 = 0; if (coop_safe_copy(&st, ctx + 0xC, 4) && st >= 0x80000000 && st < 0x84000000) { coop_safe_copy(&pel, st, 4); coop_safe_copy(&s20, st + 0x20, 4); }
      float f20; memcpy(&f20, &s20, 4); autofire = f20 > 0.0f && f20 < 0.2f;
      int wtc = weapon_type(W);
      if (pel > 1 && pel <= 64) cat = 1; else if (coop_is_handgun(W)) cat = 2; else if (wtc == 6) cat = 3; }
    uint32_t plo = 0, phi = 0; int pick_wt = -3, best = -1; const char *why = "";
    {
        uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, T = 0, arr = 0; int cnt = 0;
        uint32_t myh[2] = {0, 0}, mydef = 0; if (coop_safe_copy(&mydef, W + 0xE8, 4) && mydef >= 0x80000000 && mydef < 0x84000000) coop_safe_copy(myh, mydef, 8);
        if (wld >= 0x80000000 && wld < 0x84000000 && coop_safe_copy(&T, wld + 0x5B30, 4) && T >= 0x80000000 && T < 0x84000000 &&
            coop_safe_copy(&arr, T + 4, 4) && coop_safe_copy(&cnt, T + 8, 4) && arr >= 0x80000000 && arr < 0x84000000 && cnt > 0 && cnt < 64) {
            for (int i = 0; i < cnt; i++) {
                uint32_t e[10] = {0};
                if (!coop_safe_copy(e, arr + i * 0x28, 0x28) || e[6] < 0x80000000 || e[6] >= 0x84000000 || !e[8]) continue;
                uint32_t wv[2] = {0, 0}; uint8_t lp = 0;
                if (!coop_safe_copy(wv, e[6] + 0x18, 8) || !(wv[0] | wv[1])) continue;
                coop_safe_copy(&lp, e[6] + 0xAC, 1);
                const bool own = e[4] == myh[0] && e[5] == myh[1];
                char en[17] = {0}; memcpy(en, e, 16);
                const bool sg = wv[0] == 0x23E00000u && wv[1] == 0xB778E77Au, rpg = strstr(en, "_rpg") != nullptr, pst = strstr(en, "_pst") != nullptr;
                if (!own) {
                    if (e[4] == 0xB8230000u && e[5] == 0x54461524u) continue;   // the sniper's
                    if (sg && cat != 1) continue;
                    if (rpg && cat != 3) continue;
                    if (cat == 1 && !sg) continue;   // a shotgun takes the blast or nothing
                    if (cat == 3 && !rpg) continue;
                }
                if (!coop_wave_loaded(wv[0], wv[1])) continue;
                int score = (own ? 100 : 0) + ((cat == 1 && sg) || (cat == 2 && pst) || (cat == 3 && rpg) ? 50 : 0) + ((lp != 0) == autofire ? 10 : 0);
                if (score > best) { best = score; plo = e[4]; phi = e[5]; why = own ? "its OWN" : (cat == 1 ? "the level's SHOTGUN" : cat == 2 && pst ? "the level's PISTOL" : cat == 3 ? "the level's ROCKET LAUNCHER" : lp ? "a level gun's LOOPING" : "a level gun's SINGLE-SHOT"); }
            }
        }
    }
    uint32_t sil_w[2] = {0, 0}; bool sil_want = false; const char *sil_bank = ""; static char sil_why[64];
    { uint8_t sil = 0; coop_safe_copy(&sil, W + 0x108, 1); sil_want = sil && coop_peer_sil_wave(W, sil_w, &sil_bank) && coop_wave_loaded(sil_w[0], sil_w[1]); }
    if (!plo && !sil_want) { static uint32_t l0; if (l0++ < 6) logf("coop: partner shot sound: weapon type %d - no loaded sound of that kind in this level's gun table", weapon_type(W)); return; }
    // owner (two-PC play 20261130 on -134): "the glock gun sound is not a pistol sound on mission 1" - LevelSelect(1)'s gun table
    // has no pistol (shotgun / AK / SMG / RPG): the Glock took the AK's loop. But the PLAYERS' Glock shot is loaded there
    // ('gk1LF', 08eb8000 71ffa16e, the player bank - wave list of 20261130). A handgun with no pistol of its own here is set up
    // from a SINGLE-SHOT enemy definition (the handles for one layer) and then plays a private copy of that definition whose
    // wave is the Glock's.
    bool use_gk = false; uint32_t gk_lo = 0, gk_hi = 0, gk_tdef = 0, gk_wave[2] = {0, 0};
    // -137 (owner: "use the remington sound fix we did for mission 6"): that fix used a definition the level KEEPS whose wave
    // is loaded. Here no pistol wave is loaded at all (48e00000 a79c7446 is not among LevelSelect(1)'s 203 loaded waves) and the
    // players' Glock (player bank) crashes in an enemy emitter. What the level has: each automatic gun's definition layers
    // single-shot samples - layer 0 ('Were_S0' for the AK) is ONE shot. So a handgun with no pistol here plays a level gun's
    // single-shot sample as a ONE-SHOT: the emitter is set up from a loaded single-shot one-layer definition (the shotgun's)
    // whose wave is that sample for the length of the setup call (the voices take the wave there), and keeps a private copy
    // of the definition with the same wave. COOP_GK_SETUP_WAVE=1 = the -136 test with the players' Glock wave (crashes).
    static int gkw = -1; if (gkw < 0) { char e[8] = {0}; gkw = GetEnvironmentVariableA("COOP_GK_SETUP_WAVE", e, sizeof e) && e[0] == '1'; }
    // owner (20261130, "Normal Glock (gk1LF)"): the Glock (definition 79860000 54461357) plays the players' own Glock shot,
    // 'GlockE0' - k_file.cpp's bank merge adds it (decoded to PCM) to every level's enemy-weapon bank; in game it is loaded
    // as wave 11138000 722fc8d7. On a level whose table has a pistol it is preferred over that pistol too.
    bool glock_snd = false;
    if (cat == 2) {
        uint32_t gd = 0, gh[2] = {0, 0};
        if (coop_safe_copy(&gd, W + 0xE8, 4) && gd >= 0x80000000 && gd < 0x84000000 && coop_safe_copy(gh, gd, 8))
            glock_snd = gh[0] == 0x79860000u && gh[1] == 0x54461357u && coop_wave_loaded(0x11138000u, 0x722FC8D7u);
        static uint32_t lgd[2]; if (gh[0] != lgd[0] || gh[1] != lgd[1]) { lgd[0] = gh[0]; lgd[1] = gh[1];
            logf("coop: partner shot sound: handgun (weapon type %d) definition %08x %08x%s", weapon_type(W), gh[0], gh[1], glock_snd ? " = the GLOCK, its own shot is loaded" : ""); }
    }
    if ((cat == 2 && (best < 50 || glock_snd)) || sil_want) {
        uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, T = 0, arr = 0; int cnt = 0, tb = -1, sb = -1;
        if (wld >= 0x80000000 && wld < 0x84000000 && coop_safe_copy(&T, wld + 0x5B30, 4) && T >= 0x80000000 && T < 0x84000000 &&
            coop_safe_copy(&arr, T + 4, 4) && coop_safe_copy(&cnt, T + 8, 4) && arr >= 0x80000000 && arr < 0x84000000 && cnt > 0 && cnt < 64)
            for (int i = 0; i < cnt; i++) {
                uint32_t e[10] = {0}, wv[2] = {0, 0}, nl1 = 0; uint8_t lp = 1;
                if (!coop_safe_copy(e, arr + i * 0x28, 0x28) || e[6] < 0x80000000 || e[6] >= 0x84000000 || !e[8]) continue;
                if (e[4] == 0xB8230000u && e[5] == 0x54461524u) continue;
                if (!coop_safe_copy(wv, e[6] + 0x18, 8) || !coop_safe_copy(&lp, e[6] + 0xAC, 1) || !coop_safe_copy(&nl1, e[6] + 0x90, 4)) continue;
                if (!coop_wave_loaded(wv[0], wv[1])) continue;
                if (!lp && nl1 == 1) {   // the template: a loaded single-shot one-layer definition (the shotgun's preferred)
                    int sc = (wv[0] == 0x23E00000u && wv[1] == 0xB778E77Au) ? 2 : 1;
                    if (sc > tb) { tb = sc; gk_lo = e[4]; gk_hi = e[5]; gk_tdef = e[6]; }
                }
                if (lp) {   // the sample: layer 0 of a looping (automatic) gun's definition - one shot (the AK's 'Were_S0' first)
                    char en[17] = {0}; memcpy(en, e, 16);
                    int sc = strstr(en, "_ak") ? 3 : strstr(en, "_mp") || strstr(en, "_sm") ? 2 : 1;
                    if (sc > sb) { sb = sc; gk_wave[0] = wv[0]; gk_wave[1] = wv[1]; }
                }
            }
        // -138: the enemy PISTOL's shot ('Pstl0', wave 48e00000 a79c7446) when it is loaded although no pistol is in the gun
        // table: k_file.cpp's sound bank merge adds it to the levels that lack it (missions 1 / 3 / 5 / 6 / 7). Checked with
        // the dsound play log (COOP_DS_PLAYLOG=1): every partner Glock shot on LevelSelect(1) then plays Pstl0 (20000 Hz).
        bool pistol_wave = coop_wave_loaded(0x48E00000u, 0xA79C7446u);
        if (pistol_wave) { gk_wave[0] = 0x48E00000u; gk_wave[1] = 0xA79C7446u; }
        if (glock_snd) { gk_wave[0] = 0x11138000u; gk_wave[1] = 0x722FC8D7u;
            }
        if (gkw && coop_wave_loaded(0x08EB8000u, 0x71FFA16Eu)) { gk_wave[0] = 0x08EB8000u; gk_wave[1] = 0x71FFA16Eu; }
        if (sil_want) { gk_wave[0] = sil_w[0]; gk_wave[1] = sil_w[1]; }   // a silenced gun: its silenced shot (kFpSil)
        if ((gk_lo || gk_hi) && (gk_wave[0] | gk_wave[1])) { use_gk = true; plo = gk_lo; phi = gk_hi; why = gkw ? "the players' GLOCK (test)" : gk_wave[0] == 0x11138000u ? "the players' GLOCK shot (GlockE0)" : sil_want ? (snprintf(sil_why, sizeof sil_why, "the SILENCED shot of %s", sil_bank), sil_why) : gk_wave[0] == 0x48E00000u ? "the enemy PISTOL" : "a level gun's SINGLE-SHOT sample (one shot)"; }
    }
    uint32_t ci = 0, cls = 0x1E;
    if (coop_safe_copy(&ci, me + 0x320, 4) && ci >= 0x80000000 && ci < 0x84000000) coop_safe_copy(&cls, ci + 4, 4);
    if (!g_esu_fn) g_esu_fn = xbe_va(0x001457C0);
    g_esu_em = em; g_esu_lo = plo; g_esu_hi = phi; g_esu_cls = cls; g_esu_ret = 0;
    uint32_t gk_saved[2] = {0, 0}; bool gk_patched = false;
    if (use_gk && gk_tdef >= 0x80000000 && gk_tdef < 0x84000000 && coop_safe_copy(gk_saved, gk_tdef + 0x18, 8)) {
        *(volatile uint32_t *)(uintptr_t)(gk_tdef + 0x18) = gk_wave[0]; *(volatile uint32_t *)(uintptr_t)(gk_tdef + 0x1C) = gk_wave[1];
        gk_patched = true;
    }
    coop_thunk_emitter_setup();
    if (gk_patched) { *(volatile uint32_t *)(uintptr_t)(gk_tdef + 0x18) = gk_saved[0]; *(volatile uint32_t *)(uintptr_t)(gk_tdef + 0x1C) = gk_saved[1]; }
    uint32_t nd = 0, nl = 0; coop_safe_copy(&nd, em + 0x58, 4);
    if (use_gk && nd >= 0x80000000 && nd < 0x84000000) {
        static int gk_w;   // g_gk_def: the private copies (one per set-up emitter, kept)
        uint8_t (&gk_def)[16][0xB0] = g_gk_def;
        uint8_t *d = gk_def[gk_w]; gk_w = (gk_w + 1) % 16;
        if (coop_safe_copy(d, nd, 0xB0)) {
            memcpy(d + 0x18, gk_wave, 8);
            *(volatile uint32_t *)(uintptr_t)(em + 0x58) = (uint32_t)(uintptr_t)d;
            nd = (uint32_t)(uintptr_t)d;
            logf("coop: partner shot sound: weapon type %d's emitter %08x plays the single-shot wave %08x %08x as a one-shot (definition copy %08x)", weapon_type(W), em, gk_wave[0], gk_wave[1], (uint32_t)(uintptr_t)d);
        }
    }
    if (nd) g_pss_setup_em = em; if (nd >= 0x80000000 && nd < 0x84000000) coop_safe_copy(&nl, nd + 0x90, 4);
    char nm[24] = {0}; if (nd >= 0x80000000 && nd < 0x84000000) coop_safe_copy(nm, nd, 23);
    for (char &c : nm) if (c && (c < 32 || c > 126)) c = '.';
    static uint32_t ln;
    if (ln++ < 12) logf("coop: partner shot sound: weapon type %d had no shot sound - its emitter %08x set up with %s sound (weapon type %d, def %08x %08x, class %x): sound %08x '%s', %u layer(s)",
                        weapon_type(W), em, why, pick_wt, plo, phi, cls, nd, nm, nl);
}
// PARTNER SNIPER SOUND (owner 20261129: "the sniper is silent, add it"). The sniper rifle (def B8230000 54461524, "snr")
// HAS its sound on the partner model's emitter (mission 6: 82003E00 'Enemy0_None', wave aee00000 b854f3d3 + the distant
// tail Snpr0), but the enemies' shot code FUN_001db860 skips the sound for exactly this gun (its hash check at the entry).
// Each partner sniper round now triggers that emitter itself: FUN_0013fc20(EAX = emitter [ctx+0x10], &owner+0xA0, [stats
// +0x20]), stdcall RET 8 - the call FUN_001db860 makes for every other gun. COOP_PARTNER_SNIPER_SOUND=0 = off.
volatile uint32_t g_snd_fn, g_snd_em, g_snd_pos, g_snd_par;
__declspec(naked) void coop_thunk_emitter_fire()
{
    __asm {
        pushad
        push dword ptr [g_snd_par]
        push dword ptr [g_snd_pos]
        mov eax, dword ptr [g_snd_em]
        call dword ptr [g_snd_fn]          // FUN_0013fc20, RET 8
        popad
        ret
    }
}
void coop_partner_sniper_sound(uint32_t ctx, uint32_t W, uint32_t owner, uint64_t now)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_PARTNER_SNIPER_SOUND", e, sizeof e) && e[0] == '0'); }
    if (!on) return;
    uint32_t defp = 0, dh[2] = {0, 0};
    if (!coop_safe_copy(&defp, W + 0xE8, 4) || defp < 0x80000000 || defp >= 0x84000000 || !coop_safe_copy(dh, defp, 8)) return;
    // + the ROCKET LAUNCHER (owner 20261129, local probe: the partner's type 6 emitter holds the level's "bg1_rpg" sound
    // 82004000, yet the round is silent - the enemies' shot code does not sound it for the partner's ray)
    const bool sniper = dh[0] == 0xB8230000u && dh[1] == 0x54461524u, rocket = weapon_type(W) == 6;
    if (!sniper && !rocket) return;
    static uint64_t last;
    if (last && now - last < (rocket ? 300u : 40u)) return;   // one per round (a rocket: the ray and the replay never both)
    last = now;
    uint32_t em = 0, sd = 0, st = 0, par = 0;
    if (!coop_safe_copy(&em, ctx + 0x10, 4) || em < 0x80000000 || em >= 0x84000000 || !coop_safe_copy(&sd, em + 0x58, 4) || !sd) {
        static uint32_t l0; if (l0++ < 6) logf("coop: partner %s sound: its emitter has no sound here (emitter %08x)", sniper ? "sniper" : "rocket", em); return; }
    if (coop_safe_copy(&st, ctx + 0xC, 4) && st >= 0x80000000 && st < 0x84000000) coop_safe_copy(&par, st + 0x20, 4);
    if (!g_snd_fn) g_snd_fn = xbe_va(0x0013FC20);
    g_snd_em = em; g_snd_pos = owner + 0xA0; g_snd_par = par;
    coop_thunk_emitter_fire();
    static uint32_t ln;
    if (ln++ < 8) { char nm[24] = {0}; coop_safe_copy(nm, sd, 23); for (char &c : nm) if (c && (c < 32 || c > 126)) c = '.';
        logf("coop: partner %s sound: round sounded through its emitter %08x ('%s')", sniper ? "sniper" : "rocket", em, nm); }
}

// the clip guard (see coop_internal.h): FUN_00094490(set = blk+4, hash) -> the clip, 0 = not in this body's set
typedef uint32_t(__cdecl *an_find_fn)(uint32_t set, uint32_t hash);
static uint32_t coop_anim_clip_raw(uint32_t set, uint32_t hash)
{
    __try { return ((an_find_fn)(uintptr_t)xbe_va(0x00094490))(set, hash); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
uint32_t coop_anim_clip(uint32_t blk, uint32_t hash)
{
    uint32_t set = 0, tab = 0;
    if (!blk || !coop_safe_copy(&set, blk + 4, 4) || set < 0x80000000 || set >= 0x84000000) return 0;
    if (!coop_safe_copy(&tab, set + 0x24, 4) || tab < 0x80000000 || tab >= 0x84000000) return 0;
    return coop_anim_clip_raw(set, hash);
}
static bool coop_anim_guard(uint32_t blk, uint32_t hash, const char *what)
{
    if (hash == 0xFFFFFFFFu || coop_anim_clip(blk, hash)) return true;
    static uint32_t n;
    if (n++ < 40 || (n % 200) == 0) logf("coop: anim guard: %s clip %08x is not in the animation set of %08x - skipped (%u so far)", what, hash, blk, n);
    return false;
}
char coop_an_now(uint32_t blk, uint32_t hash)
{
    if (!coop_anim_guard(blk, hash, "now")) return 0;
    return ((an_now_fn)(uintptr_t)xbe_va(0x00091E70))(blk, hash);
}
char coop_an_play(uint32_t blk, uint32_t hash, int a3, int a4)
{
    if (!coop_anim_guard(blk, hash, "play")) return 0;
    return ((an_play_fn)(uintptr_t)xbe_va(0x00091E00))(blk, hash, a3, a4);
}
