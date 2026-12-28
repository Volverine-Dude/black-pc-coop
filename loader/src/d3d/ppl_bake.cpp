// The level's painted light, made again finer (owner: "can we also make all baked shadow ... 3x more sharp"; then, of the maps
// steepened on the GPU: "black spots, probably a result of the upscaling ... is it possible to recreate the shadows instead using
// the original one with more defined edges"). When the game opens a part of a level (levels\level_NN\Unit_MM.bin) threads of low
// priority read the file too and cast each of its light maps again 8 or 16 x as fine (ppl_recast.cpp); each is swapped in when it is
// ready, known by the contents of the game's own map. Until then, and where nothing was found, the game's map is drawn.
// The suns and lamps (ppl_recast_lights.inc) were found from the paintings themselves: the places whose light explains them best.
// 16 x where the card has room (owner: "2x times resolution", after 8 x): 22 MB for a 256 map, 100-350 MB for a part of a level.
// LIGHTING LOW and up. BLACK_PPL_RECAST=0 off, =8 / =16: that fine. BLACK_PPL_RECAST_LOG=1: each map. BLACK_PPL_RECAST_BLINK=<frames>: on and off (tests).
#include "d3d/ppl.h"

#include "common.h"
#include "d3d/draw.h"
#include "d3d/host.h"
#include "d3d/ppl_recast.h"
#include "d3d/state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xd3d {
namespace {

#include "d3d/ppl_recast_lights.inc" // kRecastSun[9][4], kRecastLamps[][4] (cm, strength x 1000), kRecastFrom[10]

struct Part {
    std::wstring file;
    int folder = 0, unit = 0;
    std::shared_ptr<recast::World> w; // null: not read yet, or all its maps made
    std::vector<uint64_t> keys;       // its maps, known once read
    bool reading = false, read = false, bad = false;
};
struct Made { uint64_t key = 0; int w = 0, h = 0, levels = 0; std::vector<uint8_t> px; }; // every level, one after the other

struct Shared {
    std::mutex m;
    std::condition_variable work;
    std::vector<std::shared_ptr<Part>> parts; // the last opened at the end
    std::unordered_set<uint64_t> want, have;  // drawn and not there yet; made or being made
    std::deque<Made> done;
    int threads = 0, folder = -1;
};
Shared &shared() { static Shared *s = new Shared; return *s; }
std::atomic<bool> g_any{false}, g_ready{false}, g_on{false}; // a part was opened; a map is made; LIGHTING MED or higher
std::atomic<int> g_fine{8}; // 8 or 16 x as fine (ppl_bake_pass)

bool log_on() { static const bool on = getenv("BLACK_PPL_RECAST_LOG") != nullptr; return on; }

void worker()
{
    Shared &S = shared();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST); // the game and its shaders first
    std::vector<std::array<float, 4>> lamps;
    std::unique_lock<std::mutex> l(S.m);
    for (;;) {
        if (!g_on.load()) { S.work.wait(l); continue; } // (LIGHTING OFF / LOW: nothing is made)
        std::shared_ptr<Part> p;
        size_t map = 0;
        // a part to read (the last opened first), then a map: one that is drawn already before the others
        for (size_t i = S.parts.size(); i-- > 0 && !p;)
            if (!S.parts[i]->read && !S.parts[i]->reading && !S.parts[i]->bad) p = S.parts[i];
        if (p) {
            p->reading = true;
            l.unlock();
            const auto t0 = std::chrono::steady_clock::now();
            auto w = std::make_shared<recast::World>();
            auto name = [&](int u) { wchar_t b[16]; swprintf(b, 16, L"%02d.bin", u); return p->file.substr(0, p->file.size() - 6) + b; };
            const bool ok = w->load({p->file, name(p->unit - 1), name(p->unit + 1)});
            l.lock();
            p->reading = false, p->read = ok, p->bad = !ok;
            if (ok) {
                p->w = w, p->keys.clear();
                for (const recast::Map &m : w->maps) p->keys.push_back(m.key);
            }
            logf("[recast] level %d part %d: %u light maps, %u triangles, read in %d ms", p->folder, p->unit, ok ? (unsigned)w->maps.size() : 0u, ok ? (unsigned)w->tris.size() : 0u,
                 (int)std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count());
            S.work.notify_all();
            continue;
        }
        if (S.done.size() < (g_fine.load() == 16 ? 2u : 3u)) // (22 or 5.6 MB each: they wait for the game's thread to take them)
            for (int pass = 0; pass < 2 && !p; pass++)
                for (size_t i = S.parts.size(); i-- > 0 && !p;) {
                    Part &q = *S.parts[i];
                    if (!q.w) continue;
                    bool open = false;
                    for (size_t k = 0; k < q.keys.size() && !p; k++) {
                        if (S.have.count(q.keys[k])) continue;
                        open = true;
                        if (pass || S.want.count(q.keys[k])) p = S.parts[i], map = k;
                    }
                    if (!open) q.w.reset(); // all made: its triangles are not needed any more
                }
        if (!p) { S.work.wait(l); continue; }
        std::shared_ptr<recast::World> w = p->w;
        Made o;
        o.key = p->keys[map];
        S.have.insert(o.key), S.want.erase(o.key);
        l.unlock();
        const auto t0 = std::chrono::steady_clock::now();
        const int f = p->folder, up = g_fine.load();
        lamps.clear();
        for (int i = kRecastFrom[f]; i < kRecastFrom[f + 1]; i++)
            lamps.push_back({kRecastLamps[i][0] * .01f, kRecastLamps[i][1] * .01f, kRecastLamps[i][2] * .01f, kRecastLamps[i][3] * .001f});
        recast::Stats st;
        bool made = true;
        try { w->make(map, kRecastSun[f], (const float (*)[4])lamps.data(), (int)lamps.size(), up, o.px, &st); }
        catch (const std::bad_alloc &) { made = false; }
        o.w = w->maps[map].w * up, o.h = w->maps[map].h * up, o.levels = recast::levels(up);
        const int ms = (int)std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        w.reset();
        l.lock();
        if (!made) { // (the game's own map stays there)
            logf("[recast] level %d part %d map %u: no memory to make it %d x as fine%s", f, p->unit, (unsigned)map, up, up > 8 ? "; 8 x from here on" : "");
            g_fine = 8;
            if (up > 8) S.have.erase(o.key);
            continue;
        }
        if (log_on()) logf("[recast] level %d part %d map %u: %d ms, %.2f M rays, of its edges %.0f %% cast, %.0f %% steepened", f, p->unit, (unsigned)map, ms, st.rays / 1e6, st.cast * 100, st.steep * 100);
        S.done.push_back(std::move(o));
        g_ready.store(true, std::memory_order_release);
        S.work.notify_one();
    }
}

