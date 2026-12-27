// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "native_renderer.h"

bool webglCreate(SDL_Window *window, int width, int height);
void webglDestroy();
bool webglActive();
bool webglResize(int width, int height);
bool webglPresent();
void webglFinish();
void webglFlush();
bool webglAmbientOcclusion(const float projection[16], const int viewport[4], float radius, float strength, float bias);
bool webglRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                           const RealtimeLight *lights, unsigned lightCount,
                           const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows);
void webglDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state);
void webglClear(uint32_t mask, const float color[4], float depth, uint32_t stencil, const NativeDrawState &state);
void webglUploadTexture(uint32_t texture, int level, int width, int height, const uint8_t *rgba);
void webglUploadTextureRegion(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba);
bool webglCopyColorToTexture(uint32_t texture, int x, int y, int width, int height);
void webglDeleteTexture(uint32_t texture);
bool webglReadPixels(int x, int y, int width, int height, uint8_t *rgba);
const char *webglDeviceName();
int webglMaxTextureSize();
void webglEnableProfiling(unsigned warmupFrames);
