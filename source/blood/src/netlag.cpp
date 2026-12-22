// NBlood network diagnostics. Copyright (C) 2026 NBlood contributors.
// SPDX-License-Identifier: GPL-2.0-only
// Graph semantics follow Quake III Arena's CG_DrawLagometer (id Software,
// GPL-2.0): https://github.com/id-Software/Quake-III-Arena/blob/master/code/cgame/cg_draw.c
// Shared by NBlood and Rednukem.
#include "netlag.h"

#include <algorithm>
#include <cstdio>

#ifndef NETLAG_NO_DRAW
#include "build.h"
#include "polymost.h"
#include "timer.h"
#include <vector>
#endif

int32_t gNetLagometer = 1;

namespace
{
NetLagHistory gHistory;
constexpr unsigned kMask = kNetLagSamples - 1;
constexpr unsigned kDefaultSnapshotIntervalMs = 50;
uint32_t gLastSnapshotTick = 0;
unsigned gSnapshotIntervalMs = kDefaultSnapshotIntervalMs;

void AddSnapshot(int ping, bool delayed)
{
    auto &sample = gHistory.snapshots[gHistory.snapshotCount++ & kMask];
    sample.pingMs = ping;
    sample.rateDelayed = delayed;
}

#ifndef NETLAG_NO_DRAW
palette_t Color(int red, int green, int blue)
{
    // drawlinergb uses RGB on hardware renderers and p.f on the palette renderer.
    int best = 0, distance = 0x7fffffff;
    for (int index = 0; index < 256; ++index)
    {
        int const r = int(uint8_t(curpalette[index].r)) - red;
        int const g = int(uint8_t(curpalette[index].g)) - green;
        int const b = int(uint8_t(curpalette[index].b)) - blue;
        int const candidate = r * r + g * g + b * b;
        if (candidate < distance) distance = candidate, best = index;
    }
    return {char(red), char(green), char(blue), char(best)};
}

void Line(int x, int y1, int y2, palette_t color)
{
    // Build coordinates are 20.12 fixed point. A nonzero segment also survives
    // the GL/Vulkan line rasterizer when a sample is less than one pixel high.
    if (y2 > y1) drawlinergb(x << 12, y1 << 12, x << 12, y2 << 12, color);
}

void DrawBackground(int x, int y, int width, int height)
{
    constexpr int dark = 16;
    constexpr int opacity = 30;
#ifdef USE_OPENGL
    if (videoGetRenderMode() >= REND_POLYMOST)
    {
        polymostSet2dView();
        buildgl_setDisabled(GL_ALPHA_TEST);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        buildgl_setEnabled(GL_BLEND);
        polymost_useColorOnly(true);
        glColor4f(dark / 255.f, dark / 255.f, dark / 255.f, opacity / 100.f);
        glRecti(x, y, x + width, y + height);
        polymost_useColorOnly(false);
        return;
    }
#endif

    // The classic framebuffer stores palette indices. Blend in RGB, then
    // pick the nearest entry in the active palette (including underwater).
    static palette_t previousPalette[256];
    static uint8_t shaded[256];
    static bool valid = false;
    if (!valid || Bmemcmp(previousPalette, curpalette, sizeof(previousPalette)) != 0)
    {
        Bmemcpy(previousPalette, curpalette, sizeof(previousPalette));
        for (int i = 0; i < 256; ++i)
        {
            auto const blend = [=](uint8_t channel) { return ((100 - opacity) * channel + opacity * dark + 50) / 100; };
            const int r = blend(curpalette[i].r), g = blend(curpalette[i].g), b = blend(curpalette[i].b);
            int best = 0, distance = INT32_MAX;
            for (int j = 0; j < 256; ++j)
            {
                const int dr = r - uint8_t(curpalette[j].r);
                const int dg = g - uint8_t(curpalette[j].g);
                const int db = b - uint8_t(curpalette[j].b);
                const int candidate = dr * dr + dg * dg + db * db;
                if (candidate < distance) distance = candidate, best = j;
            }
            shaded[i] = uint8_t(best);
        }
        valid = true;
    }

    const int right = std::min(x + width, int(xdim)), bottom = std::min(y + height, int(ydim));
    videoBeginDrawing();
    for (int row = y; row < bottom; ++row)
    {
        auto *const pixels = reinterpret_cast<uint8_t *>(frameplace + ylookup[row]);
        for (int column = x; column < right; ++column)
            pixels[column] = shaded[pixels[column]];
    }
    videoEndDrawing();
}
#endif
} // namespace

