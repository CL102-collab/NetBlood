// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "native_renderer.h"

void webgpuRequest();
bool webgpuRequested();
bool webgpuCreate(int width, int height);
void webgpuDestroy();
bool webgpuActive();
bool webgpuResize(int width, int height);
bool webgpuPresent();
void webgpuFinish();
void webgpuFlush();
bool webgpuAmbientOcclusion(const float projection[16], const int viewport[4], float radius, float strength, float bias);
bool webgpuRealtimeLighting(const float projection[16], const float eyeToWorld[16], const int viewport[4],
                            const RealtimeLight *lights, unsigned lightCount,
                            const RealtimeShadowVertex *shadowVertices, unsigned shadowVertexCount, bool shadows);
void webgpuDraw(const NativeVertex *vertices, unsigned count, const NativeDrawState &state);
void webgpuClear(uint32_t mask, const float color[4], float depth, uint32_t stencil, const NativeDrawState &state);
void webgpuUploadTexture(uint32_t texture, int level, int width, int height, const uint8_t *rgba);
void webgpuUploadTextureRegion(uint32_t texture, int level, int x, int y, int width, int height, const uint8_t *rgba);
bool webgpuCopyColorToTexture(uint32_t texture, int x, int y, int width, int height);
void webgpuDeleteTexture(uint32_t texture);
bool webgpuReadPixels(int x, int y, int width, int height, uint8_t *rgba);
int webgpuMaxTextureSize();
