// Runtime routing for the shared Polymost native frontend.
// Copyright (C) 2026 NBlood contributors. GPL-2.0-only.
#include "native_renderer.h"
#if defined(USE_VULKAN) || defined(USE_METAL) || defined(USE_WEBGL)
#include <SDL.h>
#include "video_gpu.h"
#ifdef USE_VULKAN
#include "vulkan_renderer.h"
#endif
#ifdef USE_METAL
#include "metal_renderer.h"
#endif
#ifdef USE_WEBGL
#include "webgl_renderer.h"
#include "webgpu_renderer.h"
#endif

int nativeRendererMode()
{
#ifdef USE_METAL
    if (metalActive()) return REND_METAL;
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return REND_VULKAN;
#endif
#ifdef USE_WEBGL
    if (webgpuActive() || webglActive()) return REND_POLYMOST;
#endif
    return REND_CLASSIC;
}

bool nativeActive() { return nativeRendererMode() != REND_CLASSIC; }

bool nativeSupported(int renderer)
{
    switch (renderer)
    {
#ifdef USE_METAL
        case REND_METAL: return metalSupported();
#endif
#ifdef USE_VULKAN
        case REND_VULKAN: return vulkanSupported();
#endif
#ifdef USE_WEBGL
        case REND_POLYMOST: return true;
#endif
        default: return false;
    }
}

void nativeDestroy()
{
#ifdef USE_METAL
    metalDestroy();
#endif
#ifdef USE_VULKAN
    vulkanDestroy();
#endif
#ifdef USE_WEBGL
    webgpuDestroy();
    webglDestroy();
#endif
}

bool nativeCreate(int renderer, SDL_Window *window, int width, int height, int vsync, int renderWidth, int renderHeight,
                  int presentationWidth, int presentationHeight)
{
    nativeDestroy();
    switch (renderer)
    {
#ifdef USE_METAL
        case REND_METAL: return metalCreate(window, renderWidth ? renderWidth : width,
                                           renderHeight ? renderHeight : height, vsync,
                                           renderWidth != 0 && renderWidth != presentationWidth,
                                           presentationWidth, presentationHeight, videoGetGpuPreference(renderer));
#endif
#ifdef USE_VULKAN
        case REND_VULKAN: return vulkanCreate(window, width, height, vsync, renderWidth, renderHeight,
                                             presentationWidth, presentationHeight, videoGetGpuPreference(renderer));
#endif
#ifdef USE_WEBGL
        case REND_POLYMOST:
        {
            int const targetWidth = renderWidth ? renderWidth : width;
            int const targetHeight = renderHeight ? renderHeight : height;
            if (webgpuRequested()) return webgpuCreate(targetWidth, targetHeight);
            return webglCreate(window, targetWidth, targetHeight);
        }
#endif
        default: SDL_SetError("The requested native renderer is unavailable in this build."); return false;
    }
}

bool nativeResize(int width, int height, int renderWidth, int renderHeight, int presentationWidth, int presentationHeight)
{
#ifdef USE_METAL
    if (metalActive()) return metalResize(renderWidth ? renderWidth : width,
                                          renderHeight ? renderHeight : height,
                                          renderWidth != 0 && renderWidth != presentationWidth,
                                          presentationWidth, presentationHeight);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanResize(width, height, renderWidth, renderHeight, presentationWidth, presentationHeight);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuResize(renderWidth ? renderWidth : width, renderHeight ? renderHeight : height);
    if (webglActive()) return webglResize(renderWidth ? renderWidth : width, renderHeight ? renderHeight : height);
#endif
    return false;
}

void nativeSetVsync(int vsync)
{
#ifdef USE_METAL
    if (metalActive()) return metalSetVsync(vsync);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanSetVsync(vsync);
#endif
}

bool nativePresent()
{
#ifdef USE_METAL
    if (metalActive()) return metalPresent();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanPresent();
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuPresent();
    if (webglActive()) return webglPresent();
#endif
    return false;
}

void nativeFinish()
{
#ifdef USE_METAL
    if (metalActive()) return metalFinish();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanFinish();
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuFinish();
    if (webglActive()) return webglFinish();
#endif
}

void nativeFlush()
{
#ifdef USE_METAL
    if (metalActive()) return metalFlush();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanFlush();
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuFlush();
    if (webglActive()) return webglFlush();
#endif
}

bool nativeAmbientOcclusion(const float projection[16], const int viewport[4], float radius, float strength, float bias)
{
#ifdef USE_METAL
    if (metalActive()) return metalAmbientOcclusion(projection, viewport, radius, strength, bias);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanAmbientOcclusion(projection, viewport, radius, strength, bias);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuAmbientOcclusion(projection, viewport, radius, strength, bias);
    if (webglActive()) return webglAmbientOcclusion(projection, viewport, radius, strength, bias);
#endif
    return false;
}