void netLagReset()
{
    gHistory = NetLagHistory{};
    gLastSnapshotTick = 0;
    gSnapshotIntervalMs = kDefaultSnapshotIntervalMs;
}

void netLagFrame(int timingOffsetMs)
{
    gHistory.frameMs[gHistory.frameCount++ & kMask] = std::max(-60000, std::min(60000, timingOffsetMs));
}

void netLagometerSnapshot(int pingMs, int dropped, bool rateDelayed, uint32_t serverTick, unsigned serverTickRate)
{
    uint32_t const tickDelta = serverTick - gLastSnapshotTick;
    if (serverTickRate && gHistory.active && tickDelta && tickDelta < 0x80000000u)
    {
        uint64_t const snapshots = uint64_t(std::max(0, dropped)) + 1;
        uint64_t const intervalMs = uint64_t(tickDelta) * 1000 / (serverTickRate * snapshots);
        gSnapshotIntervalMs = unsigned(std::max<uint64_t>(1, std::min<uint64_t>(1000, intervalMs)));
    }
    gLastSnapshotTick = serverTick;
    // A hostile or stale sequence gap cannot turn a diagnostics update into an
    // unbounded loop. Only the last history window can be drawn in any case.
    int const visibleDrops = std::max(0, std::min(int(kNetLagSamples), dropped));
    for (int i = 0; i < visibleDrops; ++i) AddSnapshot(-1, false);
    AddSnapshot(std::max(0, std::min(60000, pingMs)), rateDelayed);
    netLagometerDisconnect(false);
    gHistory.active = true;
}

void netLagometerSnapshotAge(uint32_t ageMs)
{
    gHistory.interrupted = gHistory.active && ageMs > std::max(1000u, 2 * gSnapshotIntervalMs);
    // Show missed updates during a stall. When a snapshot arrives, its
    // sequence gap replaces these estimates with the actual loss count.
    gHistory.missingSnapshots = gHistory.interrupted ? std::min(kNetLagSamples, ageMs / gSnapshotIntervalMs) : 0;
}

void netLagometerCommandAck(unsigned pending) { gHistory.pendingCommands = pending; }
void netLagometerDisconnect(bool interrupted)
{
    gHistory.interrupted = interrupted;
    if (!interrupted) gHistory.missingSnapshots = 0;
}
const NetLagHistory &netLagHistory() { return gHistory; }

