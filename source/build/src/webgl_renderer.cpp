// WebGL 2 submission backend for the shared Polymost frontend.
// SPDX-License-Identifier: GPL-2.0-only
#ifdef USE_WEBGL

#include <GLES3/gl3.h>
#include <SDL.h>
#include <emscripten/html5_webgl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "video_present.h"
#include "webgl_lighting.h"
#include "webgl_profile.h"
#include "webgl_renderer.h"

extern char const *ambient_occlusion;

char const webglFullscreenVertex[] = R"(#version 300 es
void main()
{
    vec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

namespace
{
struct Texture
{
    GLuint object = 0;
    int width = 0, height = 0;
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
constexpr unsigned kEffectsDepthUnit = 5, kAmbientVoxelUnit = 6;

struct AmbientProgram
{
    GLuint object = 0;
    GLint projection = -1, depth = -1, viewport = -1, target = -1;
    bool failed = false;
};

struct WorldEffects
{
    GLuint framebuffer = 0, depth = 0, voxelIds = 0;
    GLuint vertexArray = 0, maskProgram = 0;
    AmbientProgram ambient[2];
    bool maskFailed = false, depthTargetFailed = false, voxelTargetFailed = false;
};

struct Renderer
{
    SDL_Window *window = nullptr;
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = 0;
    GLuint framebuffer = 0, color = 0, depthStencil = 0;
    GLuint voxelIds = 0;
    bool voxelIdsUnavailable = false, voxelIdsWritten = false;
    bool writingVoxelIds = false;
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
    WorldEffects effects;
};

Renderer renderer;
WebGLProfile profile;
int profileWarmup = -1;

GLuint compileShaderSource(GLenum type, const char *source, const char *label)
{
    GLuint const shader = glCreateShader(type);
    if (!shader)
    {
        SDL_SetError("Unable to create the WebGL shader %s.", label);
        return 0;
    }
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint compiled;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return shader;

    char log[2048] = {};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    SDL_SetError("WebGL shader %s: %s", label, log);
    glDeleteShader(shader);
    return 0;
}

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
    return compileShaderSource(type, source.c_str(), path);
}

GLuint linkProgram(GLuint vertex, GLuint fragment, const char *label)
{
    GLuint const program = glCreateProgram();
    if (program)
    {
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glLinkProgram(program);
    }
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    if (!program)
    {
        SDL_SetError("Unable to create the WebGL %s program.", label);
        return 0;
    }

    GLint linked;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked)
        return program;

    char log[2048] = {};
    glGetProgramInfoLog(program, sizeof(log), nullptr, log);
    SDL_SetError("Unable to link the WebGL %s program: %s", label, log);
    glDeleteProgram(program);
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

    renderer.program = linkProgram(vertex, fragment, "scene");
    if (!renderer.program)
        return false;

    glUseProgram(renderer.program);
    glUniformBlockBinding(renderer.program, glGetUniformBlockIndex(renderer.program, "VulkanUniforms"), 0);
    const char *const names[] = { "s_texture", "s_palswap", "s_palette", "s_detail", "s_glow" };
    for (unsigned unit = 0; unit < renderer.units.size(); ++unit)
        glUniform1i(glGetUniformLocation(renderer.program, names[unit]), unit);
    return true;
}

void releaseEffectTargets()
{
    auto &effects = renderer.effects;
    glDeleteFramebuffers(1, &effects.framebuffer);
    glDeleteTextures(1, &effects.depth);
    glDeleteTextures(1, &effects.voxelIds);
    effects.framebuffer = effects.depth = effects.voxelIds = 0;
    effects.depthTargetFailed = effects.voxelTargetFailed = false;
}

GLuint createEffectTexture(unsigned unit, GLenum format)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (!texture)
        return 0;
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, renderer.width, renderer.height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return texture;
}

bool createEffectDepthTarget()
{
    auto &effects = renderer.effects;
    if (effects.depthTargetFailed)
        return false;
    if (effects.framebuffer)
        return true;

    effects.depth = createEffectTexture(kEffectsDepthUnit, GL_DEPTH24_STENCIL8);
    glGenFramebuffers(1, &effects.framebuffer);
    if (effects.framebuffer && effects.depth)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, effects.framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, effects.depth, 0);
        GLenum const noColor = GL_NONE;
        glDrawBuffers(1, &noColor);
        glReadBuffer(GL_NONE);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            return true;
    }

    std::fprintf(stderr, "WebGL: world effects require a sampleable depth/stencil target at %dx%d.\n",
                 renderer.width, renderer.height);
    releaseEffectTargets();
    effects.depthTargetFailed = true;
    return false;
}