std::vector<std::shared_ptr<Part>> g_test_back;

struct Tex { IDirect3DTexture9 *t; uint32_t used; };
std::unordered_map<uint64_t, Tex> g_made;                     // contents -> the finer map
std::unordered_set<uint64_t> g_asked;                         // drawn, and the workers told
std::unordered_map<IDirect3DBaseTexture9 *, uint64_t> g_src;  // the game's texture -> its contents, 0: no light map
std::mutex g_lost_m;
std::vector<IDirect3DBaseTexture9 *> g_lost; // textures released or filled again since (any thread)
std::atomic<bool> g_lost_any{false};
// the way to the card: 1 MB a frame, a strip of rows at a time (a whole map of 22 MB would hold a frame up)
const int kStrips = 16, kStripW = 4096, kStripH = 128, kFrameBytes = 1 << 20;
IDirect3DSurface9 *g_strip[kStrips]; // used in turn: the card may still be reading the last ones
int g_strip_at;
struct { Made o; IDirect3DTexture9 *t = nullptr; int level = 0, row = 0; size_t at = 0; } g_going; // the map on its way, none: t null

void take_lost()
{
    if (!g_lost_any.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> k(g_lost_m);
    for (IDirect3DBaseTexture9 *t : g_lost) g_src.erase(t);
    g_lost.clear();
    g_lost_any = false;
}

uint64_t contents(IDirect3DBaseTexture9 *b)
{
    D3DSURFACE_DESC sd;
    if (b->GetType() != D3DRTYPE_TEXTURE || b->GetLevelCount() != 1) return 0;
    auto *t = (IDirect3DTexture9 *)b;
    D3DLOCKED_RECT lr;
    if (FAILED(t->GetLevelDesc(0, &sd)) || sd.Format != D3DFMT_A8R8G8B8 || sd.Pool != D3DPOOL_MANAGED || sd.Width != sd.Height || (sd.Width != 128 && sd.Width != 256)) return 0;
    if (FAILED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) return 0;
    uint64_t k = 0;
    if (lr.Pitch == (INT)sd.Width * 4) k = recast::key_of((const uint32_t *)lr.pBits, (size_t)sd.Width * sd.Height);
    t->UnlockRect(0);
    return k;
}

void upload_failed(const Made &o)
{
    static int bad;
    const bool big = o.levels > recast::levels(8);
    if (bad++ < 5) logf("[recast] no %dx%d texture: %s", o.w, o.h, big ? "8 x as fine from here on" : "that light map stays as it is");
    if (!big) return;
    g_fine = 8; // the card is full: made again, smaller
    Shared &S = shared();
    std::lock_guard<std::mutex> k(S.m);
    S.have.erase(o.key), S.want.insert(o.key);
    for (auto &p : S.parts) if (p->read && !p->w && std::find(p->keys.begin(), p->keys.end(), o.key) != p->keys.end()) p->read = false; // read again
    S.work.notify_all();
}

bool upload_begin(Made &&o)
{
    IDirect3DDevice9 *d = host3d::dev();
    static int nl;
    for (IDirect3DSurface9 *&p : g_strip) {
        if (p) continue;
        IDirect3DTexture9 *t = nullptr; // (a texture's surface: a plain one in DXT5 is refused)
        const HRESULT hr = d->CreateTexture(kStripW, kStripH, 1, 0, D3DFMT_DXT5, D3DPOOL_SYSTEMMEM, &t, nullptr);
        if (SUCCEEDED(hr)) t->GetSurfaceLevel(0, &p), t->Release();
        if (!p) { if (nl++ < 5) logf("[recast] no strip to send light maps through (%08lx)", hr); return false; }
    }
    IDirect3DTexture9 *t = nullptr;
    const HRESULT hr = d->CreateTexture(o.w, o.h, o.levels, 0, D3DFMT_DXT5, D3DPOOL_DEFAULT, &t, nullptr);
    if (FAILED(hr)) { if (nl++ < 5) logf("[recast] CreateTexture %dx%d: %08lx", o.w, o.h, hr); return false; }
    g_going.o = std::move(o), g_going.t = t, g_going.level = g_going.row = 0, g_going.at = 0;
    return true;
}

void upload_stop()
{
    if (g_going.t) g_going.t->Release();
    g_going.t = nullptr;
    std::vector<uint8_t>().swap(g_going.o.px);
}

// this frame's share; 1: the map is there, 0: not all yet, -1: failed
int upload_some()
{
    IDirect3DDevice9 *d = host3d::dev();
    auto &g = g_going;
    for (int sent = 0; sent < kFrameBytes;) {
        const int w = g.o.w >> g.level, h = g.o.h >> g.level, n = std::min(h - g.row, kStripH);
        IDirect3DSurface9 *s = g_strip[g_strip_at], *to = nullptr;
        g_strip_at = (g_strip_at + 1) % kStrips;
        D3DLOCKED_RECT lr;
        if (FAILED(s->LockRect(&lr, nullptr, 0))) return -1;
        for (int y = 0; y < n / 4; y++, g.at += (size_t)w * 4) memcpy((uint8_t *)lr.pBits + y * lr.Pitch, g.o.px.data() + g.at, (size_t)w * 4); // (a row of blocks)
        s->UnlockRect();
        if (FAILED(g.t->GetSurfaceLevel(g.level, &to))) return -1;
        const RECT from = {0, 0, w, n};
        const POINT at = {0, g.row};
        const HRESULT hr = d->UpdateSurface(s, &from, to, &at);
        to->Release();
        if (FAILED(hr)) { static int nl; if (nl++ < 5) logf("[recast] UpdateSurface level %d row %d: %08lx", g.level, g.row, hr); return -1; }
        sent += w * n;
        if ((g.row += n) < h) continue;
        g.row = 0;
        if (++g.level < g.o.levels) continue;
        Tex &x = g_made[g.o.key];
        if (x.t) x.t->Release();
        x = {g.t, g_frame_count.load()};
        g.t = nullptr;
        upload_stop();
        stage1_forget(); // (a new texture may get an old one's address)
        return 1;
    }
    return 0;
}

} // namespace

