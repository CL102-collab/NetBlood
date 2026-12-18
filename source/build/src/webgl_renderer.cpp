// WebGL 2 submission backend for the shared Polymost frontend.
// SPDX-License-Identifier: GPL-2.0-only
#ifdef USE_WEBGL

#include <GLES3/gl3.h>
#include <SDL.h>
#include <emscripten/html5_webgl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "video_present.h"
#include "webgl_profile.h"
#include "webgl_renderer.h"

namespace
{
struct Texture
{
    GLuint object = 0;
    int lastLevel = 0;
    int base = 0;
    int max = 0;
};

struct TextureUnit
{
    GLuint texture = 0;
    GLuint sampler = 0;
    NativeSamplerState settings = {};
};

struct PendingDraw
{
    unsigned first, count;
    NativeDrawState state;
};

// Bound staging memory while allowing many small Polymost draws per upload.
constexpr unsigned kBatchVertices = 16384;
constexpr unsigned kBatchDraws = 512;

struct Renderer
{
    SDL_Window *window = nullptr;
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = 0;
    GLuint framebuffer = 0, color = 0, depthStencil = 0;
    GLuint program = 0, vertexArray = 0, vertexBuffer = 0, uniforms = 0;
    int width = 0, height = 0, maxTextureSize = 0;
    unsigned activeTextureUnit = 0;
    bool drawStateValid = false;
    NativeDrawState drawState = {};
    bool uniformsValid = false;
    NativeUniforms uploadedUniforms = {};
    std::vector<NativeVertex> pendingVertices;
    std::vector<PendingDraw> pendingDraws;
    std::array<TextureUnit, 5> units;
    std::map<uint32_t, Texture> textures;
};

Renderer renderer;
WebGLProfile profile;
int profileWarmup = -1;

GLuint compileShader(GLenum type, const char *path)
{
    std::ifstream file(path);
    std::string source(std::istreambuf_iterator<char>(file), {});
    auto const versionEnd = source.find('\n');
    if (versionEnd == std::string::npos)
    {
        SDL_SetError("Unable to read the embedded WebGL shader %s.", path);
        return 0;
    }

    source.replace(0, versionEnd, "#version 300 es\n#define NBLOOD_WEBGL\n"
                                  "precision highp float;\nprecision highp int;");
    auto *const code = source.c_str();
    GLuint const shader = glCreateShader(type);
    glShaderSource(shader, 1, &code, nullptr);
    glCompileShader(shader);

    GLint compiled;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return shader;

    char log[2048];
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    SDL_SetError("WebGL shader %s: %s", path, log);
    glDeleteShader(shader);
    return 0;
}

bool createProgram()
{
    GLuint const vertex = compileShader(GL_VERTEX_SHADER, "/assets/vulkan_polymost.vert");
    if (!vertex)
        return false;
    GLuint const fragment = compileShader(GL_FRAGMENT_SHADER, "/assets/vulkan_polymost.frag");
    if (!fragment)
    {
        glDeleteShader(vertex);
        return false;
    }

    renderer.program = glCreateProgram();
    glAttachShader(renderer.program, vertex);
    glAttachShader(renderer.program, fragment);
    glLinkProgram(renderer.program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    GLint linked;
    glGetProgramiv(renderer.program, GL_LINK_STATUS, &linked);
    if (!linked)
    {
        char log[2048];
        glGetProgramInfoLog(renderer.program, sizeof(log), nullptr, log);
        SDL_SetError("Unable to link the WebGL renderer: %s", log);
        return false;
    }

    glUseProgram(renderer.program);
    glUniformBlockBinding(renderer.program, glGetUniformBlockIndex(renderer.program, "VulkanUniforms"), 0);
    const char *const names[] = { "s_texture", "s_palswap", "s_palette", "s_detail", "s_glow" };
    for (unsigned unit = 0; unit < renderer.units.size(); ++unit)
        glUniform1i(glGetUniformLocation(renderer.program, names[unit]), unit);
    return true;
}

void setEnabled(GLenum capability, bool enabled)
{
    if (enabled)
        glEnable(capability);
    else
        glDisable(capability);
}

void applyState(const NativeDrawState &state)
{
    auto const &previous = renderer.drawState;
    bool const reset = !renderer.drawStateValid;
    if (reset || std::memcmp(previous.viewport, state.viewport, sizeof(state.viewport)))
        glViewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
    if (reset || std::memcmp(previous.scissor, state.scissor, sizeof(state.scissor)))
        glScissor(state.scissor[0], state.scissor[1], state.scissor[2], state.scissor[3]);
    if (reset || previous.scissorTest != state.scissorTest)
        setEnabled(GL_SCISSOR_TEST, state.scissorTest);
    if (reset || previous.depthTest != state.depthTest)
        setEnabled(GL_DEPTH_TEST, state.depthTest);
    if (reset || previous.depthWrite != state.depthWrite)
        glDepthMask(state.depthWrite);
    if (reset || previous.depthFunc != state.depthFunc)
        glDepthFunc(state.depthFunc);
    if (reset || std::memcmp(previous.depthRange, state.depthRange, sizeof(state.depthRange)))
        glDepthRangef(state.depthRange[0], state.depthRange[1]);
    if (reset || previous.depthBias != state.depthBias)
        setEnabled(GL_POLYGON_OFFSET_FILL, state.depthBias);
    if (reset || previous.depthBiasFactor != state.depthBiasFactor || previous.depthBiasUnits != state.depthBiasUnits)
        glPolygonOffset(state.depthBiasFactor, state.depthBiasUnits);
    if (reset || previous.blend != state.blend)
        setEnabled(GL_BLEND, state.blend);
    if (reset || previous.blendSrc != state.blendSrc || previous.blendDst != state.blendDst)
        glBlendFunc(state.blendSrc, state.blendDst);
    if (reset || previous.blendEquation != state.blendEquation)
        glBlendEquation(state.blendEquation);
    if (reset || previous.cull != state.cull)
        setEnabled(GL_CULL_FACE, state.cull);
    if (state.cull && (reset || !previous.cull || previous.cullFace != state.cullFace))
        glCullFace(state.cullFace);
    if (reset || previous.frontFace != state.frontFace)
        glFrontFace(state.frontFace);
    if (reset || previous.lineWidth != state.lineWidth)
        glLineWidth(state.lineWidth);
    if (reset || previous.stencilTest != state.stencilTest)
        setEnabled(GL_STENCIL_TEST, state.stencilTest);
    if (state.stencilTest &&
        (reset || !previous.stencilTest || previous.stencilFunc != state.stencilFunc ||
         previous.stencilReference != state.stencilReference || previous.stencilCompareMask != state.stencilCompareMask))
        glStencilFunc(state.stencilFunc, state.stencilReference, state.stencilCompareMask);
    if (state.stencilTest &&
        (reset || !previous.stencilTest || previous.stencilFail != state.stencilFail ||
         previous.stencilDepthFail != state.stencilDepthFail || previous.stencilPass != state.stencilPass))
        glStencilOp(state.stencilFail, state.stencilDepthFail, state.stencilPass);
    if (reset || previous.stencilWriteMask != state.stencilWriteMask)
        glStencilMask(state.stencilWriteMask);
    if (reset || std::memcmp(previous.colorWrite, state.colorWrite, sizeof(state.colorWrite)))
        glColorMask(state.colorWrite[0], state.colorWrite[1], state.colorWrite[2], state.colorWrite[3]);
    renderer.drawState = state;
    renderer.drawStateValid = true;
}

void releaseRenderTarget()
{
    glDeleteFramebuffers(1, &renderer.framebuffer);
    glDeleteRenderbuffers(1, &renderer.color);
    glDeleteRenderbuffers(1, &renderer.depthStencil);
    renderer.framebuffer = renderer.color = renderer.depthStencil = 0;
    renderer.width = renderer.height = 0;
}

void bindTexture(unsigned unit, GLuint object)
{
    if (renderer.activeTextureUnit != unit)
    {
        glActiveTexture(GL_TEXTURE0 + unit);
        renderer.activeTextureUnit = unit;
    }
    if (renderer.units[unit].texture != object)
    {
        glBindTexture(GL_TEXTURE_2D, object);
        renderer.units[unit].texture = object;
    }
}

void setTextureLevel(GLenum parameter, int &configured, int requested)
{
    if (configured != requested)
    {
        glTexParameteri(GL_TEXTURE_2D, parameter, requested);
        configured = requested;
    }
}

constexpr GLint clampToEdge(GLenum mode)
{
    // ES versions of clamp and clamp-to-border use the edge texel.
    return mode == GL_REPEAT || mode == GL_MIRRORED_REPEAT ? mode : GL_CLAMP_TO_EDGE;
}

void bindSampler(unsigned unit, const NativeSamplerState &state)
{
    auto it = renderer.textures.find(state.texture);
    if (it == renderer.textures.end())
        it = renderer.textures.find(0);
    auto &texture = it->second;
    int const base = std::max(0, std::min(int(state.minLod), texture.lastLevel));
    int const max = std::max(base, std::min(int(state.maxLod), texture.lastLevel));
    if (renderer.units[unit].texture != texture.object || texture.base != base || texture.max != max)
    {
        bindTexture(unit, texture.object);
        setTextureLevel(GL_TEXTURE_BASE_LEVEL, texture.base, base);
        setTextureLevel(GL_TEXTURE_MAX_LEVEL, texture.max, max);
    }

    auto &textureUnit = renderer.units[unit];
    auto &previous = textureUnit.settings;
    if (previous.minFilter != state.minFilter)
        glSamplerParameteri(textureUnit.sampler, GL_TEXTURE_MIN_FILTER, state.minFilter);
    if (previous.magFilter != state.magFilter)
        glSamplerParameteri(textureUnit.sampler, GL_TEXTURE_MAG_FILTER, state.magFilter);
    if (previous.wrapS != state.wrapS)
        glSamplerParameteri(textureUnit.sampler, GL_TEXTURE_WRAP_S, clampToEdge(state.wrapS));
    if (previous.wrapT != state.wrapT)
        glSamplerParameteri(textureUnit.sampler, GL_TEXTURE_WRAP_T, clampToEdge(state.wrapT));
    previous = state;
}

void uploadVertices(const NativeVertex *vertices, size_t count, WebGLProfile::Frame *sample)
{
    size_t const bytes = count * sizeof(*vertices);
    glBufferData(GL_ARRAY_BUFFER, bytes, vertices, GL_STREAM_DRAW);
    if (sample)
    {
        ++sample->vertexUploadCalls;
        sample->vertexUploadBytes += bytes;
    }
}

void drawVertices(unsigned first, unsigned count, const NativeDrawState &state, WebGLProfile::Frame *sample)
{
    applyState(state);
    for (unsigned unit = 0; unit < renderer.units.size(); ++unit)
        bindSampler(unit, state.samplers[unit]);
    if (!renderer.uniformsValid || std::memcmp(&renderer.uploadedUniforms, &state.uniforms, sizeof(state.uniforms)))
    {
        glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(state.uniforms), &state.uniforms);
        renderer.uploadedUniforms = state.uniforms;
        renderer.uniformsValid = true;
        if (sample)
        {
            ++sample->uniformUploadCalls;
            sample->uniformUploadBytes += sizeof(state.uniforms);
        }
    }
    glDrawArrays(state.topology, first, count);
    if (sample)
        ++sample->draws;
}

void flushDraws()
{
    if (renderer.pendingDraws.empty())
        return;

    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    uploadVertices(renderer.pendingVertices.data(), renderer.pendingVertices.size(), sample);
    for (auto const &draw : renderer.pendingDraws)
        drawVertices(draw.first, draw.count, draw.state, sample);
    renderer.pendingDraws.clear();
    renderer.pendingVertices.clear();
    if (sample)
        sample->submitMs += emscripten_get_now() - start;
}

bool canMerge(const PendingDraw &previous, unsigned count, const NativeDrawState &state)
{
    // Joining incomplete lists could create a primitive across the draw boundary.
    unsigned primitiveSize;
    switch (state.topology)
    {
        case GL_TRIANGLES: primitiveSize = 3; break;
        case GL_LINES: primitiveSize = 2; break;
        case GL_POINTS: primitiveSize = 1; break;
        default: return false;
    }
    return previous.count % primitiveSize == 0 && count % primitiveSize == 0 &&
           std::memcmp(&previous.state, &state, sizeof(state)) == 0;
}
} // namespace

