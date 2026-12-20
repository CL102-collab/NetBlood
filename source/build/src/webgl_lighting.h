// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <GLES3/gl3.h>

struct RealtimeLight;
struct RealtimeShadowVertex;

GLuint webglLinkEffectProgram(const char *vertexSource, const char *fragmentSource, const char *label);
extern const char webglFullscreenVertex[];

bool webglApplyRealtimeLighting(GLuint sceneFramebuffer, GLuint fullscreenVertexArray,
                                int width, int height, const float projection[16], const float eyeToWorld[16],
                                const int viewport[4], const RealtimeLight *lights, unsigned lightCount,
                                const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows);
void webglDestroyRealtimeLighting();
