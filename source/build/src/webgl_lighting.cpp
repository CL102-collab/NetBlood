// SPDX-License-Identifier: GPL-2.0-only
#ifdef USE_WEBGL

#include "webgl_lighting.h"
#include "realtime_lighting.h"

#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>

extern char const *ambient_occlusion;
extern char const *realtime_lighting;

namespace
{
constexpr int kShadowFaceSize = 256;
constexpr int kShadowFaces = 6;
constexpr GLint kSceneDepthUnit = 5;
constexpr GLint kShadowAtlasUnit = 7;
static_assert(kMaxRealtimeLights == 8, "Keep the WebGL lighting uniforms in sync");

struct LightingResources
{
    GLuint program = 0;
    GLint projection = -1, depth = -1, viewport = -1, target = -1;
    GLint eyeToWorld = -1, params = -1, positions = -1, colors = -1;
    GLuint shadowProgram = 0, shadowFramebuffer = 0, shadowAtlas = 0;
    GLuint shadowVertexArray = 0, shadowVertexBuffer = 0;
    GLint shadowLight = -1, shadowFace = -1;
    bool failed = false;
};

LightingResources lighting;

bool createPrograms()
{
    if (lighting.program && lighting.shadowProgram)
        return true;

    std::string fragment =
        "#version 300 es\n"
        "precision highp float; precision highp int;\n"
        "uniform highp sampler2D u_depth, s_shadow;\n"
        "uniform vec4 u_aoProjection, u_aoDepth, u_aoViewport, u_aoTarget;\n"
        "uniform mat4 u_eyeToWorld;\n"
        "uniform vec4 u_lightParams, u_lightPositionRadius[8], u_lightColor[8];\n"
        "layout(location = 0) out vec4 fragColor;\n"
        "#define AO_DEPTH(uv) texture(u_depth, uv).r\n"
        "#define LIGHTING_SHADOW(uv) texture(s_shadow, uv).r\n"
        "#define LIGHT_POSITION(i) u_lightPositionRadius[i]\n"
        "#define LIGHT_COLOR(i) u_lightColor[i]\n";
    fragment += ambient_occlusion;
    fragment += '\n';
    fragment += realtime_lighting;
    fragment += "\nvoid main() { fragColor = vec4(realtimeLighting(gl_FragCoord.xy), 0.0); }\n";
    lighting.program = webglLinkEffectProgram(webglFullscreenVertex, fragment.c_str(), "realtime lighting");
    if (!lighting.program)
        return false;

    // Both the scene and atlas use WebGL's bottom-left framebuffer origin.
    // Match the shared shader's six face orientations and store radial depth.
    lighting.shadowProgram = webglLinkEffectProgram(
        "#version 300 es\n"
        "precision highp float; precision highp int;\n"
        "layout(location = 0) in vec3 a_position;\n"
        "uniform vec4 u_light; uniform int u_face; out vec3 v_lightPosition;\n"
        "void main() {\n"
        " vec3 p = a_position - u_light.xyz; v_lightPosition = p; vec3 face;\n"
        " if (u_face == 0) face = vec3(-p.z, -p.y, p.x);\n"
        " else if (u_face == 1) face = vec3(p.z, -p.y, -p.x);\n"
        " else if (u_face == 2) face = vec3(p.x, p.z, p.y);\n"
        " else if (u_face == 3) face = vec3(p.x, -p.z, -p.y);\n"
        " else if (u_face == 4) face = vec3(p.x, -p.y, p.z);\n"
        " else face = vec3(-p.x, -p.y, -p.z);\n"
        " float nearPlane = max(0.001, u_light.w / 4096.0);\n"
        " float z = u_light.w * (face.z - nearPlane) / (u_light.w - nearPlane);\n"
        " gl_Position = vec4(face.xy, 2.0 * z - face.z, face.z);\n"
        "}\n",
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform vec4 u_light; in vec3 v_lightPosition;\n"
        "void main() { gl_FragDepth = min(length(v_lightPosition) / u_light.w, 1.0); }\n",
        "shadow atlas");
    if (!lighting.shadowProgram)
        return false;

    lighting.projection = glGetUniformLocation(lighting.program, "u_aoProjection");
    lighting.depth = glGetUniformLocation(lighting.program, "u_aoDepth");
    lighting.viewport = glGetUniformLocation(lighting.program, "u_aoViewport");
    lighting.target = glGetUniformLocation(lighting.program, "u_aoTarget");
    lighting.eyeToWorld = glGetUniformLocation(lighting.program, "u_eyeToWorld");
    lighting.params = glGetUniformLocation(lighting.program, "u_lightParams");
    lighting.positions = glGetUniformLocation(lighting.program, "u_lightPositionRadius[0]");
    lighting.colors = glGetUniformLocation(lighting.program, "u_lightColor[0]");
    lighting.shadowLight = glGetUniformLocation(lighting.shadowProgram, "u_light");
    lighting.shadowFace = glGetUniformLocation(lighting.shadowProgram, "u_face");
    glUseProgram(lighting.program);
    glUniform1i(glGetUniformLocation(lighting.program, "u_depth"), kSceneDepthUnit);
    glUniform1i(glGetUniformLocation(lighting.program, "s_shadow"), kShadowAtlasUnit);
    return true;
}

bool createShadowAtlas()
{
    if (lighting.shadowAtlas)
        return true;

    glGenTextures(1, &lighting.shadowAtlas);
    glBindTexture(GL_TEXTURE_2D, lighting.shadowAtlas);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, kShadowFaceSize * kMaxRealtimeLights, kShadowFaceSize * kShadowFaces);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &lighting.shadowFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, lighting.shadowFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, lighting.shadowAtlas, 0);
    GLenum const none = GL_NONE;
    glDrawBuffers(1, &none);
    glReadBuffer(GL_NONE);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;

    glGenVertexArrays(1, &lighting.shadowVertexArray);
    glGenBuffers(1, &lighting.shadowVertexBuffer);
    glBindVertexArray(lighting.shadowVertexArray);
    glBindBuffer(GL_ARRAY_BUFFER, lighting.shadowVertexBuffer);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(RealtimeShadowVertex), nullptr);
    return lighting.shadowVertexArray && lighting.shadowVertexBuffer;
}