bool webglCreate(SDL_Window *window, int width, int height)
{
    EmscriptenWebGLContextAttributes attributes;
    emscripten_webgl_init_context_attributes(&attributes);
    attributes.majorVersion = 2;
    attributes.alpha = false;
    attributes.depth = false;
    attributes.stencil = false;
    attributes.antialias = false;
    // OffscreenCanvas presents implicitly when the game worker yields. Keep
    // the last completed frame visible while the next one is drawn offscreen.
    attributes.preserveDrawingBuffer = true;
    attributes.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
    attributes.explicitSwapControl = true;
    attributes.proxyContextToMainThread = EMSCRIPTEN_WEBGL_CONTEXT_PROXY_DISALLOW;
    auto const context = emscripten_webgl_create_context("#canvas", &attributes);
    if (context <= 0 || emscripten_webgl_make_context_current(context) != EMSCRIPTEN_RESULT_SUCCESS)
    {
        if (context > 0)
            emscripten_webgl_destroy_context(context);
        SDL_SetError("Unable to create a WebGL 2 context on the game worker.");
        return false;
    }

    renderer.window = window;
    renderer.context = context;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &renderer.maxTextureSize);
    if (!createProgram())
    {
        webglDestroy();
        return false;
    }

    glGenVertexArrays(1, &renderer.vertexArray);
    glGenBuffers(1, &renderer.vertexBuffer);
    glGenBuffers(1, &renderer.uniforms);
    glBindVertexArray(renderer.vertexArray);
    glBindBuffer(GL_ARRAY_BUFFER, renderer.vertexBuffer);
    constexpr size_t offsets[] = {
        offsetof(NativeVertex, position),
        offsetof(NativeVertex, color),
        offsetof(NativeVertex, texcoord[0]),
        offsetof(NativeVertex, texcoord[1]),
        offsetof(NativeVertex, texcoord[2]),
    };
    for (unsigned index = 0; index < sizeof(offsets) / sizeof(*offsets); ++index)
    {
        glEnableVertexAttribArray(index);
        glVertexAttribPointer(index, 4, GL_FLOAT, GL_FALSE, sizeof(NativeVertex),
                              reinterpret_cast<void const *>(offsets[index]));
    }

    glBindBuffer(GL_UNIFORM_BUFFER, renderer.uniforms);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(NativeUniforms), nullptr, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, renderer.uniforms);
    for (unsigned index = 0; index < renderer.units.size(); ++index)
    {
        glGenSamplers(1, &renderer.units[index].sampler);
        glBindSampler(index, renderer.units[index].sampler);
    }

    uint8_t const white[] = { 255, 255, 255, 255 };
    webglUploadTexture(0, 0, 1, 1, white);
    if (webglResize(width, height))
    {
        if (profileWarmup >= 0)
            profile.start(renderer.context, static_cast<unsigned>(profileWarmup));
        return true;
    }
    webglDestroy();
    return false;
}

