// WebGPU submission bridge for the shared Polymost frontend.
// SPDX-License-Identifier: GPL-2.0-only
#ifdef USE_WEBGL

#include "webgpu_renderer.h"
#include "video_present.h"

#include <SDL.h>
#include <emscripten/emscripten.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>

// The JavaScript backend reads the frontend's packed state from Wasm memory.
static_assert(sizeof(NativeDrawState) == 892 && offsetof(NativeDrawState, uniforms) == 0 &&
              offsetof(NativeDrawState, samplers) == 576 && offsetof(NativeDrawState, viewport) == 736 &&
              offsetof(NativeDrawState, scissor) == 752, "WebGPU draw state layout");
static_assert(offsetof(NativeUniforms, voxelId) == 560, "WebGPU voxel ID layout");
static_assert(offsetof(NativeDrawState, topology) == 768 && offsetof(NativeDrawState, depthFunc) == 772 &&
              offsetof(NativeDrawState, blendSrc) == 776 && offsetof(NativeDrawState, blendDst) == 780 &&
              offsetof(NativeDrawState, blendEquation) == 784 && offsetof(NativeDrawState, cullFace) == 788 &&
              offsetof(NativeDrawState, frontFace) == 792 && offsetof(NativeDrawState, polygonMode) == 796,
              "WebGPU raster state layout");
static_assert(offsetof(NativeDrawState, stencilFunc) == 800 && offsetof(NativeDrawState, stencilFail) == 804 &&
              offsetof(NativeDrawState, stencilDepthFail) == 808 && offsetof(NativeDrawState, stencilPass) == 812 &&
              offsetof(NativeDrawState, stencilReference) == 816 && offsetof(NativeDrawState, stencilCompareMask) == 820 &&
              offsetof(NativeDrawState, stencilWriteMask) == 824, "WebGPU stencil state layout");
static_assert(offsetof(NativeDrawState, depthRange) == 828 && offsetof(NativeDrawState, depthBiasFactor) == 836 &&
              offsetof(NativeDrawState, depthBiasUnits) == 840 && offsetof(NativeDrawState, lineWidth) == 844 &&
              offsetof(NativeDrawState, depthTest) == 848 && offsetof(NativeDrawState, depthWrite) == 849 &&
              offsetof(NativeDrawState, blend) == 850 && offsetof(NativeDrawState, cull) == 851 &&
              offsetof(NativeDrawState, scissorTest) == 852 && offsetof(NativeDrawState, stencilTest) == 853 &&
              offsetof(NativeDrawState, depthBias) == 854 && offsetof(NativeDrawState, depthClamp) == 855 &&
              offsetof(NativeDrawState, colorWrite) == 856, "WebGPU draw flags layout");
static_assert(sizeof(NativeSamplerState) == 32 && offsetof(NativeSamplerState, texture) == 0 &&
              offsetof(NativeSamplerState, minFilter) == 4 && offsetof(NativeSamplerState, magFilter) == 8 &&
              offsetof(NativeSamplerState, wrapS) == 12 && offsetof(NativeSamplerState, wrapT) == 16 &&
              offsetof(NativeSamplerState, anisotropy) == 20 && offsetof(NativeSamplerState, minLod) == 24 &&
              offsetof(NativeSamplerState, maxLod) == 28, "WebGPU sampler state layout");
static_assert(sizeof(RealtimeLight) == 32 && offsetof(RealtimeLight, color) == 16 && sizeof(RealtimeShadowVertex) == 12,
              "WebGPU lighting input layout");

struct WorldEffectsUniforms
{
    float projection[4], depth[4], viewport[4], targetInfo[4];
    float eyeToWorld[16], lightParams[4];
    RealtimeLight lights[kMaxRealtimeLights];
};
static_assert(sizeof(WorldEffectsUniforms) == 400 && offsetof(WorldEffectsUniforms, targetInfo) == 48 &&
              offsetof(WorldEffectsUniforms, lightParams) == 128 && offsetof(WorldEffectsUniforms, lights) == 144,
              "WebGPU world effects uniform layout");