bool createEffectVoxelTarget()
{
    auto &effects = renderer.effects;
    if (effects.voxelTargetFailed)
        return false;
    if (effects.voxelIds)
        return true;

    effects.voxelIds = createEffectTexture(kAmbientVoxelUnit, GL_R32UI);
    if (effects.voxelIds)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, effects.framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, effects.voxelIds, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            return true;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glDeleteTextures(1, &effects.voxelIds);
        effects.voxelIds = 0;
    }

    std::fprintf(stderr, "WebGL: ambient occlusion could not allocate its voxel ID copy.\n");
    effects.voxelTargetFailed = true;
    return false;
}

bool createDepthMaskProgram()
{
    auto &effects = renderer.effects;
    if (effects.maskFailed)
        return false;
    if (effects.maskProgram)
        return true;

    char const fragment[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp uint voxelId;
void main()
{
    gl_FragDepth = 1.0;
    voxelId = 0u;
}
)";
    effects.maskProgram = webglLinkEffectProgram(webglFullscreenVertex, fragment, "world depth mask");
    if (effects.maskProgram)
    {
        glGenVertexArrays(1, &effects.vertexArray);
        if (effects.vertexArray)
            return true;
        SDL_SetError("Unable to create the WebGL world effects vertex array.");
    }

    std::fprintf(stderr, "%s\n", SDL_GetError());
    effects.maskFailed = true;
    return false;
}

AmbientProgram *ambientProgram(bool useVoxelIds)
{
    auto &program = renderer.effects.ambient[useVoxelIds];
    if (program.failed)
        return nullptr;
    if (program.object)
        return &program;

    std::string source = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D s_depth;
uniform vec4 u_aoProjection, u_aoDepth, u_aoViewport, u_aoTarget;
layout(location = 0) out vec4 fragColor;
#define AO_DEPTH(uv) texture(s_depth, uv).r
)";
    if (useVoxelIds)
        source += R"(
uniform highp usampler2D s_voxelId;
#define AO_VOXEL_ID_TYPE uint
#define AO_VOXEL_ID(uv) texture(s_voxelId, uv).r
)";
    source += ambient_occlusion;
    source += R"(
void main()
{
    fragColor = vec4(vec3(ambientOcclusion(gl_FragCoord.xy)), 1.0);
}
)";
    program.object = webglLinkEffectProgram(webglFullscreenVertex, source.c_str(), "ambient occlusion");
    if (!program.object)
    {
        std::fprintf(stderr, "%s\n", SDL_GetError());
        program.failed = true;
        return nullptr;
    }

    glUseProgram(program.object);
    glUniform1i(glGetUniformLocation(program.object, "s_depth"), kEffectsDepthUnit);
    if (useVoxelIds)
        glUniform1i(glGetUniformLocation(program.object, "s_voxelId"), kAmbientVoxelUnit);
    program.projection = glGetUniformLocation(program.object, "u_aoProjection");
    program.depth = glGetUniformLocation(program.object, "u_aoDepth");
    program.viewport = glGetUniformLocation(program.object, "u_aoViewport");
    program.target = glGetUniformLocation(program.object, "u_aoTarget");
    return &program;
}

void restoreWorldEffect()
{
    glBindFramebuffer(GL_FRAMEBUFFER, renderer.framebuffer);
    glUseProgram(renderer.program);
    glBindVertexArray(renderer.vertexArray);
    glBindBuffer(GL_ARRAY_BUFFER, renderer.vertexBuffer);
    glActiveTexture(GL_TEXTURE0 + renderer.activeTextureUnit);
    renderer.drawStateValid = false;
}

