// Test and diagnostic tools: the enemy watch camera, routes, arm / reload surveys, sound and
// registration dumps.
// Split out of coop.cpp (2026-11-30); shared declarations in coop_internal.h.
#include "coop/coop_internal.h"
bool coop_watch_enemy_cam(uint32_t ctrl, uint32_t mo)
{
    // the reference point: the joiner films toward the host it watches over; the HOST (owner 20261129: "redo the test but on
    // the host side, the reload animation is probably not synced for the joiner") is the camera itself
    float ref[3] = {g_coop_host_pawnmat[12], g_coop_host_pawnmat[13], g_coop_host_pawnmat[14]};
    if (g_cfg.coop_role == 1) for (int k = 0; k < 3; k++) ref[k] = *(volatile float *)(uintptr_t)(mo + 0xA0 + 4 * k);
    static int want = -2; static float dist = 2.4f;
    if (want == -2) {
        char e[8] = {0}; want = GetEnvironmentVariableA("COOP_WATCH_ENEMY", e, sizeof e) ? atoi(e) : -1;
        char e2[16] = {0}; if (GetEnvironmentVariableA("COOP_WATCH_DIST", e2, sizeof e2)) dist = (float)atof(e2);
    }
    if (want < 0) return false;
    static uint32_t tgt; static int last_clip = -1, max_clip, bursts; static bool in_burst;
    static uint64_t burst_ms, refill_ms, shot_ms, pick_ms;
    uint64_t now = GetTickCount64();
    auto wt_of = [](uint32_t b) -> int { uint32_t W = 0; if (!coop_safe_copy(&W, b + 0x278 + 0x28, 4)) return -1; return weapon_type(W); };
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    bool alive = false;
    for (uint32_t i = 0; i < ns; i++) if (tgt && s[i] == tgt) alive = true;
    if (!alive || wt_of(tgt) != want || (!in_burst && now - pick_ms > 15000)) {   // re-pick the nearest every 15 s (a drained soldier gets time to reload)
        pick_ms = now;
        uint32_t best = 0; float bd = 1e18f;
        for (uint32_t i = 0; i < ns; i++) {
            uint32_t b = s[i]; float p[3];
            if (!b || b == g_p10_gdst || coop_is_self(b) || wt_of(b) != want || !coop_safe_copy(p, b + 0xA0, 12)) continue;
            float dx = p[0] - ref[0], dz = p[2] - ref[2], d = dx * dx + dz * dz;
            if (d < bd) { bd = d; best = b; }
        }
        {   // COOP_WATCH_BODY=<hex> (test): that soldier first whenever it is alive (the mission 4 SMG soldier is 801e48a0 every run)
            static uint32_t pref = 1;
            if (pref == 1) { char e[16] = {0}; pref = GetEnvironmentVariableA("COOP_WATCH_BODY", e, sizeof e) ? strtoul(e, nullptr, 16) : 0; }
            for (uint32_t i = 0; pref && i < ns; i++) if (s[i] == pref && wt_of(pref) == want) { best = pref; bd = 0.0f; }
        }
        if (best != tgt) {
            if (in_burst) logf("coop: watch: burst %d ended - the soldier is gone", bursts);
            tgt = best; last_clip = -1; max_clip = 0; in_burst = false;
            if (best) logf("coop: watch: watching soldier %08x (weapon type %d), %.0f m from the host", best, want, sqrtf(bd));
        }
    }
    if (!tgt) return false;
    float p[3];
    if (!coop_safe_copy(p, tgt + 0xA0, 12)) return false;
    static int nocam = -1; if (nocam < 0) { char e[8] = {0}; nocam = GetEnvironmentVariableA("COOP_WATCH_HOST", e, sizeof e) && e[0] == '2' && g_cfg.coop_role == 1; }
    float hx = ref[0] - p[0], hz = ref[2] - p[2], hl = sqrtf(hx * hx + hz * hz);
    if (hl < 0.1f) { hx = 0.0f; hz = 1.0f; hl = 1.0f; }
    hx /= hl; hz /= hl;
    float eyeh = *(volatile float *)(uintptr_t)(mo + 0x104) - *(volatile float *)(uintptr_t)(mo + 0xA4);
    if (!(eyeh > 0.5f && eyeh < 2.5f)) eyeh = 1.5f;
    float tx = p[0] + dist * hx + 0.6f * hz, tz = p[2] + dist * hz - 0.6f * hx, ty = p[1] + 1.4f - eyeh;
    volatile float *f = (volatile float *)(uintptr_t)(mo + 0xA0);
    volatile float *snap = (volatile float *)(uintptr_t)(mo + 0x190);
    float dx = tx - f[0], dy = ty - f[1], dz = tz - f[2];
    float lx = p[0] - tx, lz = p[2] - tz;
    if (!nocam) {   // COOP_WATCH_HOST=2: the host only drains (its camera stays on the route; the downed joiner films)
        f[0] += dx; f[1] += dy; f[2] += dz; snap[0] += dx; snap[1] += dy; snap[2] += dz;
        *(volatile float *)(uintptr_t)(ctrl + 0x18) = 57.2957795f * atan2f(lx, lz);
        *(volatile float *)(uintptr_t)(ctrl + 0x1C) = 57.2957795f * atan2f(0.5f, sqrtf(lx * lx + lz * lz));   // + = down, at the chest
    }
    // the magazine: W +0xF4 ammo ctx, +0x18 rounds in the clip. The refill comes at the END of the reload, so the shots roll:
    // one every 100 ms (w_<ms since the first>.png), kept when 4.5 s before .. 1.5 s after a refill, else deleted 6 s later.
    uint32_t W = 0, ctx = 0; int16_t c16 = -1;
    if (coop_safe_copy(&W, tgt + 0x278 + 0x28, 4) && coop_safe_copy(&ctx, W + 0xF4, 4) && ctx >= 0x80000000 && ctx < 0x84000000) coop_safe_copy(&c16, ctx + 0x18, 2);
    int clip = c16;
    struct Shot { char tag[16]; uint64_t ms; bool keep; };
    static Shot ring[96]; static uint32_t rh, rn; static uint64_t t0, keep_until; static int refills;
    {   // COOP_WATCH_DRAIN=1 (test): every 10 s (not within 4 s of a refill) the watched soldier's magazine is set to 2 rounds,
        // so it empties it and reloads in front of the camera (SMG soldiers seldom reload on their own)
        static int drain = -1; static uint64_t drain_ms;
        if (drain < 0) { char e[8] = {0}; drain = GetEnvironmentVariableA("COOP_WATCH_DRAIN", e, sizeof e) && e[0] == '1'; }
        if (drain && clip > 2 && now - drain_ms > 10000 && now > keep_until + 2500) {
            drain_ms = now; int16_t two = 2; *(volatile int16_t *)(uintptr_t)(ctx + 0x18) = two;
            logf("coop: watch: soldier %08x magazine %d -> 2 (test drain) at w_%06u", tgt, clip, (unsigned)(now - (t0 ? t0 : now)));
            clip = 2;
        }
    }
    if (!t0) t0 = now;
    if (clip >= 0) {
        if (last_clip >= 0 && clip > last_clip && refills < 12) {
            refills++; keep_until = now + 1500;
            for (uint32_t k = 0; k < rn; k++) { Shot &q = ring[(rh + 96 - rn + k) % 96]; if (q.ms + 4500 >= now) q.keep = true; }
            logf("coop: watch: soldier %08x REFILL %d -> %d (#%d) at w_%06u - shots w_%06u .. w_%06u kept", tgt, last_clip, clip, refills,
                 (unsigned)(now - t0), (unsigned)(now - t0 > 4500 ? now - t0 - 4500 : 0), (unsigned)(now - t0 + 1500));
        }
        last_clip = clip;
    }
    {   // the watched soldier's hands (bones 23 / 24) more than 45 cm apart = a reload (or the swing): keep 2.5 s before .. 4 s after
        uint32_t blk = coop_anim_blk(tgt), arr = 0; float h[2][16];
        if (blk && coop_safe_copy(&arr, blk + 0x50, 4) && arr >= 0x80000000 && arr < 0x84000000 && coop_safe_copy(h, arr + 23 * 64, sizeof h)) {
            float ax = h[0][12] - h[1][12], ay = h[0][13] - h[1][13], az = h[0][14] - h[1][14], hd = sqrtf(ax * ax + ay * ay + az * az);
            static uint64_t apart_ms; static int napart;
            if (hd > 0.45f && hd < 3.0f && now > keep_until) {
                keep_until = now + 4000;
                for (uint32_t k = 0; k < rn; k++) { Shot &q = ring[(rh + 96 - rn + k) % 96]; if (q.ms + 2500 >= now) q.keep = true; }
                if (napart++ < 30) logf("coop: watch: soldier %08x HANDS APART %.0f cm at w_%06u - shots w_%06u .. w_%06u kept", tgt, hd * 100.0f,
                                        (unsigned)(now - t0), (unsigned)(now - t0 > 2500 ? now - t0 - 2500 : 0), (unsigned)(now - t0 + 4000));
                apart_ms = now;
            }
            (void)apart_ms;
        }
    }
    if (nocam) return false;   // the host takes no shots (and its route goes on)
    if (now - shot_ms >= 100) {
        shot_ms = now;
        if (rn == 96) {   // full: drop the oldest
            Shot &q = ring[(rh + 96 - rn) % 96]; rn--;
            if (!q.keep) DeleteFileW((g_cfg.screenshot_dir + L"\\" + std::wstring(q.tag, q.tag + strlen(q.tag)) + L".png").c_str());
        }
        while (rn && ring[(rh + 96 - rn) % 96].ms + 6000 < now) {
            Shot &q = ring[(rh + 96 - rn) % 96]; rn--;
            if (!q.keep) DeleteFileW((g_cfg.screenshot_dir + L"\\" + std::wstring(q.tag, q.tag + strlen(q.tag)) + L".png").c_str());
        }
        Shot &q = ring[rh]; rh = (rh + 1) % 96; rn++;
        snprintf(q.tag, sizeof q.tag, "w_%06u", (unsigned)(now - t0)); q.ms = now; q.keep = now <= keep_until;
        xd3d::request_screenshot(q.tag);
    }
    (void)max_clip; (void)bursts; (void)burst_ms; (void)refill_ms; (void)in_burst;
    return true;
}
void coop_switch_anim_start(int from, int to);
void coop_route_step(uint32_t ctrl, uint32_t obj)
{
    static int init = 0, npts = 0, arrived = 0;
    static FILE *rec = nullptr;
    static float (*pts)[4] = nullptr;          // x y z yaw
    static float *cum = nullptr;               // distance along the route at each point
    static float *spd = nullptr;               // (tests) a sixth column: > 0 the speed to this point (m/s); -10n: here part n must be current, -20n: entered
    static float *pit = nullptr;               // (tests) an optional fifth column: the view's pitch, + = down; 999: as it is
    static float at = 75.0f, speed = 6.0f, stop = 0.0f, dist = 0.0f;
    static uint64_t last_ms = 0, rec_ms = 0;
    static float rl[3] = {1e9f, 0, 0};
    if (!init) {
        init = 1;
        char e[512] = {0};
        if (GetEnvironmentVariableA("COOP_ROUTE_REC", e, sizeof e) && e[0]) {
            rec = fopen(e, "a");
            if (rec) { fprintf(rec, "# route recording, role %d\n", g_cfg.coop_role); logf("coop: route: recording to %s", e); }
        }
        char v[32] = {0};
        if (GetEnvironmentVariableA("COOP_ROUTE_AT", v, sizeof v)) at = (float)atof(v);
        if (GetEnvironmentVariableA("COOP_ROUTE_SPEED", v, sizeof v)) speed = (float)atof(v);
        if (GetEnvironmentVariableA("COOP_ROUTE_STOP", v, sizeof v)) stop = (float)atof(v);
        e[0] = 0;
        {   // COOP_ROUTE_ROLE=host|joiner: only that copy rides the route (the other stays where it is) - split-player tests
            char rr[16] = {0};
            if (GetEnvironmentVariableA("COOP_ROUTE_ROLE", rr, sizeof rr) && rr[0]) {
                int want = (rr[0] == 'h' || rr[0] == 'H') ? 1 : 2;
                if (g_cfg.coop_role != want) { SetEnvironmentVariableA("COOP_ROUTE", ""); logf("coop: route: this copy does not ride (COOP_ROUTE_ROLE=%s)", rr); }
            }
        }
        {   // COOP_ROUTE_HOST / COOP_ROUTE_JOINER (absolute paths): each copy rides ITS OWN route (replaying both
            // recordings of an owner session, play_coop.ps1 rec_<time>_host / _joiner)
            char rp[512] = {0};
            if (GetEnvironmentVariableA(g_cfg.coop_role == 1 ? "COOP_ROUTE_HOST" : "COOP_ROUTE_JOINER", rp, sizeof rp) && rp[0]) {
                SetEnvironmentVariableA("COOP_ROUTE", rp);
                logf("coop: route: this copy rides its own route %s", rp);
            }
        }
        if (GetEnvironmentVariableA("COOP_ROUTE", e, sizeof e) && e[0]) {
            FILE *f = fopen(e, "r");
            if (!f) logf("coop: route: cannot open %s", e);
            else {
                pts = (float (*)[4])calloc(8192, sizeof *pts); cum = (float *)calloc(8192, sizeof *cum); pit = (float *)calloc(8192, sizeof *pit); spd = (float *)calloc(8192, sizeof *spd);
                char line[256];
                while (pts && cum && pit && spd && npts < 8192 && fgets(line, sizeof line, f)) {
                    if (line[0] == '#') continue;
                    float x, y, z, yw = 0.0f, pt = 999.0f, sp = 0.0f;
                    if (sscanf(line, "%f,%f,%f,%f,%f,%f", &x, &y, &z, &yw, &pt, &sp) < 3) continue;
                    pts[npts][0] = x; pts[npts][1] = y; pts[npts][2] = z; pts[npts][3] = yw; pit[npts] = pt; spd[npts] = sp;
                    if (npts) {
                        float dx = x - pts[npts - 1][0], dy = y - pts[npts - 1][1], dz = z - pts[npts - 1][2];
                        cum[npts] = cum[npts - 1] + sqrtf(dx * dx + dy * dy + dz * dz);
                    }
                    npts++;
                }
                fclose(f);
                logf("coop: route: %s loaded, %d points, %.0f m; ghost run from %.0f s at %.1f m/s (stop %.1f m early)",
                     e, npts, npts ? cum[npts - 1] : 0.0f, at, speed, stop);
            }
        }
    }
    if (obj < 0x80000000 || obj >= 0x84000000 || ctrl < 0x80000000 || ctrl >= 0x84000000) return;
    volatile float *f = (volatile float *)(uintptr_t)(obj + 0xA0);
    uint64_t now = GetTickCount64();
    if (rec && now - rec_ms >= 250) {
        float dx = f[0] - rl[0], dy = f[1] - rl[1], dz = f[2] - rl[2];
        if (dx * dx + dy * dy + dz * dz > 0.09f) {
            rec_ms = now; rl[0] = f[0]; rl[1] = f[1]; rl[2] = f[2];
            fprintf(rec, "%.2f,%.2f,%.2f,%.1f\n", f[0], f[1], f[2], *(volatile float *)(uintptr_t)(ctrl + 0x18));
            fflush(rec);
        }
    }
    if (npts < 2 || !g_coop_t0 || (float)(now - g_coop_t0) * 0.001f < at) { last_ms = now; return; }
    if (g_watch_host_on) { last_ms = now; return; }   // COOP_WATCH_HOST: the camera is on an enemy - the ride waits
    // the level must be the route's: start only when we stand within 30 m of its first point
    static int started = 0;
    {   // COOP_ROUTE_RERUN=1 (test, 20261216 restart + part-switch runs): a restart / new level (g_cp_gen) starts the ride over
        // from the route's first point once we stand there again
        static int rerun = -1; static uint32_t ride_gen = 0xFFFFFFFF;
        if (rerun < 0) { char e[8] = {0}; rerun = GetEnvironmentVariableA("COOP_ROUTE_RERUN", e, sizeof e) && e[0] == '1'; }
        if (rerun && ride_gen != g_cp_gen) {
            if (ride_gen != 0xFFFFFFFF && started) { started = 0; arrived = 0; dist = 0.0f; logf("coop: route: a restart - the ride starts over (COOP_ROUTE_RERUN)"); }
            ride_gen = g_cp_gen;
        }
    }
    if (!started) {
        float dx = f[0] - pts[0][0], dy = f[1] - pts[0][1], dz = f[2] - pts[0][2];
        if (dx * dx + dy * dy + dz * dz > 900.0f) {
            static int wl;
            if (wl++ % 600 == 0) logf("coop: route: waiting - we are %.0f m from the route start (%.1f %.1f %.1f)", sqrtf(dx * dx + dy * dy + dz * dz), pts[0][0], pts[0][1], pts[0][2]);
            last_ms = now; return;
        }
        started = 1; dist = 0.0f;
        logf("coop: route: GHOST RUN starts at %.1f %.1f %.1f", f[0], f[1], f[2]);
    }
    float dt = last_ms ? (float)(now - last_ms) * 0.001f : 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    last_ms = now;
    float total = cum[npts - 1] - stop;
    if (total < 0.0f) total = 0.0f;
    if (!arrived) {
        {   // owner 20261116 ("adjust the speed once the ghost accomplishes the cross-the-border objective"): a fast
            // ghost outruns the part set-up and the spawners' "player near" start (the tunnel's spawns never came).
            // COOP_ROUTE_SPEED2=<speed> from the moment COOP_ROUTE_SLOW_AFTER (default 1) objectives of this copy's
            // list (world +0x930 {records, count}, record +8 state, 3 = done) are complete.
            static float speed2 = -2.0f; static int after = 1; static bool switched;
            if (speed2 == -2.0f) {
                char v2[32] = {0};
                speed2 = GetEnvironmentVariableA("COOP_ROUTE_SPEED2", v2, sizeof v2) ? (float)atof(v2) : -1.0f;
                if (GetEnvironmentVariableA("COOP_ROUTE_SLOW_AFTER", v2, sizeof v2)) after = atoi(v2);
                if (speed2 > 0.0f) logf("coop: route: speed %.1f, then %.1f after %d completed objective(s)", speed, speed2, after);
            }
            if (speed2 > 0.0f && !switched) {
                uint32_t W2 = *(volatile uint32_t *)(uintptr_t)0x002D45D4, arr = 0, cnt = 0;
                int done = 0;
                if (W2 >= 0x80000000 && W2 < 0x84000000 && coop_safe_copy(&arr, W2 + 0x930, 4) && coop_safe_copy(&cnt, W2 + 0x934, 4) && arr && cnt <= 64)
                    for (uint32_t k = 0; k < cnt; k++) { uint32_t st = 0; if (coop_safe_copy(&st, arr + k * 12 + 8, 4) && st == 3) done++; }
                if (done >= after) {
                    switched = true;
                    logf("coop: route: %d objective(s) complete - speed %.1f -> %.1f (at %.0f m along the route)", done, speed, speed2, dist);
                    speed = speed2;
                }
            }
        }
        bool hold = false;
        {   // COOP_ROUTE_HOLD="<types>;<m>;<ms>" (test, 20261215 melee survey: "the melee only occurs when staying very close to
            // shielded enemies"): the ride stops while an enemy carrying one of those weapon types is within <m> (flat), at most
            // <ms> per soldier
            static int hinit; static uint64_t htypes; static float hdist = 2.0f; static int hms = 8000;
            static uint32_t hbody; static uint64_t hstart;
            if (!hinit) {
                hinit = 1; char hv[64] = {0};
                if (GetEnvironmentVariableA("COOP_ROUTE_HOLD", hv, sizeof hv) && hv[0]) {
                    const char *q = hv;
                    while (*q && *q != ';') { int v = atoi(q); if (v >= 0 && v < 64) htypes |= 1ull << v; while (*q && *q != ',' && *q != ';') q++; if (*q == ',') q++; }
                    if (*q == ';') { q++; hdist = (float)atof(q); while (*q && *q != ';') q++; if (*q == ';') hms = atoi(q + 1); }
                    logf("coop: route: holds while an enemy of the listed weapon types is within %.1f m (max %d ms each)", hdist, hms);
                }
            }
            if (htypes) {
                uint32_t sl[16]; uint32_t ns = enemy_slots(sl), nearb = 0;
                for (uint32_t i = 0; i < ns && !nearb; i++) {
                    uint32_t b = sl[i], W = 0; uint8_t tm = 0;
                    if (!b || !coop_safe_copy(&tm, b + 0x39C, 1) || tm != 1 || !coop_safe_copy(&W, b + 0x278 + 0x28, 4)) continue;
                    int wt = weapon_type(W); float ef[3];
                    if (wt < 0 || wt >= 64 || !(htypes >> wt & 1) || !coop_safe_copy(ef, b + 0xA0, 12)) continue;
                    float hx = ef[0] - f[0], hz = ef[2] - f[2];
                    if (hx * hx + hz * hz < hdist * hdist && fabsf(ef[1] - f[1]) < 2.0f) nearb = b;
                }
                if (nearb && nearb != hbody) { hbody = nearb; hstart = now; logf("coop: route: HOLD - enemy %08x is close", nearb); }
                if (nearb && now - hstart < (uint64_t)hms) hold = true;
                if (!nearb) hbody = 0;
            }
        }
        float sp = speed;
        {   // the route's own marks (column six), in order: a slower stretch, or a level part that must be there before the ride goes on.
            // A sampled route (a point every 2 s) cuts the corners where a part's trigger area lies: 1.5 s after the mark the
            // game's own switch is asked for (world +0x5AE8: 1 = advance to the next part, 2 = enter it, as the area triggers do)
            static int mk; static uint64_t t0, treq;
            int nk = 0;
            while (nk < npts - 1 && cum[nk] <= dist) nk++;
            if (spd[nk] > 0.0f) sp = spd[nk];
            while (mk < npts && cum[mk] <= dist && spd[mk] >= 0.0f) mk++;
            if (mk < npts && cum[mk] <= dist) {
                const int code = (int)(-spd[mk] + 0.5f), want_part = code % 100; const bool enter = code >= 200;
                uint32_t W = *(volatile uint32_t *)(uintptr_t)0x002D45D4;
                if (!t0) t0 = now;
                bool done = !(W >= 0x80000000 && W < 0x84000000) || now - t0 > 20000;
                if (!done) {
                    const int cur = *(volatile int32_t *)(uintptr_t)(W + 0x5AF0);
                    int sl = -1; bool loading = false;
                    for (int q = 0; q < 2; q++) {
                        const uint32_t so = W + 0x49D0 + q * 0x880;
                        if (*(volatile int32_t *)(uintptr_t)(so + 8) == want_part) sl = q;
                        if (*(volatile int32_t *)(uintptr_t)(so + 8) >= 0 && *(volatile uint32_t *)(uintptr_t)so != 0x1C) loading = true;
                    }
                    const uint32_t so = W + 0x49D0 + (sl < 0 ? 0 : sl) * 0x880;
                    done = cur >= want_part ? !loading : enter && sl >= 0 && *(volatile uint8_t *)(uintptr_t)(so + 0x38) != 0;
                    const bool idle = *(volatile uint32_t *)(uintptr_t)(W + 0x5AE0) == 0x1C && *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) == 0 && !loading;
                    if (!done && idle && now - t0 > 1500 && now - treq > 3000 && cur == want_part - 1) {
                        treq = now;
                        *(volatile uint32_t *)(uintptr_t)(W + 0x5AE8) = enter ? 2u : 1u;
                        logf("coop: route: part %d - the ride missed its trigger: asked for it (+0x5AE8 = %d, part %d here)", want_part, enter ? 2 : 1, cur);
                    }
                }
                if (done) {
                    logf("coop: route: mark %s part %d: %s after %.1f s", enter ? "enter" : "advance", want_part, now - t0 > 20000 ? "GIVEN UP" : treq >= t0 ? "there (asked for)" : "there (the game's own trigger)", (now - t0) / 1000.0);
                    t0 = 0; mk++;
                } else hold = true;
            }
        }
        if (!hold) dist += sp * dt;
        if (dist >= total) { dist = total; arrived = 1; logf("coop: route: ARRIVED at the end of the route (%.0f m) - %.1f %.1f %.1f", total, f[0], f[1], f[2]); }
    }
    float d = dist - (g_cfg.coop_role == 2 ? 2.5f : 0.0f);     // the joiner trails behind the host
    if (d < 0.0f) d = 0.0f;
    int k = 0;
    while (k < npts - 2 && cum[k + 1] < d) k++;
    float seg = cum[k + 1] - cum[k], t = seg > 1e-4f ? (d - cum[k]) / seg : 0.0f;
    if (t > 1.0f) t = 1.0f;
    float want[3], yaw;
    for (int i = 0; i < 3; i++) want[i] = pts[k][i] + t * (pts[k + 1][i] - pts[k][i]);
    float dy = pts[k + 1][3] - pts[k][3];
    while (dy > 180.0f) dy -= 360.0f;
    while (dy < -180.0f) dy += 360.0f;
    yaw = pts[k][3] + t * dy;
    {   // COOP_ROUTE_YAW_OFS=<deg> (test, 20261118 partner-model clips): look that far off the recorded heading - 180 walks
        // the ghost BACKWARD, 90 sideways
        static float yofs = -9999.0f;
        if (yofs < -9000.0f) { char e[16] = {0}; yofs = GetEnvironmentVariableA("COOP_ROUTE_YAW_OFS", e, sizeof e) ? (float)atof(e) : 0.0f; }
        yaw += yofs;
    }
    // keep full health (the pilot cannot fight); never while downed logic is being tested
    float hp = *(volatile float *)(uintptr_t)(obj + 0x2F0);
    float full = (obj == g_player_max_obj && g_player_max_hp > 1.0f) ? g_player_max_hp : 1200.0f;
    if (!g_cfg.downed_at && hp > 0.0f && hp < full) *(volatile float *)(uintptr_t)(obj + 0x2F0) = full;
    if (arrived) return;                                        // standing at the end: the script / we control it
    volatile float *snap = (volatile float *)(uintptr_t)(obj + 0x190);
    float mx = want[0] - f[0], my = want[1] - f[1], mz = want[2] - f[2];
    f[0] += mx; f[1] += my; f[2] += mz;
    snap[0] += mx; snap[1] += my; snap[2] += mz;
    *(volatile float *)(uintptr_t)(ctrl + 0x18) = yaw;
    if (pit[k + 1] < 90.0f) *(volatile float *)(uintptr_t)(ctrl + 0x1C) = pit[k + 1];
    static uint32_t pl;
    if ((pl++ % 180) == 0) logf("coop: route: %.0f / %.0f m, at %.1f %.1f %.1f yaw %.0f", dist, total, want[0], want[1], want[2], yaw);
}

