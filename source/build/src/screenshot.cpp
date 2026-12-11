#include "compat.h"
#include "build.h"
#include "editor.h"

#include "pngwrite.h"

#include "vfs.h"
#include "communityapi.h"
#include <string>

#if defined(RENDERTYPESDL) && defined(USE_OPENGL)
# include "polymost.h"
#endif
#ifdef RENDERTYPESDL
# include "sdlayer.h"
#endif

#include "screenshot.h"

char screenshot_dir[BMAX_PATH] = "screenshots";

//
// screencapture
//

buildvfs_FILE OutputFileCounter::opennextfile(char *fn, char *zeros)
{
    do      // JBF 2004022: So we don't overwrite existing screenshots
    {
        if (count > 9999) return nullptr;

        zeros[0] = ((count/1000)%10)+'0';
        zeros[1] = ((count/100)%10)+'0';
        zeros[2] = ((count/10)%10)+'0';
        zeros[3] = (count%10)+'0';
        if (!buildvfs_exists(fn))
            break;
        count++;
    } while (1);

    return buildvfs_fopen_write(fn);
}

buildvfs_FILE OutputFileCounter::opennextfile_withext(char *fn, const char *ext)
{
    char *dot = strrchr(fn, '.');
    strcpy(dot+1, ext);
    return opennextfile(fn, dot-4);
}

static OutputFileCounter capturecounter;
static std::string pendingScreenshot;

static void screencapture_end(char *fn, buildvfs_FILE * filptr)
{
#ifdef VWSCREENSHOT
    communityapiSendScreenshot(fn);
#endif
    buildvfs_fclose(*filptr);
    OSD_Printf("Saved screenshot to %s\n", fn);
    Xfree(fn);
    capturecounter.count++;
}

# ifdef USE_OPENGL
#  define HICOLOR (videoGetRenderMode() >= REND_POLYMOST && in3dmode())
# else
#  define HICOLOR 0
# endif

static palette_t screenshotPaletteColor(int index, bool inverse)
{
    palette_t color = curpalettefaded[index];
#if defined(RENDERTYPESDL) && defined(USE_OPENGL)
    if (!nogl && bpp == 8)
    {
        // Classic SDL presents the indexed frame through glsurface's color
        // correction shader. Apply the same transform to the captured palette.
        auto const &correction = g_glColorCorrection;
        float const red = color.r / 255.f, green = color.g / 255.f, blue = color.b / 255.f;
        float const luma = red * 0.2126f + green * 0.7152f + blue * 0.0722f;
        float const offset = (1.f - correction.y) * 0.5f + (correction.x - 1.f);
        auto channel = [&](float value) {
            float const saturated = value * correction.z + luma * (1.f - correction.z);
            return uint8_t(Blrintf(255.f * clamp(saturated * correction.y + offset, 0.f, 1.f)));
        };
        color.r = channel(red);
        color.g = channel(green);
        color.b = channel(blue);
    }
#endif
#ifdef RENDERTYPESDL
    if (nogl && bpp == 8 && !offscreenrendering)
        color = videoGetSoftwareScreenshotColor(color);
#endif
    if (inverse)
    {
        color.r = 255 - color.r;
        color.g = 255 - color.g;
        color.b = 255 - color.b;
    }
    return color;
}

static char* getScreenshotPath(const char* filename)
{
    char fn[BMAX_PATH];

    if (screenshot_dir[0] != 0)
    {
        struct Bstat st;
        if (!Bstat(screenshot_dir, &st) && ((st.st_mode & S_IFMT) == S_IFDIR))
            Bsnprintf(fn, sizeof(fn), "%s/%s", screenshot_dir, filename);
        else if (buildvfs_mkdir(screenshot_dir, S_IRWXU) == 0)
        {
#ifndef NDEBUG
            OSD_Printf("Directory \"%s\" created successfully!\n", screenshot_dir);
#endif
            Bsnprintf(fn, sizeof(fn), "%s/%s", screenshot_dir, filename);
        }
        else
        {
            OSD_Printf("Failed to create directory \"%s\", using root.\n", screenshot_dir);
            Bsnprintf(fn, sizeof(fn), "%s", filename);
        }
    }
    else
        Bsnprintf(fn, sizeof(fn), "%s", filename);

    char* ret = Xstrdup(fn);

    return ret;
}