bool prepareWorldEffect(GLuint worldMask, bool &useVoxelIds)
{
    auto const &effects = renderer.effects;
    if (!createDepthMaskProgram() || !createEffectDepthTarget())
        return false;
    useVoxelIds = useVoxelIds && renderer.voxelIds && renderer.voxelIdsWritten && createEffectVoxelTarget();

    int const width = renderer.width, height = renderer.height;
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, renderer.framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, effects.framebuffer);
    GLenum const drawBuffer = useVoxelIds ? GL_COLOR_ATTACHMENT0 : GL_NONE;
    glDrawBuffers(1, &drawBuffer);
    GLbitfield copyMask = GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
    if (useVoxelIds)
    {
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        copyMask |= GL_COLOR_BUFFER_BIT;
    }
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, copyMask, GL_NEAREST);
    if (useVoxelIds)
        glReadBuffer(GL_COLOR_ATTACHMENT0);

    // WebGL samples packed depth/stencil through its depth aspect only. Stamp
    // depth 1 in the copy wherever stencil excludes a pixel from world effects.
    glViewport(0, 0, width, height);
    glUseProgram(effects.maskProgram);
    glBindVertexArray(effects.vertexArray);
    glDisable(GL_CULL_FACE);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glDepthRangef(0.f, 1.f);
    glDepthFunc(GL_ALWAYS);
    glDepthMask(GL_TRUE);
    glEnable(GL_STENCIL_TEST);
    glStencilMask(0);
    glStencilFunc(GL_NOTEQUAL, kAmbientOcclusionWorldStencil, worldMask);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (useVoxelIds)
    {
        // A later non-voxel depth write can replace the voxel stencil bit.
        // Erase those IDs from the copy before sampling it for nearby pixels.
        glStencilFunc(GL_EQUAL, 0, kAmbientOcclusionVoxelStencil);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glActiveTexture(GL_TEXTURE0 + kAmbientVoxelUnit);
        glBindTexture(GL_TEXTURE_2D, effects.voxelIds);
    }
    glDisable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, renderer.framebuffer);
    glActiveTexture(GL_TEXTURE0 + kEffectsDepthUnit);
    glBindTexture(GL_TEXTURE_2D, effects.depth);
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
    glDeleteTextures(1, &renderer.voxelIds);
    renderer.framebuffer = renderer.color = renderer.depthStencil = 0;
    renderer.voxelIds = 0;
    renderer.voxelIdsUnavailable = renderer.voxelIdsWritten = renderer.writingVoxelIds = false;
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

bool ensureVoxelIds()
{
    if (renderer.voxelIds || renderer.voxelIdsUnavailable)
        return renderer.voxelIds != 0;

    // Keep material texture bindings and their cache intact.
    glActiveTexture(GL_TEXTURE8);
    glGenTextures(1, &renderer.voxelIds);
    glBindTexture(GL_TEXTURE_2D, renderer.voxelIds);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, renderer.width, renderer.height);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0 + renderer.activeTextureUnit);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, renderer.voxelIds, 0);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        return true;

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    glDeleteTextures(1, &renderer.voxelIds);
    renderer.voxelIds = 0;
    renderer.voxelIdsUnavailable = true;
    SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "WebGL: unable to allocate voxel IDs for ambient occlusion");
    return false;
}