// owner: "can we put this in the LIGHTING MED and higher. OFF and LOW keep the old shadow layer"
bool ppl_bake_on()
{
    static const bool on = !(getenv("BLACK_PPL_RECAST") && getenv("BLACK_PPL_RECAST")[0] == '0');
    return on && ppl_med();
}

// the game opened a part of a level (kernel/k_file.cpp, any thread)
void ppl_bake_part(const std::wstring &nt, int folder, int unit)
{
    if (folder < 0 || folder > 8 || unit < 1 || unit > 98) return;
    Shared &S = shared();
    std::wstring file = nt.compare(0, 4, L"\\??\\") == 0 ? nt.substr(4) : nt;
    std::lock_guard<std::mutex> k(S.m);
    if (S.folder != folder) S.folder = folder, S.parts.clear(), S.want.clear();
    std::shared_ptr<Part> p;
    for (size_t i = 0; i < S.parts.size() && !p; i++)
        if (S.parts[i]->file == file) p = S.parts[i], S.parts.erase(S.parts.begin() + i);
    if (!p) p = std::make_shared<Part>(), p->file = file, p->folder = folder, p->unit = unit;
    S.parts.push_back(p);
    g_any.store(true, std::memory_order_release);
    S.work.notify_all();
}

void ppl_bake_lost(IDirect3DBaseTexture9 *t)
{
    std::lock_guard<std::mutex> k(g_lost_m);
    g_lost.push_back(t);
    g_lost_any.store(true, std::memory_order_release);
}