void webglDestroy()
{
    if (!renderer.window)
        return;
    profile.reset();
    releaseRenderTarget();
    for (auto const &entry : renderer.textures)
        glDeleteTextures(1, &entry.second.object);
    for (auto const &unit : renderer.units)
        glDeleteSamplers(1, &unit.sampler);
    glDeleteBuffers(1, &renderer.uniforms);
    glDeleteBuffers(1, &renderer.vertexBuffer);
    glDeleteVertexArrays(1, &renderer.vertexArray);
    glDeleteProgram(renderer.program);
    emscripten_webgl_destroy_context(renderer.context);
    renderer = {};
}

bool webglActive()
{
    return renderer.window != nullptr;
}

bool webglResize(int width, int height)
{
    if (width == renderer.width && height == renderer.height)
        return true;
    if (width <= 0 || height <= 0)
    {
        SDL_SetError("Invalid WebGL render resolution %dx%d.", width, height);
        return false;
    }

    flushDraws();
    releaseRenderTarget();
    glGenFramebuffers(1, &renderer.framebuffer);
    glGenRenderbuffers(1, &renderer.color);
    glGenRenderbuffers(1, &renderer.depthStencil);
    glBindFramebuffer(GL_FRAMEBUFFER, renderer.framebuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, renderer.color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderer.color);
    glBindRenderbuffer(GL_RENDERBUFFER, renderer.depthStencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, renderer.depthStencil);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        SDL_SetError("Unable to allocate the WebGL render target at %dx%d.", width, height);
        releaseRenderTarget();
        return false;
    }

    renderer.width = width;
    renderer.height = height;
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(~GLuint(0));
    glClearColor(0, 0, 0, 1);
    glClearDepthf(1);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    renderer.drawStateValid = false;
    return true;
}

