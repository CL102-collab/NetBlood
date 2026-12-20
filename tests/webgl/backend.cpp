// SPDX-License-Identifier: GPL-2.0-only
// Exercise the browser renderers using synthetic geometry with no game data.
#include "native_renderer.h"
#include "webgpu_renderer.h"
#include <GLES3/gl3.h>
#include <SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
int width = 160, height = 120;
constexpr unsigned mask = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
constexpr float background[] = {0.12f, 0.23f, 0.34f, 0.7f};
constexpr float wallColor[] = {0.8f, 0.6f, 0.4f, 0.7f};
constexpr float lightColor[] = {0.35f, 0.45f, 0.55f, 0.7f};
constexpr float hudColor[] = {1.f, 1.f, 1.f, 1.f};

void require(bool ok, const char *why)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s (%s)\n", why, SDL_GetError());
        std::exit(1);
    }
}

void checkWebGLErrors(const char *scope)
{
    if (webgpuActive()) return;
    GLenum const glError = glGetError();
    if (glError) std::fprintf(stderr, "WebGL error 0x%x: %s\n", glError, scope);
    require(glError == GL_NO_ERROR, scope);
}

void identity(float (&matrix)[16])
{
    for (unsigned i = 0; i < 4; ++i) matrix[i * 5] = 1.f;
}

NativeDrawState defaults()
{
    NativeDrawState state{};
    identity(state.uniforms.modelView);
    identity(state.uniforms.projection);
    identity(state.uniforms.rotation);
    for (auto &matrix : state.uniforms.textureMatrix) identity(matrix);
    std::fill_n(state.uniforms.correction, 4, 1.f);
    state.uniforms.misc[0] = 1.f;
    for (auto &sampler : state.samplers)
    {
        sampler.minFilter = sampler.magFilter = GL_NEAREST;
        sampler.wrapS = sampler.wrapT = GL_CLAMP_TO_EDGE;
    }
    state.viewport[2] = state.scissor[2] = width;
    state.viewport[3] = state.scissor[3] = height;
    state.topology = GL_TRIANGLES;
    state.depthFunc = GL_LESS;
    state.depthWrite = true;
    state.depthRange[1] = state.lineWidth = 1.f;
    state.blendSrc = GL_ONE;
    state.blendDst = GL_ZERO;
    state.blendEquation = GL_FUNC_ADD;
    state.frontFace = GL_CCW;
    state.cullFace = GL_BACK;
    state.stencilFunc = GL_ALWAYS;
    state.stencilFail = state.stencilDepthFail = state.stencilPass = GL_KEEP;
    state.stencilCompareMask = state.stencilWriteMask = 255;
    std::fill_n(state.colorWrite, 4, true);
    return state;
}

NativeDrawState worldState(bool eligible, bool inset)
{
    auto state = defaults();
    nativeClear(mask, background, 1.f, 0, state);
    state.depthTest = state.stencilTest = true;
    state.stencilReference = eligible ? kAmbientOcclusionWorldStencil : 0;
    state.stencilWriteMask = kAmbientOcclusionWorldStencil;
    state.stencilPass = GL_REPLACE;
    if (inset)
    {
        state.viewport[0] = width / 8;
        state.viewport[1] = height / 8;
        state.viewport[2] = width * 3 / 4;
        state.viewport[3] = height * 3 / 4;
    }
    // Polymost positive-Z projection, near=1 and far=16.
    state.uniforms.projection[10] = 17.f / 15.f;
    state.uniforms.projection[11] = 1.f;
    state.uniforms.projection[14] = -32.f / 15.f;
    state.uniforms.projection[15] = 0.f;
    return state;
}

void quad(NativeDrawState const &state, float left, float right, float bottom, float top,
          float leftZ, float rightZ, const float (&color)[4], std::vector<RealtimeShadowVertex> *mesh = nullptr)
{
    float const corners[][3] = {{left, bottom, leftZ}, {right, bottom, rightZ},
                                {right, top, rightZ}, {left, top, leftZ}};
    unsigned const indices[] = {0, 2, 1, 0, 3, 2};
    NativeVertex vertices[6]{};
    for (unsigned i = 0; i < 6; ++i)
    {
        auto const &point = corners[indices[i]];
        std::copy_n(point, 3, vertices[i].position);
        vertices[i].position[3] = 1.f;
        std::copy_n(color, 4, vertices[i].color);
        if (mesh) mesh->push_back({{point[0], point[1], point[2]}});
    }
    nativeDraw(vertices, 6, state);
}

using Image = std::vector<uint8_t>;