// the finer map to bind in t's place, or null
IDirect3DBaseTexture9 *ppl_baked(IDirect3DBaseTexture9 *t)
{
    if (!t || !g_any.load(std::memory_order_acquire) || !ppl_bake_on()) return nullptr;
    const uint32_t now = g_frame_count.load();
    static const int blink = getenv("BLACK_PPL_RECAST_BLINK") ? atoi(getenv("BLACK_PPL_RECAST_BLINK")) : 0;
    if (blink > 0 && (now / blink & 1)) return nullptr;
    take_lost();
    auto it = g_src.find(t);
    if (it == g_src.end()) {
        static uint32_t frame, read;
        if (frame != now) frame = now, read = 0;
        if (read++ >= 4) return nullptr; // (the rest in the next frames)
        it = g_src.emplace(t, contents(t)).first;
    }
    if (!it->second) return nullptr;
    auto m = g_made.find(it->second);
    if (m == g_made.end()) {
        if (g_asked.insert(it->second).second) { // these first
            Shared &S = shared();
            std::lock_guard<std::mutex> k(S.m);
            if (!S.have.count(it->second)) {
                S.want.insert(it->second);
                for (auto &p : S.parts) if (p->read && !p->w && std::find(p->keys.begin(), p->keys.end(), it->second) != p->keys.end()) p->read = false; // (taken off the card before: read again)
                S.work.notify_all();
            }
        }
        return nullptr;
    }
    m->second.used = now;
    return m->second.t;
}

