// Shared native submission interface for Polymost scene preparation.
// Copyright (C) 2026 NBlood contributors. GPL-2.0-only.
#pragma once
#include <stdint.h>
#include "renderer_types.h"
#include "realtime_lighting.h"

struct SDL_Window;

constexpr uint32_t kAmbientOcclusionWorldStencil = 0x80;
constexpr uint32_t kAmbientOcclusionVoxelStencil = 0x40;
constexpr uint32_t kAmbientOcclusionEmitterStencil = 0x20;

struct NativeVertex
{
    float position[4];
    float color[4];
    float texcoord[3][4]; // Polymost texture units 0, 3 and 4.
};

// Float4-aligned layout shared by the Vulkan and Metal scene shaders.
struct NativeUniforms
{
    float modelView[16];
    float projection[16]; // Polymost/Duke64 modes 1/4: projection * modelView; otherwise projection.
    float textureMatrix[3][16];
    float rotation[16];
    float texturePosSize[4];
    float halfTexelPalswapPos[4];
    float palswapSizeClamp[4];
    float shadeNumVis[4];
    float fog[4]; // enabled, end, scale, alpha cutoff
    float fogColor[4];
    float effects[4]; // color only, palette, detail, glow; Duke64: combiner color 1
    float npot[4]; // Duke64: combiner color 2
    float correction[4];
    float misc[4]; // brightness (Duke64: combiner), shade interpolation, alpha test, program mode
    float fixed[4]; // texture enabled, fog enabled, alpha comparison, fog mode
    // AO voxel ID, lighting material capture flag, and shade-zero ART flag.
    uint32_t voxelId[4];
};

struct NativeSamplerState
{
    uint32_t texture;
    uint32_t minFilter, magFilter, wrapS, wrapT;
    float anisotropy;
    float minLod, maxLod;
};

// State enumerants use the shared frontend's GL numeric constants, but are
// translated into native Vulkan/Metal state without calling an OpenGL driver.
struct NativeDrawState
{
    NativeUniforms uniforms;
    NativeSamplerState samplers[5];
    int viewport[4], scissor[4];
    uint32_t topology, depthFunc, blendSrc, blendDst, blendEquation;
    uint32_t cullFace, frontFace, polygonMode;
    uint32_t stencilFunc, stencilFail, stencilDepthFail, stencilPass;
    uint32_t stencilReference, stencilCompareMask, stencilWriteMask;
    float depthRange[2], depthBiasFactor, depthBiasUnits, lineWidth;
    bool depthTest, depthWrite, blend, cull, scissorTest, stencilTest, depthBias, depthClamp;
    bool colorWrite[4];
    NativeSamplerState lightingMaterialSampler; // Shade-zero ART on frontend texture unit 5.
};

static_assert(sizeof(NativeVertex) == 80, "Native vertex shader ABI");
static_assert(sizeof(NativeUniforms) == 576, "Native uniform shader ABI");

#if defined(USE_VULKAN) || defined(USE_METAL) || defined(USE_WEBGL)
// A zero render size uses the backend's default target size for the video mode.
// A nonzero presentation size gives the aspect ratio to fit into the output.
bool nativeCreate(int renderer, SDL_Window *window, int width, int height, int vsync, int renderWidth, int renderHeight,
                  int presentationWidth = 0, int presentationHeight = 0);
void nativeDestroy();
bool nativeActive();
int nativeRendererMode();
bool nativeSupported(int renderer);
bool nativeResize(int width, int height, int renderWidth, int renderHeight,
                  int presentationWidth = 0, int presentationHeight = 0);
void nativeSetVsync(int vsync);
bool nativePresent();
void nativeFinish();
void nativeFlush();
// World-only AO uses the frontend's OpenGL projection and bottom-left viewport.
// Stencil bit 0x80 masks eligible world pixels; alpha/depth remain unchanged.
bool nativeAmbientOcclusion(const float projection[16], const int viewport[4],
                            float radius, float strength, float bias);
bool nativeRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                            const RealtimeLight *lights, unsigned lightCount,
                            const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount,
                            bool shadows = true, bool materialColors = false);
void nativeDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state);
void nativeClear(uint32_t mask, const float color[4], float depth, uint32_t stencil,
                 const NativeDrawState &state);
void nativeUploadTexture(uint32_t texture, int level, int width, int height, const uint8_t *rgba);
void nativeUploadTextureRegion(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba);
void nativeDeleteTexture(uint32_t texture);
// Copy a bottom-left viewport on the GPU. Report the resulting texture's origin.
bool nativeCopyColorToTexture(uint32_t texture, int x, int y, int width, int height, bool &topLeft);
bool nativeReadPixels(int x, int y, int width, int height, uint8_t *rgba);
const char *nativeDeviceName();
int nativeMaxTextureSize();
float nativeMaxAnisotropy();
bool nativeDepthClampSupported();

// Frontend owns virtual texture/buffer IDs and material state without a GL context.
void nativeFrontendInstall(int width, int height);
void nativeFrontendUninstall();
void nativeFrontendResize(int width, int height);
void nativeFrontendSetVoxelId(uint32_t id);
void nativeFrontendSetLightingMaterialCapture(bool enable);
void nativeFrontendSetLightingMaterialTexture(bool enable);
#else
static inline bool nativeActive() { return false; }
static inline int nativeRendererMode() { return REND_CLASSIC; }
static inline bool nativeSupported(int) { return false; }
#endif