void netLagDraw(int playerHudHeight)
{
#ifdef NETLAG_NO_DRAW
    (void)playerHudHeight;
#else
    if (!gHistory.active || xdim < 160 || ydim < 100) return;
    if (gNetLagometer)
    {
        int const scale = std::max(1, ydim / 400);
        int const width = 64 * scale;
        // The blue team flag starts near y=70 in the 320x200 HUD. Anchor
        // the graph above it, independently of the size of the 3D viewport.
        int const bottom = ydim * 66 / 200;
        // Fit the graph and its label below the player-name rows.
        int const top = std::max(ydim / 10, playerHudHeight);
        int const height = std::min(48 * scale, std::max(4, bottom - top - 10));
        int const x = std::max(2, xdim - width - 8 * scale);
        int const y = bottom - height;
        int const mid = y + height / 4;
        int const frameRange = height / 4;
        int const pingRange = height / 2;
        palette_t const blue = Color(64, 128, 255);
        palette_t const yellow = Color(255, 224, 32);
        palette_t const green = Color(32, 224, 64);
        palette_t const red = Color(255, 32, 32);
        uint64_t const frameCount = std::min<uint64_t>(gHistory.frameCount, kNetLagSamples);
        unsigned const missingSnapshots = gHistory.missingSnapshots;
        uint64_t const recordedCount = std::min<uint64_t>(gHistory.snapshotCount, kNetLagSamples - missingSnapshots);
        uint64_t const snapshotCount = recordedCount + missingSnapshots;
        DrawBackground(x, y, width, height);
        // This is a full-screen HUD element, like the flags. Give the line
        // primitives full-screen clipping, including software column bounds.
        int32_t const oldWx1 = wx1, oldWy1 = wy1, oldWx2 = wx2, oldWy2 = wy2;
        auto const oldUpper = startumost, oldLower = startdmost;
        static std::vector<int16_t> upperClip, lowerClip;
        if (upperClip.size() != static_cast<size_t>(xdim))
            upperClip.assign(xdim, 0);
        if (lowerClip.size() != static_cast<size_t>(xdim) || lowerClip.front() != ydim)
            lowerClip.assign(xdim, ydim);
        wx1 = wy1 = 0;
        wx2 = xdim * 4096; wy2 = ydim * 4096;
        startumost = upperClip.data(); startdmost = lowerClip.data();
        for (int column = 0; column < width; ++column)
        {
            int const at = x + width - column - 1;
            unsigned const age = unsigned(column / scale);
            if (age < frameCount)
            {
                int const sample = gHistory.frameMs[(gHistory.frameCount - 1 - age) & kMask];
                if (sample)
                {
                    int const magnitude = sample < 0 ? -sample : sample;
                    int const pixels = std::max(1, std::min(frameRange, magnitude * frameRange / 300));
                    if (sample > 0) Line(at, mid - pixels, mid, yellow);
                    else Line(at, mid, mid + pixels, blue);
                }
            }
            if (age < snapshotCount)
            {
                auto const sample = age < missingSnapshots ? NetLagSample{-1, false}
                    : gHistory.snapshots[(gHistory.snapshotCount - 1 - (age - missingSnapshots)) & kMask];
                int const pixels = sample.pingMs < 0 ? pingRange
                    : std::max(1, std::min(pingRange, sample.pingMs * pingRange / 900));
                Line(at, y + height - pixels, y + height,
                    sample.pingMs < 0 ? red : sample.rateDelayed ? yellow : green);
            }
        }
        wx1 = oldWx1; wy1 = oldWy1; wx2 = oldWx2; wy2 = oldWy2;
        startumost = oldUpper; startdmost = oldLower;
        int lost = int(missingSnapshots);
        for (uint64_t age = 0; age < recordedCount; ++age)
        {
            auto const &sample = gHistory.snapshots[(gHistory.snapshotCount - 1 - age) & kMask];
            if (sample.pingMs < 0) ++lost;
        }
        int const ping = gHistory.snapshotCount ? gHistory.snapshots[(gHistory.snapshotCount - 1) & kMask].pingMs : 0;
        char label[64];
        std::snprintf(label, sizeof(label), "%d ms %d%%", ping,
            snapshotCount ? lost * 100 / int(snapshotCount) : 0);
        // The small font covers four pixels per character and starts one
        // pixel to the left of its origin in the classic renderer.
        DrawBackground(x - 1, y - 9, 4 * int(Bstrlen(label)) + 1, 8);
        printext256(x, y - 9, whitecol, -1, label, 1);
    }
    // Match Quake III's disconnect notice even when the graph is disabled.
    if (gHistory.interrupted && !(timerGetTicks() & 512))
    {
        const char *text = "CONNECTION INTERRUPTED";
        int const x = std::max(windowxy1.x, (xdim - 22 * 8) / 2);
        printext256(x, std::max(windowxy1.y + 8, ydim / 4), redcol, blackcol, text, 0);
    }
#endif
}
