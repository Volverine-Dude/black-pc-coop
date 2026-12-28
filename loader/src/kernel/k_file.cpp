// Files, devices, symbolic links and handles.
//
// Xbox object paths are 8-bit strings: "\??\D:\media\x.bin" goes through the symbolic link table
// ("\??\D:" -> "\Device\CdRom0") to a device path, and device prefixes map to host folders:
//   \Device\CdRom0                 -> the game folder (read-only)
//   \Device\Harddisk0\PartitionN   -> <hdd>\PartitionN   (1 = E: with TDATA/UDATA, 2 = C:, 3-5 = X/Y/Z caches)
// File handles are real Windows handles opened through ntdll, so read/write/APC/event semantics carry over.
#include "kernel/kexports.h"
#include "kernel/nt.h"

#include <intrin.h>
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

volatile char g_coop_fp_bank[16];   // the player gun bank opened last ("bg1_ak1"), see open_common
volatile uint32_t g_coop_fp_bank_seq;   // +1 on each player gun bank open
std::atomic<uint32_t> g_level_io_frame; // see open_common (the geometry cache, d3d/vcache.inc)
namespace xd3d { void ppl_bake_part(const std::wstring &nt_path, int folder, int unit); void ppl_water_part(const std::wstring &nt_path, int folder, int unit); }
std::atomic<int> g_level_dir{-1};      // the level folder (levels\level_NN) a file was last opened from: NN (the lighting: mission 6's sun)
namespace {

constexpr uint32_t FILE_OPEN_ = 1, FILE_OPEN_IF_ = 3;
constexpr uint32_t OPT_DIRECTORY_FILE = 0x1, OPT_NO_INTERMEDIATE_BUFFERING = 0x8, OPT_SYNC_ALERT = 0x10,
                   OPT_SYNC_NONALERT = 0x20, OPT_DELETE_ON_CLOSE = 0x1000;
constexpr ACCESS_MASK WRITE_ACCESS = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE |
                                     GENERIC_WRITE | GENERIC_ALL | WRITE_DAC | WRITE_OWNER;

struct Mount {
    std::string device; // as Xbox code spells it
    std::string key;    // lowercase
    std::wstring host;  // absolute host folder, no trailing backslash
    bool readonly;
    int partition;      // HDD partition number (0 = whole disk), -1 for the DVD
};

struct PartitionGeom {
    uint64_t start, size;
};
// Partition layout of a retail 8 GB drive (0 = the whole disk).
const PartitionGeom kPartitions[] = {
    {0, 0x1DD156000ull},
    {0xABE80000ull, 0x1312D6000ull}, // 1: E
    {0x8CA80000ull, 0x1F400000ull},  // 2: C
    {0x00080000ull, 0x2EE00000ull},  // 3: X
    {0x2EE80000ull, 0x2EE00000ull},  // 4: Y
    {0x5DC80000ull, 0x2EE00000ull},  // 5: Z
};

struct HandleInfo {
    std::string xbox_path;
    const Mount *mount;
    bool raw_volume;
};

struct LinkObject {
    std::string name, target;
};

std::recursive_mutex g_mutex;
std::vector<Mount> g_mounts;
std::wstring g_hdd; // absolute host folder for the hard disk
std::map<std::string, std::string> g_links; // lowercase name -> target
std::unordered_map<HANDLE, HandleInfo> g_handles;
std::unordered_map<HANDLE, LinkObject> g_link_handles;
uint32_t g_next_link_handle = 0x7F000000;

std::string lower(std::string s)
{
    for (char &c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::wstring full_path(const std::wstring &p);

struct Resolved {
    std::string xbox_path; // canonical device path
    const Mount *mount = nullptr;
    std::string rest;      // part after the device, starts with '\' or is empty
    std::wstring host_nt;  // \??\C:\...
    bool raw_volume = false;
};

// Saves written before issue #38's fix: a name with Latin-1 letters (accents) went through the old byte-wise
// RtlUnicodeStringToAnsiString (one byte per letter, not UTF-8), and the path decoded those bytes as UTF-8, so the
// file or folder on disk has U+FFFD in their place. The game now asks for the real name; where that is missing and
// the old spelling exists, the old one is renamed (one component at a time, HDD only). Names above 0xFF became '?'
// then, which Windows does not allow in a file name, so none of those were ever written.
void migrate_legacy_names(const std::wstring &host_root, const std::string &rest)
{
    bool ascii = true;
    for (char c : rest)
        if ((unsigned char)c >= 0x80) ascii = false;
    if (ascii) return;
    std::wstring cur = host_root;
    size_t pos = 0;
    while (pos < rest.size()) {
        size_t next = rest.find('\\', pos);
        std::string comp = rest.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        pos = next == std::string::npos ? rest.size() : next + 1;
        if (comp.empty()) continue;
        std::wstring now = widen(comp);
        std::wstring want = cur + L"\\" + now;
        if (GetFileAttributesW(want.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::string old_bytes;
            for (wchar_t c : now) old_bytes += c < 256 ? (char)c : '?';
            std::wstring old = cur + L"\\" + widen(old_bytes);
            if (old == want || GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) return; // nothing further can exist
            if (MoveFileW(old.c_str(), want.c_str())) logf("files: renamed %s to %s (a name from before UTF-8 names, issue #38)", narrow(old).c_str(), narrow(want).c_str());
            else {
                logf("files: could not rename %s to %s (%lu)", narrow(old).c_str(), narrow(want).c_str(), GetLastError());
                return;
            }
        }
        cur = want;
    }
}

NTSTATUS resolve(HANDLE root, const XANSI_STRING *name, Resolved &r)
{
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    std::string path = name ? xstr(name) : std::string();
    if (root == (HANDLE)(LONG_PTR)-3) { // ObDosDevicesDirectory(): XAPI passes "d:\x" relative to \??\ like this
        path = "\\??\\" + path;
        root = nullptr;
    }
    if (root) {
        auto it = g_handles.find(root);
        if (it == g_handles.end()) return XSTATUS_INVALID_HANDLE;
        std::string base = it->second.xbox_path;
        if (!path.empty() && path[0] != '\\' && (base.empty() || base.back() != '\\')) base += '\\';
        path = base + path;
    }
    for (int depth = 0; depth < 8; depth++) {
        std::string lp = lower(path);
        if (lp.rfind("\\??\\", 0) == 0) {
            path = path.substr(4);
            continue;
        }
        if (lp.rfind("\\dosdevices\\", 0) == 0) {
            path = path.substr(12);
            continue;
        }
        if (path.size() >= 2 && path[1] == ':' && isalpha((unsigned char)path[0])) {
            auto it = g_links.find("\\??\\" + lower(path.substr(0, 2)));
            if (it == g_links.end()) return XSTATUS_OBJECT_PATH_NOT_FOUND;
            path = it->second + path.substr(2);
            continue;
        }
        break;
    }
    std::string lp = lower(path);
    const Mount *best = nullptr;
    for (const auto &m : g_mounts) {
        if (lp.rfind(m.key, 0) == 0 && (lp.size() == m.key.size() || lp[m.key.size()] == '\\'))
            if (!best || m.key.size() > best->key.size()) best = &m;
    }
    if (!best) return XSTATUS_OBJECT_PATH_NOT_FOUND;
    r.mount = best;
    r.rest = path.substr(best->key.size());
    r.raw_volume = r.rest.empty();
    r.xbox_path = best->device + r.rest;
    std::string rest = r.rest;
    while (!rest.empty() && rest.back() == '\\') rest.pop_back();
    for (char &c : rest)
        if (c == '/') c = '\\';
    if (best->partition >= 0) migrate_legacy_names(best->host, rest);
    r.host_nt = L"\\??\\" + best->host + widen(rest);
    // --game-override, then the port's rebuilt menus: a file of the same relative path there replaces the game's
    if (best->partition == -1 && !rest.empty())
        for (const std::wstring *root : {&g_cfg.game_override, &g_cfg.menu_cache}) {
            if (root->empty()) continue;
            std::wstring alt = full_path(*root) + widen(rest);
            DWORD a = GetFileAttributesW(alt.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                r.host_nt = L"\\??\\" + alt;
                static std::set<std::wstring> told;
                if (told.insert(alt).second) logf("files: %s from %s", rest.c_str(), narrow(alt).c_str());
                break;
            }
        }
    return XSTATUS_SUCCESS;
}

void remember(HANDLE h, const Resolved &r)
{
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    g_handles[h] = HandleInfo{r.xbox_path, r.mount, r.raw_volume};
}

const HandleInfo *handle_info(HANDLE h, HandleInfo &copy)
{
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    auto it = g_handles.find(h);
    if (it == g_handles.end()) return nullptr;
    copy = it->second;
    return &copy;
}

std::string handle_desc(HANDLE h)
{
    HandleInfo hi;
    return handle_info(h, hi) ? hi.xbox_path : std::string("?");
}

bool is_link_handle(HANDLE h) { return (uint32_t)(uintptr_t)h >= 0x7F000000 && (uint32_t)(uintptr_t)h < 0x7F100000; }

void ensure_dir(const std::wstring &dir)
{
    if (CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return;
    size_t slash = dir.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash > 2) {
        ensure_dir(dir.substr(0, slash));
        CreateDirectoryW(dir.c_str(), nullptr);
    }
}

std::wstring full_path(const std::wstring &p)
{
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH * 2, buf, nullptr);
    std::wstring s(buf, n);
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

void complete(XIO_STATUS_BLOCK *iosb, NTSTATUS s, uint32_t info, HANDLE ev)
{
    if (iosb) {
        iosb->Status = s;
        iosb->Information = info;
    }
    if (ev) SetEvent(ev);
}

// ---- ENEMY-WEAPON SOUND BANK MERGE (co-op, 20261130) ----
// A level's enemy-weapon sound bank (levels\level_NN\stg_NNNN\AIWpns.awd) holds only the waves of that level's enemy guns,
// and the partner's guns are heard through enemy sound emitters. When the game opens such a bank, a copy with two more waves
// is written to <port>\cache\sound and served instead - built from the user's own files, the game folder is never written:
//  - 'Pstl0', the enemy pistol shot (from a level bank that has it), where it is missing (missions 1 / 3 / 5 / 6 / 7);
//  - 'GlockE0', the players' Glock shot (owner 20261130: the Glock should sound like the Glock, "Normal Glock (gk1LF)"):
//    'bg1_gk1LF' of levels\level_NN\fpguns\bg1_gk1.db / .wdd, Xbox ADPCM there, decoded to the 16-bit PCM of enemy banks
//    (an ADPCM wave in an enemy emitter crashed, 0xbc898).
// Checked in game (LevelSelect(1)): the level's own guns play the very same samples, and an added wave is loaded with an
// id that comes from the wave itself (Pstl0 gets level_00's 48e00000 a79c7446).
// Bank format (all 8 levels): header 0x809, data start at +8 (and +0x28), data size + 4 at +0x14, wave list head at
// +0x38 {last node, first node}. A wave = descriptor D (0x50 bytes: name pointer, 0, 0x43CDC0, rate, 1, size, codec
// 0x120110 (16-bit PCM; 0x120104 = ADPCM in the player gun files), ..., the same four again at +0x28, data offset (from
// the data start) at +0x48) + node H (6, 0, prev node, next node, D - 4, 0) + its name at H + 0x18 (4-aligned, + 4).
// In the file: D0 at 0x60, H0, name0, D1, H1, name1 ..., then one zeroed 0x50 slot. COOP_AWD_MERGE=0 = off.
namespace awd {
struct Wave { uint32_t H, D, off, size, end; std::string name; };
uint32_t rd(const std::vector<uint8_t> &d, size_t o) { return o + 4 <= d.size() ? *(const uint32_t *)&d[o] : 0; }
void wr(std::vector<uint8_t> &d, size_t o, uint32_t v) { *(uint32_t *)&d[o] = v; }
// data = false: a wave list without its data (the player gun files keep the samples in the .wdd)
bool parse(const std::vector<uint8_t> &d, uint32_t &ds, std::vector<Wave> &w, bool data = true)
{
    w.clear();
    if (d.size() < 0x100 || rd(d, 0) != 0x809) return false;
    ds = rd(d, 8);
    if (ds < 0x100 || ds > d.size() || (data && ds == d.size()) || rd(d, 0x28) != ds) return false;
    uint32_t node = rd(d, 0x3C);
    for (int k = 0; node != 0x38; k++) {
        if (k >= 1000 || node < 0x48 || node + 0x10 > ds) return false; // the node; the name is checked below
        Wave x;
        x.H = node - 8;
        x.D = rd(d, x.H + 0x10) + 4;
        if (x.D < 0x40 || x.D + 0x50 > ds) return false;
        uint32_t n = 0;
        while (n < 64 && x.H + 0x18 + n < ds && d[x.H + 0x18 + n]) n++;
        if (n == 0 || n == 64) return false;
        x.name.assign((const char *)&d[x.H + 0x18], n);
        x.end = x.H + 0x18 + ((n + 4) & ~3u) + 4;
        x.off = rd(d, x.D + 0x48);
        x.size = rd(d, x.D + 0x14);
        if (rd(d, x.D) != x.H + 0x18 || rd(d, x.D + 8) != 0x43CDC0 || (data && (uint64_t)ds + x.off + x.size > d.size())) return false;
        w.push_back(x);
        node = rd(d, x.H + 0xC);
    }
    return !w.empty();
}
// appends a wave (descriptor `desc` 0x50 bytes, its samples) to bank d after its last wave; the old waves keep their places
bool append(std::vector<uint8_t> &d, const uint8_t *desc, const uint8_t *sample, uint32_t size, const std::string &name)
{
    uint32_t ds = 0;
    std::vector<Wave> dw;
    if (!size || !parse(d, ds, dw)) return false;
    for (const Wave &x : dw)
        if (x.name == name) return false;
    const Wave last = dw.back();
    const uint32_t nl = (((uint32_t)name.size() + 4) & ~3u) + 4, D = last.end, H = D + 0x50, E = H + 0x18 + nl;
    if (E + 0x50 > ds) {   // no room before the data: the data moves down 0x800 (its offsets count from the data start)
        const uint32_t grow = ((E + 0x50 - ds) + 0x7FF) & ~0x7FFu;
        d.insert(d.begin() + ds, grow, 0);
        ds += grow;
        wr(d, 8, ds); wr(d, 0x28, ds);
    }
    for (uint32_t i = D; i < D + 0x50; i++)
        if (d[i]) return false; // not the zeroed slot
    uint32_t mx = 0;
    for (const Wave &x : dw) mx = std::max(mx, x.off + x.size);
    const uint32_t off = (mx + 0xFF) & ~0xFFu;
    memcpy(&d[D], desc, 0x50);
    wr(d, D, H + 0x18);
    wr(d, D + 0x48, off);
    memset(&d[H], 0, E + 0x50 - H);
    wr(d, H, 6);
    wr(d, H + 8, last.H + 8);
    wr(d, H + 0xC, 0x38);
    wr(d, H + 0x10, D - 4);
    memcpy(&d[H + 0x18], name.data(), name.size());
    wr(d, last.H + 0xC, H + 8); // old last -> new
    wr(d, 0x38, H + 8);         // list head: the last node
    const size_t need = (size_t)ds + off + size;
    if (d.size() < need) d.resize(need, 0);
    memcpy(&d[(size_t)ds + off], sample, size);
    wr(d, 0x14, off + size + 4);
    d.resize((d.size() + 0x7FF) & ~(size_t)0x7FF, 0);
    std::vector<Wave> v;
    uint32_t ds2 = 0;
    return parse(d, ds2, v) && v.size() == dw.size() + 1 && v.back().name == name && v.back().size == size;
}
// wave `name` of bank s, appended to d
bool add(std::vector<uint8_t> &d, const std::vector<uint8_t> &s, const std::string &name)
{
    uint32_t ss = 0;
    std::vector<Wave> sw;
    if (!parse(s, ss, sw)) return false;
    for (const Wave &x : sw)
        if (x.name == name) return append(d, &s[x.D], &s[(size_t)ss + x.off], x.size, name);
    return false;
}
bool read_file(const std::wstring &p, std::vector<uint8_t> &out)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64 << 20);
    DWORD got = 0;
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}
// Xbox ADPCM (IMA, mono): 36-byte blocks = int16 first sample, step index, 0, then 32 bytes of nibbles (low first)
std::vector<int16_t> adpcm_mono(const uint8_t *b, uint32_t size)
{
    static const int16_t step[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73,
        80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876,
        963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
        7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static const int adj[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    std::vector<int16_t> out;
    for (uint32_t k = 0; k + 36 <= size; k += 36) {
        int s = *(const int16_t *)(b + k), i = std::min<int>(b[k + 2], 88);
        out.push_back((int16_t)s);
        for (int j = 0; j < 32; j++)
            for (int nib : {b[k + 4 + j] & 15, b[k + 4 + j] >> 4}) {
                const int st = step[i];
                int diff = st >> 3;
                if (nib & 4) diff += st;
                if (nib & 2) diff += st >> 1;
                if (nib & 1) diff += st >> 2;
                s = std::max(-32768, std::min(32767, (nib & 8) ? s - diff : s + diff));
                i = std::max(0, std::min(88, i + adj[nib & 7]));
                out.push_back((int16_t)s);
            }
    }
    return out;
}
// the players' Glock shot as 16-bit PCM, from any level's fpguns\bg1_gk1.db (its wave list, at the end) + .wdd (the data)
bool glock_shot(const std::wstring &levels, std::vector<int16_t> &pcm, uint32_t &rate, std::wstring &from, const char *wave = "bg1_gk1LF", const wchar_t *bank = L"bg1_gk1")
{
    for (int n = 0; n <= 9; n++) {
        wchar_t lvn[16];
        swprintf(lvn, 16, L"level_%02d", n);
        std::vector<uint8_t> db, wdd;
        const std::wstring p = levels + lvn + L"\\fpguns\\" + bank;
        if (!read_file(p + L".db", db) || !read_file(p + L".wdd", wdd)) continue;
        for (size_t b = (db.size() - 0x100) & ~(size_t)3; b > 0 && b + 0x100 <= db.size() && db.size() - b < 0x10000; b -= 4) {
            if (rd(db, b) != 0x809) continue;
            std::vector<uint8_t> dict(db.begin() + b, db.end());
            uint32_t ds = 0;
            std::vector<Wave> w;
            if (!parse(dict, ds, w, false)) continue;
            for (const Wave &x : w)
                if (x.name == wave && rd(dict, x.D + 0x18) == 0x120104 && (uint64_t)x.off + x.size <= wdd.size()) {
                    pcm = adpcm_mono(&wdd[x.off], x.size);
                    rate = rd(dict, x.D + 0xC);
                    from = lvn;
                    return pcm.size() > 1000 && rate >= 8000 && rate <= 48000;
                }
        }
    }
    return false;
}
// host path of the game's bank (no \??\) -> the merged copy, or "" (keep the game's); once per bank and run
std::wstring merged_for(const std::wstring &bank)
{
    static std::mutex m;
    static std::map<std::wstring, std::wstring> done;
    std::lock_guard<std::mutex> g(m);
    auto it = done.find(bank);
    if (it != done.end()) return it->second;
    std::wstring &res = done[bank];
    std::wstring lb = bank;
    for (wchar_t &c : lb) c = (wchar_t)towlower(c);
    const size_t lv = lb.rfind(L"\\levels\\level_");
    if (lv == std::wstring::npos || lv + 26 > lb.size()) return res;
    const std::wstring level = lb.substr(lv + 8, 8), stg = lb.substr(lv + 17, 8), levels = bank.substr(0, lv + 8); // "level_01", "stg_0001"
    std::vector<uint8_t> d, s;
    uint32_t ds = 0;
    std::vector<Wave> w;
    if (!read_file(bank, d) || !parse(d, ds, w)) {
        logf("sound banks: %s - not a bank this port knows, kept", narrow(bank).c_str());
        return res;
    }
    const size_t n0 = w.size();
    std::string added;
    bool has_pistol = false;
    for (const Wave &x : w)
        if (x.name == "Pstl0") has_pistol = true;
    for (int n = 0; n <= 9 && !has_pistol; n++) {
        wchar_t lvn[16];
        swprintf(lvn, 16, L"level_%02d", n);
        if (level == lvn) continue;
        std::vector<uint8_t> t = d;
        if (read_file(levels + lvn + L"\\stg_0001\\AIWpns.awd", s) && add(t, s, "Pstl0")) {
            d.swap(t);
            has_pistol = true;
            added += " + the enemy pistol shot (Pstl0, from " + narrow(lvn) + ")";
        }
    }
    std::vector<int16_t> pcm;
    uint32_t rate = 0;
    std::wstring gfrom;
    if (glock_shot(levels, pcm, rate, gfrom) && parse(d, ds, w)) {
        uint8_t desc[0x50];
        memcpy(desc, &d[w.back().D], 0x50); // an enemy wave's descriptor (16-bit PCM, mono), with the Glock's rate and size
        const uint32_t bytes = (uint32_t)pcm.size() * 2;
        for (uint32_t o : {0xCu, 0x28u}) {
            *(uint32_t *)(desc + o) = rate;
            *(uint32_t *)(desc + o + 8) = bytes;
        }
        std::vector<uint8_t> t = d;
        if (append(t, desc, (const uint8_t *)pcm.data(), bytes, "GlockE0")) {
            d.swap(t);
            char b[160];
            snprintf(b, sizeof b, " + the players' Glock shot (GlockE0 = bg1_gk1LF from %s, %u Hz, %.2f s)", narrow(gfrom).c_str(), rate,
                     pcm.size() / (double)rate);
            added += b;
        }
    }
    // owner 20261202 on -153: "the glock sound plays with an explosion echo" - mission 1's Glock carries the SILENCER: the player
    // hears 'bg1_gk1sLF' (0.33 s, dsound play log: 2628 bytes at 16 kHz per own shot) while the partner's clone played the loud
    // 'bg1_gk1LF' (1.17 s, with its long tail). Then: "can we put more silencer sounds for all the weapons that can have a
    // silencer". Every player gun bank (levels/level_NN/fpguns/bg1_*.db) has its SILENCED shot as its second wave; the nine
    // distinct ones are added as '<x>S0' (coop_partner.cpp plays them for a silenced partner gun). The data moves down when the
    // bank's wave list runs out of room (append).
    static const struct { const wchar_t *bank; const char *wave, *as; } kSil[] = {
        {L"bg1_gk1", "bg1_gk1sLF", "GlockS0"}, {L"bg1_ak1", "bg1_ak1sLF", "AkS0"},   {L"bg1_asr", "bg1_asrsLF", "AsrS0"},
        {L"bg1_m16", "bg1_m16sLF", "M16S0"},   {L"bg1_mp1", "bg1_mp1sLF", "Mp1S0"},  {L"bg1_sm3", "bg1_sm3sLF", "Sm3S0"},
        {L"bg1_p90", "bg1_p90sLF", "P90S0"},   {L"bg1_pst", "bg1_pstsLF", "PstS0"},  {L"bg1_smg", "bg1_smgsLF", "SmgS0"}};
    std::string sil;
    for (const auto &k : kSil) {
        pcm.clear(); rate = 0;
        if (!glock_shot(levels, pcm, rate, gfrom, k.wave, k.bank) || !parse(d, ds, w)) { sil += std::string(" ") + k.as + "(missing)"; continue; }
        uint8_t desc[0x50];
        memcpy(desc, &d[w.back().D], 0x50);
        const uint32_t bytes = (uint32_t)pcm.size() * 2;
        for (uint32_t o : {0xCu, 0x28u}) {
            *(uint32_t *)(desc + o) = rate;
            *(uint32_t *)(desc + o + 8) = bytes;
        }
        std::vector<uint8_t> t = d;
        if (append(t, desc, (const uint8_t *)pcm.data(), bytes, k.as)) { d.swap(t); sil += std::string(" ") + k.as; }
        else sil += std::string(" ") + k.as + "(failed)";
    }
    if (!sil.empty()) added += " + the silenced shots:" + sil;
    if (added.empty()) {
        logf("sound banks: %s - nothing could be added, kept", narrow(level).c_str());
        return res;
    }
    std::wstring dir = g_cfg.port_dir + L"\\cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\sound";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring out = dir + L"\\" + level + L"_" + stg + L"_AIWpns.awd";
    HANDLE h = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD put = 0;
    const bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, d.data(), (DWORD)d.size(), &put, nullptr) && put == d.size();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) {
        logf("sound banks: could not write %s - kept the game's", narrow(out).c_str());
        return res;
    }
    parse(d, ds, w);
    logf("sound banks: %s's enemy-weapon bank%s -> %s (%u + %u waves, %u bytes)", narrow(level).c_str(), added.c_str(),
         narrow(out).c_str(), (unsigned)n0, (unsigned)(w.size() - n0), (unsigned)d.size());
    res = out;
    return res;
}
} // namespace awd

// SOUND ZONE (owner 20261202 on -154: "I hear the Glock normal sound and its silencer sound when an explosion echoes far
// away"): the game lays its sound memory out at a level start in ten ZONES (table 0x2AB618, {id lo, id hi, base, size},
// FUN_0013ef10: base after base, in table order), the enemy-weapon bank's zone (id b69c0000 4edb1595, entry 1) sized from the
// level data (level object +0x2FC) = the ORIGINAL AIWpns.awd size. The merged bank is bigger, so its added waves ran past the
// zone into the next one: another bank's waves (the far explosion echoes) shared their bytes with Pstl0 / GlockE0 / GlockS0...
// (COOP_WAVE_LIST=1: descriptor +0x4C sample pointers overlapped). coop_level.cpp's zone hook raises the zone to the merged
// size (this function: the merged copy of a level's bank, built now if needed; 0 = none) before the layout - the zones after it
// move down with it.
uint32_t awd_merged_size_level_impl(int level, int stage)
{
    static int on = -1;
    if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_AWD_MERGE", e, sizeof e) && e[0] == '0'); }
    if (!on || level < 0 || level > 99 || stage < 0 || stage > 9999) return 0;
    char pth[96];
    snprintf(pth, sizeof pth, "D:\\Levels\\Level_%02d\\Stg_%04d\\AIWpns.awd", level, stage);
    XANSI_STRING xs; xs.Length = (uint16_t)strlen(pth); xs.MaximumLength = (uint16_t)(xs.Length + 1); xs.Buffer = pth;
    Resolved r;
    if (!NT_OK(resolve((HANDLE)(LONG_PTR)-3, &xs, r)) || !r.mount || !r.mount->readonly || r.host_nt.compare(0, 4, L"\\??\\") != 0) return 0;
    std::wstring alt = awd::merged_for(r.host_nt.substr(4));
    if (alt.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(alt.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return fa.nFileSizeLow;
}
NTSTATUS open_common(const char *what, HANDLE *FileHandle, ACCESS_MASK access, XOBJECT_ATTRIBUTES *oa, XIO_STATUS_BLOCK *iosb,
                     LARGE_INTEGER *alloc, uint32_t attrs, uint32_t share, uint32_t disp, uint32_t opts)
{
    if (!oa || !FileHandle) return XSTATUS_INVALID_PARAMETER;
    std::string req = oa->ObjectName ? xstr(oa->ObjectName) : std::string();
    Resolved r;
    NTSTATUS s = resolve(oa->RootDirectory, oa->ObjectName, r);
    if (!NT_OK(s)) {
        logf("[k] %s('%s', root %p) -> 0x%08x (no mapping)", what, req.c_str(), oa->RootDirectory, s);
        complete(iosb, s, 0, nullptr);
        return s;
    }
    // --skip-videos: a missing video is a fatal disc error, so serve the 9-second logo video instead of
    // every other one (the title background AK_N stays).
    if (g_cfg.skip_videos && r.mount->readonly) {
        std::string lp = lower(r.rest);
        size_t slash = lp.rfind('\\');
        std::string file = slash == std::string::npos ? lp : lp.substr(slash + 1);
        if (lp.size() > 4 && lp.substr(lp.size() - 4) == ".xmv" && file != "lo_n_us.xmv" && file != "ak_n.xmv") {
            size_t hslash = r.host_nt.rfind(L'\\');
            r.host_nt = r.host_nt.substr(0, hslash + 1) + L"LO_n_US.xmv";
            logf("[k] %s('%s') -> LO_n_US.xmv (--skip-videos)", what, req.c_str());
        }
    }
    if (r.mount->readonly && lower(r.rest).find("levels\\") != std::string::npos) { // a level part (or level) is loading
        g_level_io_frame.store(g_frame_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        const std::string lp = lower(r.rest);
        const size_t at = lp.find("levels\\level_");
        // (a stage part: levels\\level_NN\\stg_XXXX - the level in play; every level's banks are opened at the disc's mount)
        if (at != std::string::npos && at + 20 <= lp.size() && isdigit((unsigned char)lp[at + 13]) && isdigit((unsigned char)lp[at + 14]) && lp.compare(at + 15, 5, "\\stg_") == 0)
            g_level_dir.store((lp[at + 13] - '0') * 10 + (lp[at + 14] - '0'), std::memory_order_relaxed);
        // (a part of it, levels\\level_NN\\unit_MM.bin: its painted light is made again finer, d3d/ppl_bake.cpp)
        if (at != std::string::npos && lp.size() == at + 27 && lp.compare(at + 15, 6, "\\unit_") == 0 && lp.compare(at + 23, 4, ".bin") == 0 && isdigit((unsigned char)lp[at + 13]) &&
            isdigit((unsigned char)lp[at + 14]) && isdigit((unsigned char)lp[at + 21]) && isdigit((unsigned char)lp[at + 22]))
        {
            xd3d::ppl_bake_part(r.host_nt, (lp[at + 13] - '0') * 10 + (lp[at + 14] - '0'), (lp[at + 21] - '0') * 10 + (lp[at + 22] - '0'));
            xd3d::ppl_water_part(r.host_nt, (lp[at + 13] - '0') * 10 + (lp[at + 14] - '0'), (lp[at + 21] - '0') * 10 + (lp[at + 22] - '0')); // (mission 6: the far land its water mirrors)
        }
    }
    {   // the player gun bank the game opened last (levels/level_NN/fpguns/bg1_xxx.db): the gun in hand - co-op sends it so the
        // partner's copy can play that gun's silenced shot (coop.cpp packet anim bits 16..23)
        std::string lp = lower(r.rest);
        size_t f = lp.find("fpguns");
        if (f != std::string::npos && lp.size() > 3 && lp.compare(lp.size() - 3, 3, ".db") == 0) {
            size_t b0 = lp.find_last_of("/\\") + 1;
            std::string nm = lp.substr(b0, lp.size() - 3 - b0);
            if (nm.size() < sizeof g_coop_fp_bank) { memset((void *)g_coop_fp_bank, 0, sizeof g_coop_fp_bank); memcpy((void *)g_coop_fp_bank, nm.data(), nm.size()); g_coop_fp_bank_seq++; }
        }
    }
    if (r.mount->readonly && r.mount->partition < 0) {   // the game disc is mapped: every level's merged bank once (the zone sizes)
        static int tries; void awd_premerge_all(void); if (tries < 3) { tries++; awd_premerge_all(); }
    }
    // the enemy-weapon sound bank merge (above): a level bank is served from its copy with the pistol / Glock shots
    if (r.mount->readonly && r.mount->partition < 0) {
        static int on = -1;
        if (on < 0) { char e[8] = {0}; on = !(GetEnvironmentVariableA("COOP_AWD_MERGE", e, sizeof e) && e[0] == '0'); }
        std::string lp = lower(r.rest);
        if (on && lp.size() > 10 && lp.compare(lp.size() - 10, 10, "aiwpns.awd") == 0 && lp.find("level_") != std::string::npos &&
            r.host_nt.compare(0, 4, L"\\??\\") == 0) {
            std::wstring alt = awd::merged_for(r.host_nt.substr(4));
            if (!alt.empty()) {
                r.host_nt = L"\\??\\" + alt;
                {   // the sound zones now (laid out at the level start): the enemy-weapon zone must hold the merged bank
                    const volatile uint32_t *z = (const volatile uint32_t *)(uintptr_t)0x2AB618;
                    WIN32_FILE_ATTRIBUTE_DATA fa; uint32_t msz = GetFileAttributesExW(alt.c_str(), GetFileExInfoStandard, &fa) ? fa.nFileSizeLow : 0;
                    char zl[600]; int zp = 0;
                    for (int k = 0; k < 10; k++) zp += snprintf(zl + zp, sizeof zl - zp, " [%08x %08x @%08x +%x]", z[k * 4], z[k * 4 + 1], z[k * 4 + 2], z[k * 4 + 3]);
                    logf("sound zones: the merged enemy-weapon bank is %#x bytes, its zone %#x%s;%s", msz, z[7], msz > z[7] ? " - TOO SMALL (the added waves overlap the next zone)" : "", zl);
                }
                logf("[k] %s('%s') -> %s (merged enemy-weapon sound bank)", what, req.c_str(), narrow(alt).c_str());
            }
        }
    }
    ACCESS_MASK a = access;
    uint32_t d = disp, o = opts & ~OPT_NO_INTERMEDIATE_BUFFERING, sh = share;
    if (r.raw_volume && r.mount->partition >= 0) {
        // Raw hard disk device (Partition0 = whole disk with the cache-partition table at sector 4, or a
        // partition opened for formatting). Backed by a host file that grows as sectors are written;
        // reads past its end return zeros (see NtReadFile).
        r.host_nt = L"\\??\\" + g_hdd + L"\\Partition" + std::to_wstring(r.mount->partition) + L".raw";
        a = GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE | FILE_READ_ATTRIBUTES;
        sh = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        o = (o & (OPT_SYNC_ALERT | OPT_SYNC_NONALERT)) | 0x40 /* FILE_NON_DIRECTORY_FILE */;
        d = FILE_OPEN_IF_;
    } else if (r.raw_volume) {
        // The DVD device itself: back it with the game folder so volume queries and IOCTLs have a handle.
        a = FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
        sh = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        o = (o & (OPT_SYNC_ALERT | OPT_SYNC_NONALERT)) | OPT_DIRECTORY_FILE;
        d = FILE_OPEN_;
    } else if (r.mount->readonly) {
        if (d != FILE_OPEN_ && d != FILE_OPEN_IF_) {
            logf("[k] %s('%s') disposition %u on read-only media -> ACCESS_DENIED", what, req.c_str(), d);
            complete(iosb, XSTATUS_ACCESS_DENIED, 0, nullptr);
            return XSTATUS_ACCESS_DENIED;
        }
        if (a & GENERIC_ALL) a |= GENERIC_READ;
        a &= ~WRITE_ACCESS;
        d = FILE_OPEN_;
        o &= ~OPT_DELETE_ON_CLOSE;
    }
    if (o & (OPT_SYNC_ALERT | OPT_SYNC_NONALERT)) a |= SYNCHRONIZE; // NT requires it for synchronous handles
    // The Xbox kernel lets any handle query attributes (XAPI queries FileNetworkOpenInformation on
    // write-only handles); Windows needs FILE_READ_ATTRIBUTES for that.
    a |= FILE_READ_ATTRIBUTES;
    host::UNICODE_STRING us{(USHORT)(r.host_nt.size() * 2), (USHORT)(r.host_nt.size() * 2), r.host_nt.data()};
    host::OBJECT_ATTRIBUTES hoa;
    host::init_oa(hoa, &us);
    HANDLE h = nullptr;
    s = host::NtCreateFile(&h, a, &hoa, (host::IO_STATUS_BLOCK *)iosb, alloc, attrs, sh, d, o, nullptr, 0);
    if (NT_OK(s)) {
        *FileHandle = h;
        remember(h, r);
    }
    logf("[k] %s('%s' -> %s, access 0x%x, share %u, disp %u, opts 0x%x) -> 0x%08x handle %p", what, req.c_str(),
         r.xbox_path.c_str(), access, share, disp, opts, s, NT_OK(s) ? h : nullptr);
    {   // co-op pause hold (coop/coop.cpp coop_np_hold): the moment the pause menu's page file is opened
        if (NT_OK(s) && req.size() >= 11 && _stricmp(req.c_str() + req.size() - 11, "PseMenu.bin") == 0) g_pse_open_ms = GetTickCount64();
    }
    if (!NT_OK(s))
        logf("[k]     attrs 0x%x, alloc %lld, host access 0x%x opts 0x%x disp %u", attrs, alloc ? alloc->QuadPart : -1LL, a, o, d);
    return s;
}

// The game's 8-bit names are UTF-8 here, as in resolve() (issue #38; see k_rtl.cpp).
std::wstring ansi_to_wide(const char *s, size_t n) { return widen(std::string(s, n)); }

} // namespace
// the merged banks' sizes, built ONCE at the start (awd_premerge_all): the zone hook runs inside the game's sound layout,
// sometimes while another thread streams a file - building a bank there deadlocked a level load (level 4, after the intro
// video); the hook now only reads this table
static uint32_t g_awd_sizes[10][10];
void awd_premerge_all(void)
{
    static bool done; if (done) return;
    int n = 0;
    for (int lv = 0; lv < 10; lv++)
        for (int st = 1; st < 10; st++) {
            uint32_t sz = awd_merged_size_level_impl(lv, st);
            g_awd_sizes[lv][st] = sz;
            if (sz) n++;
        }
    if (n) done = true;   // the game's drive not mapped yet: tried again on the next file open
    logf("sound zones: %d merged enemy-weapon banks ready", n);
}
uint32_t awd_merged_size_level(int level, int stage)   // coop_level.cpp's zone hook: the table only, no file access
{
    return level >= 0 && level < 10 && stage >= 0 && stage < 10 ? g_awd_sizes[level][stage] : 0;
}

std::string xstr(const XANSI_STRING *s)
{
    if (!s || !s->Buffer) return {};
    return std::string(s->Buffer, s->Length);
}

void kfile_add_symlink(const std::string &name, const std::string &target)
{
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    g_links[lower(name)] = target;
}

bool kfile_init()
{
    std::wstring game = full_path(g_cfg.game_dir);
    std::wstring hdd = full_path(g_cfg.hdd_dir);
    ensure_dir(hdd);
    g_hdd = hdd;
    g_mounts.push_back({"\\Device\\CdRom0", lower("\\Device\\CdRom0"), game, true, -1});
    g_mounts.push_back({"\\Device\\Harddisk0\\Partition0", lower("\\Device\\Harddisk0\\Partition0"), hdd, false, 0});
    for (int p = 1; p <= 5; p++) {
        std::string dev = "\\Device\\Harddisk0\\Partition" + std::to_string(p);
        std::wstring dir = hdd + L"\\Partition" + std::to_wstring(p);
        ensure_dir(dir);
        g_mounts.push_back({dev, lower(dev), dir, false, p});
    }
    ensure_dir(hdd + L"\\Partition1\\TDATA");
    ensure_dir(hdd + L"\\Partition1\\UDATA");
    logf("files: \\Device\\CdRom0 = %s (read-only), \\Device\\Harddisk0\\Partition1-5 = %s\\PartitionN", narrow(game).c_str(),
         narrow(hdd).c_str());
    return true;
}

void contig_report(const char *why);
namespace xk {

NTSTATUS __stdcall NtCreateFile(HANDLE *FileHandle, ACCESS_MASK DesiredAccess, XOBJECT_ATTRIBUTES *ObjectAttributes,
                                XIO_STATUS_BLOCK *IoStatusBlock, LARGE_INTEGER *AllocationSize, uint32_t FileAttributes,
                                uint32_t ShareAccess, uint32_t CreateDisposition, uint32_t CreateOptions)
{
    return open_common("NtCreateFile", FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize, FileAttributes,
                       ShareAccess, CreateDisposition, CreateOptions);
}

NTSTATUS __stdcall NtOpenFile(HANDLE *FileHandle, ACCESS_MASK DesiredAccess, XOBJECT_ATTRIBUTES *ObjectAttributes,
                              XIO_STATUS_BLOCK *IoStatusBlock, uint32_t ShareAccess, uint32_t OpenOptions)
{
    return open_common("NtOpenFile", FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, nullptr, 0, ShareAccess, FILE_OPEN_,
                       OpenOptions);
}

NTSTATUS __stdcall NtClose(HANDLE Handle)
{
    KTRACE("%p", Handle);
    {
        std::lock_guard<std::recursive_mutex> g(g_mutex);
        if (is_link_handle(Handle)) return g_link_handles.erase(Handle) ? XSTATUS_SUCCESS : XSTATUS_INVALID_HANDLE;
        g_handles.erase(Handle);
    }
    return host::NtClose(Handle);
}

NTSTATUS __stdcall NtDuplicateObject(HANDLE SourceHandle, HANDLE *TargetHandle, uint32_t Options)
{
    KTRACE("%p, %p, 0x%x", SourceHandle, TargetHandle, Options);
    HANDLE dup = nullptr;
    DWORD opt = DUPLICATE_SAME_ACCESS | ((Options & 1) ? DUPLICATE_CLOSE_SOURCE : 0);
    if (!DuplicateHandle(GetCurrentProcess(), SourceHandle, GetCurrentProcess(), &dup, 0, FALSE, opt))
        return XSTATUS_INVALID_HANDLE;
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    auto it = g_handles.find(SourceHandle);
    if (it != g_handles.end()) {
        g_handles[dup] = it->second;
        if (Options & 1) g_handles.erase(SourceHandle);
    }
    *TargetHandle = dup;
    return XSTATUS_SUCCESS;
}

NTSTATUS __stdcall NtReadFile(HANDLE FileHandle, HANDLE Event, void *ApcRoutine, void *ApcContext, XIO_STATUS_BLOCK *IoStatusBlock,
                              void *Buffer, uint32_t Length, LARGE_INTEGER *ByteOffset)
{
    HandleInfo hi;
    if (handle_info(FileHandle, hi) && hi.raw_volume && hi.mount->partition >= 0) {
        // Raw disk: unwritten sectors read as zeros, the full length is always returned.
        memset(Buffer, 0, Length);
        host::IO_STATUS_BLOCK hio{};
        NTSTATUS s = host::NtReadFile(FileHandle, nullptr, nullptr, nullptr, &hio, Buffer, Length, ByteOffset, nullptr);
        if (s == XSTATUS_PENDING) {
            WaitForSingleObject(FileHandle, INFINITE);
            s = hio.Status;
        }
        if (s == (NTSTATUS)0xC0000011 /* END_OF_FILE */) s = XSTATUS_SUCCESS;
        logf("[k] NtReadFile(raw '%s', len 0x%x, off 0x%llx) -> 0x%08x", hi.xbox_path.c_str(), Length,
             ByteOffset ? ByteOffset->QuadPart : -1LL, s);
        if (ApcRoutine) KNOTE_ONCE("raw-disk NtReadFile with an APC routine: completed synchronously, APC not queued");
        complete(IoStatusBlock, s, NT_OK(s) ? Length : 0, Event);
        return s;
    }
    NTSTATUS s = host::NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, (host::IO_STATUS_BLOCK *)IoStatusBlock, Buffer, Length,
                                  ByteOffset, nullptr);
    KTRACE("%p '%s', ev %p, apc %p, %p, len 0x%x, off %lld) -> 0x%08x (", FileHandle, handle_desc(FileHandle).c_str(), Event,
           ApcRoutine, Buffer, Length, ByteOffset ? ByteOffset->QuadPart : -1LL, s);
    if (!NT_OK(s) && s != XSTATUS_PENDING && s != (NTSTATUS)0xC0000011 /* END_OF_FILE */) {
        MEMORY_BASIC_INFORMATION mi = {}; // a buffer too small for the file: where its memory ends
        VirtualQuery(Buffer, &mi, sizeof mi);
        logf("[k] NtReadFile('%s', len 0x%x) failed 0x%08x (buffer %p, region %p + 0x%zx, state 0x%x)", handle_desc(FileHandle).c_str(),
             Length, s, Buffer, mi.BaseAddress, mi.RegionSize, (unsigned)mi.State);
        if (!Buffer) {   // who asked (the allocation came back null): game return addresses on the stack
            uint32_t *sp = (uint32_t *)_AddressOfReturnAddress();
            char line[512]; int n = 0;
            MEMORY_BASIC_INFORMATION sm = {};
            VirtualQuery(sp, &sm, sizeof sm);
            uint32_t *end = (uint32_t *)((uint8_t *)sm.BaseAddress + sm.RegionSize);
            for (int i = 0; i < 400 && sp + i < end && n < 480; i++) {
                uint32_t v = sp[i];
                if (v >= 0x00011000 && v < 0x00290000) n += snprintf(line + n, sizeof line - n, " %08x", v);
            }
            logf("[k] NtReadFile null buffer: stack game addresses%s", line);
            ::contig_report("menu read failed");
            {   // the game's memory manager 0x2D12E8: current region, flag, region records (9 dwords each)
                const uint32_t *m = (const uint32_t *)(uintptr_t)0x002D12E8;
                const uint8_t *mb = (const uint8_t *)m;
                logf("[k] memory manager: +364 cur region %08x, +370 flag %u, +374 arena %08x", m[0x364 / 4], mb[0x370], m[0x374 / 4]);
                for (int r = 0; r < 16; r++) {
                    const uint32_t *q = (const uint32_t *)(mb + 4 + r * 0x24);
                    logf("[k]   region %2d @%08x: start %08x end %08x cur %08x (used %u KB of %u KB) align %u base %08x", r,
                         0x002D12E8 + 4 + r * 0x24, q[2], q[3], q[4], (q[4] - q[2]) >> 10, (q[3] - q[2]) >> 10, q[5], q[8]);
                }
            }
        }
    }
    return s;
}

NTSTATUS __stdcall NtWriteFile(HANDLE FileHandle, HANDLE Event, void *ApcRoutine, void *ApcContext, XIO_STATUS_BLOCK *IoStatusBlock,
                               void *Buffer, uint32_t Length, LARGE_INTEGER *ByteOffset)
{
    NTSTATUS s = host::NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext, (host::IO_STATUS_BLOCK *)IoStatusBlock, Buffer, Length,
                                   ByteOffset, nullptr);
    KTRACE("%p '%s', ev %p, apc %p, %p, len 0x%x, off %lld) -> 0x%08x (", FileHandle, handle_desc(FileHandle).c_str(), Event,
           ApcRoutine, Buffer, Length, ByteOffset ? ByteOffset->QuadPart : -1LL, s);
    if (!NT_OK(s) && s != XSTATUS_PENDING) logf("[k] NtWriteFile('%s') failed 0x%08x", handle_desc(FileHandle).c_str(), s);
    return s;
}

NTSTATUS __stdcall NtQueryInformationFile(HANDLE FileHandle, XIO_STATUS_BLOCK *IoStatusBlock, void *FileInformation,
                                          uint32_t Length, uint32_t FileInformationClass)
{
    KTRACE("%p '%s', %p, %u, class %u", FileHandle, handle_desc(FileHandle).c_str(), FileInformation, Length, FileInformationClass);
    switch (FileInformationClass) {
    case 4: case 5: case 6: case 7: case 8: case 14: case 16: case 17: case 34: case 35: {
        NTSTATUS s = host::NtQueryInformationFile(FileHandle, (host::IO_STATUS_BLOCK *)IoStatusBlock, FileInformation, Length,
                                                  FileInformationClass);
        if (!NT_OK(s))
            logf("[k] NtQueryInformationFile('%s', class %u) failed 0x%08x", handle_desc(FileHandle).c_str(), FileInformationClass, s);
        return s;
    }
    case 9: { // FileNameInformation, 8-bit name relative to the volume
        HandleInfo hi;
        if (!handle_info(FileHandle, hi)) return XSTATUS_INVALID_HANDLE;
        std::string rel = hi.xbox_path.substr(hi.mount->device.size());
        if (rel.empty()) rel = "\\";
        if (Length < 4) return XSTATUS_BUFFER_TOO_SMALL;
        uint32_t n = (uint32_t)rel.size();
        *(uint32_t *)FileInformation = n;
        uint32_t copy = n < Length - 4 ? n : Length - 4;
        memcpy((uint8_t *)FileInformation + 4, rel.data(), copy);
        NTSTATUS s = copy < n ? (NTSTATUS)0x80000005 /* BUFFER_OVERFLOW */ : XSTATUS_SUCCESS;
        complete(IoStatusBlock, s, 4 + copy, nullptr);
        return s;
    }
    default:
        logf("[k] NtQueryInformationFile: class %u not implemented ('%s')", FileInformationClass, handle_desc(FileHandle).c_str());
        complete(IoStatusBlock, XSTATUS_INVALID_PARAMETER, 0, nullptr);
        return XSTATUS_INVALID_PARAMETER;
    }
}

NTSTATUS __stdcall NtSetInformationFile(HANDLE FileHandle, XIO_STATUS_BLOCK *IoStatusBlock, void *FileInformation,
                                        uint32_t Length, uint32_t FileInformationClass)
{
    KTRACE("%p '%s', %p, %u, class %u", FileHandle, handle_desc(FileHandle).c_str(), FileInformation, Length, FileInformationClass);
    switch (FileInformationClass) {
    case 4: case 13: case 14: case 19: case 20: {
        NTSTATUS s = host::NtSetInformationFile(FileHandle, (host::IO_STATUS_BLOCK *)IoStatusBlock, FileInformation, Length,
                                                FileInformationClass);
        if (!NT_OK(s))
            logf("[k] NtSetInformationFile('%s', class %u) failed 0x%08x", handle_desc(FileHandle).c_str(), FileInformationClass, s);
        return s;
    }
    case 10: { // FileRenameInformation: { BOOLEAN Replace; HANDLE Root; OBJECT_STRING Name; }
        uint8_t *p = (uint8_t *)FileInformation;
        Resolved r;
        NTSTATUS s = resolve(*(HANDLE *)(p + 4), (XANSI_STRING *)(p + 8), r);
        if (!NT_OK(s)) {
            complete(IoStatusBlock, s, 0, nullptr);
            return s;
        }
        std::vector<uint8_t> buf(12 + r.host_nt.size() * 2 + 2);
        buf[0] = p[0];
        *(uint32_t *)&buf[8] = (uint32_t)(r.host_nt.size() * 2);
        memcpy(&buf[12], r.host_nt.data(), r.host_nt.size() * 2);
        s = host::NtSetInformationFile(FileHandle, (host::IO_STATUS_BLOCK *)IoStatusBlock, buf.data(), (ULONG)buf.size(), 10);
        logf("[k] rename '%s' -> '%s': 0x%08x", handle_desc(FileHandle).c_str(), r.xbox_path.c_str(), s);
        if (NT_OK(s)) remember(FileHandle, r);
        return s;
    }
    default:
        logf("[k] NtSetInformationFile: class %u not implemented ('%s')", FileInformationClass, handle_desc(FileHandle).c_str());
        complete(IoStatusBlock, XSTATUS_INVALID_PARAMETER, 0, nullptr);
        return XSTATUS_INVALID_PARAMETER;
    }
}

NTSTATUS __stdcall NtQueryVolumeInformationFile(HANDLE FileHandle, XIO_STATUS_BLOCK *IoStatusBlock, void *FsInformation,
                                                uint32_t Length, uint32_t FsInformationClass)
{
    KTRACE("%p '%s', %p, %u, class %u", FileHandle, handle_desc(FileHandle).c_str(), FsInformation, Length, FsInformationClass);
    HandleInfo hi;
    bool known = handle_info(FileHandle, hi) != nullptr;
    int part = known ? hi.mount->partition : 0;
    uint8_t *p = (uint8_t *)FsInformation;
    if ((FsInformationClass == 3 || FsInformationClass == 7) && part >= 1 && part <= 5) {
        // FATX-like numbers: 16 KB clusters, capped at the partition size.
        uint64_t total = kPartitions[part].size;
        ULARGE_INTEGER free_host{};
        GetDiskFreeSpaceExW(hi.mount->host.c_str(), &free_host, nullptr, nullptr);
        uint64_t avail = free_host.QuadPart < total ? free_host.QuadPart : total;
        uint32_t need = FsInformationClass == 3 ? 24 : 32;
        if (Length < need) return XSTATUS_BUFFER_TOO_SMALL;
        *(uint64_t *)(p + 0) = total / 0x4000;
        *(uint64_t *)(p + 8) = avail / 0x4000;
        if (FsInformationClass == 7) *(uint64_t *)(p + 16) = avail / 0x4000;
        uint32_t o = FsInformationClass == 3 ? 16 : 24;
        *(uint32_t *)(p + o) = 32;      // SectorsPerAllocationUnit
        *(uint32_t *)(p + o + 4) = 512; // BytesPerSector
        complete(IoStatusBlock, XSTATUS_SUCCESS, need, nullptr);
        return XSTATUS_SUCCESS;
    }
    switch (FsInformationClass) {
    case 3: case 7:
        return host::NtQueryVolumeInformationFile(FileHandle, (host::IO_STATUS_BLOCK *)IoStatusBlock, FsInformation, Length,
                                                  FsInformationClass);
    case 1: { // FileFsVolumeInformation { LARGE_INTEGER Created; ULONG Serial; ULONG LabelLength; BOOLEAN SupportsObjects; CHAR Label[]; }
        if (Length < 18) return XSTATUS_BUFFER_TOO_SMALL;
        memset(p, 0, 18);
        *(uint32_t *)(p + 8) = 0x0B1AC000 + part;
        complete(IoStatusBlock, XSTATUS_SUCCESS, 18, nullptr);
        return XSTATUS_SUCCESS;
    }
    case 5: { // FileFsAttributeInformation { ULONG Attributes; LONG MaxNameLength; ULONG NameLength; CHAR Name[]; }
        const char *fs = part >= 0 ? "FATX" : "UDF";
        uint32_t n = (uint32_t)strlen(fs);
        if (Length < 12 + n) return XSTATUS_BUFFER_TOO_SMALL;
        *(uint32_t *)(p + 0) = 0;
        *(uint32_t *)(p + 4) = 42;
        *(uint32_t *)(p + 8) = n;
        memcpy(p + 12, fs, n);
        complete(IoStatusBlock, XSTATUS_SUCCESS, 12 + n, nullptr);
        return XSTATUS_SUCCESS;
    }
    default:
        logf("[k] NtQueryVolumeInformationFile: class %u not implemented ('%s')", FsInformationClass,
             handle_desc(FileHandle).c_str());
        complete(IoStatusBlock, XSTATUS_INVALID_PARAMETER, 0, nullptr);
        return XSTATUS_INVALID_PARAMETER;
    }
}

NTSTATUS __stdcall NtQueryDirectoryFile(HANDLE FileHandle, HANDLE Event, void *ApcRoutine, void *ApcContext,
                                        XIO_STATUS_BLOCK *IoStatusBlock, void *FileInformation, uint32_t Length,
                                        uint32_t FileInformationClass, XANSI_STRING *FileName, BOOLEAN RestartScan)
{
    std::string mask = FileName ? xstr(FileName) : std::string();
    KTRACE("%p '%s', ev %p, apc %p, %p, %u, class %u, mask '%s', restart %u", FileHandle, handle_desc(FileHandle).c_str(), Event,
           ApcRoutine, FileInformation, Length, FileInformationClass, mask.c_str(), RestartScan);
    if (FileInformationClass != 1) {
        logf("[k] NtQueryDirectoryFile: class %u not implemented", FileInformationClass);
        complete(IoStatusBlock, XSTATUS_INVALID_PARAMETER, 0, Event);
        return XSTATUS_INVALID_PARAMETER;
    }
    if (ApcRoutine) KNOTE_ONCE("NtQueryDirectoryFile with an APC routine: completed synchronously, APC not queued");
    std::wstring wmask = ansi_to_wide(mask.data(), mask.size());
    host::UNICODE_STRING us{(USHORT)(wmask.size() * 2), (USHORT)(wmask.size() * 2), wmask.data()};
    alignas(8) uint8_t buf[sizeof(FILE_ID_BOTH_DIR_INFO) + 1024];
    // Wine and Proton refuse a directory query that carries an event (STATUS_NOT_IMPLEMENTED), so the host
    // call gets none. The host file handles are synchronous; if a call ever pends, wait on the file handle.
    BOOLEAN restart = RestartScan;
    for (;;) {
        host::IO_STATUS_BLOCK hio{};
        NTSTATUS s = host::NtQueryDirectoryFile(FileHandle, nullptr, nullptr, nullptr, &hio, buf, sizeof buf, 1, TRUE,
                                                wmask.empty() ? nullptr : &us, restart);
        if (s == XSTATUS_PENDING) {
            WaitForSingleObject(FileHandle, INFINITE);
            s = hio.Status;
        }
        restart = FALSE;
        if (!NT_OK(s)) {
            complete(IoStatusBlock, s, 0, Event);
            return s;
        }
        // Host FILE_DIRECTORY_INFORMATION: same fields, WCHAR name at offset 64.
        uint32_t name_bytes = *(uint32_t *)(buf + 60);
        const wchar_t *wname = (const wchar_t *)(buf + 64);
        uint32_t nwide = name_bytes / 2;
        if ((nwide == 1 && wname[0] == L'.') || (nwide == 2 && wname[0] == L'.' && wname[1] == L'.')) continue;
        std::string name = narrow(std::wstring(wname, nwide)); // UTF-8, as the paths (was Latin-1, '_' above 0xFF)
        uint32_t nchars = (uint32_t)name.size();
        uint32_t need = 64 + nchars;
        if (Length < 64) {
            complete(IoStatusBlock, XSTATUS_BUFFER_TOO_SMALL, 0, Event);
            return XSTATUS_BUFFER_TOO_SMALL;
        }
        uint8_t *out = (uint8_t *)FileInformation;
        memcpy(out, buf, 60);
        *(uint32_t *)out = 0; // NextEntryOffset: one entry per call
        *(uint32_t *)(out + 60) = nchars;
        uint32_t copy = need <= Length ? nchars : Length - 64;
        memcpy(out + 64, name.data(), copy);
        NTSTATUS rs = copy < nchars ? (NTSTATUS)0x80000005 /* BUFFER_OVERFLOW */ : XSTATUS_SUCCESS;
        complete(IoStatusBlock, rs, 64 + copy, Event);
        return rs;
    }
}

NTSTATUS __stdcall NtQueryFullAttributesFile(XOBJECT_ATTRIBUTES *ObjectAttributes, XFILE_NETWORK_OPEN_INFORMATION *FileInformation)
{
    std::string req = ObjectAttributes && ObjectAttributes->ObjectName ? xstr(ObjectAttributes->ObjectName) : std::string();
    Resolved r;
    NTSTATUS s = resolve(ObjectAttributes ? ObjectAttributes->RootDirectory : nullptr,
                         ObjectAttributes ? ObjectAttributes->ObjectName : nullptr, r);
    if (NT_OK(s)) {
        host::UNICODE_STRING us{(USHORT)(r.host_nt.size() * 2), (USHORT)(r.host_nt.size() * 2), r.host_nt.data()};
        host::OBJECT_ATTRIBUTES hoa;
        host::init_oa(hoa, &us);
        s = host::NtQueryFullAttributesFile(&hoa, FileInformation);
    }
    logf("[k] NtQueryFullAttributesFile('%s' -> %s) -> 0x%08x", req.c_str(), r.xbox_path.c_str(), s);
    return s;
}

NTSTATUS __stdcall NtFlushBuffersFile(HANDLE FileHandle, XIO_STATUS_BLOCK *IoStatusBlock)
{
    KTRACE("%p", FileHandle);
    return host::NtFlushBuffersFile(FileHandle, (host::IO_STATUS_BLOCK *)IoStatusBlock);
}

NTSTATUS __stdcall NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event, void *ApcRoutine, void *ApcContext,
                                         XIO_STATUS_BLOCK *IoStatusBlock, uint32_t IoControlCode, void *InputBuffer,
                                         uint32_t InputBufferLength, void *OutputBuffer, uint32_t OutputBufferLength)
{
    HandleInfo hi;
    bool known = handle_info(FileHandle, hi) != nullptr;
    int part = known ? hi.mount->partition : -1;
    uint8_t *out = (uint8_t *)OutputBuffer;
    NTSTATUS s = XSTATUS_INVALID_DEVICE_REQUEST;
    uint32_t info = 0;
    if (part >= 0 && part <= 5) {
        const PartitionGeom &pg = kPartitions[part];
        if (IoControlCode == 0x70000 && OutputBufferLength >= 24) { // IOCTL_DISK_GET_DRIVE_GEOMETRY
            memset(out, 0, 24);
            *(uint64_t *)(out + 0) = pg.size / 512; // Cylinders
            *(uint32_t *)(out + 8) = 12;            // FixedMedia
            *(uint32_t *)(out + 12) = 1;            // TracksPerCylinder
            *(uint32_t *)(out + 16) = 1;            // SectorsPerTrack
            *(uint32_t *)(out + 20) = 512;          // BytesPerSector
            s = XSTATUS_SUCCESS;
            info = 24;
        } else if (IoControlCode == 0x74004 && OutputBufferLength >= 32) { // IOCTL_DISK_GET_PARTITION_INFO
            memset(out, 0, 32);
            *(uint64_t *)(out + 0) = pg.start;
            *(uint64_t *)(out + 8) = pg.size;
            *(uint32_t *)(out + 16) = 0;          // HiddenSectors
            *(uint32_t *)(out + 20) = (uint32_t)part;
            out[24] = 0;                          // PartitionType
            out[26] = 1;                          // RecognizedPartition
            s = XSTATUS_SUCCESS;
            info = 32;
        }
    }
    logf("[k] NtDeviceIoControlFile('%s', ioctl 0x%x, in %p/%u, out %p/%u) -> 0x%08x%s", known ? hi.xbox_path.c_str() : "?",
         IoControlCode, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength, s,
         s == XSTATUS_INVALID_DEVICE_REQUEST ? "  <not implemented>" : "");
    if (ApcRoutine) KNOTE_ONCE("NtDeviceIoControlFile with an APC routine: completed synchronously, APC not queued");
    complete(IoStatusBlock, s, info, Event);
    return s;
}

NTSTATUS __stdcall NtFsControlFile(HANDLE FileHandle, HANDLE Event, void *ApcRoutine, void *ApcContext,
                                   XIO_STATUS_BLOCK *IoStatusBlock, uint32_t FsControlCode, void *InputBuffer,
                                   uint32_t InputBufferLength, void *OutputBuffer, uint32_t OutputBufferLength)
{
    NTSTATUS s = FsControlCode == 0x90020 /* FSCTL_DISMOUNT_VOLUME */ ? XSTATUS_SUCCESS : XSTATUS_INVALID_DEVICE_REQUEST;
    logf("[k] NtFsControlFile('%s', fsctl 0x%x, in %u, out %u) -> 0x%08x%s", handle_desc(FileHandle).c_str(), FsControlCode,
         InputBufferLength, OutputBufferLength, s, NT_OK(s) ? "" : "  <not implemented>");
    complete(IoStatusBlock, s, 0, Event);
    return s;
}

NTSTATUS __stdcall IoCreateSymbolicLink(XANSI_STRING *SymbolicLinkName, XANSI_STRING *DeviceName)
{
    std::string name = xstr(SymbolicLinkName), target = xstr(DeviceName);
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    std::string key = lower(name);
    NTSTATUS s = XSTATUS_SUCCESS;
    if (g_links.count(key))
        s = XSTATUS_OBJECT_NAME_COLLISION;
    else
        g_links[key] = target;
    logf("[k] IoCreateSymbolicLink('%s' -> '%s') -> 0x%08x", name.c_str(), target.c_str(), s);
    return s;
}

NTSTATUS __stdcall IoDeleteSymbolicLink(XANSI_STRING *SymbolicLinkName)
{
    std::string name = xstr(SymbolicLinkName);
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    NTSTATUS s = g_links.erase(lower(name)) ? XSTATUS_SUCCESS : XSTATUS_OBJECT_NAME_NOT_FOUND;
    logf("[k] IoDeleteSymbolicLink('%s') -> 0x%08x", name.c_str(), s);
    return s;
}

NTSTATUS __stdcall NtOpenSymbolicLinkObject(HANDLE *LinkHandle, XOBJECT_ATTRIBUTES *ObjectAttributes)
{
    std::string name = ObjectAttributes ? xstr(ObjectAttributes->ObjectName) : std::string();
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    auto it = g_links.find(lower(name));
    NTSTATUS s = XSTATUS_OBJECT_NAME_NOT_FOUND;
    if (it != g_links.end()) {
        HANDLE h = (HANDLE)(uintptr_t)g_next_link_handle;
        g_next_link_handle += 4;
        g_link_handles[h] = LinkObject{name, it->second};
        *LinkHandle = h;
        s = XSTATUS_SUCCESS;
    }
    logf("[k] NtOpenSymbolicLinkObject('%s') -> 0x%08x", name.c_str(), s);
    return s;
}

NTSTATUS __stdcall NtQuerySymbolicLinkObject(HANDLE LinkHandle, XANSI_STRING *LinkTarget, uint32_t *ReturnedLength)
{
    std::lock_guard<std::recursive_mutex> g(g_mutex);
    auto it = g_link_handles.find(LinkHandle);
    if (it == g_link_handles.end()) return XSTATUS_INVALID_HANDLE;
    const std::string &t = it->second.target;
    KTRACE("%p '%s' -> '%s'", LinkHandle, it->second.name.c_str(), t.c_str());
    if (ReturnedLength) *ReturnedLength = (uint32_t)t.size();
    if (LinkTarget->MaximumLength < t.size()) return XSTATUS_BUFFER_TOO_SMALL;
    memcpy(LinkTarget->Buffer, t.data(), t.size());
    LinkTarget->Length = (uint16_t)t.size();
    return XSTATUS_SUCCESS;
}

} // namespace xk

std::wstring host_full_path(const std::wstring &p) { return full_path(p); }
