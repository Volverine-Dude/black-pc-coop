// Xbox vertex shaders: declaration parsing (stream/register layout) and the NV2A microcode program.
#pragma once

#include "d3d/state.h"

namespace xd3d {

VertexShader *vs_create(const uint32_t *declaration, const uint32_t *function, uint32_t usage);
void vs_delete(VertexShader *vs);
uint32_t vsdt_size(uint32_t xtype); // bytes of one Xbox D3DVSDT_* element

// Translate the NV2A program to a host vertex shader (vs_2_0). Returns null if not possible.
IDirect3DVertexShader9 *vs_host_shader(VertexShader *vs);
IDirect3DVertexShader9 *vs_host_shader_sm3(VertexShader *vs); // the lighting variant as vs_3_0 (d3d/ppl.h), or null
uint32_t vs_input_mask(const VertexShader *vs); // vertex registers the declaration provides
IDirect3DVertexShader9 *vs_host_shader_blood(VertexShader *vs); // the plain program + the view position (body blood, LIGHTING off), or null
IDirect3DVertexShader9 *vs_host_shader_low_blood(VertexShader *vs); // the lighting variant with body blood's values (LIGHTING LOW), or null
IDirect3DVertexShader9 *vs_host_shader_pick(VertexShader *vs);   // body blood's pick (draw.cpp)

} // namespace xd3d