extern "C" {
int nb_webgpu_create(const char *shader, const char *effectsShader, int width, int height, char *error, int errorSize);
void nb_webgpu_destroy();
int nb_webgpu_resize(int width, int height);
void nb_webgpu_canvas_size(int *width, int *height);
int nb_webgpu_present(int x, int y, int width, int height);
void nb_webgpu_get_error(char *error, int errorSize);
void nb_webgpu_flush();
int nb_webgpu_finish();
int nb_webgpu_world_effects(const WorldEffectsUniforms *uniforms, int x, int y, int width, int height,
                            const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount,
                            unsigned lightCount, int shadows);
void nb_webgpu_draw(const NativeVertex *vertices, unsigned count, const NativeDrawState *state);
void nb_webgpu_clear(uint32_t mask, const float *color, float depth, uint32_t stencil, const NativeDrawState *state);
void nb_webgpu_upload(uint32_t texture, int level, int width, int height, const uint8_t *rgba);
void nb_webgpu_upload_region(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba);
int nb_webgpu_copy_color_to_texture(uint32_t texture, int x, int y, int width, int height);
void nb_webgpu_delete_texture(uint32_t texture);
int nb_webgpu_read_pixels(int x, int y, int width, int height, uint8_t *rgba);
int nb_webgpu_max_texture_size();
}