#ifdef USE_OPENGL
static void readScreenshotRGB(uint8_t *image, bool readClassicViewport)
{
    GLint viewport[] = { 0, 0, xdim, ydim };
    if (readClassicViewport)
    {
        glGetIntegerv(GL_VIEWPORT, viewport);
        if (viewport[2] <= 0 || viewport[3] <= 0)
        {
            viewport[0] = viewport[1] = 0;
            viewport[2] = xdim;
            viewport[3] = ydim;
        }
    }

    GLint oldAlignment;
    glGetIntegerv(GL_PACK_ALIGNMENT, &oldAlignment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
#ifndef EDUKE32_GLES
    GLint oldRowLength;
    glGetIntegerv(GL_PACK_ROW_LENGTH, &oldRowLength);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
#endif

    int const width = viewport[2], height = viewport[3];
    bool const scaled = width != xdim || height != ydim;
    auto *const pixels = scaled ? (uint8_t *) Xmalloc(size_t(width) * height * 3) : image;
    glReadPixels(viewport[0], viewport[1], width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_PACK_ALIGNMENT, oldAlignment);
#ifndef EDUKE32_GLES
    glPixelStorei(GL_PACK_ROW_LENGTH, oldRowLength);
#endif

    if (scaled)
    {
        // Classic presents directly to the drawable. Keep the saved image at
        // the render size, sampling inside the displayed game viewport.
        for (int y = 0; y < ydim; ++y)
        {
            int const srcY = (2 * y + 1) * height / (2 * ydim);
            for (int x = 0; x < xdim; ++x)
            {
                int const srcX = (2 * x + 1) * width / (2 * xdim);
                Bmemcpy(image + (y * xdim + x) * 3, pixels + (srcY * width + srcX) * 3, 3);
            }
        }
        Xfree(pixels);
    }
}
#endif

static int captureScreenshot(const char *filename, char inverseit, bool readClassicViewport)
{
    char* fn = getScreenshotPath(filename);
    buildvfs_FILE fp = capturecounter.opennextfile_withext(fn, "png");

    if (fp == nullptr)
    {
        Xfree(fn);
        return -1;
    }

    bool const trueColor = HICOLOR || readClassicViewport;
    uint8_t * const imgBuf = (uint8_t *) Xmalloc(size_t(xdim) * ydim * (trueColor ? 3 : 1));

    videoBeginDrawing(); //{{{

#ifdef USE_OPENGL
    if (trueColor)
    {
        readScreenshotRGB(imgBuf, readClassicViewport);
        int const bytesPerLine = xdim * 3;

        if (inverseit)
        {
            for (int i=0, j = ydim * bytesPerLine; i<j; i+=3)
                swapchar(&imgBuf[i], &imgBuf[i+2]);
        }

        // flip rows
        uint8_t* rowBuf = (uint8_t *) Xmalloc(bytesPerLine);

        for (int i = 0, numRows = ydim >> 1; i < numRows; ++i)
        {
            Bmemcpy(rowBuf, imgBuf + i * bytesPerLine, bytesPerLine);
            Bmemcpy(imgBuf + i * bytesPerLine, imgBuf + (ydim - i - 1) * bytesPerLine, bytesPerLine);
            Bmemcpy(imgBuf + (ydim - i - 1) * bytesPerLine, rowBuf, bytesPerLine);
        }

        Xfree(rowBuf);
    }
    else
#endif
    {
        struct {
            uint8_t r, g, b;
        } palette[256];

        for (int i = 0; i < 256; ++i)
        {
            auto const color = screenshotPaletteColor(i, inverseit);
            palette[i] = { color.r, color.g, color.b };
        }

        png_set_pal((uint8_t *)palette, 256);

        for (int i = 0; i < ydim; ++i)
            Bmemcpy(imgBuf + i * xdim, (uint8_t *)frameplace + ylookup[i], xdim);
    }

    videoEndDrawing(); //}}}

    png_set_text("Software", osd->version.buf);
    png_write(fp, xdim, ydim, trueColor ? PNG_TRUECOLOR : PNG_INDEXED, imgBuf);
    Xfree(imgBuf);
    screencapture_end(fn, &fp);

    return 0;
}

int videoCaptureScreen(const char *filename, char inverseit)
{
    return captureScreenshot(filename, inverseit, false);
}

void videoRequestScreenshot(const char* filename)
{
    if (in3dmode() && !offscreenrendering)
        pendingScreenshot = filename;
    else
        videoCaptureScreen(filename, 0);
}

void videoCapturePendingScreenshot(bool readClassicViewport)
{
    if (pendingScreenshot.empty() || !in3dmode() || offscreenrendering)
        return;

    std::string filename;
    filename.swap(pendingScreenshot);
    captureScreenshot(filename.c_str(), 0, readClassicViewport);
}

int videoCaptureScreenTGA(const char *filename, char inverseit)
{
    int32_t i;
    char head[18] = { 0,1,1,0,0,0,1,24,0,0,0,0,0/*wlo*/,0/*whi*/,0/*hlo*/,0/*hhi*/,8,0 };
    //char palette[4*256];
    char* fn = getScreenshotPath(filename);

    buildvfs_FILE fil = capturecounter.opennextfile_withext(fn, "tga");
    if (fil == nullptr)
    {
        Xfree(fn);
        return -1;
    }

#ifdef USE_OPENGL
    if (HICOLOR)
    {
        head[1] = 0;    // no colourmap
        head[2] = 2;    // uncompressed truecolour
        head[3] = 0;    // (low) first colourmap index
        head[4] = 0;    // (high) first colourmap index
        head[5] = 0;    // (low) number colourmap entries
        head[6] = 0;    // (high) number colourmap entries
        head[7] = 0;    // colourmap entry size
        head[16] = 24;  // 24 bits per pixel
    }
#endif

    head[12] = xdim & 0xff;
    head[13] = (xdim >> 8) & 0xff;
    head[14] = ydim & 0xff;
    head[15] = (ydim >> 8) & 0xff;

    buildvfs_fwrite(head, 18, 1, fil);

    // palette first
#ifdef USE_OPENGL
    if (!HICOLOR)
#endif
    {
        for (i = 0; i < 256; ++i)
        {
            auto const color = screenshotPaletteColor(i, inverseit);
            buildvfs_fputc(color.b, fil);
            buildvfs_fputc(color.g, fil);
            buildvfs_fputc(color.r, fil);
        }
    }

    videoBeginDrawing(); //{{{

# ifdef USE_OPENGL
    if (HICOLOR)
    {
        // 24bit
        int const size = xdim * ydim * 3;
        uint8_t *inversebuf = (uint8_t *) Xmalloc(size);

        readScreenshotRGB(inversebuf, false);

        for (i = 0; i < size; i += 3)
            swapchar(&inversebuf[i], &inversebuf[i + 2]);

        buildvfs_fwrite(inversebuf, xdim*ydim, 3, fil);
        Xfree(inversebuf);
    }
    else
# endif
    {
        char * const ptr = (char *) frameplace;

        for (i = ydim-1; i >= 0; i--)
            buildvfs_fwrite(ptr + i * bytesperline, xdim, 1, fil);
    }

    videoEndDrawing();   //}}}

    screencapture_end(fn, &fil);

    return 0;
}
#undef HICOLOR