Image capture()
{
    Image pixels(size_t(width) * height * 4);
    require(nativeReadPixels(0, 0, width, height, pixels.data()), "read rendered pixels");
    checkWebGLErrors("read rendered pixels");
    return pixels;
}

void checkBypass(Image const &original, Image const &updated, bool inset, bool hud)
{
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            size_t const i = (size_t(y) * width + x) * 4;
            require(updated[i + 3] == original[i + 3], "posteffect preserves destination alpha");
            bool const outside = inset && (x < width / 8 || x >= width / 8 + width * 3 / 4 ||
                                           y < height / 8 || y >= height / 8 + height * 3 / 4);
            bool const inHud = hud && x >= width / 4 && x < width * 3 / 4 &&
                               y >= height / 8 && y < height / 4;
            if (outside || inHud)
                require(std::equal(original.begin() + i, original.begin() + i + 4, updated.begin() + i),
                        "pixels outside world viewport or drawn by HUD are unchanged");
        }
}

void drawHud()
{
    auto state = defaults();
    state.scissorTest = true;
    state.scissor[0] = width / 4;
    state.scissor[1] = height / 8;
    state.scissor[2] = width / 2;
    state.scissor[3] = height / 8;
    quad(state, -1, 1, -1, 1, 0, 0, hudColor);
}

Image ambient(bool corner, bool apply, float strength = 1.f, bool eligible = true, bool inset = false,
              bool hud = false, uint32_t leftVoxelId = 0, uint32_t rightVoxelId = 0)
{
    auto state = worldState(eligible, inset);
    if (corner)
    {
        state.stencilWriteMask |= kAmbientOcclusionVoxelStencil;
        auto const wall = [&](float left, float right, float leftZ, float rightZ, uint32_t voxelId)
        {
            state.uniforms.voxelId[0] = voxelId;
            state.stencilReference = eligible ? kAmbientOcclusionWorldStencil : 0;
            if (voxelId) state.stencilReference |= kAmbientOcclusionVoxelStencil;
            state.blend = voxelId != 0; // ONE, ZERO preserves exact base material.
            quad(state, left, right, -4, 4, leftZ, rightZ, wallColor);
        };
        wall(-2, 0, 2, 4, leftVoxelId);
        wall(0, 2, 4, 2, rightVoxelId);
    }
    else
        quad(state, -4, 4, -4, 4, 4, 4, wallColor);
    if (apply)
        require(nativeAmbientOcclusion(state.uniforms.projection, state.viewport, 2.f, strength, 0.06f),
                "apply ambient occlusion");
    if (hud) drawHud();
    return capture();
}

void checkAmbient()
{
    auto const flatOff = ambient(false, false);
    auto const flatOn = ambient(false, true);
    for (size_t i = 0; i < flatOff.size(); ++i)
        require(std::abs(int(flatOff[i]) - int(flatOn[i])) <= 1, "flat wall avoids self-occlusion");
    auto const off = ambient(true, false, 1.f, true, true, true);
    auto const on = ambient(true, true, 1.f, true, true, true);
    checkBypass(off, on, true, true);
    unsigned changed = 0;
    for (size_t i = 0; i < off.size(); i += 4)
    {
        for (unsigned c = 0; c < 3; ++c)
            require(on[i + c] <= off[i + c] + 1, "ambient occlusion only darkens material");
        changed += on[i] + 3 <= off[i];
    }
    require(changed > 20, "concave corner receives visible ambient occlusion");
    require(ambient(true, true, 0.f, true, true, true) == off, "zero-strength AO restores original pixels");
    require(ambient(true, true, 1.f, false, true, true) == off, "world stencil gates AO");
    require(ambient(true, false, 1.f, true, true, true) == off, "disabling AO restores original pixels");
    auto const corner = ambient(true, false);
    require(ambient(true, true, 1.f, true, false, false, 0x100, 0x100) == corner,
            "faces from a single voxel instance do not self-occlude");
    // Use IDs with identical low bytes to detect truncated voxel IDs.
    auto const different = ambient(true, true, 1.f, true, false, false, 0x100, 0x200);
    size_t const center = (size_t(height / 2) * width + width / 2) * 4;
    size_t const offset = (width / 32) * 4;
    require(different[center - offset] + 2 <= corner[center - offset] &&
            different[center + offset] + 2 <= corner[center + offset],
            "different voxel instances mutually occlude");
    std::printf("PASS: AO at %dx%d darkened %u corner pixels and preserves voxel instance IDs\n",
                width, height, changed);
}

