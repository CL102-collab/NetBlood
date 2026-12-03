/*
 * softsurface.h
 *  An 8-bit rendering surface that scales and blits paletted buffers to an external screen buffer.
 *
 * Copyright © 2018, Alex Dawson. All rights reserved.
 */

#ifndef SOFTSURFACE_H_
#define SOFTSURFACE_H_

#include "compat.h"

// Initialize the softsurface with the software renderer's buffer resolution
// and the initial size of the destination rectangle.
// If a surface already exists, softsurface_destroy() will be automatically called before re-initializing.
// Returns whether or not the softsurface could be successfully initialized.
bool softsurface_initialize(vec2_t bufferResolution,
                            vec2_t destBufferResolution);

// Destroy an existing surface.
void softsurface_destroy();

// Sets the palette to contain the RGBA byte buffer pointed to by pPalette.
// destRedMask/destGreenMask/destBlueMask mask the bits that represent each colour component in the destination buffer's pixel format.
// If the surface is not initialized, the function returns immediately.
void softsurface_setPalette(void* pPalette,
                            uint32_t destRedMask,
                            uint32_t destGreenMask,
                            uint32_t destBlueMask);

// Returns a pointer to the start of the surface's 8-bit pixel buffer
// Returns NULL if the surface is not initialized.
uint8_t* softsurface_getBuffer();

// Returns the resolution of the surface's buffer
vec2_t softsurface_getBufferResolution();

// Returns the resolution of the destination buffer
vec2_t softsurface_getDestinationBufferResolution();

// Blit the surface's pixel buffer to the destination buffer using the palette set with softsurface_setPalette().
// If the surface is not initialized, the function returns immediately.
void softsurface_blitBuffer(void* destBuffer, uint32_t destBytesPerPixel,
                            int32_t destPitch, vec2_t destResolution);

#endif /* SOFTSURFACE_H_ */
