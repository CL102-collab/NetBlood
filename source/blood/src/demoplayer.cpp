#include "demoplayer.h"

#include "blood.h"
#include "colmatch.h"
#include "control.h"
#include "demo.h"
#include "function.h"
#include "gamemenu.h"
#include "network.h"
#include "osd.h"
#include "view.h"

#include <algorithm>
#include <string>
#include <utility>

namespace BloodDemoPlayer
{
namespace
{
enum class Source { Idle, Input, Packet };
enum Control { Open, HideUi, Close, Timeline, Rewind, BackTick, PlayPause, NextTick, View, FirstSpeed };

struct Bounds
{
    int x, y, width, height;

    int center() const { return x + width / 2; }
    bool contains(vec2_t const &point) const
    {
        return !gGameMenuMgr.MouseOutsideBounds(&point, x << 16, y << 16, width << 16, height << 16);
    }
};

struct Button
{
    const char *label;
    Bounds bounds;
    int row;
    int speed = 0;
};

constexpr Button buttons[] = {
    { "OPEN",       { 20,  12, 52, 20 }, 0 },
    { "HIDE UI",    {248,  12, 52, 20 }, 0 },
    { "CLOSE",      {248,  36, 52, 18 }, 1 },
    { nullptr,     { 70, 136,180, 14 }, 2 },
    { "REWIND",     { 24, 153, 50, 17 }, 3 },
    { "-1 TICK",    { 79, 153, 50, 17 }, 3 },
    { nullptr,     {134, 153, 51, 17 }, 3 },
    { "+1 TICK",    {190, 153, 50, 17 }, 3 },
    { nullptr,     {245, 153, 51, 17 }, 3 },
    { "0.25X",      { 70, 176, 30, 17 }, 4, 25 },
    { "0.5X",       {103, 176, 29, 17 }, 4, 50 },
    { "1X",         {135, 176, 29, 17 }, 4, 100 },
    { "1.25X",      {167, 176, 30, 17 }, 4, 125 },
    { "1.5X",       {200, 176, 29, 17 }, 4, 150 },
    { "2X",         {232, 176, 29, 17 }, 4, 200 },
    { "3X",         {264, 176, 32, 17 }, 4, 300 },
};

constexpr const char *cameraLabels[] = { "1ST PERSON", "DEMO CAM", "3RD PERSON" };

struct Playback
{
    uint64_t position = 0, duration = 0;
    uint32_t tickRate = kTicsPerSec;
    int speed = 100;
    bool paused = true, seeking = false, active = false;
    std::string error;
};

CGameMenu toolbarMenu;
CGameMenu browserMenu;
char browserPath[BMAX_PATH];
std::string pendingPath, selectedFile, errorMessage;
Source source = Source::Idle;
Camera selectedCamera = Camera::FirstPerson;
int focus = Open;
bool hidden = false;
bool mapOverlay = false;

Camera nextCamera()
{
    return Camera((int(selectedCamera) + 1) % ARRAY_SIZE(cameraLabels));
}

bool demoFile(const char *name)
{
    auto const extension = Bstrrchr(name, '.');
    return extension && (!Bstrcasecmp(extension, ".dem") || (netIsPacketDemoExtension(extension) && netCanPlayPacketDemos()));
}

void fileSelected()
{
    pendingPath = browserPath;
    auto const slash = Bstrrchr(browserPath, '/');
    if (slash)
        slash[1] = '\0';
}

CGameMenuItemTitle browserTitle("OPEN DEMO", 1, 160, 20, 2038);
CGameMenuFileSelect browserFiles("", 3, 0, 0, 0, ".", "*", browserPath, fileSelected, 1, demoFile);

Playback playback()
{
    if (source == Source::Input)
    {
        auto const state = Demo_GetPlayerStatus();
        return { uint64_t(std::max(0, state.currentTick)), uint64_t(std::max(0, state.totalTicks)),
                 kTicsPerSec, state.speedPercent, state.paused, state.seeking,
                 Demo_PlayerIsActive(), Demo_GetPlayerError() };
    }
    if (source == Source::Packet)
    {
        auto const &state = netGetPacketDemoPlayback();
        return { state.position, state.duration, state.tickRate, int(state.speed * 100 + 0.5),
                 state.paused, state.seeking, state.active, state.error };
    }
    return {};
}

void resetMap()
{
    if (hidden && gViewMode == 4)
        viewToggle(gViewMode);
    mapOverlay = false;
}

void cycleMap()
{
    if (gViewMode == 3)
    {
        viewToggle(gViewMode);
        mapOverlay = true;
    }
    else if (mapOverlay)
        mapOverlay = false;
    else
        viewToggle(gViewMode);
}

void stop()
{
    resetMap();
    if (source == Source::Input)
        Demo_ClosePlayer();
    else if (source == Source::Packet)
        netClosePacketDemo();
    source = Source::Idle;
}

void openPending()
{
    if (pendingPath.empty())
        return;

    std::string const path = std::move(pendingPath);
    pendingPath.clear();
    auto const base = path.find_last_of("/\\");
    selectedFile = path.substr(base == std::string::npos ? 0 : base + 1);
    for (char &ch : selectedFile)
        if (static_cast<unsigned char>(ch) < 32)
            ch = ' ';
    if (selectedFile.size() > 38)
        selectedFile = selectedFile.substr(0, 25) + "..." + selectedFile.substr(selectedFile.size() - 10);

    stop();
    errorMessage.clear();
    focus = Open;
    selectedCamera = Camera::FirstPerson;
    if (netIsPacketDemoExtension(Bstrrchr(path.c_str(), '.')))
    {
        if (netOpenPacketDemo(path.c_str(), errorMessage))
            source = Source::Packet;
    }
    else if (Demo_OpenPlayer(path.c_str()))
        source = Source::Input;
    else
        errorMessage = Demo_GetPlayerError();

    if (source == Source::Idle && errorMessage.empty())
        errorMessage = "Could not open this demo.";
}

void setPaused(bool value)
{
    if (source == Source::Input)
        Demo_SetPlayerPaused(value);
    else if (source == Source::Packet)
        netSetPacketDemoPaused(value);
}

void setSpeed(int speed)
{
    if (source == Source::Input)
        Demo_SetPlayerSpeed(speed);
    else if (source == Source::Packet)
        netSetPacketDemoSpeed(speed / 100.0);
}

void seek(uint64_t position)
{
    if (source == Source::Input)
        Demo_SeekPlayer(int32_t(position));
    else if (source == Source::Packet)
        netSeekPacketDemo(position);
}

void step(Playback const &state, bool forward)
{
    setPaused(true);
    if (source == Source::Input)
        Demo_StepPlayer(forward ? 1 : -1);
    else if (forward && state.position < state.duration)
        seek(state.position + 1);
    else if (!forward && state.position > 0)
        seek(state.position - 1);
}

bool playing(Playback const &state)
{
    return !state.paused && state.position < state.duration;
}

void togglePlayback(Playback const &state)
{
    if (playing(state))
        setPaused(true);
    else
    {
        if (state.position >= state.duration)
            seek(0);
        setPaused(false);
    }
}

bool enabled(int control, Playback const &state)
{
    return control <= Close || (state.active && state.duration > 0);
}

bool activate(int control, Playback const &state)
{
    switch (control)
    {
    case Open: gGameMenuMgr.Push(&browserMenu, -1); break;
    case HideUi: hidden = true; break;
    case Close: return true;
    case Rewind: setPaused(true); seek(0); break;
    case BackTick: step(state, false); break;
    case PlayPause: togglePlayback(state); break;
    case NextTick: step(state, true); break;
    case View: selectedCamera = nextCamera(); break;
    default: setSpeed(buttons[control].speed); break;
    }
    return false;
}

void moveFocus(int horizontal, int vertical, Playback const &state)
{
    int const row = buttons[focus].row;
    if (vertical)
    {
        int distance = 320;
        int next = focus;
        for (int i = 0; i < ARRAY_SSIZE(buttons); ++i)
        {
            if (buttons[i].row != row + vertical || !enabled(i, state))
                continue;
            int const delta = klabs(buttons[i].bounds.center() - buttons[focus].bounds.center());
            if (delta < distance)
            {
                distance = delta;
                next = i;
            }
        }
        focus = next;
    }
    else if (focus == Timeline && state.duration)
    {
        uint64_t const position = std::min(state.position, state.duration);
        if (horizontal > 0)
            seek(position + std::min<uint64_t>(state.tickRate, state.duration - position));
        else
            seek(position - std::min<uint64_t>(state.tickRate, position));
    }
    else
    {
        int const next = focus + horizontal;
        if (unsigned(next) < ARRAY_SIZE(buttons) && buttons[next].row == row && enabled(next, state))
            focus = next;
    }
}

vec2_t screenPoint(int x, int y)
{
    // Match rotatesprite and menu mouse coordinates in widescreen and Classic.
    int32_t const width = scale(240 << 16, xdim, ydim);
    int32_t const offsetY = mulscale16((y << 16) + rotatesprite_y_offset - (100 << 16), rotatesprite_yxaspect)
                           + (100 << 16);
    return { scale((x << 16) + (width >> 1) - (160 << 16), xdim << 12, width),
             scale(offsetY, ydim << 12, 200 << 16) };
}

palette_t color(uint8_t r, uint8_t g, uint8_t b)
{
    return { r, g, b, uint8_t(paletteGetClosestColor(r, g, b)) };
}

void line(int x, int y, int endX, int endY, palette_t tint)
{
    auto const a = screenPoint(x, y), b = screenPoint(endX, endY);
    drawlinergb(a.x, a.y, b.x, b.y, tint);
}

void frame(Bounds const &box, palette_t tint)
{
    int const right = box.x + box.width, bottom = box.y + box.height;
    line(box.x, box.y, right, box.y, tint);
    line(right, box.y, right, bottom, tint);
    line(box.x, bottom, right, bottom, tint);
    line(box.x, box.y, box.x, bottom, tint);
}

void panel(Bounds const &box)
{
    // Blood's native file selector uses palette 5 and tile 0 for its dark scrim.
    auto const a = screenPoint(box.x, box.y), b = screenPoint(box.x + box.width, box.y + box.height);
    int const xScale = divscale16(box.width << 16, tilesiz[0].x << 16);
    int const yScale = divscale16(box.height << 16, tilesiz[0].y << 16);
    rotatesprite_(box.x << 16, box.y << 16, std::max(xScale, yScale), 0, 0, 127, 5,
                  RS_AUTO | RS_NOCLIP | RS_TOPLEFT | RS_TRANS1 | RS_TRANS2, 0, 0,
                  a.x >> 12, a.y >> 12, (b.x >> 12) - 1, (b.y >> 12) - 1);
    frame(box, color(111, 71, 44));
    frame({ box.x + 2, box.y + 2, box.width - 4, box.height - 4 }, color(57, 34, 28));
}

void label(const char *text, int x, int centerY, int align = 1, bool highlighted = false, bool disabled = false, int font = 3)
{
    int height = 0;
    viewGetFontInfo(font, text, nullptr, &height);
    viewDrawText(font, text, x, centerY - height / 2, disabled ? 42 : highlighted ? -16 : 5,
                 disabled ? 5 : 0, align, true);
}

void formatTime(char (&out)[24], uint64_t ticks, uint32_t rate)
{
    uint64_t const seconds = ticks / rate;
    Bsnprintf(out, sizeof(out), "%02llu:%02u.%u", (unsigned long long)(seconds / 60),
              unsigned(seconds % 60), unsigned((ticks % rate) * 10 / rate));
}

class DemoToolbar : public CGameMenuItem
{
#ifndef __EMSCRIPTEN__
    bool scoreboardKeyHeld = false;
#endif
    uint64_t lastKeyPress = 0;

