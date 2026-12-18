// WebGPU submission bridge for the shared Polymost frontend.
// SPDX-License-Identifier: GPL-2.0-only
#ifdef USE_WEBGL

#include "webgpu_renderer.h"
#include "video_present.h"

#include <SDL.h>
#include <emscripten/emscripten.h>

#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

// The JavaScript backend reads the frontend's packed state from Wasm memory.
static_assert(sizeof(NativeDrawState) == 860 && offsetof(NativeDrawState, uniforms) == 0 &&
              offsetof(NativeDrawState, samplers) == 576 && offsetof(NativeDrawState, viewport) == 736 &&
              offsetof(NativeDrawState, scissor) == 752, "WebGPU draw state layout");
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

extern "C" {
int nb_webgpu_create(const char *shader, int width, int height, char *error, int errorSize);
void nb_webgpu_destroy();
int nb_webgpu_resize(int width, int height);
void nb_webgpu_canvas_size(int *width, int *height);
int nb_webgpu_present(int x, int y, int width, int height);
void nb_webgpu_get_error(char *error, int errorSize);
void nb_webgpu_flush();
int nb_webgpu_finish();
void nb_webgpu_draw(const NativeVertex *vertices, unsigned count, const NativeDrawState *state);
void nb_webgpu_clear(uint32_t mask, const float *color, float depth, uint32_t stencil, const NativeDrawState *state);
void nb_webgpu_upload(uint32_t texture, int level, int width, int height, const uint8_t *rgba);
void nb_webgpu_upload_region(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba);
void nb_webgpu_delete_texture(uint32_t texture);
int nb_webgpu_read_pixels(int x, int y, int width, int height, uint8_t *rgba);
int nb_webgpu_max_texture_size();
}

namespace
{
bool requested;
bool active;
int renderWidth, renderHeight;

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
    std::ifstream file("/assets/webgpu_polymost.wgsl");
    std::string const shader(std::istreambuf_iterator<char>(file), {});
    if (shader.empty())
        std::snprintf(startupError, sizeof(startupError), "Unable to read the embedded WebGPU scene shader.");
    else if (nb_webgpu_create(shader.c_str(), width, height, startupError, sizeof(startupError)))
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

void webgpuDeleteTexture(uint32_t texture) { nb_webgpu_delete_texture(texture); }

bool webgpuReadPixels(int x, int y, int width, int height, uint8_t *rgba)
{
    return nb_webgpu_read_pixels(x, y, width, height, rgba) != 0;
}

int webgpuMaxTextureSize() { return nb_webgpu_max_texture_size(); }
#endif
