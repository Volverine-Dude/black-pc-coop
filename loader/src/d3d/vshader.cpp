#include "d3d/vshader.h"

#include "d3d/host.h"
#include "perf.h"
#include "d3d/nv2a_vsh.h"
#include "kernel/kexports.h"

#include "d3d/compiler.h"
#include "d3d/ppl.h"
#include "d3d/shader_cache.h"

#include <cstring>
#include <string>

namespace xd3d {

uint32_t vsdt_size(uint32_t t)
{
    switch (t) {
    case 0x12: return 4;  // FLOAT1
    case 0x22: return 8;  // FLOAT2
    case 0x32: return 12; // FLOAT3
    case 0x42: return 16; // FLOAT4
    case 0x40: return 4;  // D3DCOLOR
    case 0x25: return 4;  // SHORT2
    case 0x45: return 8;  // SHORT4
    case 0x11: return 2;  // NORMSHORT1
    case 0x21: return 4;  // NORMSHORT2
    case 0x31: return 6;  // NORMSHORT3
    case 0x41: return 8;  // NORMSHORT4
    case 0x16: return 4;  // NORMPACKED3
    case 0x15: return 2;  // SHORT1
    case 0x35: return 6;  // SHORT3
    case 0x14: return 1;  // PBYTE1
    case 0x24: return 2;  // PBYTE2
    case 0x34: return 3;  // PBYTE3
    case 0x44: return 4;  // PBYTE4
    case 0x72: return 12; // FLOAT2H
    case 0x02: return 0;  // NONE
    default: return 0;
    }
}

VertexShader *vs_create(const uint32_t *decl, const uint32_t *function, uint32_t usage)
{
    auto *vs = (VertexShader *)xk::ExAllocatePoolWithTag(sizeof(VertexShader), 'hsVX');
    memset(vs, 0, sizeof *vs);
    vs->magic = VSH_MAGIC;
    vs->usage = usage;
    uint32_t stream = 0, offset[16] = {};
    for (int guard = 0; decl && guard < 512; guard++) {
        uint32_t tok = *decl++;
        uint32_t type = tok >> 29;
        if (tok == 0xFFFFFFFF || type == 7) break;
        switch (type) {
        case 0: // NOP
            break;
        case 1: // STREAM
            stream = tok & 0xF;
            break;
        case 2: // STREAMDATA
            if (tok & 0x10000000) { // skip
                uint32_t n = (tok >> 16) & 0xF;
                offset[stream] += (tok & 0x08000000) ? n : n * 4;
            } else if (vs->num_elements < 32) {
                VertexElement &e = vs->elements[vs->num_elements++];
                e.stream = (uint8_t)stream;
                e.reg = (uint8_t)(tok & 0x1F);
                e.xtype = (uint8_t)((tok >> 16) & 0xFF);
                e.offset = (uint16_t)offset[stream];
                offset[stream] += vsdt_size(e.xtype);
            }
            break;
        case 3: // TESSELLATOR
            break;
        case 4: { // CONSTMEM: count in bits 25-28, address in bits 0-7, then 4 dwords per constant
            uint32_t count = (tok >> 25) & 0xF, reg = tok & 0xFF;
            KNOTE_ONCE("vertex shader declaration loads %u constants at %u (applied at creation)", count, reg);
            decl += count * 4;
            break;
        }
        case 5: // EXT
            decl += (tok >> 24) & 0x1F;
            break;
        }
    }
    for (int s = 0; s < 16; s++) vs->stream_stride[s] = offset[s];
    if (function) {
        uint32_t header = function[0];
        vs->program_type = header & 0xFFFF;
        vs->program_insts = header >> 16;
        vs->program = (uint32_t *)xk::ExAllocatePoolWithTag(vs->program_insts * 16 + 16, 'grPV');
        memcpy(vs->program, function + 1, vs->program_insts * 16);
    }
    static std::atomic<int> logged{0};
    if (logged++ < 1000) {
        std::string decl;
        for (uint32_t i = 0; i < vs->num_elements; i++) {
            char b[48];
            snprintf(b, sizeof b, "%sv%u=s%u+%u:%02x", i ? " " : "", vs->elements[i].reg, vs->elements[i].stream, vs->elements[i].offset,
                     vs->elements[i].xtype);
            decl += b;
        }
        logf("[vsh] shader %p: type 0x%x, %u instructions, decl [%s]", vs, vs->program_type, vs->program_insts, decl.c_str());
        if (vs->program) {
            std::string dis = vsh_disasm(vs->program, vs->program_insts);
            size_t pos = 0;
            while (pos < dis.size()) {
                size_t nl = dis.find('\n', pos);
                logf("[vsh] %s", dis.substr(pos, nl - pos).c_str());
                pos = nl + 1;
            }
        }
    }
    return vs;
}

void vs_delete(VertexShader *vs)
{
    if (!vs) return;
    if (vs->host_vs) vs->host_vs->Release();
    if (vs->host_vs_ppl) vs->host_vs_ppl->Release();
    if (vs->host_vs_sm3) vs->host_vs_sm3->Release();
    if (vs->host_vs_blood) vs->host_vs_blood->Release();
    if (vs->host_vs_lowb) vs->host_vs_lowb->Release();
    if (vs->host_vs_pick) vs->host_vs_pick->Release();
    if (vs->program) xk::ExFreePool(vs->program);
    vs->magic = 0;
    xk::ExFreePool(vs);
}

uint32_t vs_input_mask(const VertexShader *vs)
{
    uint32_t m = 0;
    for (uint32_t i = 0; i < vs->num_elements; i++) m |= 1u << vs->elements[i].reg;
    return m;
}

IDirect3DVertexShader9 *vs_host_shader(VertexShader *vs)
{
    if (!vs || !vs->program) return nullptr;
    // LIGHTING (d3d/ppl.h) on: the variant that also passes the view-space position; it can be switched in play,
    // so both translations are kept (off: the plain one, exactly as before)
    bool ppl = ppl_level() != 0;
    IDirect3DVertexShader9 *&host = ppl ? vs->host_vs_ppl : vs->host_vs;
    bool &failed = ppl ? vs->ppl_failed : vs->translate_failed;
    if (host || failed) return host;
    std::string hlsl = vsh_to_hlsl(vs->program, vs->program_insts, vs_input_mask(vs), ppl);
    std::vector<uint8_t> code;
    std::string errors;
    bool ok = compile_cached(hlsl, "nv2a_vsh", {"vs_2_0", "vs_2_a"}, code, errors);   // disk cache, see shader_cache.h
    if (!ok) {
        failed = true;
        logf("[vsh] compile failed for shader %p: %s", vs, errors.c_str());
        static std::atomic<int> dumped{0};
        if (dumped++ < 3) logf("[vsh] HLSL:\n%s", hlsl.c_str());
    } else if (FAILED(host3d::dev()->CreateVertexShader((const DWORD *)code.data(), &host))) {
        failed = true;
        logf("[vsh] CreateVertexShader failed for shader %p", vs);
    } else {
        static std::atomic<int> n{0};
        if (++n <= 30) logf("[vsh] shader %p translated (%u instructions)", vs, vs->program_insts);
    }
    return host;
}

// BODY BLOOD (blood.cpp) with LIGHTING off: the plain translation plus the view-space position in TEXCOORD4 (as the lighting
// variant makes it: clip x / P00, clip y / P11, w), read by the blood pixel shader. Null when it does not compile.
IDirect3DVertexShader9 *vs_host_shader_blood(VertexShader *vs)
{
    if (!vs || !vs->program) return nullptr;
    if (vs->host_vs_blood || vs->blood_failed) return vs->host_vs_blood;
    std::string hlsl = vsh_to_hlsl(vs->program, vs->program_insts, vs_input_mask(vs), false, false, true);
    if (getenv("BLACK_BLOOD_VSDUMP")) {   // tests: the skinned programs' HLSL (body blood: where the bones come from)
        static int nd;
        char fn[64];
        snprintf(fn, sizeof fn, "blood_vs_%02d.hlsl", nd++);
        if (nd <= 6) if (FILE *f = fopen(fn, "w")) fputs(hlsl.c_str(), f), fclose(f);
    }
    std::vector<uint8_t> code;
    std::string errors;
    if (!compile_cached(hlsl, "nv2a_vsh", {"vs_2_0", "vs_2_a"}, code, errors) ||
        FAILED(host3d::dev()->CreateVertexShader((const DWORD *)code.data(), &vs->host_vs_blood))) {
        vs->blood_failed = true;
        vs->host_vs_blood = nullptr;
        static std::atomic<int> nf{0};
        if (nf++ < 5) logf("[blood] vertex shader with the view position failed for %p: %s", vs, errors.c_str());
    }
    return vs->host_vs_blood;
}

// ... and with LIGHTING LOW, for the draws its light pass lights: the lighting variant with the blood's values (nv2a_vsh.cpp low_blood)
IDirect3DVertexShader9 *vs_host_shader_low_blood(VertexShader *vs)
{
    if (!vs || !vs->program) return nullptr;
    if (vs->host_vs_lowb || vs->lowb_failed) return vs->host_vs_lowb;
    std::string hlsl = vsh_to_hlsl(vs->program, vs->program_insts, vs_input_mask(vs), true, false, true);
    std::vector<uint8_t> code;
    std::string errors;
    if (!compile_cached(hlsl, "nv2a_vsh", {"vs_2_0", "vs_2_a"}, code, errors) ||
        FAILED(host3d::dev()->CreateVertexShader((const DWORD *)code.data(), &vs->host_vs_lowb))) {
        vs->lowb_failed = true;
        vs->host_vs_lowb = nullptr;
        static std::atomic<int> nf{0};
        if (nf++ < 5) logf("[blood] LIGHTING LOW vertex shader with body blood failed for %p: %s", vs, errors.c_str());
    }
    return vs->host_vs_lowb;
}

// Body blood's pick (draw.cpp blood_pick_draw): the program with its position put into the pick's view and the rest pose
// point (v0) out in TEXCOORD0
IDirect3DVertexShader9 *vs_host_shader_pick(VertexShader *vs)
{
    if (!vs || !vs->program) return nullptr;
    if (vs->host_vs_pick || vs->pick_failed) return vs->host_vs_pick;
    std::string hlsl = vsh_to_hlsl(vs->program, vs->program_insts, vs_input_mask(vs), false, false, false, true);
    std::vector<uint8_t> code;
    std::string errors;
    if (!compile_cached(hlsl, "nv2a_vsh", {"vs_2_0", "vs_2_a"}, code, errors) ||
        FAILED(host3d::dev()->CreateVertexShader((const DWORD *)code.data(), &vs->host_vs_pick))) {
        vs->pick_failed = true;
        vs->host_vs_pick = nullptr;
        static std::atomic<int> nf{0};
        if (nf++ < 5) logf("[blood] pick vertex shader failed for %p: %s", vs, errors.c_str());
    }
    return vs->host_vs_pick;
}

// The lighting variant compiled as vs_3_0: a ps_3_0 light pass (12 world lights) needs a vs_3_0 partner (D3D9 does not
// mix shader model 3 with 2). Null when it does not compile: the draw keeps the shader model 2 pair.
IDirect3DVertexShader9 *vs_host_shader_sm3(VertexShader *vs)
{
    if (!vs || !vs->program) return nullptr;
    if (vs->host_vs_sm3 || vs->sm3_failed) return vs->host_vs_sm3;
    std::string hlsl = vsh_to_hlsl(vs->program, vs->program_insts, vs_input_mask(vs), true, true);
    std::vector<uint8_t> code;
    std::string errors;
    if (!compile_cached(hlsl, "nv2a_vsh", {"vs_3_0"}, code, errors) ||
        FAILED(host3d::dev()->CreateVertexShader((const DWORD *)code.data(), &vs->host_vs_sm3))) {
        vs->sm3_failed = true;
        vs->host_vs_sm3 = nullptr;
        static std::atomic<int> nf{0};
        if (nf++ < 5) logf("[ppl] vs_3_0 build failed for shader %p (the draw keeps shader model 2): %s", vs, errors.c_str());
    }
    return vs->host_vs_sm3;
}

} // namespace xd3d