    bool Event(CGameMenuEvent &event) override
    {
#ifndef __EMSCRIPTEN__
        bool const scoreboardKeyPressed = event.at2 == sc_F11 && !scoreboardKeyHeld;
        scoreboardKeyHeld = KB_KeyPressed(sc_F11);
#endif
        uint64_t const previousKeyPress = lastKeyPress;
        lastKeyPress = keyGetPressSequence();
        if (event.at0 == kMenuEventInit)
        {
            stop();
            pendingPath.clear();
            selectedFile.clear();
            errorMessage.clear();
            focus = Open;
            hidden = false;
            selectedCamera = Camera::FirstPerson;
            return false;
        }
        if (event.at0 == kMenuEventDeInit)
        {
            pendingPath.clear();
            stop();
            hidden = false;
            return false;
        }
        openPending();
        if (OSD_GetRowsCur() > 0)
            return false;
        if (event.at0 == kMenuEventEscape)
        {
            if (isHiddenPacketPlayback())
                gShowScoreboard = false;
            if (hidden)
                resetMap();
            hidden = !hidden;
            return false;
        }
        if (source == Source::Packet
            && (BUTTONJUSTPRESSED(gamefunc_See_Coop_View) || CONTROL_BoundKeyPressed("gamefunc_See_Coop_View", previousKeyPress))
            && netCyclePacketDemoView())
        {
            CONTROL_ClearButton(gamefunc_See_Coop_View);
            return false;
        }
        if (hidden)
        {
#ifdef __EMSCRIPTEN__
            bool const scoreboardKeyPressed = CONTROL_BoundKeyPressed("gamefunc_Show_Scoreboard", previousKeyPress);
#endif
            if (scoreboardKeyPressed && isHiddenPacketPlayback() && gGameOptions.nGameType != kGameTypeSinglePlayer)
                gShowScoreboard = !gShowScoreboard;
            if (previousKeyPress != lastKeyPress && gGameStarted && playback().active
                && (source != Source::Packet || netClientHasSnapshot()))
            {
                if (CONTROL_BoundKeyPressed("gamefunc_Map_Toggle", previousKeyPress))
                    cycleMap();
                // Use one tick of map zoom even when the playback clock is paused.
                if (CONTROL_BoundKeyPressed("gamefunc_Shrink_Screen", previousKeyPress))
                    viewAdjustScreenSize(true, kTicsPerFrame);
                if (CONTROL_BoundKeyPressed("gamefunc_Enlarge_Screen", previousKeyPress))
                    viewAdjustScreenSize(false, kTicsPerFrame);
            }
            return false;
        }

        Playback const state = playback();
        if (!enabled(focus, state))
            focus = Open;

        if (event.at2 == sc_Tab)
        {
            int const delta = event.at0 == kMenuEventUp ? -1 : 1;
            do
                focus = (focus + delta + ARRAY_SSIZE(buttons)) % ARRAY_SSIZE(buttons);
            while (!enabled(focus, state));
            return false;
        }

        switch (event.at0)
        {
        case kMenuEventEnter: return activate(focus, state);
        case kMenuEventLeft: moveFocus(-1, 0, state); break;
        case kMenuEventRight: moveFocus(1, 0, state); break;
        case kMenuEventUp: moveFocus(0, -1, state); break;
        case kMenuEventDown: moveFocus(0, 1, state); break;
        case kMenuEventSpace: if (state.duration) togglePlayback(state); break;
        case kMenuEventKey:
            if (!state.duration)
                break;
            switch (event.at2)
            {
            case sc_Home: activate(Rewind, state); break;
            case sc_End: setPaused(true); seek(state.duration); break;
            case sc_Comma: step(state, false); break;
            case sc_Period: step(state, true); break;
            }
            break;
        }
        return false;
    }

