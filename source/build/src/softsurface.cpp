/*
 * softsurface.cpp
 *  An 8-bit rendering surface that scales and blits paletted buffers to an external screen buffer.
 *
 * Copyright © 2018, Alex Dawson. All rights reserved.
 */

#include "softsurface.h"

static uint8_t* buffer;
static vec2_t bufferRes;
static vec2_t destBufferRes;
static uint32_t pPal[256];

// Lookup table to find the source position within a scanline.
static uint16_t* scanPosLookupTable;

static void softsurface_setDestinationResolution(vec2_t resolution)
{
    if (resolution.x != destBufferRes.x)
    {
        scanPosLookupTable = (uint16_t*) Xrealloc(scanPosLookupTable, sizeof(uint16_t) * resolution.x);
        for (int32_t x = 0; x < resolution.x; ++x)
            scanPosLookupTable[x] = (2 * int64_t(x) + 1) * bufferRes.x / (2 * int64_t(resolution.x));
    }

    destBufferRes = resolution;
}

static uint32_t countTrailingZeros(uint32_t u)
{
#if (defined __GNUC__  && __GNUC__>=3) || defined __clang__
    return __builtin_ctz(u);
#elif defined _MSC_VER
    DWORD result;
    _BitScanForward(&result, u);
    return result;
#else
    uint32_t last = u;
    for (; u != 0; last = u, u >>= 1);
    return last;
#endif
}

bool softsurface_initialize(vec2_t bufferResolution,
                            vec2_t destBufferResolution)
{
    if (buffer)
        softsurface_destroy();

    bufferRes = bufferResolution;
    buffer = (uint8_t*) Xmalloc(size_t(bufferRes.x) * bufferRes.y);
    softsurface_setDestinationResolution(destBufferResolution);

    return true;
}

void softsurface_destroy()
{
    if (!buffer)
        return;

    DO_FREE_AND_NULL(buffer);

    DO_FREE_AND_NULL(scanPosLookupTable);

    bufferRes = {};
    destBufferRes = {};
}

void softsurface_setPalette(void* pPalette,
                            uint32_t destRedMask,
                            uint32_t destGreenMask,
                            uint32_t destBlueMask)
{
    if (!buffer)
        return;
    if (!pPalette)
        return;

    uint32_t destRedShift = countTrailingZeros(destRedMask);
    uint32_t destRedLoss = 8 - countTrailingZeros((destRedMask>>destRedShift)+1);
    uint32_t destGreenShift = countTrailingZeros(destGreenMask);
    uint32_t destGreenLoss = 8 - countTrailingZeros((destGreenMask>>destGreenShift)+1);
    uint32_t destBlueShift = countTrailingZeros(destBlueMask);
    uint32_t destBlueLoss = 8 - countTrailingZeros((destBlueMask>>destBlueShift)+1);

    uint8_t* pUI8Palette = (uint8_t*) pPalette;
    for (int i = 0; i < 256; ++i)
    {
        pPal[i] = ((pUI8Palette[sizeof(uint32_t)*i] >> destRedLoss << destRedShift) & destRedMask) |
                  ((pUI8Palette[sizeof(uint32_t)*i+1] >> destGreenLoss << destGreenShift) & destGreenMask) |
                  ((pUI8Palette[sizeof(uint32_t)*i+2] >> destBlueLoss << destBlueShift) & destBlueMask);
    }
}

uint8_t* softsurface_getBuffer()
{
    return buffer;
}

vec2_t softsurface_getBufferResolution()
{
    return bufferRes;
}

vec2_t softsurface_getDestinationBufferResolution()
{
    return destBufferRes;
}

struct SoftSurfacePixel24
{
    uint8_t bytes[3];

    SoftSurfacePixel24& operator=(uint32_t color)
    {
#if B_BIG_ENDIAN
        bytes[0] = color >> 16;
        bytes[1] = color >> 8;
        bytes[2] = color;
#else
        bytes[0] = color;
        bytes[1] = color >> 8;
        bytes[2] = color >> 16;
#endif
        return *this;
    }
};

template <typename Pixel>
static void softsurface_blitBufferInternal(uint8_t* destBuffer, int32_t destPitch)
{
    size_t const rowBytes = sizeof(Pixel) * destBufferRes.x;
    int32_t previousSrcRow = -1;
    for (int32_t y = 0; y < destBufferRes.y; ++y)
    {
        uint8_t* const destRow = destBuffer + size_t(y) * destPitch;
        int32_t const srcRow = (2 * int64_t(y) + 1) * bufferRes.y / (2 * int64_t(destBufferRes.y));
        if (srcRow == previousSrcRow)
        {
            memcpy(destRow, destRow - destPitch, rowBytes);
            continue;
        }

        uint8_t const* const src = buffer + srcRow * bufferRes.x;
        auto* const dest = reinterpret_cast<Pixel*>(destRow);
        for (int32_t x = 0; x < destBufferRes.x; ++x)
            dest[x] = pPal[src[scanPosLookupTable[x]]];
        previousSrcRow = srcRow;
    }
}

void softsurface_blitBuffer(void* destBuffer, uint32_t destBytesPerPixel,
                            int32_t destPitch, vec2_t destResolution)
{
    if (!buffer || !destBuffer || destResolution.x <= 0 || destResolution.y <= 0)
        return;

    softsurface_setDestinationResolution(destResolution);

    switch (destBytesPerPixel)
    {
    case 2:
        softsurface_blitBufferInternal<uint16_t>((uint8_t*) destBuffer, destPitch);
        break;
    case 3:
        softsurface_blitBufferInternal<SoftSurfacePixel24>((uint8_t*) destBuffer, destPitch);
        break;
    case 4:
        softsurface_blitBufferInternal<uint32_t>((uint8_t*) destBuffer, destPitch);
        break;
    }
}