bool webglPresent()
{
    flushDraws();
    int width, height;
    if (emscripten_webgl_get_drawing_buffer_size(renderer.context, &width, &height) != EMSCRIPTEN_RESULT_SUCCESS)
        return false;
    if (width <= 0 || height <= 0)
        return true;

    auto *const sample = profile.beginWork();
    double const presentStart = sample ? emscripten_get_now() : 0;
    auto const rect = videoGetPresentationRect(width, height, renderer.width, renderer.height);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    if (rect.width != width || rect.height != height)
    {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBlitFramebuffer(0, 0, renderer.width, renderer.height, rect.x, rect.y, rect.x + rect.width, rect.y + rect.height,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    profile.endGpuFrame(sample);
    // The game worker draws outside a requestAnimationFrame callback.
    // Submit the completed canvas blit before it returns to the event loop.
    glFlush();
    auto const presentResult = emscripten_webgl_commit_frame();
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, renderer.framebuffer);
    renderer.drawStateValid = false;
    profile.present(renderer.width, renderer.height, presentStart);
    return presentResult == EMSCRIPTEN_RESULT_SUCCESS;
}

void webglFinish()
{
    flushDraws();
    glFinish();
}

void webglFlush()
{
    flushDraws();
    glFlush();
}

void webglDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state)
{
    if (!count)
        return;
    if (count > kBatchVertices - renderer.pendingVertices.size() || renderer.pendingDraws.size() == kBatchDraws)
        flushDraws();

    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    if (count > kBatchVertices)
    {
        uploadVertices(vertices, count, sample);
        drawVertices(0, count, state, sample);
    }
    else
    {
        unsigned const first = static_cast<unsigned>(renderer.pendingVertices.size());
        renderer.pendingVertices.insert(renderer.pendingVertices.end(), vertices, vertices + count);
        if (!renderer.pendingDraws.empty() && canMerge(renderer.pendingDraws.back(), count, state))
            renderer.pendingDraws.back().count += count;
        else
            renderer.pendingDraws.push_back({ first, count, state });
    }
    if (sample)
    {
        sample->submitMs += emscripten_get_now() - start;
        ++sample->submits;
    }
}