void drawShadowAtlas(const RealtimeLight *lights, unsigned lightCount,
                     const RealtimeShadowVertex *vertices, unsigned vertexCount)
{
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, lighting.shadowFramebuffer);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glEnable(GL_DEPTH_TEST);
    glDepthRangef(0.f, 1.f);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LEQUAL);
    glClearDepthf(1.f);
    glClear(GL_DEPTH_BUFFER_BIT);
    if (!vertexCount)
        return;

    glBindVertexArray(lighting.shadowVertexArray);
    glBindBuffer(GL_ARRAY_BUFFER, lighting.shadowVertexBuffer);
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(size_t(vertexCount) * sizeof(*vertices)), vertices, GL_STREAM_DRAW);
    glUseProgram(lighting.shadowProgram);
    glEnable(GL_SCISSOR_TEST);
    for (unsigned light = 0; light < lightCount; ++light)
    {
        glUniform4fv(lighting.shadowLight, 1, lights[light].positionRadius);
        for (int face = 0; face < kShadowFaces; ++face)
        {
            glUniform1i(lighting.shadowFace, face);
            glViewport(light * kShadowFaceSize, face * kShadowFaceSize, kShadowFaceSize, kShadowFaceSize);
            glScissor(light * kShadowFaceSize, face * kShadowFaceSize, kShadowFaceSize, kShadowFaceSize);
            glDrawArrays(GL_TRIANGLES, 0, GLsizei(vertexCount));
        }
    }
}
} // namespace