// REVIVE (owner 20261119): a downed player has 15 s to be revived (COOP_BLEED_MS); after that they are OUT until the
// next respawn (a main objective, coop_main_obj_poll). The partner revives by standing close (COOP_REVIVE_RADIUS, 2.5 m)
// - the countdown stops and a progress bar fills in 5 s (COOP_REVIVE_MS); walking away resets it. A revive costs the
// reviver 25 % of their full health; at 25 % or less they cannot revive (a popup says so). The DOWNED side owns the
// countdown (paused while the partner's packet carries a revive in progress); the STANDING side runs the revive and
// sends "CLRS" kind 1 (respawn at the downed spot, no 0.8 m offset). Packet: downed 1 = down, 2 = out; bleed = the
// countdown left (ms); revive = the sender's revive progress 0..1000.
volatile uint32_t g_coop_bled;                 // our downed player bled out (OUT): no revive, back at a main objective
volatile int g_coop_bleed_left_ms = 15000;     // our countdown while downed
volatile int g_coop_revive_prog;               // 0..1000: OUR revive of the downed partner
volatile uint32_t g_coop_peer_bleed_ms;        // the partner's countdown (their packet)
volatile uint32_t g_coop_peer_revive;          // the partner's revive progress of US (their packet)

// ---- Stage 2 capture C: the level stream interpreter journal (pilot 7 prep). ----
// FUN_001e1800 is the level entity-stream interpreter; its caller (FUN_001eb440) sets
// EDI to the record context and passes the stream pointer as the first stack arg
// (stream: [0]=record count, [1]=records base; 16-byte records: byte0 opcode + 3 dwords).
// The journal dumps the first records per level (cap-limited) so pilot 7 can replay one
// real case-0x0A spawn record through FUN_001df340.
extern "C" void coop_journal_stream(uint32_t edi, uint32_t args_base)
{
    static int jruns;
    if (jruns >= 4) return;
    if (!g_cfg.coop_log) return;
    jruns++;
    // args_base points at arg1's stack SLOT; the slot holds the stream struct pointer
    // (verified live: {count=983, records*} for mission 1's Vratska stream).
    uint32_t param = *(volatile uint32_t *)(uintptr_t)args_base;
    if (param < 0x10000 || param >= 0x84000000) {
        logf("coop: stream #%d: arg1 not a stream ptr (%08x)", jruns, param);
        return;
    }
    uint32_t cnt = *(volatile uint32_t *)(uintptr_t)param;
    uint32_t recs = *(volatile uint32_t *)(uintptr_t)(param + 4);
    logf("coop: stream #%d: struct %08x count %u records %08x (ctx EDI %08x)", jruns, param, cnt, recs, edi);
    if (recs < 0x10000 || recs >= 0x84000000) return;
    int show = cnt < 4096 ? (int)cnt : 4096;
    int n0a = 0;
    uint32_t hist[256] = {};
    for (int i = 0; i < show; i++) {
        uint32_t base = recs + (uint32_t)i * 0x10;
        uint8_t op = *(volatile uint8_t *)(uintptr_t)base;
        hist[op]++;
        if (op != 0x0A || n0a >= 8) continue;
        uint32_t a1 = *(volatile uint32_t *)(uintptr_t)(base + 4);
        uint32_t a2 = *(volatile uint32_t *)(uintptr_t)(base + 8);
        uint32_t a3 = *(volatile uint32_t *)(uintptr_t)(base + 12);
        float blk[8];
        memcpy(blk, (const void *)(uintptr_t)(a1 + 0x10), 32);
        logf("coop:   SPAWN rec %02d a1 %08x a2 %08x a3 %08x pos %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f",
             i, a1, a2, a3, blk[0], blk[1], blk[2], blk[3], blk[4], blk[5], blk[6], blk[7]);
        n0a++;
    }
    char line[300];
    int w = 0;
    for (int op = 0; op < 256; op++) {
        if (!hist[op]) continue;
        int need = snprintf(line + w, sizeof line - w, " %02x:%u", op, hist[op]);
        if (need < 0 || w + need >= (int)sizeof line) break;
        w += need;
    }
    logf("coop:   opcode histogram (%d records):%s", show, line);
}

