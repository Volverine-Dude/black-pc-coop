// Included by draw.cpp (inside its unnamed namespace). Geometry cache for old CPUs (2026-12-06, Athlon II X4 630: 12 ms
// of draw calls and 2.3 ms of vertex conversion a frame). Indexed vertex-program draws whose source vertices stay the
// same are converted once into a static vertex buffer instead of being converted and sent with DrawIndexedPrimitiveUP
// on every draw. Source data is hashed: in the first checks every frame, later every 4th frame (a change shows at most
// 3 frames late); indices are hashed at every draw. Data that keeps changing stays on the old path.
// A level part that streams in reuses the memory of the one it replaces: a new piece of the same size at an old piece's
// address would have drawn the old one's buffer for up to 3 frames. While level files are read and for kVcLoadFrames
// after (g_level_io_frame, kernel/k_file.cpp) every piece is hashed at every draw again; after a pause in level drawing
// (a load screen) the cache starts again.
// BLACK_VCACHE=0 turns it off. With LIGHTING at MED or more, whose glow / bulb / light-cone checks read the converted
// vertices of every draw, an entry also keeps a CPU copy of them (vc_draw's cpu_out): the checks read that copy and the draw
// takes the static buffer, instead of every vertex being converted and sent again each frame (BLACK_VCACHE_PPL=0: those
// levels draw the old way, for comparisons).

struct VcVerts {
    IDirect3DVertexBuffer9 *vb = nullptr;
    std::vector<float> cpu; // the converted vertices, kept for the lighting's checks (LIGHTING MED and up)
    uint64_t hash = 0;
    uint32_t stable = 0, changes = 0, checked = ~0u, retry = 0, bytes = 0;
    bool seen = false;
};
struct VcIndices {
    IDirect3DIndexBuffer9 *ib = nullptr;
    uint32_t uses = 0, bytes = 0;
};
std::unordered_map<uint64_t, VcVerts> g_vc_verts;
std::unordered_map<uint64_t, VcIndices> g_vc_indices;
uint32_t g_vc_bytes;

constexpr uint32_t kVcMaxBytes = 96u << 20, kVcMaxEntries = 20000;
constexpr uint32_t kVcReady = 3, kVcStable = 30, kVcMaxChanges = 4, kVcRetryFrames = 600, kVcLoadFrames = 300, kVcPauseFrames = 90;