void webglClear(uint32_t mask, const float color[4], float depth, uint32_t stencil, const NativeDrawState &state)
{
    flushDraws();
    profile.beginWork();
    applyState(state);
    glClearColor(color[0], color[1], color[2], color[3]);
    glClearDepthf(depth);
    glClearStencil(stencil);
    glClear(mask);
}

void webglUploadTexture(uint32_t id, int level, int width, int height, const uint8_t *rgba)
{
    flushDraws();
    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    auto &texture = renderer.textures[id];
    if (!texture.object)
    {
        glGenTextures(1, &texture.object);
        texture.max = 1000;
    }
    bindTexture(0, texture.object);
    glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    texture.lastLevel = level == 0 ? 0 : std::max(level, texture.lastLevel);
    if (sample)
    {
        sample->textureUploadMs += emscripten_get_now() - start;
        ++sample->textureUploadCalls;
        if (rgba)
            sample->textureUploadBytes += size_t(width) * height * 4;
    }
}

void webglUploadTextureRegion(uint32_t id, int level, int x, int y, int width, int height, const uint8_t *rgba)
{
    flushDraws();
    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    bindTexture(0, renderer.textures.at(id).object);
    glTexSubImage2D(GL_TEXTURE_2D, level, x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (sample)
    {
        sample->textureUploadMs += emscripten_get_now() - start;
        ++sample->textureUploadCalls;
        sample->textureUploadBytes += size_t(width) * height * 4;
    }
}

void webglDeleteTexture(uint32_t id)
{
    auto const it = renderer.textures.find(id);
    if (it == renderer.textures.end())
        return;
    flushDraws();
    for (auto &unit : renderer.units)
        if (unit.texture == it->second.object)
            unit.texture = 0;
    glDeleteTextures(1, &it->second.object);
    renderer.textures.erase(it);
}

bool webglReadPixels(int x, int y, int width, int height, uint8_t *rgba)
{
    if (x < 0 || y < 0 || width < 0 || height < 0 || x > renderer.width - width || y > renderer.height - height)
        return false;
    flushDraws();
    glReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return true;
}

const char *webglDeviceName()
{
    return reinterpret_cast<const char *>(glGetString(GL_RENDERER));
}

int webglMaxTextureSize() { return renderer.maxTextureSize; }

void webglEnableProfiling(unsigned warmupFrames)
{
    profileWarmup = static_cast<int>(warmupFrames);
}
#endif