// ---- Naked thunks (byte-for-byte replacement of patched instruction pairs). ----

// Pilot 12: the registration logger body (reads the capture channels; runs on the
// game thread between pushad/popad).
extern "C" void coop_log_registration(void)
{
    uint32_t body = g_regcap_body, worldv = g_regcap_world, caller = g_regcap_ret;
    if (body < 0x10000 || body >= 0x84000000) return;
    if (!g_regc_quiet)
    logf("coop: regc: body %08x vt %08x caller %08x pos %.1f %.1f %.1f",
         body, *(volatile uint32_t *)(uintptr_t)body, caller,
         *(volatile float *)(uintptr_t)(body + 0xA0),
         *(volatile float *)(uintptr_t)(body + 0xA4),
         *(volatile float *)(uintptr_t)(body + 0xA8));
    (void)worldv;
    // pilot 13c: adopt the redirected pawn (the world-register return address sits
    // in FUN_001df440: 001df582/001df587) as the LAN-drive puppet for our pose
    if (g_regcap_on && g_coop_clone && caller >= 0x001df500 && caller <= 0x001df600 && !g_rematch_hit) {
        float bx = *(volatile float *)(uintptr_t)(body + 0xA0);
        float by = *(volatile float *)(uintptr_t)(body + 0xA4);
        float bz = *(volatile float *)(uintptr_t)(body + 0xA8);
        float dx = bx - g_rematch_pos[0], dz = bz - g_rematch_pos[2];
        if (dx * dx + dz * dz < 1.0f) {
            g_rematch_hit = 1;
            g_p10_gdst = body;
            g_p10_done = 1;
            g_coop_clone_on = 1;
            g_coop_clone_pos[0] = bx;
            g_coop_clone_pos[1] = by;
            g_coop_clone_pos[2] = bz;
            logf("coop: p13c: FACTORY PAWN ADOPTED: %08x at %.1f %.1f %.1f", body, bx, by, bz);
        }
    }
}