bool nativeRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                            const RealtimeLight *lights, unsigned lightCount,
                            const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows,
                            bool materialColors)
{
#ifdef USE_METAL
    if (metalActive()) return metalRealtimeLighting(projection, eyeToWorld, viewport, lights, lightCount,
                                                    shadowVertices, shadowVertexCount, shadows, materialColors);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanRealtimeLighting(projection, eyeToWorld, viewport, lights, lightCount,
                                                     shadowVertices, shadowVertexCount, shadows, materialColors);
#endif
#ifdef USE_WEBGL
    (void)materialColors;
    if (webgpuActive()) return webgpuRealtimeLighting(projection, eyeToWorld, viewport, lights, lightCount,
                                                     shadowVertices, shadowVertexCount, shadows);
    if (webglActive()) return webglRealtimeLighting(projection, eyeToWorld, viewport, lights, lightCount,
                                                    shadowVertices, shadowVertexCount, shadows);
#endif
    return false;
}

void nativeDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state)
{
#ifdef USE_METAL
    if (metalActive()) return metalDraw(vertices, count, state);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanDraw(vertices, count, state);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuDraw(vertices, count, state);
    if (webglActive()) return webglDraw(vertices, count, state);
#endif
}

void nativeClear(uint32_t mask, const float color[4], float depth, uint32_t stencil, const NativeDrawState &state)
{
#ifdef USE_METAL
    if (metalActive()) return metalClear(mask, color, depth, stencil, state);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanClear(mask, color, depth, stencil, state);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuClear(mask, color, depth, stencil, state);
    if (webglActive()) return webglClear(mask, color, depth, stencil, state);
#endif
}

void nativeUploadTexture(uint32_t texture, int level, int width, int height, const uint8_t *rgba)
{
#ifdef USE_METAL
    if (metalActive()) return metalUploadTexture(texture, level, width, height, rgba);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanUploadTexture(texture, level, width, height, rgba);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuUploadTexture(texture, level, width, height, rgba);
    if (webglActive()) return webglUploadTexture(texture, level, width, height, rgba);
#endif
}

void nativeUploadTextureRegion(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba)
{
#ifdef USE_METAL
    if (metalActive()) return metalUploadTextureRegion(texture, level, x, y, width, height, rgba);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanUploadTextureRegion(texture, level, x, y, width, height, rgba);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuUploadTextureRegion(texture, level, x, y, width, height, rgba);
    if (webglActive()) return webglUploadTextureRegion(texture, level, x, y, width, height, rgba);
#endif
}

void nativeDeleteTexture(uint32_t texture)
{
#ifdef USE_METAL
    if (metalActive()) return metalDeleteTexture(texture);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanDeleteTexture(texture);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuDeleteTexture(texture);
    if (webglActive()) return webglDeleteTexture(texture);
#endif
}

bool nativeCopyColorToTexture(uint32_t texture, int x, int y, int width, int height, bool &topLeft)
{
    topLeft = true;
#ifdef USE_METAL
    if (metalActive()) return metalCopyColorToTexture(texture, x, y, width, height);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanCopyColorToTexture(texture, x, y, width, height);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuCopyColorToTexture(texture, x, y, width, height);
    topLeft = false;
    if (webglActive()) return webglCopyColorToTexture(texture, x, y, width, height);
#endif
    return false;
}

bool nativeReadPixels(int x, int y, int width, int height, uint8_t *rgba)
{
#ifdef USE_METAL
    if (metalActive()) return metalReadPixels(x, y, width, height, rgba);
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanReadPixels(x, y, width, height, rgba);
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuReadPixels(x, y, width, height, rgba);
    if (webglActive()) return webglReadPixels(x, y, width, height, rgba);
#endif
    return false;
}

const char * nativeDeviceName()
{
#ifdef USE_METAL
    if (metalActive()) return metalDeviceName();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanDeviceName();
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return "WebGPU";
    if (webglActive()) return webglDeviceName();
#endif
    return "No native renderer";
}

int nativeMaxTextureSize()
{
#ifdef USE_METAL
    if (metalActive()) return metalMaxTextureSize();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanMaxTextureSize();
#endif
#ifdef USE_WEBGL
    if (webgpuActive()) return webgpuMaxTextureSize();
    if (webglActive()) return webglMaxTextureSize();
#endif
    return 0;
}

float nativeMaxAnisotropy()
{
#ifdef USE_METAL
    if (metalActive()) return metalMaxAnisotropy();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanMaxAnisotropy();
#endif
    return 1.f;
}

bool nativeDepthClampSupported()
{
#ifdef USE_METAL
    if (metalActive()) return metalDepthClampSupported();
#endif
#ifdef USE_VULKAN
    if (vulkanActive()) return vulkanDepthClampSupported();
#endif
    return false;
}

#endif // USE_VULKAN || USE_METAL || USE_WEBGL