inline uint64_t vc_mix(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

uint64_t vc_hash(const void *p, uint32_t bytes)
{
    constexpr uint32_t P = 16777619u;
    const uint32_t *d = (const uint32_t *)p;
    const uint32_t n = bytes / 4;
    uint32_t a = 2166136261u, b = a ^ 1, c = a ^ 2, e = a ^ 3, i = 0;
    for (; i + 4 <= n; i += 4) {
        a = (a ^ d[i]) * P;
        b = (b ^ d[i + 1]) * P;
        c = (c ^ d[i + 2]) * P;
        e = (e ^ d[i + 3]) * P;
    }
    for (; i < n; i++) a = (a ^ d[i]) * P;
    if (bytes & 3) {
        uint32_t tail = 0;
        memcpy(&tail, d + n, bytes & 3);
        b = (b ^ tail) * P;
    }
    return vc_mix(vc_mix(bytes, (uint64_t)a << 32 | b), (uint64_t)c << 32 | e);
}

void vc_clear()
{
    for (auto &kv : g_vc_verts)
        if (kv.second.vb) kv.second.vb->Release();
    for (auto &kv : g_vc_indices)
        if (kv.second.ib) kv.second.ib->Release();
    g_vc_verts.clear();
    g_vc_indices.clear();
    g_vc_bytes = 0;
}

// Draws from the cache. False: the caller draws the old way. cpu_out (LIGHTING MED and up): the entry keeps a CPU copy of
// its converted vertices (16 bytes an element, vertex mn first) and *cpu_out points at it after a cached draw.
bool vc_draw(const VertexShader *vs, uint32_t xprim, uint32_t nidx, const uint16_t *idx, uint32_t mn, uint32_t mx,
             const float **cpu_out = nullptr)
{
    static const bool off = [] {
        const char *e = getenv("BLACK_VCACHE");
        bool o = e && e[0] == '0';
        logf("[draw] geometry cache %s", o ? "off (BLACK_VCACHE=0)" : "on");
        return o;
    }();
    const uint32_t ne = vs->num_elements;
    static const bool ppl_off = [] {
        const char *e = getenv("BLACK_VCACHE_PPL");
        bool o = e && e[0] == '0';
        if (o) logf("[draw] geometry cache: not used with LIGHTING MED and up (BLACK_VCACHE_PPL=0)");
        return o;
    }();
    if (cpu_out) *cpu_out = nullptr;
    if (off || (cpu_out && ppl_off) || !ne || ne >= 16 || mx < mn) return false;
    const Prim p = conv_prim(xprim, nidx);
    if (!p.count) return true;
    const uint32_t count = mx - mn + 1, stride = 16 * ne, frame = g_frame_count.load(std::memory_order_relaxed);
    IDirect3DDevice9 *d = host3d::dev();

    if (g_vc_bytes > kVcMaxBytes || g_vc_verts.size() > kVcMaxEntries || g_vc_indices.size() > kVcMaxEntries) {
        logf("[draw] geometry cache full (%u MB, %zu + %zu entries): starting again", g_vc_bytes >> 20, g_vc_verts.size(), g_vc_indices.size());
        vc_clear();
    }
    static uint32_t last_frame;
    if (last_frame && frame - last_frame > kVcPauseFrames && !g_vc_verts.empty()) {
        logf("[draw] geometry cache: level drawing paused %u frames (a load): starting again", frame - last_frame);
        vc_clear();
    }
    last_frame = frame;
    const bool loading = frame - g_level_io_frame.load(std::memory_order_relaxed) < kVcLoadFrames;

    // what is drawn: the vertex layout, the streams and the range
    uint64_t key = vc_mix(vc_mix(0x5643, (uint64_t)mn << 32 | count), ne);
    const uint8_t *base[16] = {};
    uint32_t sstride[16] = {};
    for (uint32_t i = 0; i < ne; i++) {
        const VertexElement &el = vs->elements[i];
        if (el.stream >= 16) return false;
        if (!base[el.stream]) {
            base[el.stream] = stream_data(el.stream);
            sstride[el.stream] = g_st.streams[el.stream].stride ? g_st.streams[el.stream].stride : vs->stream_stride[el.stream];
            if (!base[el.stream] || !sstride[el.stream]) return false;
        }
        key = vc_mix(key, (uint64_t)(uintptr_t)base[el.stream] << 32 | sstride[el.stream]);
        key = vc_mix(key, (uint64_t)el.reg << 32 | (uint64_t)el.xtype << 16 | el.offset);
    }

    VcVerts &v = g_vc_verts[key];
    if (v.changes >= kVcMaxChanges) { // changes all the time
        if ((int32_t)(frame - v.retry) < 0) return false;
        v.changes = v.stable = 0;
    }
    if (v.checked != frame) {
        v.checked = frame;
        if (!v.vb || v.stable < kVcStable || loading || ((frame + (uint32_t)key) & 3) == 0) {
            perf::Scope perf_scope(perf::kConvert);
            uint64_t h = 1;
            for (uint32_t s = 0; s < 16; s++)
                if (base[s]) h = vc_mix(h, vc_hash(base[s] + (size_t)mn * sstride[s], count * sstride[s]));
            if (v.seen && h == v.hash) {
                if (v.stable < kVcStable) v.stable++;
            } else {
                if (v.seen && ++v.changes >= kVcMaxChanges) v.retry = frame + kVcRetryFrames;
                v.seen = true;
                v.hash = h;
                v.stable = 0;
                if (v.vb) {
                    v.vb->Release();
                    v.vb = nullptr;
                    g_vc_bytes -= v.bytes;
                    v.bytes = 0;
                    std::vector<float>().swap(v.cpu);
                }
            }
        }
    }
    if (v.stable < kVcReady) return false;
    if (cpu_out && v.vb && v.cpu.empty()) { // made before the lighting needed a copy (LIGHTING raised in the menus): again
        v.vb->Release();
        v.vb = nullptr;
        g_vc_bytes -= v.bytes;
        v.bytes = 0;
    }

    // the indices, rebased to the first vertex (exact: their hash is part of the key)
    const uint64_t ikey = vc_mix(vc_mix(vc_hash(idx, nidx * 2), (uint64_t)mn << 32 | nidx), xprim);
    VcIndices &x = g_vc_indices[ikey];
    if (!x.ib) {
        if (++x.uses < kVcReady) return false;
        const uint32_t n = p.quads ? nidx / 4 * 6 : nidx;
        IDirect3DIndexBuffer9 *ib = nullptr;
        uint16_t *o = nullptr;
        if (FAILED(d->CreateIndexBuffer(n * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr)) || !ib) return false;
        if (FAILED(ib->Lock(0, 0, (void **)&o, 0)) || !o) {
            ib->Release();
            return false;
        }
        if (p.quads) {
            for (uint32_t q = 0; q < nidx / 4; q++, o += 6) {
                const uint16_t *s = idx + q * 4;
                o[0] = (uint16_t)(s[0] - mn), o[1] = (uint16_t)(s[1] - mn), o[2] = (uint16_t)(s[2] - mn);
                o[3] = o[0], o[4] = o[2], o[5] = (uint16_t)(s[3] - mn);
            }
        } else {
            for (uint32_t i = 0; i < nidx; i++) o[i] = (uint16_t)(idx[i] - mn);
        }
        ib->Unlock();
        x.ib = ib;
        x.bytes = n * 2;
        g_vc_bytes += x.bytes;
    }
    if (!v.vb) {
        convert_vertices(vs, mn, count, nullptr, 0);
        IDirect3DVertexBuffer9 *vb = nullptr;
        void *o = nullptr;
        if (FAILED(d->CreateVertexBuffer(count * stride, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb, nullptr)) || !vb) return false;
        if (FAILED(vb->Lock(0, 0, &o, 0)) || !o) {
            vb->Release();
            return false;
        }
        memcpy(o, g_conv.data(), (size_t)count * stride);
        vb->Unlock();
        v.vb = vb;
        v.bytes = count * stride;
        if (cpu_out) {
            v.cpu.assign(g_conv.begin(), g_conv.begin() + (size_t)count * ne * 4);
            v.bytes += count * stride; // the copy counts against the cache's size too
        }
        g_vc_bytes += v.bytes;
    }
    if (cpu_out) *cpu_out = v.cpu.data();
    perf::add_draw(count, 0);
    set_decl(d, decl_for(vs));
    d->SetStreamSource(0, v.vb, 0, stride); // every time: the ...UP draws unbind both
    d->SetIndices(x.ib);
    d->DrawIndexedPrimitive(p.type, 0, 0, count, 0, p.count);
    return true;
}