// Pilot 12b: the pawn-def logger (def = the spawn definition struct the army of
// factory calls pass; one dump per pawn spawn, ~4 per mission).
extern "C" void coop_log_pawn_def(void)
{
    uint32_t n = ++g_pawncap_n;
    {   // ar5 / ar6: a spawner re-spawns with the previous body's +0x324 as the new enemy's brain - when
        // that body was the clone or a puppet it is OUR private copy (the clone's 03963010 brained 14
        // new enemies; a puppet's crashed the renderer in ar3). Give the factory the game's class instead.
        uint32_t o = g_pawncap_owner, fix = 0;
        if (o && o == g_aim_link) {
            // sp3: the CLONE's private brain came off the game's free list while the clone lives; its class
            // is still the brain of the natural pawn it was copied with -> do not hand that out. The new enemy
            // keeps this brain; the clone gets a fresh private copy next frame.
            // sp5: resetting and waiting for coop_aim_body left the clone brainless for good (its +0x324 still
            // held the old native-memory copy, which coop_aim_body will not copy) -> no aim / fire / enemy tick.
            // Make the new copy now, from the original class.
            // free slots: the class agent was handed back to the game - it may be another enemy's brain now; the new
            // copy comes from the snapshot taken when it was freed
            uint32_t nl = coop_src_freed(g_aim_link_src) ? coop_clone_link_from_snap(g_p10_gdst)
                        : (g_aim_link_src >= 0x80000000 && g_aim_link_src < 0x84000000 && g_p10_gdst) ? coop_make_private_link(g_p10_gdst, g_aim_link_src) : 0;
            logf("coop: spawn #%u: the clone's private brain %08x was reused by the game - the clone got a new copy %08x", n, o, nl);
            if (nl) g_aim_link = nl;
            o = 0;
        }
        for (int i = 0; i < g_pl_n && !fix; i++) if (g_pl[i].link == o && g_pl[i].orig) fix = g_pl[i].orig;
        for (int i = 0; i < 128 && !fix; i++) if (g_pl_all[i].link == o && g_pl_all[i].orig) fix = g_pl_all[i].orig;
        if (fix) {   // is that class still the brain of a LIVE enemy (directly, or behind one of our private links)?
            uint32_t mgr = *(volatile uint32_t *)(uintptr_t)0x2D1980, arr = 0, user = 0;
            if (mgr >= 0x80000000 && mgr < 0x84000000) arr = *(volatile uint32_t *)(uintptr_t)(mgr + 0x79BC);
            for (int i = 0; arr >= 0x80000000 && arr < 0x84000000 && i < 16 && !user; i++) {
                uint32_t b = *(volatile uint32_t *)(uintptr_t)(arr + 4 * i);
                if (b < 0x80000000 || b >= 0x84000000 || !(*(volatile float *)(uintptr_t)(b + 0x2F0) > 0.0f)) continue;
                uint32_t l = *(volatile uint32_t *)(uintptr_t)(b + 0x324);
                if (l == fix) user = b;
                for (int q = 0; q < g_pl_n && !user; q++) if (g_pl[q].body == b && g_pl[q].link == l && g_pl[q].orig == fix) user = b;
            }
            // m1p4 test (joiner crash 0x19D493 on our clone's brain): the class behind one of our links was the brain of
            // OUR SELF MODEL (own spawn) - the swap gave it to a new enemy, two bodies on one brain. Our own bodies'
            // brains are never handed out.
            for (int q = 0; q < g_own_brains_n && !user; q++) if (g_own_brains[q] == fix) user = 0xFFFFFFFF;
            static int cl;
            if (user && cl++ < 60) logf("coop: spawn #%u: class %08x (for our link %08x) is still the brain of %s %08x - no swap, the copy stays", n, fix, o, user == 0xFFFFFFFF ? "OUR own body" : "live enemy", user);
            if (user) fix = 0;
        }
        if (fix && g_pawncap_owner_slot >= 0x10000) {
            *(volatile uint32_t *)(uintptr_t)g_pawncap_owner_slot = fix;
            g_pawncap_owner = fix;
            static int fl;
            if (fl++ < 300) logf("coop: spawn #%u: owner %08x is one of our private links - the factory gets its class %08x", n, o, fix);
        }
    }
    uint32_t owner = g_pawncap_owner, def = g_pawncap_def, mgrv = g_pawncap_mgr;
    uint32_t ctx = g_pawncap_ctx;
    {   // ENEMY IDENTITY hunt: which level unit does this spawn come from? (owner / def / ctx pointers into the unit array)
        const uint32_t v[3] = {owner, def, ctx}; const char *nm[3] = {"owner", "def", "ctx"};
        for (int i = 0; i < 3; i++)
            if (g_unit_arr && v[i] >= g_unit_arr && v[i] < g_unit_arr + g_unit_cnt * 0x1D0)
                logf("coop: spawn #%u: %s %08x = unit %u (+%x)", n, nm[i], v[i], (v[i] - g_unit_arr) / 0x1D0, (v[i] - g_unit_arr) % 0x1D0);
        if (n <= 40) {
            uint32_t dw[16] = {0};
            if (def >= 0x10000 && def < 0x84000000) coop_safe_copy(dw, def, 64);
            logf("coop: spawn #%u: owner %08x def %08x ctx %08x (unit array %08x, %u units) | model words d8 %08x d9 %08x d10 %08x d11 %08x d12 %08x d13 %08x",
                 n, owner, def, ctx, g_unit_arr, g_unit_cnt, dw[8], dw[9], dw[10], dw[11], dw[12], dw[13]);
        }
    }
    {   // TRIGGER HUNT (env COOP_SPAWN_STACK=1): the game return addresses on the stack at every natural
        // spawn after the level start - the script / trigger code that caused the spawn is among them
        static int ss = -1;
        if (ss < 0) { char e[8] = {0}; ss = GetEnvironmentVariableA("COOP_SPAWN_STACK", e, sizeof e) && e[0] == '1'; }
        if (ss && n <= 60) {
            const uint32_t *sp = (const uint32_t *)_AddressOfReturnAddress();
            char buf[700]; int o = 0, cnt = 0;
            for (int i = 0; i < 0x300 && cnt < 40 && o < 660; i++) {
                uint32_t v = 0;
                if (!coop_safe_copy(&v, (uint32_t)(uintptr_t)(sp + i), 4)) break;
                if (v >= 0x00011000 && v < 0x00230000) { o += snprintf(buf + o, sizeof buf - o, " %06x", v); cnt++; }
            }
            logf("coop: spawn #%u stack:%s", n, buf);
        }
    }
    if (owner >= 0x80000000 && owner < 0x84000000) {
        bool have = false;
        for (int i = 0; i < g_class_objs_n; i++) if (g_class_objs[i] == owner) have = true;
        if (!have && g_class_objs_n < 24) g_class_objs[g_class_objs_n++] = owner;
    }
    if (ctx >= 0x80000000 && ctx < 0x84000000 && def >= 0x10000 && def < 0x84000000) {   // build-missing: the def words per spawn point (the def sits on the stack)
        uint32_t ww[14] = {0};
        if (coop_safe_copy(ww, def + 0x20, sizeof ww)) {
            int q = -1;
            for (int i = 0; i < g_ctx_wpn_n; i++) if (g_ctx_wpn[i].ctx == ctx) q = i;
            if (q < 0) q = g_ctx_wpn_n < 64 ? g_ctx_wpn_n++ : (int)(g_ctx_wpn_w++ % 64);
            g_ctx_wpn[q].ctx = ctx; memcpy(g_ctx_wpn[q].dw, ww, sizeof ww); memset(g_ctx_wpn[q].afp, 0, 16);
            uint32_t ap = ww[18 - 8];
            if (ap >= 0x80000000 && ap < 0x84000000) coop_safe_copy(g_ctx_wpn[q].afp, ap, 16);
        }
    }
    if (ctx >= 0x80000000 && ctx < 0x84000000) {   // enemy identity: the ordinal of this spawn at its spawn point
        // PER PART LOAD (owner two-PC play 20261220, mission 4 hot join: unseen shooters and frozen enemies on the joiner all the
        // way through): the id's ordinal counted EVERY spawn at this ADDRESS since the level load - and a later part reuses its
        // slot's memory (parts 1 / 3 / 5 / 7 in slot 0). The host, playing from the start, counted part 1's spawns into part 5's
        // spawn point 81af1ad0 (host id 9070d9d4 = #3); the hot joiner, loaded at checkpoint 2, never had part 1 (#1, id 906ed9d2):
        // the host's enemy had no puppet here (shots from nowhere) and ours had no host twin (never driven: frozen 40+ s). The
        // count now starts again when another part holds this address's slot - the same on both copies however they got there.
        int32_t cpart = coop_ctx_part(ctx);
        int k = -1;
        for (int i = 0; i < g_spawn_ctx_n; i++) if (g_spawn_ctx[i].ctx == ctx) k = i;
        if (k >= 0 && g_spawn_ctx[k].part != cpart) {
            static uint32_t rl;
            if (rl++ < 60) logf("coop: enemy id: spawn point %08x now belongs to part %d (was %d, %u spawns) - its count starts again", ctx, cpart, g_spawn_ctx[k].part, g_spawn_ctx[k].count);
            g_spawn_ctx[k].count = 0; g_spawn_ctx[k].part = cpart;
        }
        if (k < 0 && g_spawn_ctx_n < COOP_SPAWN_CTX_MAX) { k = g_spawn_ctx_n++; g_spawn_ctx[k].ctx = ctx; g_spawn_ctx[k].count = 0; g_spawn_ctx[k].part = cpart; }
        if (k < 0) { static uint32_t fl; if ((fl++ % 50) == 0) logf("coop: enemy id: WARNING the spawn point table is full (%d) - spawn point %08x gets no counter (its enemies share one id)", g_spawn_ctx_n, ctx); }
        if (k >= 0) {
            g_spawn_ctx[k].count++;
            if (g_spawn_pend_n >= 32) { memmove(g_spawn_pend, g_spawn_pend + 1, 31 * sizeof g_spawn_pend[0]); g_spawn_pend_n = 31; }
            g_spawn_pend[g_spawn_pend_n].ctx = ctx; g_spawn_pend[g_spawn_pend_n].ord = g_spawn_ctx[k].count;
            g_spawn_pend[g_spawn_pend_n].ms = GetTickCount64(); g_spawn_pend_n++;
        }
    }
    if (def < 0x10000 || def >= 0x84000000) return;
    // pilot 13e: cache the def words (the last real spawn's values)
    memcpy((void *)g_defcache, (const void *)(uintptr_t)def, 0x38);
    // pilot 13f: chain OUR factory call at the natural spawn #4 ENTRY - the one
    // instant the def's runtime links are freshest (the game reuses/refills its
    // requester objects per spawn; later = stale = the 13b crash). Full-size
    // copy (the factory's FUN_001d21f0(def) walks far past 0x38 - the 13e crash).
    // FRIENDLY LOOK (owner, day 15: "fixed friendly look" - the lobby step 4 choice): the clone (and the self model)
    // chain onto the level's SQUAD soldier when it has one. A spawn whose request (def) is the one the previous spawn
    // used and whose previous body came out on the player's side (team +0x39C 0 = ours; the immortal squad) is a
    // squad spawn: its links are as fresh as spawn #4's. Otherwise (no squad before #4) spawn #4 as before.
    // Both copies see the same spawn order, so they decide alike. Env COOP_FRIENDLY_LOOK=0 = always #4.
    static uint32_t prev_def, prev_ctx;
    static int friendly = -1;
    if (friendly < 0) { char e[8] = {0}; friendly = !(GetEnvironmentVariableA("COOP_FRIENDLY_LOOK", e, sizeof e) && e[0] == '0'); }
    bool chain_now = false;
    // level survey 20261114: missions 4 and 5 crashed ~1 s in on both copies (AV 0x1A0086, FUN_001A0050(brain + 0x1EC0)
    // with a null body at +0x1ED0): the brain was 8014F220 = this FIRST natural spawn's own, and our two own-spawn
    // builds ran NESTED inside its entry (the factory's per-spawn state reused) - that unit came out with no body link
    // and its AI action read [0 + 0xC4]. The own spawn is no longer built here: the first play tick builds it (the
    // mission 1 path, which never had a natural spawn before it), the same moment on both copies.
    // (was: if (!g_p10_done && coop_own_spawn_on() && owner >= 0x80000000) coop_spawn_own(nullptr, "first natural spawn's entry");)
    // own spawn on: the clone is built on the first play tick - the old chain (spawn #4 / the squad soldier's look) stays off
    if (g_p13_on && !g_p10_done && g_coop_clone && !coop_own_spawn_on()) {
        if (n == 1) { prev_def = 0; prev_ctx = 0; }
        if (friendly && n >= 2 && n <= 4 && def == prev_def && prev_ctx) {
            uint32_t s16[16]; uint32_t ns = enemy_slots(s16), ally = 0, team = 0xFF; float hp = 0;
            for (uint32_t k = 0; k < ns && !ally; k++) {
                uint32_t b = s16[k], cx = 0;
                if (b == g_p10_gdst || !coop_safe_copy(&cx, b + 0x31C, 4) || cx != prev_ctx) continue;
                coop_safe_copy(&team, b + 0x39C, 4); coop_safe_copy(&hp, b + 0x2F0, 4);
                ally = b;
            }
            logf("coop: friendly look: spawn #%u reuses spawn #%u's request; that body %08x team %u hp %g -> %s", n, n - 1, ally, team, hp,
                 ally && team == 0 ? "a SQUAD spawn: the clone chains here" : "not the squad");
            if (ally && team == 0) chain_now = true;
        }
        if (n == 4) chain_now = true;   // fallback: as before
        prev_def = def; prev_ctx = ctx;
    }
    if (chain_now && g_p13_on && !g_p10_done && g_coop_clone) coop_squad_donor_step();   // before the clone's type is chosen
    if (chain_now && g_p13_on && !g_p10_done && g_coop_clone) {
        // the cinematic camera (static, alive from boot) - the player bridge has
        // NOT fired yet at spawn time (52.7 s vs ~60 s), so no ctrl basis exists
        uint32_t cam = 0x801FD1B0;
        const float *eye = (const float *)(uintptr_t)(cam + 0x100);
        const float *fwd = (const float *)(uintptr_t)(cam + 0xF0);
        const float *lrow = (const float *)(uintptr_t)(cam + 0xD0);
        if (!(eye[0] == 0.0f && eye[2] == 0.0f)) {
            float tx = eye[0] + 4.0f * fwd[0] + 3.0f * lrow[0];
            float ty = eye[1] - 1.5f;
            float tz = eye[2] + 4.0f * fwd[2] + 3.0f * lrow[2];
            float yawdeg = 0.0f;
            float sy2 = fwd[0], cz2 = fwd[2];
            float len2 = sy2 * sy2 + cz2 * cz2;
            if (len2 > 1e-6f) yawdeg = 57.2957795f * (float)atan2(sy2, cz2);
            uint32_t defcopy = (uint32_t)_aligned_malloc(0x400, 16);
            if (defcopy) {
                // def lives on the caller's stack: copy only the fields the factory
                // reads (deepest = +0x54, FUN_001d21f0); 0x400 crossed the stack top
                // (run 38 AV). Zero the rest of the buffer.
                memset((void *)(uintptr_t)defcopy, 0, 0x400);
                memcpy((void *)(uintptr_t)defcopy, (const void *)(uintptr_t)def, 0x60);
                coop_clone_type_override(defcopy);
                *(volatile float *)(uintptr_t)(defcopy + 0x10) = tx;
                *(volatile float *)(uintptr_t)(defcopy + 0x14) = ty;
                *(volatile float *)(uintptr_t)(defcopy + 0x18) = tz;
                *(volatile float *)(uintptr_t)(defcopy + 0x1C) = yawdeg;
                g_fact_mgr = mgrv;          // live, this instant
                g_fact_a1 = owner;           // live class object
                g_fact_def = defcopy;        // full-size copy, our pose
                g_fact_ctx = ctx;            // live class ctx
                // snapshot the requester frame BEFORE the call: our chained factory
                // call re-enters coop_thunk_pawncap and overwrites g_pawncap_ebp with
                // OUR frame (run 49 read 00200216/00/1 instead of the real pointers;
                // run 50 watch: the requester writes 81b111c0/02/81afd2f0 at 1af982..98e)
                uint32_t rbp = g_pawncap_ebp;
                coop_thunk_factory();
                uint32_t newBody = g_fact_out;
                if (newBody >= 0x80100000 && newBody < 0x84000000) {
                    // replay the requester's post-call steps (0x1af96c) on OUR body,
                    // with the live requester frame (spawn #4's own args)
                    if (rbp >= 0x10000 && rbp < 0x84000000) {
                        uint32_t a5 = *(volatile uint32_t *)(uintptr_t)(rbp + 0x18);
                        uint32_t a9 = *(volatile uint32_t *)(uintptr_t)(rbp + 0x28);
                        uint8_t a10 = *(volatile uint8_t *)(uintptr_t)(rbp + 0x2C);
                        uint32_t k = *(volatile uint32_t *)(uintptr_t)0x295CEC;
                        *(volatile uint32_t *)(uintptr_t)(newBody + 0x10) = a9;
                        *(volatile uint8_t *)(uintptr_t)(newBody + 0x14) = a10;
                        *(volatile uint32_t *)(uintptr_t)(newBody + 0x31C) = a5;
                        *(volatile uint32_t *)(uintptr_t)(newBody + 0x2F0) = k;
                        logf("coop: p13f: post-steps replayed (ebp %08x): +10=%08x +14=%02x +31C=%08x +2F0=%08x",
                             rbp, a9, a10, a5, k);
                        // run 52 watch: health +0x2F0 zeroed 1 frame after spawn at
                        // 001df7f3 = FUN_001df630, the fall/landing physics (fatal
                        // landing: the ctor seeds the old pose from the pose globals =
                        // natural #4's spot ~9 m away -> one-frame "impact"). Its first
                        // test is `[esi+0x3a7] != 0 -> skip`: opt the LAN-driven puppet
                        // out of fall physics (we drive its position every frame).
                        *(volatile uint8_t *)(uintptr_t)(newBody + 0x3A7) = 1;
                    } else {
                        logf("coop: p13f: post-steps SKIPPED - bad requester ebp %08x", rbp);
                    }
                    g_p10_gdst = newBody;
                    g_p10_done = 1;
                    g_coop_clone_on = 1;
                    g_coop_clone_pos[0] = *(volatile float *)(uintptr_t)(newBody + 0xA0);
                    g_coop_clone_pos[1] = *(volatile float *)(uintptr_t)(newBody + 0xA4);
                    g_coop_clone_pos[2] = *(volatile float *)(uintptr_t)(newBody + 0xA8);
                    logf("coop: p13f: CHAINED factory built %08x at %.1f %.1f %.1f",
                         newBody, g_coop_clone_pos[0], g_coop_clone_pos[1], g_coop_clone_pos[2]);
                    // SELF MODEL: a second chained call, same instant, same live links (both copies build it, so
                    // the spawn counters stay equal). Built parked 100 m below the clone's spot.
                    static int self_on = -1;
                    if (self_on < 0) { char e[8] = {0}; self_on = g_cfg.coop_downed && !(GetEnvironmentVariableA("COOP_SELF_MODEL", e, sizeof e) && e[0] == '0'); }
                    uint32_t dc2 = self_on ? (uint32_t)_aligned_malloc(0x400, 16) : 0;
                    if (dc2) {
                        memset((void *)(uintptr_t)dc2, 0, 0x400);
                        memcpy((void *)(uintptr_t)dc2, (const void *)(uintptr_t)def, 0x60);
                        coop_clone_type_override(dc2);
                        *(volatile float *)(uintptr_t)(dc2 + 0x10) = tx;
                        *(volatile float *)(uintptr_t)(dc2 + 0x14) = ty - 100.0f;
                        *(volatile float *)(uintptr_t)(dc2 + 0x18) = tz;
                        *(volatile float *)(uintptr_t)(dc2 + 0x1C) = yawdeg;
                        g_fact_mgr = mgrv; g_fact_a1 = owner; g_fact_def = dc2; g_fact_ctx = ctx;
                        coop_thunk_factory();
                        uint32_t sb = g_fact_out;
                        if (sb >= 0x80100000 && sb < 0x84000000 && sb != newBody) {
                            if (rbp >= 0x10000 && rbp < 0x84000000) {
                                *(volatile uint32_t *)(uintptr_t)(sb + 0x10) = *(volatile uint32_t *)(uintptr_t)(rbp + 0x28);
                                *(volatile uint8_t *)(uintptr_t)(sb + 0x14) = *(volatile uint8_t *)(uintptr_t)(rbp + 0x2C);
                                *(volatile uint32_t *)(uintptr_t)(sb + 0x31C) = *(volatile uint32_t *)(uintptr_t)(rbp + 0x18);
                            }
                            *(volatile float *)(uintptr_t)(sb + 0x2F0) = 3.4028235e38f;
                            *(volatile uint8_t *)(uintptr_t)(sb + 0x3A7) = 1;     // no fall physics: we place it
                            g_coop_self_body = sb; g_self_link = 0; g_self_link_src = 0;
                            g_self_park[0] = tx; g_self_park[1] = ty - 100.0f; g_self_park[2] = tz;
                            logf("coop: self model: built %08x (parked at %.1f %.1f %.1f) - shown crouched where we go down",
                                 sb, tx, ty - 100.0f, tz);
                        } else logf("coop: self model: chained call returned %08x - no self model this level", sb);
                    }
                } else {
                    logf("coop: p13f: chained call returned %08x", newBody);
                }
            }
        }
    }
    if (g_regc_quiet) return;
    logf("coop: pawncap: spawn #%u mgr %08x a1 %08x def %08x ctx %08x", n, mgrv, owner, def, ctx);
    uint32_t d[14];
    memcpy(d, (const void *)g_defcache, 56);
    logf("coop: pawndef 0-7 : %08x %08x %08x %08x %08x %08x %08x %08x",
         d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    logf("coop: pawndef 8-13: %08x %08x %08x %08x %08x %08x",
         d[8], d[9], d[10], d[11], d[12], d[13]);
}

// two-PC play 20261114 (owner): "pausing the game doesn't remove in-game input for the player - can still move, fire,
// throw grenades". Co-op keeps the world running under the pause menu (install_no_pause), and this player update runs
// inside it; single player runs neither while paused. While co-op is on and our pause menu is open, the game's player
// update is skipped (our bridge above still runs: the partner keeps getting our state).
volatile uint32_t g_skip_player;
void coop_arm_survey()
{
    static int on = -1; static FILE *af; static int saved_shot, saved_rel, saved_run, nlog;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_ARM_SURVEY", e, sizeof e) && e[0] == '1'; }   // tests only
    if (!on || !g_cfg.coop_role) return;
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    uint64_t now = GetTickCount64();
    for (uint32_t i = 0; i < 16; i++) {
        ArmWin &a = g_arm[i];
        uint32_t b = i < ns ? s[i] : 0;
        if (a.body != b) { memset(&a, 0, sizeof a); a.body = b; a.last_clip = -1; }
        if (!b || b == g_p10_gdst || coop_is_self(b)) continue;
        uint32_t W = 0, ctx = 0; int16_t clip = -1;
        if (!coop_safe_copy(&W, b + 0x278 + 0x28, 4) || W < 0x80000000 || W >= 0x84000000) continue;
        if (!coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000 || !coop_safe_copy(&clip, ctx + 0x18, 2)) continue;
        uint32_t blk = coop_anim_blk(b), arr = 0;
        float m[25][16];
        bool have = blk && coop_safe_copy(&arr, blk + 0x50, 4) && arr >= 0x80000000 && arr < 0x84000000 && coop_safe_copy(m, arr, sizeof m);
        if (have) for (int k = 0; k < 25 && have; k++) for (int q = 12; q < 15; q++) if (!(fabsf(m[k][q]) < 10.0f)) have = false;
        int ev = 0;
        if (a.last_clip >= 0 && clip >= 0 && clip != a.last_clip) ev = clip < a.last_clip ? 1 : 2;
        // RUN (owner 20261201: "it's probably a whole body animation rig where we just need the upper body part"): a soldier
        // moving over 3 m/s in its normal run - its main clip is not the vault (be3de8e1/2/3) nor the dodge (be3ce8a6/a7)
        uint32_t runh = 0; float rsp = 0.0f;
        if (!ev && blk) {
            coop_safe_copy(&runh, blk + 0x10, 4); coop_safe_copy(&rsp, b + 0x2D8, 4);
            bool skip = (runh & 0xFFFFFFF0u) == 0xBE3DE8E0u || runh == 0xBE3CE8A6u || runh == 0xBE3CE8A7u;
            if (rsp > 3.0f && !skip) ev = 3;
        }
        a.last_clip = clip;
        if (ev && have && !a.on) {
            a.on = 1; a.tag = ev; a.t0 = now; a.frames = 0; a.wtype = (uint32_t)weapon_type(W); a.maxd[0] = a.maxd[1] = 0;
            for (int h = 0; h < 2; h++) for (int q = 0; q < 3; q++) a.base[h][q] = m[23 + h][12 + q];
            bool shotgun = a.wtype == 1 || a.wtype == 13;
            a.saving = 0;
            if ((ev == 1 && shotgun && saved_shot < 6) || (ev == 2 && saved_rel < 6) || (ev == 3 && saved_run < 8)) {
                if (!af) af = fopen("arm_survey.bin", "wb");
                if (af) { a.saving = 1; if (ev == 1) saved_shot++; else if (ev == 2) saved_rel++; else saved_run++; }
            }
            if (ev == 3 && nlog < 300) logf("coop: arm survey: soldier %08x RUN starts at %.1f m/s, clip %08x", b, rsp, runh);
        }
        if (!a.on) continue;
        if (have) {
            for (int h = 0; h < 2; h++) {
                float dx = m[23 + h][12] - a.base[h][0], dy = m[23 + h][13] - a.base[h][1], dz = m[23 + h][14] - a.base[h][2];
                float d = sqrtf(dx * dx + dy * dy + dz * dz);
                if (d > a.maxd[h]) a.maxd[h] = d;
            }
            if (a.saving && af) { uint32_t hd[4] = {(uint32_t)a.tag, b, a.wtype, a.frames}; fwrite(hd, 4, 4, af); fwrite(m, 64, 25, af); fflush(af); }
            a.frames++;
        }
        if (now - a.t0 >= 1500) {
            a.on = 0;
            if (nlog++ < 300)
                logf("coop: arm survey: soldier %08x weapon type %u %s: hands moved up to %.0f / %.0f cm in 1.5 s (%u frames%s)",
                     b, a.wtype, a.tag == 1 ? "SHOT" : a.tag == 2 ? "RELOAD" : "RUN", a.maxd[0] * 100.0f, a.maxd[1] * 100.0f, a.frames, a.saving ? ", saved" : "");
        }
    }
}
// RELOAD SURVEY (owner 20261129: "the enemy do reload when crouched but you recorded no arm animation, perhaps we should
// just take the upper body animation and work from there"). The arm survey started its 1.5 s window when the magazine
// count ROSE - but the magazine refills at the END of the reload animation, so the window began after the arms had moved.
// Now each soldier keeps a rolling buffer of its last 3.2 s of bones (30 a second, the 25-bone rig, model space); when its
// magazine refills, the 3.2 s before and 0.6 s after are written to reload_survey.bin (first 8 reloads): per frame
// {u32 tag 'RLD1', u32 body, u32 wtype, i32 ms from the refill, 25 x 16 floats}. Log only; COOP_RELOAD_SURVEY=1 = on.

RlRing *g_rl;
void coop_reload_survey()
{
    static int on = -1; static FILE *f; static int saved, nlog;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_RELOAD_SURVEY", e, sizeof e) && e[0] == '1'; }
    static int smax = -1; if (smax < 0) { char e[8] = {0}; smax = GetEnvironmentVariableA("COOP_RELOAD_SURVEY_MAX", e, sizeof e) ? atoi(e) : 8; }
    // MELEE SURVEY (owner 20261215: "look for a melee animation for the self model ... the shielded enemy perform a melee",
    // mission 3): an ENEMY soldier (+0x39C == 1) that comes within COOP_MELEE_SURVEY_DIST (2.5 m, flat) of our player gets its last 3.2 s and the
    // next 1.5 s written to melee_survey.bin - per frame {u32 'MEL1', body, wtype, i32 ms from the approach, u32 its main
    // clip hash ([blk+0x10])}, 25 x 16 floats; then 5 s before that soldier is taken again; max COOP_MELEE_SURVEY_MAX (8).
    static int mon = -1, mmax = 8, msaved; static float mdist = 2.5f; static FILE *mf;
    if (mon < 0) {
        char e[16] = {0}; mon = GetEnvironmentVariableA("COOP_MELEE_SURVEY", e, sizeof e) && e[0] == '1';
        if (GetEnvironmentVariableA("COOP_MELEE_SURVEY_MAX", e, sizeof e)) mmax = atoi(e);
        if (GetEnvironmentVariableA("COOP_MELEE_SURVEY_DIST", e, sizeof e)) mdist = (float)atof(e);
    }
    // COOP_RELOAD_SURVEY_TYPES="1,13" = only those weapon types reload-recorded; COOP_MELEE_SURVEY_SKIP="15,4,6" = types the
    // melee survey ignores (mission 4 test: the rifle soldiers walking past filled it)
    static uint64_t rl_types = ~0ull, mel_skip = 0; static int tparsed;
    if (!tparsed) {
        tparsed = 1; char e[128] = {0};
        auto parse = [](const char *t) { uint64_t m = 0; for (const char *q = t; *q;) { int v = atoi(q); if (v >= 0 && v < 64) m |= 1ull << v; while (*q && *q != ',') q++; if (*q) q++; } return m; };
        if (GetEnvironmentVariableA("COOP_RELOAD_SURVEY_TYPES", e, sizeof e)) rl_types = parse(e);
        if (GetEnvironmentVariableA("COOP_MELEE_SURVEY_SKIP", e, sizeof e)) mel_skip = parse(e);
    }
    bool rl_on = on && saved < smax, mel_on = mon && msaved < mmax;
    if (!(rl_on || mel_on) || !g_cfg.coop_role) return;
    if (!g_rl) { g_rl = (RlRing *)calloc(16, sizeof(RlRing)); if (!g_rl) { on = 0; return; } for (int i = 0; i < 16; i++) g_rl[i].last_clip = -1; }
    uint32_t s[16]; uint32_t ns = enemy_slots(s);
    uint64_t now = GetTickCount64();
    for (uint32_t i = 0; i < 16; i++) {
        RlRing &r = g_rl[i];
        uint32_t b = i < ns ? s[i] : 0;
        if (r.body != b) { r.body = b; r.last_clip = -1; r.armed = 0; r.head = 0; r.n = 0; r.last_ms = 0; r.mel_armed = 0; r.mel_cool = 0; }
        if (!b || b == g_p10_gdst || coop_is_self(b)) continue;
        uint32_t W = 0, ctx = 0; int16_t clip = -1;
        if (!coop_safe_copy(&W, b + 0x278 + 0x28, 4) || W < 0x80000000 || W >= 0x84000000) continue;
        if (!coop_safe_copy(&ctx, W + 0xF4, 4) || ctx < 0x80000000 || ctx >= 0x84000000 || !coop_safe_copy(&clip, ctx + 0x18, 2)) continue;
        // owner on -123: a gun CHANGE also raised the count (the new gun's magazine) - only the same gun's refill is a reload
        bool refill = r.last_clip >= 0 && clip > r.last_clip && W == r.W;
        r.last_clip = clip; r.W = W;
        int wtn = weapon_type(W);
        if (rl_on && refill && !r.armed && r.n >= 30 && wtn >= 0 && wtn < 64 && (rl_types >> wtn & 1)) { r.armed = 1; r.refill_ms = now; r.wtype = (uint32_t)wtn; }
        {   // once per weapon type: who carries it and their attachment slots (+0x258..+0x274) - to tell the shielded enemy
            static uint64_t seen; uint8_t tm = 0; coop_safe_copy(&tm, b + 0x39C, 1);
            if (wtn >= 0 && wtn < 64 && !(seen >> wtn & 1)) {
                seen |= 1ull << wtn; uint32_t at[8] = {0}; coop_safe_copy(at, b + 0x258, sizeof at);
                uint32_t eh[2] = {0, 0}, ent = 0; if (coop_safe_copy(&ent, W + 0xE8, 4) && ent >= 0x80000000 && ent < 0x84000000) coop_safe_copy(eh, ent, 8);
                logf("coop: survey: weapon type %d (%08x_%08x) first on soldier %08x team %u | attachments %08x %08x %08x %08x %08x %08x %08x %08x",
                     wtn, eh[1], eh[0], b, tm, at[0], at[1], at[2], at[3], at[4], at[5], at[6], at[7]);
            }
        }
        if (now - r.last_ms < 33) continue;   // 30 a second
        uint32_t blk = coop_anim_blk(b), arr = 0;
        if (!blk || !coop_safe_copy(&arr, blk + 0x50, 4) || arr < 0x80000000 || arr >= 0x84000000) continue;
        if (!coop_safe_copy(r.fr[r.head], arr, sizeof r.fr[0])) continue;
        r.ms[r.head] = (int32_t)(now & 0x7FFFFFFF);
        r.clip[r.head] = 0; coop_safe_copy(&r.clip[r.head], blk + 0x10, 4);
        r.head = (r.head + 1) % 135; if (r.n < 135) r.n++;
        r.last_ms = now;
        if (mel_on && g_player_max_obj >= 0x80000000 && g_player_max_obj < 0x84000000) {
            float pf[3] = {0, 0, 0}, ef[3] = {0, 0, 0};
            coop_safe_copy(pf, g_player_max_obj + 0xA0, 12); coop_safe_copy(ef, b + 0xA0, 12);
            float dx = pf[0] - ef[0], dz = pf[2] - ef[2], dd = sqrtf(dx * dx + dz * dz);
            uint8_t team = 0; coop_safe_copy(&team, b + 0x39C, 1);   // 1 = an enemy (mission 5 test: the squadmates beside us fired it)
            if (team == 1 && !(wtn >= 0 && wtn < 64 && (mel_skip >> wtn & 1)) && !r.mel_armed && r.n >= 60 && dd < mdist && now >= r.mel_cool && fabsf(pf[1] - ef[1]) < 2.0f) {
                r.mel_armed = 1; r.mel_ms = now; r.wtype = (uint32_t)weapon_type(W);
                logf("coop: melee survey: soldier %08x (weapon type %u) within %.1f m of our player - recording", b, r.wtype, dd);
            }
            if (r.mel_armed && now - r.mel_ms >= 1500) {
                if (!mf) mf = fopen("melee_survey.bin", "wb");
                if (mf) {
                    uint32_t start = (r.head + 135 - r.n) % 135;
                    uint32_t nclips = 0, last = 0;
                    for (uint32_t k = 0; k < r.n; k++) {
                        uint32_t q = (start + k) % 135;
                        uint32_t hd[5] = {0x314C454Du, b, r.wtype, (uint32_t)(r.ms[q] - (int32_t)(r.mel_ms & 0x7FFFFFFF)), r.clip[q]};
                        fwrite(hd, 4, 5, mf); fwrite(r.fr[q], 64, 25, mf);
                        if (r.clip[q] != last) { nclips++; last = r.clip[q]; }
                    }
                    fflush(mf); msaved++;
                    logf("coop: melee survey: soldier %08x weapon type %u - %u frames saved (#%d), %u clip changes, now %.1f m away",
                         b, r.wtype, r.n, msaved, nclips, dd);
                }
                r.mel_armed = 0; r.mel_cool = now + 5000;
            }
        }
        static int post = -1; if (post < 0) { char e[12] = {0}; post = GetEnvironmentVariableA("COOP_RELOAD_SURVEY_POST", e, sizeof e) ? atoi(e) : 600; }
        if (r.armed && now - r.refill_ms >= (uint64_t)post) {   // COOP_RELOAD_SURVEY_POST (0.6 s) after the refill: write the whole ring
            if (!f) f = fopen("reload_survey.bin", "wb");
            if (f) {
                uint32_t start = (r.head + 135 - r.n) % 135;
                for (uint32_t k = 0; k < r.n; k++) {
                    uint32_t q = (start + k) % 135;
                    uint32_t hd[4] = {0x31444C52u, b, r.wtype, (uint32_t)(r.ms[q] - (int32_t)(r.refill_ms & 0x7FFFFFFF))};
                    fwrite(hd, 4, 4, f); fwrite(r.fr[q], 64, 25, f);
                }
                fflush(f);
                saved++;
                // quick measure: the hands (23, 24) against the neck (14), most movement in the window
                float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
                for (uint32_t k = 0; k < r.n; k++) {
                    uint32_t q = (start + k) % 135;
                    for (int h = 0; h < 2; h++) {
                        float dx = r.fr[q][23 + h][12] - r.fr[q][14][12], dy = r.fr[q][23 + h][13] - r.fr[q][14][13], dz = r.fr[q][23 + h][14] - r.fr[q][14][14];
                        float d = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (d < lo[h]) lo[h] = d; if (d > hi[h]) hi[h] = d;
                    }
                }
                if (nlog++ < 20) logf("coop: reload survey: soldier %08x weapon type %u - %u frames saved (%.1f s before the refill); hands to the neck vary %.0f / %.0f cm, pelvis height %.2f m",
                                      b, r.wtype, r.n, (float)(r.n - 18) / 30.0f, (hi[0] - lo[0]) * 100.0f, (hi[1] - lo[1]) * 100.0f, r.fr[(r.head + 134) % 135][1][13]);
            }
            r.armed = 0;
        }
    }
}
// SOUND RECORD DUMP (diagnostics, COOP_SND_DUMP=1): the records behind some sound ids (the lookup FUN_00169960 makes) and
// what their pointers lead to - to see how a record names its audio in the level's AIWpns.awd (entries "Shtg0", ...).
void coop_snd_dump(uint32_t sys)
{
    static int on = -1, done;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_SND_DUMP", e, sizeof e) && e[0] == '1'; }
    if (!on || done) return;
    done = 1;
    static const struct { uint32_t lo, hi; const char *n; } ids[] = {
        {0xCFB00000, 0x97312924, "Remington enemy"}, {0xFED6DBBF, 0x9731828C, "Remington 1st-person"},
        {0x52742000, 0x97312913, "rifle (types 2 / 4) enemy"}, {0x6EACB000, 0x9731291A, "M60 enemy"},
        {0xEC38B000, 0x97312924, "type 8 enemy"}, {0xFDD3B000, 0x68C077EB, "wave Shtg0 as a sound id"},
        {0x5346B000, 0x68C077EC, "wave 5346b000 68c077ec as a sound id"}, {0x052F8000, 0x94615046, "wave Snpr0 as a sound id"}};
    auto hexdump = [](const char *tag, uint32_t a, int n) {
        uint32_t v[32]; if (n > 32) n = 32;
        if (!coop_safe_copy(v, a, n * 4)) { logf("coop: snd dump: %s %08x unreadable", tag, a); return; }
        char line[512]; int o = 0;
        for (int i = 0; i < n && o < 480; i++) o += snprintf(line + o, sizeof line - o, "%08x ", v[i]);
        char asc[132]; int k = 0; const uint8_t *b = (const uint8_t *)v;
        for (int i = 0; i < n * 4 && k < 128; i++) asc[k++] = (b[i] >= 32 && b[i] < 127) ? (char)b[i] : '.';
        asc[k] = 0;
        logf("coop: snd dump: %s @%08x: %s| %s", tag, a, line, asc);
    };
    {   // the variant table [bank list +0x20], rows of 0x48 (the records' variant numbers index it)
        uint32_t bl = 0, tb = 0;
        if (coop_safe_copy(&bl, sys + 0x3450, 4)) {
            hexdump("bank list", bl, 16);
            if (coop_safe_copy(&tb, bl + 0x20, 4)) {
                static const uint16_t rows[] = {0x16a, 0x16b, 0x16e, 0x16f, 0x170, 0x174, 0x17b, 0x187};
                for (uint16_t r : rows) { char tag[48]; snprintf(tag, sizeof tag, "variant row %03x", r); hexdump(tag, tb + r * 0x48, 18); }
            }
        }
    }
    {   // the wave table (32-byte rows {wave ptr, 0, 0x0028C518, 0, hash lo, hi, 0, 0}) around Shtg0's row 801f70b8 (run sd2):
        // find its start and length, then show the rows the records' variant numbers name
        uint32_t probe = 0;
        static uint8_t wb[0x10000];
        for (uint32_t a = 0x80100000u; a < 0x80400000u && !probe; a += 0x10000) {   // a row whose wave entry is named Shtg0
            if (!coop_safe_copy(wb, a, 0x10000)) continue;
            for (int i = 0; i + 32 <= 0x10000; i += 4) {
                uint32_t r[8]; memcpy(r, wb + i, 32);
                if (r[2] != 0x0028C518 || r[0] < 0x80000000 || r[0] >= 0x84000000) continue;
                char nm[8] = {0}; coop_safe_copy(nm, r[0] - 8, 6);
                if (!memcmp(nm, "Shtg0", 6)) { probe = a + i; break; }
            }
        }
        if (!probe) logf("coop: snd dump: wave table: no row for Shtg0");
        else {
            uint32_t base = probe, r[8];
            while (coop_safe_copy(r, base - 32, 32) && r[2] == 0x0028C518) base -= 32;
            uint32_t n = 0;
            while (coop_safe_copy(r, base + n * 32, 32) && r[2] == 0x0028C518 && n < 4096) n++;
            logf("coop: snd dump: wave table at %08x, %u rows, Shtg0 = row %03x", base, n, (probe - base) / 32);
            static const uint16_t rows[] = {0x16a, 0x16b, 0x16e, 0x16f, 0x170, 0x174, 0x17b, 0x187};
            for (uint16_t q : rows) {
                if (!coop_safe_copy(r, base + q * 32, 32)) continue;
                char nm[12] = {0}; if (r[0] >= 0x80000000 && r[0] < 0x84000000) coop_safe_copy(nm, r[0] - 8, 10);
                for (char &c : nm) if (c && (c < 32 || c > 126)) c = '.';
                logf("coop: snd dump: wave row %03x: ptr %08x hash %08x %08x name '%s'", q, r[0], r[4], r[5], nm);
            }
        }
    }
    {   // the variant DESCRIPTORS: FUN_0016fdc0 (CX = variant number): table [[EAX + 0x86830] + 0x10], 0x34 B each, +0 = 1 (sample)
        // / 2 (stream). EAX = the sound base [0x2D1990] (sys = it + 0x65690) - try both
        uint32_t base0 = *(volatile uint32_t *)(uintptr_t)0x2D1990;
        static const uint32_t bases[2] = {0, 0x65690};
        for (int bi = 0; bi < 2; bi++) {
            uint32_t P = 0, T = 0;
            if (!coop_safe_copy(&P, base0 + bases[bi] + 0x86830, 4) || P < 0x80000000 || P >= 0x84000000) { logf("coop: snd dump: descr base +%x: no table (%08x)", bases[bi], P); continue; }
            if (!coop_safe_copy(&T, P + 0x10, 4) || T < 0x80000000 || T >= 0x84000000) { logf("coop: snd dump: descr base +%x: P %08x, no +0x10 (%08x)", bases[bi], P, T); continue; }
            logf("coop: snd dump: descr base +%x: P %08x table %08x", bases[bi], P, T);
            hexdump("  P", P, 16);
            static const uint16_t vs[] = {0x16a, 0x16b, 0x16e, 0x16f, 0x170, 0x174, 0x17b, 0x183, 0x187, 0x0d};
            for (uint16_t v : vs) { char tag[40]; snprintf(tag, sizeof tag, "  descr %03x", v); hexdump(tag, T + v * 0x34, 13); }
            uint32_t S = 0; coop_safe_copy(&S, P + 0x28, 4);   // the sample table? (388 entries of 0xE0 up to [P+0x2C])
            static const uint16_t ss[] = {0x000, 0x00d, 0x161, 0x162, 0x165, 0x166, 0x167, 0x16b};
            for (uint16_t q : ss) { char tag[40]; snprintf(tag, sizeof tag, "  sample %03x", q); hexdump(tag, S + q * 0xE0, 28); }
            for (uint16_t q : ss) {   // the sample's wave list (+0x60 ptr, +0x64 count): dump it, and look each dword pair up in the wave table
                uint32_t L = 0, n = 0; coop_safe_copy(&L, S + q * 0xE0 + 0x60, 4); coop_safe_copy(&n, S + q * 0xE0 + 0x64, 4);
                if (L < 0x80000000 || L >= 0x84000000 || n > 16) continue;
                char tag[48]; snprintf(tag, sizeof tag, "  sample %03x list (%u)", q, n); hexdump(tag, L, 24);
                uint32_t w[24] = {0}; coop_safe_copy(w, L, sizeof w);
                for (int k = 0; k + 1 < 24; k++) {
                    uint32_t r[8];
                    for (int row = 0; row < 127; row++) {
                        if (!coop_safe_copy(r, 0x801F6F18u + row * 32, 32) || r[2] != 0x0028C518) break;
                        if (r[4] == w[k] && r[5] == w[k + 1]) { char nm[10] = {0}; coop_safe_copy(nm, r[0] - 8, 8); logf("coop: snd dump:     list dword %d = wave row %02x '%s'", k, row, nm); }
                    }
                }
            }
        }
    }
    {   // who points at the bank entries' AUDIO DATA (entry +0x10: Shtg0 80539580, Distant0 80539180, MCHNGNS0 8057e480)?
        static uint8_t db[0x10000];
        uint32_t datas[3] = {0, 0, 0}; static const char *dn[3] = {"Shtg0", "Distant0", "MCHNGNS0"};
        {   // read them from the bank entries (the names were found at 80325bc0 / 80325b48 / 80326334 in sd2: entry = name - 0x30)
            static const uint32_t names_at[3] = {0x80325BC0u, 0x80325B48u, 0x80326334u};
            for (int k = 0; k < 3; k++) { char nm[10] = {0}; coop_safe_copy(nm, names_at[k], 9); if (!strcmp(nm, dn[k])) coop_safe_copy(&datas[k], names_at[k] - 0x30 + 0x10, 4); }
        }
        int hits = 0;
        for (uint32_t a = 0x80000000u; a < 0x84000000u && hits < 30; a += 0x10000) {
            if (!coop_safe_copy(db, a, 0x10000)) continue;
            for (int i = 0; i + 4 <= 0x10000 && hits < 30; i += 4) {
                uint32_t v; memcpy(&v, db + i, 4);
                for (int k = 0; k < 3; k++) if (datas[k] && v == datas[k] && !(a + i >= 0x80325000u && a + i < 0x80327000u)) {
                    hits++;
                    logf("coop: snd dump: audio of %s (%08x) referenced at %08x", dn[k], v, a + i);
                    hexdump("    around", a + i - 0x20, 20);
                }
            }
        }
        logf("coop: snd dump: audio refs done (%s %08x, %s %08x, %s %08x)", dn[0], datas[0], dn[1], datas[1], dn[2], datas[2]);
    }
    {   // the VARIANT table (named entries 0x180 apart around 82003b00 "Enemy0_Mid": name, then wave hash pairs): walk it
        auto wave_loaded = [&](uint32_t lo, uint32_t hi) -> int {   // in this level's wave table (801f6f18, 127 rows of 32)
            uint32_t r[8];
            for (int q = 0; q < 160; q++) { if (!coop_safe_copy(r, 0x801F6F18u + q * 32, 32) || r[2] != 0x0028C518) break; if (r[4] == lo && r[5] == hi) return q; }
            return -1;
        };
        uint32_t base = 0x82003B00u; uint8_t nm[24];
        while (coop_safe_copy(nm, base - 0x180, 24) && nm[0] >= 'A' && nm[0] <= 'z') base -= 0x180;
        int idx = 0;
        for (uint32_t e = base; idx < 420; e += 0x180, idx++) {
            uint32_t v[24]; if (!coop_safe_copy(v, e, sizeof v)) break;
            char name[25]; memcpy(name, v, 24); name[24] = 0;
            if (!(name[0] >= 'A' && name[0] <= 'z')) { logf("coop: snd dump: variant table at %08x ends at entry %d (%08x)", base, idx, e); break; }
            char hl[300]; int o = 0;
            for (int k = 6; k + 1 < 24 && o < 280; k += 2) {
                if (!v[k] && !v[k + 1]) continue;
                if ((v[k + 1] & 0xFF000000u) == 0 || v[k + 1] == 0x3F800000u) break;
                int wr = wave_loaded(v[k], v[k + 1]);
                o += snprintf(hl + o, sizeof hl - o, " %08x:%08x%s", v[k], v[k + 1], wr >= 0 ? "(loaded)" : "");
            }
            hl[o] = 0;
            if (idx < 8 || (idx >= 0x150 && idx <= 0x190) || strstr(hl, "loaded")) logf("coop: snd dump: variant %03x '%s'%s", idx, name, hl);
        }
    }
    {   // who holds the wave hashes? (Shtg0 fdd3b000 68c077eb, Snpr0 052f8000 94615046 - from the wave table) in the sound area
        uint32_t bl = 0; coop_safe_copy(&bl, sys + 0x3450, 4);
        static const uint32_t his[] = {0x68C077EB, 0x94615046, 0x68B86E89};
        static uint8_t sb[0x10000];
        int hits = 0;
        uint32_t lo_a = 0x80000000u, hi_a = 0x84000000u;   // all of it (the first pass, around the bank list, found nothing)
        for (uint32_t a = lo_a; a < hi_a && hits < 24; a += 0x10000) {
            if (!coop_safe_copy(sb, a, 0x10000)) continue;
            for (int i = 4; i + 4 <= 0x10000 && hits < 24; i += 4) {
                uint32_t v; memcpy(&v, sb + i, 4);
                for (uint32_t h : his) if (v == h) {
                    uint32_t lo; memcpy(&lo, sb + i - 4, 4);
                    if (a + i - 4 >= 0x801F6F18u && a + i - 4 < 0x801F6F18u + 127 * 32) continue;   // the wave table itself
                    hits++;
                    logf("coop: snd dump: wave hash %08x %08x at %08x", lo, v, a + i - 4);
                    hexdump("    around", a + i - 4 - 0x18, 16);
                }
            }
        }
    }
    {   // where do the level bank's entries sit, and who points at them? (64 MB scan, once)
        static const char *names[] = {"Shtg0", "Distant0", "MCHNGNS0", "E_Hvy_S0", "Snpr0"};
        static uint8_t buf[0x10000 + 16];
        uint32_t found[5] = {0, 0, 0, 0, 0};
        for (uint32_t a = 0x80000000u; a < 0x84000000u; a += 0x10000) {
            if (!coop_safe_copy(buf, a, 0x10000 + 16)) continue;
            for (int i = 0; i < 0x10000; i++) for (int k = 0; k < 5; k++) {
                if (found[k]) continue;
                size_t L = strlen(names[k]);
                if (buf[i] == (uint8_t)names[k][0] && !memcmp(buf + i, names[k], L + 1)) found[k] = a + i;
            }
        }
        for (int k = 0; k < 5; k++) {
            if (!found[k]) { logf("coop: snd dump: bank entry %s not in memory", names[k]); continue; }
            uint32_t ent = found[k] - 0x30;   // the .awd entry starts 0x30 before its name
            logf("coop: snd dump: bank entry %s name at %08x (entry %08x)", names[k], found[k], ent);
            hexdump("  entry", ent, 30);
            int refs = 0;
            for (uint32_t a = 0x80000000u; a < 0x84000000u && refs < 6; a += 0x10000) {
                if (!coop_safe_copy(buf, a, 0x10000)) continue;
                for (int i = 0; i + 4 <= 0x10000 && refs < 6; i += 4) {
                    uint32_t v; memcpy(&v, buf + i, 4);
                    if (v == ent || v == found[k] || v == ent + 0x30 - 0x30 + 0x38) {
                        refs++;
                        logf("coop: snd dump:   %s referenced at %08x (value %08x)", names[k], a + i, v);
                        hexdump("    around", a + i - 0x20, 20);
                    }
                }
            }
        }
    }
    for (auto &d : ids) {
        if (!coop_sound_loaded(sys, d.lo, d.hi)) { logf("coop: snd dump: %s %08x %08x - no record", d.n, d.lo, d.hi); continue; }
        uint32_t rec = g_slk_ret, r[24] = {0};
        hexdump(d.n, rec, 24);
        if (!coop_safe_copy(r, rec, sizeof r)) continue;
        for (int i = 0; i < 24; i++) if (r[i] >= 0x80000000 && r[i] < 0x84000000) {
            char tag[96]; snprintf(tag, sizeof tag, "%s +%02x ->", d.n, i * 4);
            hexdump(tag, r[i], 16);
        }
    }
}
// SHOT SOUND PROBE (log only): FUN_001db860 (the enemies' shot) sounds the shot through FUN_0013fc20(EAX = [ctx+0x10] = the
// shot's sound EMITTER, owner +0xA0, [stats +0x20]) only when ctx+0x10 is set (emitter +0x58 = its sound, +0x5C = state);
// FUN_00169960 (what -110..-115 called "the gun sound") spawns the MUZZLE EFFECT (records MZ_A_*: flash / smoke). Logged
// once per weapon type: the partner's model's rounds and the enemies' rounds.
// AIWEAPON TABLE DUMP (owner 20261129: "we won't settle for a rifle sound ... look at the last mission's table, it will
// direct us to the real sound"). Once per level, on the first shot: the level's gun sound table [world+0x5B30] (+4 entries
// of 0x28, +8 count; entry +0x10/+0x14 = the weapon def hash; FUN_0013d530: +0x1C defs by class (+0x24 count), +0x18
// defs by index (+0x20 count), 0xB0 apart; def +0x88 = 8/0x10/0x20, +0x90 layers, +0xAC looping, +0x94 refire) - each def
// raw, and every dword pair in it that is a LOADED wave's hash (the loaded-wave table: 32-byte rows {wave entry + 0x38, 0,
// 0x0028C518, 0, hash lo, hi, 0, 0}, the wave's name 8 bytes before the entry pointer).
uint32_t coop_wave_table(int *rows)
{
    static uint32_t base, wld_at; static int n;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (base && wld_at == wld) { *rows = n; return base; }
    static uint8_t b[0x10000];
    for (uint32_t a = 0x80100000u; a < 0x80600000u; a += 0x10000) {
        if (!coop_safe_copy(b, a, 0x10000)) continue;
        for (int i = 0; i + 64 <= 0x10000; i += 4) {
            uint32_t r[16]; memcpy(r, b + i, 64);
            if (r[2] != 0x0028C518 || r[10] != 0x0028C518 || r[0] < 0x80000000 || r[0] >= 0x84000000) continue;
            uint32_t s0 = a + i, q[8];
            while (coop_safe_copy(q, s0 - 32, 32) && q[2] == 0x0028C518) s0 -= 32;
            int k = 0; while (coop_safe_copy(q, s0 + k * 32, 32) && q[2] == 0x0028C518 && k < 2048) k++;
            if (k >= 8) { base = s0; n = k; wld_at = wld; *rows = n; return base; }
        }
    }
    *rows = 0; return 0;
}
const char *coop_wave_name(uint32_t lo, uint32_t hi, char out[12])
{
    int n = 0; uint32_t wt = coop_wave_table(&n), r[8];
    out[0] = 0;
    for (int i = 0; wt && i < n; i++) {
        if (!coop_safe_copy(r, wt + i * 32, 32)) break;
        if (r[4] == lo && r[5] == hi && (lo || hi)) { coop_safe_copy(out, r[0] - 8, 10); out[10] = 0; for (int c = 0; c < 10; c++) if (out[c] && (out[c] < 32 || out[c] > 126)) out[c] = '.'; return out; }
    }
    return out;
}
void coop_wave_list(void)   // COOP_WAVE_LIST=1 (test): every LOADED wave row (class 0028C518) in memory with its name, once a level
{
    static int on = -1; static uint32_t done_wld;
    if (on < 0) { char e[8] = {0}; on = GetEnvironmentVariableA("COOP_WAVE_LIST", e, sizeof e) && e[0] == '1'; }
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4;
    if (!on || wld == done_wld) return;
    done_wld = wld;
    static uint8_t b[0x10000]; int n = 0;
    for (uint32_t a = 0x80000000u; a < 0x84000000u && n < 400; a += 0x10000) {
        if (!coop_safe_copy(b, a, 0x10000)) continue;
        for (int i = 0; i + 32 <= 0x10000 && n < 400; i += 4) {
            const uint32_t *r = (const uint32_t *)(b + i);
            if (r[2] != 0x0028C518u || !(r[4] | r[5]) || r[0] < 0x80000000 || r[0] >= 0x84000000) continue;
            char nm[16] = {0}; coop_safe_copy(nm, r[0] - 8, 15);
            for (char &c : nm) if (c && (c < 32 || c > 126)) c = '.';
            char nm2[40] = {0}; coop_safe_copy(nm2, r[0] - 0x20, 39);   // wider: the file entry's name field (16 bytes) around it
            for (char &c : nm2) if (!c) c = '|'; else if (c < 32 || c > 126) c = '.';
            uint32_t q[8] = {0}; coop_safe_copy(q, r[0] - 0x30, 32);
            { uint32_t z[24] = {0}; coop_safe_copy(z, r[0], 96);   // what the row points at (the wave's format: rate / size?)
              logf("coop: wave list: desc %08x +40: %08x %08x %08x %08x %08x %08x %08x %08x", r[0], z[16], z[17], z[18], z[19], z[20], z[21], z[22], z[23]);
              uint32_t pv[2] = {0, 0}; coop_safe_copy(pv, a + i - 0x10, 8);
              logf("coop: wave list: prev id %08x %08x (before row %08x)", pv[0], pv[1], a + i);
              logf("coop: wave list: id %08x %08x -> [%08x]: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", r[4], r[5], r[0], z[0], z[1], z[2], z[3], z[4], z[5], z[6], z[7], z[8], z[9], z[10], z[11]); }
            logf("coop: wave list: %08x row %08x %08x %08x %08x id %08x %08x %08x %08x name '%s' | around [%s] | -30: %08x %08x %08x %08x %08x %08x %08x %08x",
                 a + i, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], nm, nm2, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]); n++;
        }
    }
    logf("coop: wave list: %d loaded wave rows", n);
}
void coop_aiw_dump(void)
{
    coop_wave_list();
    static uint32_t done_wld; static int ndump;
    uint32_t wld = *(volatile uint32_t *)(uintptr_t)0x2D45D4, T = 0, arr = 0; int cnt = 0;
    if (wld == done_wld || ndump >= 6 || wld < 0x80000000 || wld >= 0x84000000) return;
    done_wld = wld; ndump++;
    int lvl = (int)*(volatile char *)(uintptr_t)(wld + 0x5AEC), rows = 0;
    uint32_t wt = coop_wave_table(&rows);
    if (!coop_safe_copy(&T, wld + 0x5B30, 4) || T < 0x80000000 || T >= 0x84000000 || !coop_safe_copy(&arr, T + 4, 4) || !coop_safe_copy(&cnt, T + 8, 4)) { logf("coop: aiw dump: level %d - no table", lvl); return; }
    logf("coop: aiw dump: level %d table %08x, %d gun(s); loaded-wave table %08x, %d rows", lvl, T, cnt, wt, rows);
    {   // the shotgun shot's wave (23e00000 b778e77a, the Remington's and the enemy shotgun's def in level 8): loaded here?
        static uint8_t b[0x10000]; int hits = 0;
        for (uint32_t a = 0x80000000u; a < 0x84000000u && hits < 6; a += 0x10000) {
            if (!coop_safe_copy(b, a, 0x10000)) continue;
            for (int i = 0; i + 32 <= 0x10000 && hits < 6; i += 4) {
                uint32_t r[8]; memcpy(r, b + i, 32);
                if (r[4] == 0x23E00000u && r[5] == 0xB778E77Au) {
                    hits++;
                    char nm[12] = {0}; if (r[0] >= 0x80000000 && r[0] < 0x84000000) coop_safe_copy(nm, r[0] - 8, 10);
                    for (char &c : nm) if (c && (c < 32 || c > 126)) c = '.';
                    logf("coop: aiw dump: shotgun wave 23e00000 b778e77a in a row at %08x: %08x %08x %08x %08x | name '%s'", a + i, r[0], r[1], r[2], r[3], nm);
                }
            }
        }
        if (!hits) logf("coop: aiw dump: shotgun wave 23e00000 b778e77a NOT in any loaded-wave row");
    }
    for (int i = 0; i < cnt && i < 40; i++) {
        uint32_t e[10] = {0};
        if (!coop_safe_copy(e, arr + i * 0x28, 0x28)) break;
        logf("coop: aiw dump:  gun %d hash %08x %08x | entry %08x %08x %08x %08x | defs by index %08x x%d, by class %08x x%d",
             i, e[4], e[5], e[0], e[1], e[2], e[3], e[6], (int)e[8], e[7], (int)e[9]);
        for (int pass = 0; pass < 2; pass++) {
            uint32_t da = pass ? e[7] : e[6]; int dn = (int)(pass ? e[9] : e[8]);
            for (int d = 0; d < dn && d < 6 && da >= 0x80000000 && da < 0x84000000; d++) {
                uint32_t v[44] = {0};
                if (!coop_safe_copy(v, da + d * 0xB0, 0xB0)) break;
                char nm[25]; memcpy(nm, v, 24); nm[24] = 0; for (int c = 0; c < 24; c++) if (nm[c] && (nm[c] < 32 || nm[c] > 126)) nm[c] = '.';
                char hl[400]; int o = 0;
                for (int k = 6; k + 1 < 34 && o < 380; k++) {
                    if ((v[k + 1] & 0xFF000000u) == 0 || v[k + 1] == 0x3F800000u || !v[k]) continue;
                    char wn[12]; coop_wave_name(v[k], v[k + 1], wn);
                    if (wn[0]) o += snprintf(hl + o, sizeof hl - o, " +%02x:%s", k * 4, wn);
                }
                hl[o] = 0;
                logf("coop: aiw dump:   %s def %d @%08x '%s' kind %u layers %u looping %u refire %.3f | loaded waves:%s",
                     pass ? "class" : "index", d, da + d * 0xB0, nm, v[0x88 / 4], v[0x90 / 4], v[0xAC / 4] & 0xFF, *(float *)&v[0x94 / 4], o ? hl : " none");
                if (v[0x90 / 4] == 1) {   // single-layer defs in full (the shotgun's kind)
                    for (int part = 0; part < 44; part += 11) {
                        char ln2[160]; int o2 = 0;
                        for (int k = part; k < part + 11 && k < 44; k++) o2 += snprintf(ln2 + o2, sizeof ln2 - o2, "%08x ", v[k]);
                        logf("coop: aiw dump:     full def %d +%02x: %s", d, part * 4, ln2);
                    }
                }
                char tag[48]; snprintf(tag, sizeof tag, "    raw def %d", d);
                uint32_t raw[24]; memcpy(raw, v + 6, sizeof raw);
                char line[300]; int lo2 = 0; for (int k = 0; k < 24; k++) lo2 += snprintf(line + lo2, sizeof line - lo2, "%08x ", raw[k]);
                logf("coop: aiw dump: %s +18: %s", tag, line);
            }
        }
    }
}
void coop_shot_sound_probe(uint32_t ctx, uint32_t W, const char *who)
{
    coop_aiw_dump();
    {   // once: the AIWeapon sound definition names around the ones seen (82003B00 .. 82008000)
        static int named;
        if (!named) {
            named = 1;
            char line[600]; int o = 0;
            for (uint32_t a = 0x82003000u; a < 0x82008000u && o < 560; a += 0x10) {
                char nm[20] = {0};
                if (!coop_safe_copy(nm, a, 19)) continue;
                int L = 0; while (L < 19 && nm[L] >= 32 && nm[L] < 127) L++;
                if (L >= 6 && nm[L] == 0 && nm[0] >= 'A' && nm[0] <= 'Z') o += snprintf(line + o, sizeof line - o, " %08x:%s", a, nm);
            }
            logf("coop: shot sound: definitions:%s", o ? line : " (none found)");
        }
    }
    static uint64_t seen_p, seen_e; static int nl;
    int wt = weapon_type(W);
    uint64_t &seen = who[0] == 'p' ? seen_p : seen_e;
    if (wt < 0 || wt >= 64 || ((seen >> wt) & 1) || nl >= 40) return;
    seen |= 1ull << wt; nl++;
    uint32_t em = 0, st = 0, s20 = 0, s58 = 0, s5c = 0, pel = 0;
    coop_safe_copy(&em, ctx + 0x10, 4); coop_safe_copy(&st, ctx + 0xC, 4);
    if (st >= 0x80000000 && st < 0x84000000) { coop_safe_copy(&s20, st + 0x20, 4); coop_safe_copy(&pel, st, 4); }
    if (em >= 0x80000000 && em < 0x84000000) { coop_safe_copy(&s58, em + 0x58, 4); coop_safe_copy(&s5c, em + 0x5C, 4); }
    uint32_t def = 0, dh[2] = {0, 0}; coop_safe_copy(&def, W + 0xE8, 4); if (def >= 0x80000000 && def < 0x84000000) coop_safe_copy(dh, def, 8);
    logf("coop: shot sound: %s weapon type %d (def %08x %08x, %u pellet(s)): ctx %08x emitter [+0x10] %08x (its sound +0x58 %08x, state %u), stats +0x20 %08x",
         who, wt, dh[0], dh[1], pel, ctx, em, s58, s5c, s20);
}
// PARTNER SHOT SOUND (owner 20261129, mission 6: "the remington doesn't play sound on the self model"). Found with the
// shot sound probe: the enemies' shot sound is FUN_0013fc20 on the shot's EMITTER ([ctx+0x10]), which returns at once when
// the emitter has no sound definition (+0x58). The partner's model's Remington (a player-only gun) has an emitter with
// +0x58 = 0 (silent); the M60 has one (82004180), the enemies' rifle too (82003B00 "Enemy0_Mid" - the AIWeapon sound
// definitions, which layer the level's loaded waves). Writing a definition into the empty emitter CRASHED (an emitter is
// built for its definition); instead, for one round, the shot's emitter pointer is a LIVE ENEMY's (an enemy shotgun's
// first): the game sounds it at the partner's model; the pointer goes back on the next tick (coop_partner_shot_restore).
// COOP_PARTNER_SHOT_SOUND=0 = off.
// -119 (owner on -118: "now it emits no sound"): LENDING a live enemy's emitter fails - its owner's own weapon logic keeps
// resetting it every frame (-117's donor was a silenced pistol, one short shot; -118's rifle emitter, a looping definition,
// never got to play). The emitter is now SET UP properly, once, the way the game builds a non-player shot
// (FUN_001c2760: emitter = FUN_0013fb70(); FUN_001457c0(emitter, def hash lo, hi, class [[owner+0x320]+4]) with EAX =
// a variant pick (0): stdcall RET 0x10. FUN_001457c0 finds the AIWeapon sound definition for that weapon hash in the
// level's table [world+0x5B30] (FUN_0013fd40 / FUN_0013d530 by class 0x1D..0x1F) and allocates the definition's voice
// handles - what -117's plain +0x58 write skipped and crashed on). The Remington is not in mission 6's table, so the hash
// given is an enemy-carried gun's (a shotgun first, never a silenced gun or the special pistol B8230000 54461524).
volatile uint32_t g_pss_ctx, g_pss_orig; volatile uint64_t g_pss_ms;
volatile uint32_t g_ew_em; volatile uint64_t g_ew_until;   // EMITTER WATCH (log): the partner gun's emitter after a round
volatile uint32_t g_pss_setup_em;   // the emitter coop_partner_shot_sound set up (a borrowed rifle-type definition)
