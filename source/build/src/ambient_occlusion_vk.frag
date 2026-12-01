#version 450
#extension GL_GOOGLE_include_directive : require
// SPDX-License-Identifier: GPL-2.0-only

layout(set = 0, binding = 0, std140) uniform AmbientOcclusionUniforms
{
    vec4 u_aoProjection;
    vec4 u_aoDepth;
    vec4 u_aoViewport;
    vec4 u_aoTarget;
};
layout(set = 0, binding = 1) uniform sampler2D s_depth;
layout(set = 0, binding = 2) uniform usampler2D s_stencil;
layout(set = 0, binding = 3) uniform usampler2D s_voxelId;
layout(location = 0) out vec4 fragColor;

const uint kWorldStencilBit = 0x80u;
const uint kVoxelStencilBit = 0x40u;
const uint kEmitterStencilBit = 0x20u;

vec2 aoTextureCoordinate(vec2 uv)
{
    // The shared algorithm uses OpenGL's bottom-left coordinates; native
    // Vulkan image rows, and gl_FragCoord, have their origin at the top left.
    return vec2(uv.x, 1.0 - uv.y);
}

float aoSampleDepth(vec2 uv)
{
    vec2 coordinate = aoTextureCoordinate(uv);
    return (texture(s_stencil, coordinate).r & (kWorldStencilBit | kEmitterStencilBit)) == kWorldStencilBit
        ? texture(s_depth, coordinate).r : 1.0;
}

uint aoSampleVoxelId(vec2 uv)
{
    if (u_aoTarget.w == 0.0) return 0u;
    vec2 coordinate = aoTextureCoordinate(uv);
    if ((texture(s_stencil, coordinate).r & kVoxelStencilBit) == 0u) return 0u;
    return texture(s_voxelId, coordinate).r;
}

#define AO_DEPTH(uv) aoSampleDepth(uv)
#define AO_VOXEL_ID_TYPE uint
#define AO_VOXEL_ID(uv) aoSampleVoxelId(uv)
#include "ambient_occlusion.glsl"

void main()
{
    float factor = ambientOcclusion(vec2(gl_FragCoord.x, 1.0 / u_aoTarget.y - gl_FragCoord.y));
    fragColor = vec4(vec3(factor), 1.0);
}
