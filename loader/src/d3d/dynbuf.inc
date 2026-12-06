// Included by draw.cpp (inside its unnamed namespace). Geometry that changes (particles, effects, the HUD) goes through
// two ring buffers of the port's own instead of Draw...PrimitiveUP, which made the render thread wait inside an old AMD
// driver (2026-12-06). BLACK_DYNVB=0: the ...UP calls, as before. D3DPOOL_DEFAULT: released before a Reset
// (release_dynamic_buffers) and made again by the next draw.

constexpr uint32_t kDynVerts = 4u << 20, kDynIndices = 1u << 20; // bytes
IDirect3DVertexBuffer9 *g_dyn_vb;
IDirect3DIndexBuffer9 *g_dyn_ib;
uint32_t g_dyn_vpos, g_dyn_ipos;
bool g_dyn_failed; // could not be made: not tried again until the next Reset

bool dyn_ready(IDirect3DDevice9 *d)
{
    static const bool off = [] {
        const char *e = getenv("BLACK_DYNVB");
        bool o = e && e[0] == '0';
        logf("[draw] dynamic vertex buffers %s", o ? "off (BLACK_DYNVB=0)" : "on");
        return o;
    }();
    if (off || g_dyn_failed) return false;
    if (g_dyn_vb && g_dyn_ib) return true;
    g_dyn_vpos = kDynVerts; // the first lock of each discards
    g_dyn_ipos = kDynIndices;
    if (!g_dyn_vb && FAILED(d->CreateVertexBuffer(kDynVerts, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &g_dyn_vb, nullptr)))
        g_dyn_vb = nullptr;
    if (!g_dyn_ib && FAILED(d->CreateIndexBuffer(kDynIndices, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &g_dyn_ib, nullptr)))
        g_dyn_ib = nullptr;
    if (g_dyn_vb && g_dyn_ib) return true;
    g_dyn_failed = true;
    logf("[draw] dynamic vertex buffers could not be made");
    return false;
}

// Copies vertices into the ring and binds it; *first: the index of the first one.
bool dyn_vertices(IDirect3DDevice9 *d, const void *data, uint32_t count, uint32_t stride, UINT *first)
{
    if (!data || !count || !stride || stride > 255 || count > kDynVerts / 2 / stride || !dyn_ready(d)) return false;
    const uint32_t bytes = count * stride;
    uint32_t at = (g_dyn_vpos + stride - 1) / stride * stride; // a whole number of vertices from the start
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (at + bytes > kDynVerts) at = 0, flags = D3DLOCK_DISCARD;
    void *p = nullptr;
    if (FAILED(g_dyn_vb->Lock(at, bytes, &p, flags)) || !p) return false;
    memcpy(p, data, bytes);
    g_dyn_vb->Unlock();
    g_dyn_vpos = at + bytes;
    *first = at / stride;
    d->SetStreamSource(0, g_dyn_vb, 0, stride);
    return true;
}

bool dyn_indices(IDirect3DDevice9 *d, const uint16_t *idx, uint32_t count, UINT *first)
{
    if (!count || count > kDynIndices / 4 || !dyn_ready(d)) return false;
    const uint32_t bytes = count * 2;
    uint32_t at = g_dyn_ipos;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (at + bytes > kDynIndices) at = 0, flags = D3DLOCK_DISCARD;
    void *p = nullptr;
    if (FAILED(g_dyn_ib->Lock(at, bytes, &p, flags)) || !p) return false;
    memcpy(p, idx, bytes);
    g_dyn_ib->Unlock();
    g_dyn_ipos = at + bytes;
    *first = at / 2;
    d->SetIndices(g_dyn_ib);
    return true;
}

// prims primitives from nverts vertices, with nidx indices (from vertex 0) or none. False: not drawn.
bool dyn_draw(IDirect3DDevice9 *d, D3DPRIMITIVETYPE type, uint32_t prims, const void *data, uint32_t nverts, uint32_t stride,
              const uint16_t *idx, uint32_t nidx)
{
    UINT v = 0, i = 0;
    if (!dyn_vertices(d, data, nverts, stride, &v)) return false;
    if (!idx) {
        d->DrawPrimitive(type, v, prims);
        return true;
    }
    if (!dyn_indices(d, idx, nidx, &i)) return false;
    d->DrawIndexedPrimitive(type, (INT)v, 0, nverts, i, prims);
    return true;
}
