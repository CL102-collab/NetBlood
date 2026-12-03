#pragma once

#include <stdint.h>

struct PresentationRect
{
    int x, y, width, height;
};

// An empty render size fills the output. Otherwise, center it at its original aspect ratio.
inline PresentationRect videoGetPresentationRect(int outputWidth, int outputHeight, int renderWidth, int renderHeight)
{
    if (outputWidth <= 0 || outputHeight <= 0)
        return {};

    int width = outputWidth;
    int height = outputHeight;
    if (renderWidth > 0 && renderHeight > 0)
    {
        int64_t const scaledWidth = int64_t(outputHeight) * renderWidth;
        int64_t const scaledHeight = int64_t(outputWidth) * renderHeight;
        if (scaledWidth < scaledHeight)
            width = int(scaledWidth / renderHeight);
        else if (scaledHeight < scaledWidth)
            height = int(scaledHeight / renderWidth);
    }

    if (!width)
        width = 1;
    if (!height)
        height = 1;

    return { (outputWidth - width) / 2, (outputHeight - height) / 2, width, height };
}