    bool MouseEvent(CGameMenuEvent &) override
    {
        // Use the manager's release position, as the other Blood menu items do.
        return false;
    }

    void Draw() override
    {
        if (hidden)
            return;
        Playback const state = playback();
        auto &manager = gGameMenuMgr;
        int hover = -1;
        if (MOUSEACTIVECONDITION && OSD_GetRowsCur() <= 0)
        {
            for (int i = 0; i < ARRAY_SSIZE(buttons); ++i)
            {
                Bounds const &box = buttons[i].bounds;
                if (!enabled(i, state) || !box.contains(manager.m_mousepos))
                    continue;

                hover = i;
                if (!manager.m_mousecaught && g_mouseClickState == MOUSE_RELEASED && box.contains(manager.m_mousedownpos))
                {
                    manager.m_mousecaught = 1;
                    focus = i;
                    if (i == Timeline)
                    {
                        double const fraction = (manager.m_mousepos.x / 65536. - box.x) / (box.width - 1);
                        seek(uint64_t(clamp(fraction, 0., 1.) * state.duration + 0.5));
                    }
                    else if (activate(i, state))
                        manager.PostPop();

                    if (i <= Close)
                        return;
                }
                break;
            }
        }

        palette_t const brass = color(160, 110, 63), glow = color(235, 179, 91);
        palette_t const muted = color(68, 47, 42);
        panel({ 16, 8, 288, 49 });
        panel({ 16, 129, 288, 68 });
        label("PLAY DEMO", 160, 21, 1, true, false, 1);
        if (!selectedFile.empty())
            label(selectedFile.c_str(), 160, 43);

        auto const &error = errorMessage.empty() ? state.error : errorMessage;
        if (!error.empty() || state.seeking || (!selectedFile.empty() && !state.active))
        {
            panel({ 16, 81, 288, 25 });
            std::string const message = error.empty() ? (state.seeking ? "SEEKING..." : "OPENING DEMO...") : error.substr(0, 64);
            label(message.c_str(), 160, 94);
        }

        uint32_t const tickRate = state.tickRate ? state.tickRate : kTicsPerSec;
        uint64_t const position = std::min(state.position, state.duration);
        char elapsed[24], remaining[24];
        formatTime(elapsed, position, tickRate);
        formatTime(remaining, state.duration - position, tickRate);
        label(elapsed, 24, 143, 0);
        label(remaining, 296, 143, 2);
        label("SPEED", 24, 185, 0);

        for (int i = 0; i < ARRAY_SSIZE(buttons); ++i)
        {
            auto const &button = buttons[i];
            Bounds const &box = button.bounds;
            bool const disabled = !enabled(i, state);
            bool const selected = !disabled && (i == focus || i == hover);
            bool const current = !disabled && i >= FirstSpeed && state.speed == button.speed;
            palette_t const tint = selected || current ? glow : disabled ? muted : brass;
            if (i == Timeline)
            {
                int const start = box.x + 2, end = box.x + box.width - 2, y = box.y + box.height / 2;
                int const marker = state.duration ? start + int(double(end - start) * position / state.duration) : start;
                if (selected)
                    frame(box, tint);
                line(start, y, end, y, muted);
                if (!disabled)
                {
                    line(start, y, marker, y, glow);
                    line(marker, y - 4, marker, y + 4, glow);
                }
                continue;
            }

            frame(box, tint);
            char const *text = button.label;
            if (i == PlayPause)
                text = playing(state) ? "PAUSE" : "PLAY";
            else if (i == View)
                text = cameraLabels[int(nextCamera())];
            label(text, box.center(), box.y + box.height / 2, 1, selected || current, disabled);
        }
    }
};

DemoToolbar toolbar;
}

void setup()
{
    toolbarMenu.Add(&toolbar, true);
    browserMenu.Add(&browserTitle, false);
    browserMenu.Add(&browserFiles, true);
}

CGameMenu *menu()
{
    return &toolbarMenu;
}

bool isOpen()
{
    for (int i = 0; i < gGameMenuMgr.nMenuPointer; ++i)
        if (gGameMenuMgr.pMenuStack[i] == &toolbarMenu)
            return true;
    return false;
}

bool isToolbarHidden()
{
    return gGameMenuMgr.pActiveMenu == &toolbarMenu && hidden;
}

bool isHiddenPacketPlayback()
{
    return isToolbarHidden() && source == Source::Packet && netGetPacketDemoPlayback().active;
}

bool isMapOverlay()
{
    return isToolbarHidden() && mapOverlay;
}

Camera camera()
{
    if (isOpen() && ((source == Source::Input && Demo_PlayerIsActive())
                    || (source == Source::Packet && netGetPacketDemoPlayback().active)))
        return selectedCamera;
    return Camera::DemoCam;
}
}