Image lighting(bool apply, bool shadows, bool eligible = true, bool offscreen = false, bool both = false)
{
    auto const state = worldState(eligible, true);
    std::vector<RealtimeShadowVertex> mesh;
    quad(state, -4, 4, -4, 4, 4, 4, lightColor, &mesh);
    if (offscreen) quad(state, -4.1f, -3.1f, -0.4f, 0.4f, 1.5f, 1.5f, lightColor, &mesh);
    else quad(state, -0.75f, -0.25f, -0.5f, 0.5f, 2.f, 2.f, lightColor, &mesh);
    float eyeToWorld[16]{};
    identity(eyeToWorld);
    RealtimeLight const light{{offscreen ? -6.f : -1.f, 0.f, offscreen ? 0.f : 1.f, offscreen ? 16.f : 8.f},
                              {0.8f, 0.5f, 0.2f, 1.f}};
    if (apply)
        require(nativeRealtimeLighting(state.uniforms.projection, eyeToWorld, state.viewport, &light, 1,
                                       mesh.data(), unsigned(mesh.size()), shadows),
                "apply point lighting and geometry shadows");
    if (both)
        require(nativeAmbientOcclusion(state.uniforms.projection, state.viewport, 2.f, 1.f, 0.06f),
                "apply AO after lighting");
    drawHud();
    return capture();
}

void checkLighting(bool offscreen)
{
    auto const off = lighting(false, false, true, offscreen);
    auto const lit = lighting(true, false, true, offscreen);
    auto const shadowed = lighting(true, true, true, offscreen);
    checkBypass(off, lit, true, true);
    checkBypass(off, shadowed, true, true);
    unsigned brightened = 0, blocked = 0, unblocked = 0;
    for (size_t i = 0; i < off.size(); i += 4)
    {
        for (unsigned c = 0; c < 3; ++c)
        {
            require(shadowed[i + c] + 1 >= off[i + c], "shadows preserve base lighting");
            require(shadowed[i + c] <= lit[i + c] + 1, "shadows only reduce added light");
        }
        if (lit[i] >= off[i] + 3)
        {
            ++brightened;
            blocked += shadowed[i] + 3 <= lit[i];
            unblocked += std::abs(int(lit[i]) - int(shadowed[i])) <= 1;
        }
    }
    require(brightened > 100 && blocked > 10 && unblocked > 40, "lighting casts a localized geometry shadow");
    require(lighting(true, true, false, offscreen) == off, "world stencil gates lighting");
    require(lighting(false, false, true, offscreen) == off, "disabling lighting restores original pixels");
    if (!offscreen) checkBypass(off, lighting(true, true, true, false, true), true, true);
    std::printf("PASS: lighting at %dx%d with %s caster, %u illuminated and %u shadowed pixels\n",
                width, height, offscreen ? "offscreen" : "onscreen", brightened, blocked);
}

void checkBase()
{
    auto const state = worldState(true, false);
    quad(state, -4, 4, -4, 4, 4, 4, wallColor);
    quad(state, -8, 8, -8, 8, 8, 8, hudColor);
    auto const image = capture();
    require(image[(size_t(height / 2) * width + width / 2) * 4] == 204,
            "scene draw uses depth and preserves the nearest triangle");
    require(nativePresent(), "present frame on the game worker canvas");
    checkWebGLErrors("present frame");
}
}

int main(int argc, char **argv)
{
    bool const useWebGPU = argc == 2 && std::strcmp(argv[1], "--webgpu") == 0;
    if (useWebGPU) webgpuRequest();
    char const *const renderer = useWebGPU ? "WebGPU" : "WebGL";
    require(SDL_Init(SDL_INIT_VIDEO) == 0, "initialize SDL video");
    auto *const window = SDL_CreateWindow("Browser renderer smoke test", 0, 0, width, height, 0);
    require(window && nativeCreate(REND_POLYMOST, window, width, height, 0, 0, 0), "create renderer on the worker");
    require(nativeRendererMode() == REND_POLYMOST && webgpuActive() == useWebGPU, "activate requested browser backend");
    std::printf("%s renderer: %s\n", renderer, nativeDeviceName());
    checkBase();
    checkAmbient();
    checkLighting(false);
    checkLighting(true);
    width = 224;
    height = 168;
    require(nativeResize(width, height, 0, 0), "recreate render targets on resize");
    checkAmbient();
    checkLighting(false);
    checkBase();
    nativeDestroy();
    require(!nativeActive(), "clear ownership after teardown");
    SDL_DestroyWindow(window);
    SDL_Quit();
    std::printf("PASS: browser %s renderer smoke checks\n", renderer);
    return 0;
}