bool webglApplyRealtimeLighting(GLuint sceneFramebuffer, GLuint fullscreenVertexArray,
                                int width, int height, const float projection[16], const float eyeToWorld[16],
                                const int viewport[4], const RealtimeLight *lights, unsigned lightCount,
                                const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows)
{
    if (!lightCount)
        return true;
    if (lighting.failed || !projection || !eyeToWorld || !viewport || !lights || lightCount > kMaxRealtimeLights)
        return false;
    if (shadows && (shadowVertexCount % 3 || (shadowVertexCount && !shadowVertices) ||
                    shadowVertexCount > size_t(std::numeric_limits<GLsizeiptr>::max()) / sizeof(*shadowVertices)))
        return false;
    for (unsigned i = 0; i < 16; ++i)
        if (!std::isfinite(projection[i]) || !std::isfinite(eyeToWorld[i]))
            return false;
    for (unsigned i = 0; i < lightCount; ++i)
    {
        for (unsigned component = 0; component < 4; ++component)
            if (!std::isfinite(lights[i].positionRadius[component]) || !std::isfinite(lights[i].color[component]) ||
                lights[i].color[component] < 0.f)
                return false;
        if (lights[i].positionRadius[3] <= 0.001f)
            return false;
    }
    if (projection[0] <= 0.f || projection[5] <= 0.f ||
        std::fabs(projection[11] - 1.f) > 0.00001f || std::fabs(projection[15]) > 0.00001f)
        return false;

    int64_t const left = std::max<int64_t>(0, viewport[0]);
    int64_t const bottom = std::max<int64_t>(0, viewport[1]);
    int64_t const right = std::min<int64_t>(width, int64_t(viewport[0]) + viewport[2]);
    int64_t const top = std::min<int64_t>(height, int64_t(viewport[1]) + viewport[3]);
    if (right <= left || top <= bottom)
        return true;

    glActiveTexture(GL_TEXTURE0 + kShadowAtlasUnit);
    glBindSampler(kShadowAtlasUnit, 0);
    bool const programsReady = createPrograms();
    if (!programsReady || !createShadowAtlas())
    {
        char const *reason = programsReady ? "unable to create the shadow depth atlas" : SDL_GetError();
        std::fprintf(stderr, "WebGL: realtime lighting is unavailable: %s.\n", reason);
        webglDestroyRealtimeLighting();
        lighting.failed = true;
        return false;
    }

    if (shadows)
        drawShadowAtlas(lights, lightCount, shadowVertices, shadowVertexCount);

    glBindFramebuffer(GL_FRAMEBUFFER, sceneFramebuffer);
    glBindVertexArray(fullscreenVertexArray);
    glBindTexture(GL_TEXTURE_2D, lighting.shadowAtlas);
    glViewport(0, 0, width, height);
    glUseProgram(lighting.program);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_DST_COLOR, GL_ONE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(GLint(left), GLint(bottom), GLsizei(right - left), GLsizei(top - bottom));
    glUniform4f(lighting.projection, projection[0], projection[5], projection[8], projection[9]);
    glUniform4f(lighting.depth, projection[10], projection[14], 0.f, 0.f);
    glUniform4f(lighting.viewport, float(viewport[0]), float(viewport[1]), float(viewport[2]), float(viewport[3]));
    glUniform4f(lighting.target, 1.f / width, 1.f / height, 0.f, 0.f);
    glUniformMatrix4fv(lighting.eyeToWorld, 1, GL_FALSE, eyeToWorld);
    glUniform4f(lighting.params, float(lightCount), shadows ? 1.f : 0.f, float(kShadowFaceSize), float(kMaxRealtimeLights));
    float positions[kMaxRealtimeLights][4], colors[kMaxRealtimeLights][4];
    for (unsigned i = 0; i < lightCount; ++i)
    {
        std::copy_n(lights[i].positionRadius, 4, positions[i]);
        std::copy_n(lights[i].color, 4, colors[i]);
    }
    glUniform4fv(lighting.positions, lightCount, positions[0]);
    glUniform4fv(lighting.colors, lightCount, colors[0]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    return true;
}

void webglDestroyRealtimeLighting()
{
    glDeleteProgram(lighting.program);
    glDeleteProgram(lighting.shadowProgram);
    glDeleteFramebuffers(1, &lighting.shadowFramebuffer);
    glDeleteTextures(1, &lighting.shadowAtlas);
    glDeleteVertexArrays(1, &lighting.shadowVertexArray);
    glDeleteBuffers(1, &lighting.shadowVertexBuffer);
    lighting = {};
}

#endif