// before a draw's state is applied, once a frame: the workers started, a finished map taken to the card
void ppl_bake_pass()
{
    static uint32_t last;
    const uint32_t now = g_frame_count.load();
    if (last == now || !g_any.load(std::memory_order_acquire)) return;
    last = now;
    Shared &S = shared();
    if (g_on.load() != ppl_bake_on()) { // LIGHTING changed in play: off the card, or made (again)
        const bool on = !g_on.load();
        {
            std::lock_guard<std::mutex> k(S.m);
            g_on = on;
            if (!on) {
                for (const Made &o : S.done) S.have.erase(o.key), S.want.insert(o.key);
                S.done.clear(), g_ready = false;
                for (auto &p : S.parts) if (!p->w) p->read = false;
            }
            S.work.notify_all();
        }
        if (!on && S.threads) logf("[recast] LIGHTING below MED: the game's own shadow layer, %u maps off the card", (unsigned)g_made.size());
        if (!on) ppl_bake_release();
    }
    if (!g_on.load()) return;
    if (!S.threads) {
        const int c = (int)std::thread::hardware_concurrency();
        S.threads = c >= 12 ? 4 : c >= 8 ? 3 : c >= 4 ? 2 : 1;
        D3DCAPS9 caps = {};
        host3d::dev()->GetDeviceCaps(&caps);
        const char *e = getenv("BLACK_PPL_RECAST");
        const uint32_t mb = host3d::dev()->GetAvailableTextureMem() >> 20;
        const int want = e ? atoi(e) : 0;
        g_fine = caps.MaxTextureWidth >= 4096 && caps.MaxTextureHeight >= 4096 && want != 8 && (want == 16 || mb >= 2500) ? 16 : 8;
        logf("[recast] the painted light is cast again %d x as fine, %d threads (%u MB free on the card)", g_fine.load(), S.threads, mb);
        for (int i = 0; i < S.threads; i++) std::thread(worker).detach();
    }
    LARGE_INTEGER t0, t1, tf;
    QueryPerformanceCounter(&t0);
    static float sum, worst; // (this map's, ms)
    static int frames;
    if (!g_going.t && g_ready.load(std::memory_order_acquire)) {
        Made o;
        {
            std::lock_guard<std::mutex> k(S.m);
            if (S.done.empty()) g_ready = false;
            else {
                o = std::move(S.done.front());
                S.done.pop_front();
                if (S.done.empty()) g_ready = false;
                S.work.notify_one();
            }
        }
        sum = worst = 0, frames = 0;
        if (o.w && !upload_begin(std::move(o))) upload_failed(o);
    }
    if (g_going.t) {
        const int w = g_going.o.w, h = g_going.o.h, r = upload_some();
        QueryPerformanceCounter(&t1), QueryPerformanceFrequency(&tf);
        const float ms = (float)((t1.QuadPart - t0.QuadPart) * 1000.0 / tf.QuadPart);
        sum += ms, worst = std::max(worst, ms), frames++;
        if (r < 0) upload_failed(g_going.o), upload_stop();
        if (r > 0 && log_on()) logf("[recast] frame %u: a %dx%d map to the card, %.2f ms at worst a frame, %.1f in %d frames; %u there", now, w, h, worst, sum, frames, (unsigned)g_made.size());
    }
    // tests: BLACK_PPL_RECAST_DROP=<frame>: then as after a lost device, 600 frames on as after another level and back
    static const uint32_t drop = getenv("BLACK_PPL_RECAST_DROP") ? (uint32_t)atoi(getenv("BLACK_PPL_RECAST_DROP")) : 0;
    if (drop && now == drop) logf("[recast] test: %u maps dropped", (unsigned)g_made.size()), ppl_bake_release();
    if (drop && now == drop + 600) {
        std::vector<std::shared_ptr<Part>> was;
        { std::lock_guard<std::mutex> k(S.m); was = S.parts; }
        logf("[recast] test: another level, %u maps there", (unsigned)g_made.size());
        if (!was.empty()) {
            std::wstring other = was[0]->file;
            const size_t at = other.size() - 13;
            const int f = was[0]->folder == 3 ? 4 : 3;
            other[at] = (wchar_t)(L'0' + f);
            ppl_bake_part(other, f, was[0]->unit);
            g_test_back = was;
        }
    }
    if (drop && now == drop + 1200) {
        logf("[recast] test: and back, %u maps there", (unsigned)g_made.size());
        for (auto &p : g_test_back) ppl_bake_part(p->file, p->folder, p->unit);
        ppl_bake_release();
    }
    if (now % 256) return;
    // those of parts left behind, not drawn for a minute: off the card (made again if the part comes back)
    std::lock_guard<std::mutex> k(S.m);
    std::unordered_set<uint64_t> keep;
    for (size_t i = S.parts.size() > 2 ? S.parts.size() - 2 : 0; i < S.parts.size(); i++) keep.insert(S.parts[i]->keys.begin(), S.parts[i]->keys.end());
    for (auto it = g_made.begin(); it != g_made.end();) {
        if (now - it->second.used < 3600 || keep.count(it->first)) { ++it; continue; }
        it->second.t->Release();
        S.have.erase(it->first), g_asked.erase(it->first);
        it = g_made.erase(it);
        stage1_forget();
    }
}

// the maps are lost with the device (or a new render size): made again
void ppl_bake_release()
{
    for (IDirect3DSurface9 *&u : g_strip) if (u) u->Release(), u = nullptr;
    if (g_made.empty() && !g_going.t) return;
    Shared &S = shared();
    std::lock_guard<std::mutex> k(S.m);
    if (g_going.t) S.have.erase(g_going.o.key), S.want.insert(g_going.o.key), upload_stop();
    for (auto &m : g_made) m.second.t->Release(), S.have.erase(m.first), S.want.insert(m.first);
    g_made.clear();
    for (auto &p : S.parts) if (!p->w) p->read = false; // read again
    S.work.notify_all();
    stage1_forget();
}

} // namespace xd3d