void setVoxelIdOutput(bool enabled)
{
    if (renderer.writingVoxelIds == enabled)
        return;
    GLenum const attachments[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    glDrawBuffers(enabled ? 2 : 1, attachments);
    renderer.writingVoxelIds = enabled;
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
    bool const markedVoxel = state.depthWrite && state.depthTest && state.stencilTest && state.stencilPass == GL_REPLACE
                             && state.uniforms.voxelId[0]
                             && (state.stencilReference & state.stencilWriteMask & kAmbientOcclusionVoxelStencil);
    bool const writeVoxelId = markedVoxel && ensureVoxelIds();
    setVoxelIdOutput(writeVoxelId);
    glDrawArrays(state.topology, first, count);
    renderer.voxelIdsWritten |= writeVoxelId;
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
    setVoxelIdOutput(false);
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

GLuint webglLinkEffectProgram(const char *vertexSource, const char *fragmentSource, const char *label)
{
    GLuint const vertex = compileShaderSource(GL_VERTEX_SHADER, vertexSource, label);
    if (!vertex)
        return 0;
    GLuint const fragment = compileShaderSource(GL_FRAGMENT_SHADER, fragmentSource, label);
    if (!fragment)
    {
        glDeleteShader(vertex);
        return 0;
    }

    return linkProgram(vertex, fragment, label);
}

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
    webglDestroyRealtimeLighting();
    releaseEffectTargets();
    glDeleteVertexArrays(1, &renderer.effects.vertexArray);
    glDeleteProgram(renderer.effects.maskProgram);
    for (auto const &program : renderer.effects.ambient)
        glDeleteProgram(program.object);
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
    releaseEffectTargets();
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

bool webglAmbientOcclusion(const float projection[16], const int viewport[4], float radius, float strength, float bias)
{
    if (!renderer.framebuffer || !projection || !viewport || !std::isfinite(radius) || !std::isfinite(strength) || !std::isfinite(bias))
        return false;
    if (radius <= 0.f || strength <= 0.f || viewport[2] <= 0 || viewport[3] <= 0)
        return true;
    if (!std::all_of(projection, projection + 16, [](float value) { return std::isfinite(value); }) ||
        projection[0] <= 0.f || projection[5] <= 0.f ||
        std::fabs(projection[11] - 1.f) > 0.00001f || std::fabs(projection[15]) > 0.00001f)
        return false;

    int64_t const left = std::max(0, viewport[0]), bottom = std::max(0, viewport[1]);
    int64_t const right = std::min<int64_t>(renderer.width, int64_t(viewport[0]) + viewport[2]);
    int64_t const top = std::min<int64_t>(renderer.height, int64_t(viewport[1]) + viewport[3]);
    if (right <= left || top <= bottom)
        return true;

    flushDraws();
    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    constexpr GLuint worldMask = kAmbientOcclusionWorldStencil | kAmbientOcclusionEmitterStencil;
    bool useVoxelIds = true;
    AmbientProgram *program = nullptr;
    if (prepareWorldEffect(worldMask, useVoxelIds))
    {
        program = ambientProgram(useVoxelIds);
        if (!program && useVoxelIds)
            program = ambientProgram(false);
    }
    if (program)
    {
        glUseProgram(program->object);
        glEnable(GL_SCISSOR_TEST);
        glScissor(static_cast<GLint>(left), static_cast<GLint>(bottom), static_cast<GLsizei>(right - left), static_cast<GLsizei>(top - bottom));
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_EQUAL, kAmbientOcclusionWorldStencil, worldMask);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_ZERO, GL_SRC_COLOR);
        glUniform4f(program->projection, projection[0], projection[5], projection[8], projection[9]);
        glUniform4f(program->depth, projection[10], projection[14], radius, std::max(0.f, std::min(1.f, bias)));
        glUniform4f(program->viewport, float(viewport[0]), float(viewport[1]), float(viewport[2]), float(viewport[3]));
        glUniform4f(program->target, 1.f / renderer.width, 1.f / renderer.height, strength, 0.f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    restoreWorldEffect();
    if (sample)
        sample->submitMs += emscripten_get_now() - start;
    return program != nullptr;
}

bool webglRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                           const RealtimeLight *lights, unsigned lightCount,
                           const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows)
{
    if (!renderer.framebuffer)
        return false;
    if (!lightCount)
        return true;

    flushDraws();
    auto *const sample = profile.beginWork();
    double const start = sample ? emscripten_get_now() : 0;
    bool useVoxelIds = false;
    bool const applied = prepareWorldEffect(kAmbientOcclusionWorldStencil, useVoxelIds) &&
                         webglApplyRealtimeLighting(renderer.framebuffer, renderer.effects.vertexArray,
                                                    renderer.width, renderer.height, projection, eyeToWorld, viewport,
                                                    lights, lightCount, shadowVertices, shadowVertexCount, shadows);
    restoreWorldEffect();
    if (sample)
        sample->submitMs += emscripten_get_now() - start;
    return applied;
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
        setVoxelIdOutput(false);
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
    bool const clearVoxelStencil = (mask & GL_STENCIL_BUFFER_BIT) && (state.stencilWriteMask & kAmbientOcclusionVoxelStencil)
                                   && !(stencil & kAmbientOcclusionVoxelStencil);
    bool const fullTarget = !state.scissorTest || (state.scissor[0] <= 0 && state.scissor[1] <= 0
                            && int64_t(state.scissor[0]) + state.scissor[2] >= renderer.width
                            && int64_t(state.scissor[1]) + state.scissor[3] >= renderer.height);
    if (fullTarget && (clearVoxelStencil || ((mask & GL_DEPTH_BUFFER_BIT) && state.depthWrite)))
        renderer.voxelIdsWritten = false;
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
    if (level == 0)
    {
        texture.width = width;
        texture.height = height;
    }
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

bool webglCopyColorToTexture(uint32_t id, int x, int y, int width, int height)
{
    if (!renderer.framebuffer || !id || x < 0 || y < 0 || width <= 0 || height <= 0 ||
        x > renderer.width - width || y > renderer.height - height ||
        width > renderer.maxTextureSize || height > renderer.maxTextureSize)
        return false;

    flushDraws();
    auto const it = renderer.textures.find(id);
    if (it == renderer.textures.end() || it->second.width != width || it->second.height != height)
    {
        webglUploadTexture(id, 0, width, height, nullptr);
        if (glGetError() != GL_NO_ERROR)
        {
            webglDeleteTexture(id);
            return false;
        }
    }
    else
        bindTexture(0, it->second.object);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, x, y, width, height);
    return true;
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