namespace
{
bool requested;
bool active;
int renderWidth, renderHeight;

std::string readShader(const char *path)
{
    std::ifstream file(path);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

bool finiteMatrix(const float *matrix)
{
    return matrix && std::all_of(matrix, matrix + 16, [](float value) { return std::isfinite(value); });
}

bool validProjection(const float *projection)
{
    return finiteMatrix(projection) && projection[0] > 0.f && projection[5] > 0.f &&
           std::fabs(projection[11] - 1.f) <= 0.00001f && std::fabs(projection[15]) <= 0.00001f;
}

bool applyWorldEffects(WorldEffectsUniforms &uniforms, const float projection[16], const int viewport[4],
                       const RealtimeShadowVertex *shadowVertices = nullptr, unsigned shadowVertexCount = 0,
                       unsigned lightCount = 0, bool shadows = false)
{
    int64_t const left = std::max(0, viewport[0]), bottom = std::max(0, viewport[1]);
    int64_t const right = std::min<int64_t>(renderWidth, int64_t(viewport[0]) + viewport[2]);
    int64_t const top = std::min<int64_t>(renderHeight, int64_t(viewport[1]) + viewport[3]);
    if (right <= left || top <= bottom) return true;

    uniforms.projection[0] = projection[0]; uniforms.projection[1] = projection[5];
    uniforms.projection[2] = projection[8]; uniforms.projection[3] = projection[9];
    uniforms.depth[0] = projection[10]; uniforms.depth[1] = projection[14];
    for (unsigned i = 0; i < 4; ++i) uniforms.viewport[i] = float(viewport[i]);
    uniforms.targetInfo[0] = 1.f / renderWidth;
    uniforms.targetInfo[1] = 1.f / renderHeight;
    return nb_webgpu_world_effects(&uniforms, int(left), int(renderHeight - top), int(right - left), int(top - bottom),
                                   shadowVertices, shadowVertexCount, lightCount, shadows);
}

void reportError(const char *error)
{
    MAIN_THREAD_EM_ASM({ Module['onWebGPUError']?.(UTF8ToString($0)); }, error);
    SDL_SetError("%s", error);
}
}

void webgpuRequest() { requested = true; }
bool webgpuRequested() { return requested; }

bool webgpuCreate(int width, int height)
{
    char startupError[512] = {};
    std::string const shader = readShader("/assets/webgpu_polymost.wgsl");
    std::string const ambient = readShader("/assets/webgpu_ambient_occlusion.wgsl");
    std::string const lighting = readShader("/assets/webgpu_lighting.wgsl");
    if (shader.empty() || ambient.empty() || lighting.empty())
        std::snprintf(startupError, sizeof(startupError), "Unable to read the embedded WebGPU shaders.");
    else if (nb_webgpu_create(shader.c_str(), (ambient + '\n' + lighting).c_str(), width, height, startupError, sizeof(startupError)))
    {
        renderWidth = width;
        renderHeight = height;
        active = true;
        return true;
    }

    if (!startupError[0])
        std::snprintf(startupError, sizeof(startupError), "Unable to initialize the WebGPU renderer.");
    reportError(startupError);
    return false;
}

void webgpuDestroy()
{
    if (active)
        nb_webgpu_destroy();
    active = false;
}

bool webgpuActive() { return active; }

bool webgpuResize(int width, int height)
{
    if (width == renderWidth && height == renderHeight)
        return true;
    if (!nb_webgpu_resize(width, height))
    {
        SDL_SetError("Unable to resize the WebGPU render target to %dx%d.", width, height);
        return false;
    }
    renderWidth = width;
    renderHeight = height;
    return true;
}

bool webgpuPresent()
{
    int width = 0, height = 0;
    nb_webgpu_canvas_size(&width, &height);
    auto const rect = videoGetPresentationRect(width, height, renderWidth, renderHeight);
    if (nb_webgpu_present(rect.x, rect.y, rect.width, rect.height))
        return true;

    char error[512] = {};
    nb_webgpu_get_error(error, sizeof(error));
    reportError(error);
    return false;
}

void webgpuFinish() { nb_webgpu_finish(); }
void webgpuFlush() { nb_webgpu_flush(); }

bool webgpuAmbientOcclusion(const float projection[16], const int viewport[4], float radius, float strength, float bias)
{
    if (!active || !viewport || !std::isfinite(radius) || !std::isfinite(strength) || !std::isfinite(bias))
        return false;
    if (radius <= 0.f || strength <= 0.f || viewport[2] <= 0 || viewport[3] <= 0)
        return true;
    if (!validProjection(projection)) return false;

    WorldEffectsUniforms uniforms = {};
    uniforms.depth[2] = radius;
    uniforms.depth[3] = std::max(0.f, std::min(bias, 1.f));
    uniforms.targetInfo[2] = strength;
    return applyWorldEffects(uniforms, projection, viewport);
}

bool webgpuRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                            const RealtimeLight *lights, unsigned lightCount,
                            const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows)
{
    if (!active) return false;
    if (!lightCount) return true;
    if (!viewport || !lights || lightCount > kMaxRealtimeLights || !validProjection(projection) || !finiteMatrix(eyeToWorld))
        return false;
    if (shadows && (shadowVertexCount % 3 || (shadowVertexCount && !shadowVertices) ||
                    shadowVertexCount > std::numeric_limits<size_t>::max() / sizeof(*shadowVertices)))
        return false;

    for (unsigned i = 0; i < lightCount; ++i)
    {
        if (lights[i].positionRadius[3] <= 0.001f) return false;
        for (unsigned j = 0; j < 4; ++j)
            if (!std::isfinite(lights[i].positionRadius[j]) || !std::isfinite(lights[i].color[j]) || lights[i].color[j] < 0.f)
                return false;
    }
    if (viewport[2] <= 0 || viewport[3] <= 0) return true;

    WorldEffectsUniforms uniforms = {};
    std::memcpy(uniforms.eyeToWorld, eyeToWorld, sizeof(uniforms.eyeToWorld));
    std::copy_n(lights, lightCount, uniforms.lights);
    uniforms.lightParams[0] = float(lightCount);
    uniforms.lightParams[1] = shadows ? 1.f : 0.f;
    return applyWorldEffects(uniforms, projection, viewport, shadowVertices, shadowVertexCount, lightCount, shadows);
}

void webgpuDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state)
{
    nb_webgpu_draw(vertices, count, &state);
}

void webgpuClear(uint32_t mask, const float color[4], float depth, uint32_t stencil, const NativeDrawState &state)
{
    nb_webgpu_clear(mask, color, depth, stencil, &state);
}

void webgpuUploadTexture(uint32_t texture, int level, int width, int height, const uint8_t *rgba)
{
    nb_webgpu_upload(texture, level, width, height, rgba);
}

void webgpuUploadTextureRegion(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba)
{
    nb_webgpu_upload_region(texture, level, x, y, width, height, rgba);
}

bool webgpuCopyColorToTexture(uint32_t texture, int x, int y, int width, int height)
{
    return active && nb_webgpu_copy_color_to_texture(texture, x, y, width, height) != 0;
}

void webgpuDeleteTexture(uint32_t texture) { nb_webgpu_delete_texture(texture); }

bool webgpuReadPixels(int x, int y, int width, int height, uint8_t *rgba)
{
    return nb_webgpu_read_pixels(x, y, width, height, rgba) != 0;
}

int webgpuMaxTextureSize() { return nb_webgpu_max_texture_size(); }
#endif
