#include "demoplayer.h"

#include "duke3d.h"
#include "colmatch.h"
#include "demo.h"
#include "input.h"
#include "menus.h"
#include "osd.h"
#include "rnet.h"
#include "screentext.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace demoPlayer
{
namespace
{
enum class Source { Idle, Offline, Packet };
enum class Camera { FirstPerson, Demo, ThirdPerson };
enum Control { Open, HideUi, Close, Timeline, Rewind, BackTick, TogglePlayback, NextTick, ToggleCamera, FirstSpeed };

struct Bounds
{
    int x, y, w, h;

    bool contains(vec2_t point) const
    {
        return point.x >= (x << 16) && point.x < ((x + w) << 16)
            && point.y >= (y << 16) && point.y < ((y + h) << 16);
    }

    int center() const { return x + w / 2; }
};

struct Button
{
    const char *label;
    Bounds bounds;
    int row;
    int speed = 0;
};

constexpr Button buttons[] = {
    { "Open",    { 20,  12, 52, 20 }, 0 },
    { "Hide UI", {248,  12, 52, 20 }, 0 },
    { "Close",   {248,  36, 52, 18 }, 1 },
    { "",        { 70, 136,180, 14 }, 2 },
    { "Rewind",  { 24, 153, 50, 17 }, 3 },
    { "-1 Tick", { 79, 153, 50, 17 }, 3 },
    { "",        {134, 153, 51, 17 }, 3 },
    { "+1 Tick", {190, 153, 50, 17 }, 3 },
    { "",        {245, 153, 51, 17 }, 3 },
    { "0.25x",   { 70, 176, 30, 17 }, 4, 25 },
    { "0.5x",    {103, 176, 29, 17 }, 4, 50 },
    { "1x",      {135, 176, 29, 17 }, 4, 100 },
    { "1.25x",   {167, 176, 30, 17 }, 4, 125 },
    { "1.5x",    {200, 176, 29, 17 }, 4, 150 },
    { "2x",      {232, 176, 29, 17 }, 4, 200 },
    { "3x",      {264, 176, 32, 17 }, 4, 300 },
};

constexpr const char *cameraLabels[] = { "1st Person", "Demo Cam", "3rd Person" };

struct Playback
{
    uint64_t position = 0, duration = 0;
    uint32_t tickRate = REALGAMETICSPERSEC;
    int speed = 100;
    bool paused = true, seeking = false, active = false;
    std::string error;
};

Source source = Source::Idle;
std::string filename;
std::string openError;
int focus = Open;
bool uiHidden = false;
bool scoreboardVisible = false, scoreboardKeyHeld = false;
Camera camera = Camera::FirstPerson;

Camera nextCamera()
{
    return Camera((int(camera) + 1) % ARRAY_SIZE(cameraLabels));
}

bool usesCamera(Camera mode)
{
    return camera == mode && ((source == Source::Offline && Demo_PlayerIsActive())
                           || (source == Source::Packet && rnet::demoPlayback().active));
}

Playback playback()
{
    if (source == Source::Offline)
    {
        auto const state = Demo_GetPlayerStatus();
        return { uint64_t(clamp(state.currentTick, 0, state.totalTicks)), uint64_t(state.totalTicks),
                 REALGAMETICSPERSEC, state.speedPercent, state.paused, state.seeking,
                 Demo_PlayerIsActive(), Demo_GetPlayerError() };
    }
    if (source == Source::Packet)
    {
        auto const state = rnet::demoPlayback();
        return { std::min(state.position, state.duration), state.duration, state.tickRate,
                 int(std::lround(state.speed * 100)), state.paused, state.seeking, state.active, state.error };
    }
    return {};
}

void setPaused(bool paused)
{
    if (source == Source::Offline)
        Demo_SetPlayerPaused(paused);
    else if (source == Source::Packet)
        rnet::setDemoPaused(paused);
}

void setSpeed(int speed)
{
    if (source == Source::Offline)
        Demo_SetPlayerSpeed(speed);
    else if (source == Source::Packet)
        rnet::setDemoSpeed(speed / 100.0);
}

void seek(uint64_t position)
{
    if (source == Source::Offline)
        Demo_SeekPlayer(int32_t(position));
    else if (source == Source::Packet)
        rnet::seekDemo(position);
}

void step(const Playback &state, bool forward)
{
    setPaused(true);
    if (source == Source::Offline)
        Demo_StepPlayer(forward ? 1 : -1);
    else if (forward && state.position < state.duration)
        seek(state.position + 1);
    else if (!forward && state.position > 0)
        seek(state.position - 1);
}

void stop()
{
    scoreboardVisible = false;
    if (source == Source::Offline)
        Demo_ClosePlayer();
    else if (source == Source::Packet)
        rnet::stopDemo();
    source = Source::Idle;
}

bool isPlaying(const Playback &state)
{
    return !state.paused && state.position < state.duration;
}

void togglePlayback(const Playback &state)
{
    if (isPlaying(state))
        setPaused(true);
    else
    {
        if (state.position == state.duration)
            seek(0);
        setPaused(false);
    }
}

bool enabled(int control, const Playback &state)
{
    return control <= Close || state.duration > 0;
}

void activate(int control, const Playback &state)
{
    switch (control)
    {
        case Open: Menu_OpenDemoBrowser(); break;
        case HideUi: toggleUi(); break;
        case Close: Menu_CloseDemoPlayer(); break;
        case Rewind: setPaused(true); seek(0); break;
        case BackTick: step(state, false); break;
        case TogglePlayback: togglePlayback(state); break;
        case NextTick: step(state, true); break;
        case ToggleCamera: camera = nextCamera(); break;
        default:
            if (control >= FirstSpeed)
                setSpeed(buttons[control].speed);
            break;
    }
}

bool press(int scan)
{
    if (!KB_KeyPressed(scan))
        return false;
    KB_ClearKeyDown(scan);
    return true;
}

void moveFocus(int horizontal, int vertical, const Playback &state)
{
    int const row = buttons[focus].row;
    if (vertical)
    {
        int bestDistance = 320;
        int next = focus;
        for (int i = 0; i < int(ARRAY_SIZE(buttons)); ++i)
        {
            if (buttons[i].row != row + vertical || !enabled(i, state))
                continue;
            int const distance = std::abs(buttons[i].bounds.center() - buttons[focus].bounds.center());
            if (distance < bestDistance)
            {
                bestDistance = distance;
                next = i;
            }
        }
        focus = next;
    }
    else if (focus == Timeline && state.duration)
    {
        uint64_t const position = state.position;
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
    // Invert the menu mouse transform. The line renderer uses 12-bit fixed point.
    int32_t const width = max(scale(240 << 16, xdim, ydim), 320 << 16);
    int32_t const adjustedY = mulscale16((y << 16) - (100 << 16) + rotatesprite_y_offset,
                                        rotatesprite_yxaspect) + (100 << 16);
    return { scale((x << 16) + (width >> 1) - (160 << 16), xdim << 12, width),
             scale(adjustedY, ydim << 12, 200 << 16) };
}

void line(int x, int y, int endX, int endY, palette_t color)
{
    vec2_t const startPoint = screenPoint(x, y), endPoint = screenPoint(endX, endY);
    drawlinergb(startPoint.x, startPoint.y, endPoint.x, endPoint.y, color);
}

palette_t uiColor(uint8_t r, uint8_t g, uint8_t b)
{
    return { r, g, b, uint8_t(paletteGetClosestColor(r, g, b)) };
}

void outline(const Bounds &box, palette_t color)
{
    int const right = box.x + box.w, bottom = box.y + box.h;
    line(box.x, box.y, right, box.y, color);
    line(right, box.y, right, bottom, color);
    line(right, bottom, box.x, bottom, color);
    line(box.x, bottom, box.x, box.y, color);
}

void backdrop(const Bounds &box)
{
    vec2_t const top = screenPoint(box.x, box.y), bottom = screenPoint(box.x + box.w, box.y + box.h);
    rotatesprite_(160 << 16, 100 << 16, 65536, 0, MENUSCREEN, 36, 0, RS_AUTO | RS_NOCLIP | RS_NOMASK,
                  0, 0, top.x >> 12, top.y >> 12, (bottom.x >> 12) - 1, (bottom.y >> 12) - 1);
}

void label(const char *text, int x, int y, int align = TEXT_XCENTER, bool selected = false, bool disabled = false)
{
    auto const &font = MF_Minifont;
    int const palette = disabled ? font.pal_disabled : selected ? font.pal_selected : font.pal_deselected;
    int const shade = disabled ? font.shade_disabled + 12 : font.shade_deselected;
    G_ScreenText(font.tilenum, x << 16, y << 16, font.zoom, 0, 0, text, shade, palette,
                 RS_AUTO | RS_NOCLIP | RS_TOPLEFT | ROTATESPRITE_FULL16, 0,
                 font.emptychar.x, font.emptychar.y, font.between.x, font.emptychar.y,
                 font.textflags | align | TEXT_YCENTER | TEXT_YOFFSETZERO | TEXT_LITERALESCAPE,
                 0, 0, xdim - 1, ydim - 1);
}

void formatTime(char (&out)[32], uint64_t ticks, uint32_t rate)
{
    uint64_t const seconds = ticks / rate;
    Bsnprintf(out, sizeof(out), "%02llu:%02u.%u", (unsigned long long)(seconds / 60),
              unsigned(seconds % 60), unsigned((ticks % rate) * 10 / rate));
}
}

void enter()
{
    stop();
    filename.clear();
    openError.clear();
    focus = Open;
    camera = Camera::FirstPerson;
    uiHidden = false;
    Demo_SetPlayerMenuOpen(true);
}

void close()
{
    stop();
    Demo_SetPlayerMenuOpen(false);
    uiHidden = false;
}

bool hidden() { return uiHidden; }
void toggleUi()
{
    uiHidden = !uiHidden;
    scoreboardKeyHeld = KB_KeyPressed(sc_F11);
    if (!uiHidden)
        scoreboardVisible = false;
}

bool packetPlaybackMenu()
{
    return source == Source::Packet && rnet::playback()
        && (g_currentMenu == MENU_DEMOPLAYER || g_currentMenu == MENU_PLAYDEMO);
}

bool showScoreboard()
{
    return g_currentMenu == MENU_DEMOPLAYER && uiHidden && scoreboardVisible && OSD_GetRowsCur() <= 0;
}

bool useFirstPersonView() { return usesCamera(Camera::FirstPerson); }
bool useThirdPersonView() { return usesCamera(Camera::ThirdPerson); }

bool open(const char *path)
{
    if (path == nullptr || *path == '\0')
        return false;

    std::string const file(path);
    size_t const separator = file.find_last_of("/\\");
    filename = file.substr(separator == std::string::npos ? 0 : separator + 1);
    for (char &ch : filename)
        if (static_cast<unsigned char>(ch) < 32)
            ch = ' ';
    if (filename.size() > 38)
        filename = filename.substr(0, 25) + "..." + filename.substr(filename.size() - 10);

    stop();
    openError.clear();
    Demo_SetPlayerMenuOpen(true);
    focus = Open;
    camera = Camera::FirstPerson;
    if (file.size() >= 5 && !Bstrcasecmp(file.c_str() + file.size() - 5, ".rnpd"))
    {
        if (rnet::playDemo(path, openError))
            source = Source::Packet;
    }
    else
    {
        source = Source::Offline;
        if (!Demo_OpenPlayer(path))
            openError = Demo_GetPlayerError();
    }
    return true;
}

void input()
{
    bool const scoreboardKeyDown = KB_KeyPressed(sc_F11);
    bool const scoreboardKeyPressed = scoreboardKeyDown && !scoreboardKeyHeld;
    scoreboardKeyHeld = scoreboardKeyDown;
    if (OSD_GetRowsCur() > 0)
        return;

    if (uiHidden)
    {
        if (scoreboardKeyPressed && packetPlaybackMenu() && rnet::inGame())
            scoreboardVisible = !scoreboardVisible;
        return;
    }

    Playback const state = playback();
    if (!enabled(focus, state))
        focus = Open;

    vec2_t mouse, pressPosition;
    if (Menu_DemoPlayerMouse(mouse, pressPosition))
    {
        for (int i = 0; i < int(ARRAY_SIZE(buttons)); ++i)
        {
            Bounds const &box = buttons[i].bounds;
            if (!enabled(i, state) || !box.contains(mouse) || !box.contains(pressPosition))
                continue;

            focus = i;
            if (i == Timeline)
            {
                double const fraction = (double(mouse.x) / 65536 - box.x) / (box.w - 1);
                seek(uint64_t(clamp(fraction, 0.0, 1.0) * state.duration + 0.5));
            }
            else
                activate(i, state);
            return;
        }
    }

    if (press(sc_Tab))
    {
        int constexpr count = ARRAY_SIZE(buttons);
        int const change = SHIFTS_IS_PRESSED ? -1 : 1;
        do
            focus = (focus + change + count) % count;
        while (!enabled(focus, state));
    }
    else if (I_MenuLeft() || I_MenuRight())
    {
        int const direction = I_MenuLeft() ? -1 : 1;
        I_ClearLast();
        moveFocus(direction, 0, state);
    }
    else if (I_MenuUp() || I_MenuDown())
    {
        int const direction = I_MenuUp() ? -1 : 1;
        I_ClearLast();
        moveFocus(0, direction, state);
    }
    else if (press(sc_Space))
    {
        if (state.duration)
            togglePlayback(state);
    }
    else if (state.duration && press(sc_Home))
        activate(Rewind, state);
    else if (state.duration && press(sc_End))
    {
        setPaused(true);
        seek(state.duration);
    }
    else if (state.duration && press(sc_Comma))
        step(state, false);
    else if (state.duration && press(sc_Period))
        step(state, true);
    else if (I_AdvanceTrigger())
    {
        I_AdvanceTriggerClear();
        if (enabled(focus, state))
            activate(focus, state);
    }
}

void draw()
{
    Playback const state = playback();
    palette_t const border = uiColor(115, 105, 92);
    palette_t const accent = uiColor(247, 185, 87);
    palette_t const shaded = uiColor(65, 60, 53);
    Bounds constexpr header { 16, 8, 288, 49 }, footer { 16, 129, 288, 68 };
    backdrop(header);
    backdrop(footer);
    outline(header, border);
    outline(footer, border);
    menutext_center(21, "Play Demo");

    if (!filename.empty())
        label(filename.c_str(), 160, 43);

    const char *message = nullptr;
    if (!openError.empty())
        message = openError.c_str();
    else if (!state.error.empty())
        message = state.error.c_str();
    if (!message && state.seeking)
        message = "Seeking...";
    if (!message && !state.duration)
        message = filename.empty() ? "Open a demo to start." : state.active ? "No recorded ticks." : "Opening demo...";
    if (message)
    {
        std::string const shortened(message, std::min<size_t>(Bstrlen(message), 68));
        backdrop({ 16, 81, 288, 25 });
        label(shortened.c_str(), 160, 94);
    }

    char elapsed[32], remaining[32];
    uint32_t const tickRate = state.tickRate ? state.tickRate : REALGAMETICSPERSEC;
    uint64_t const position = std::min(state.position, state.duration);
    formatTime(elapsed, position, tickRate);
    formatTime(remaining, state.duration - position, tickRate);
    int const timelineY = buttons[Timeline].bounds.y + buttons[Timeline].bounds.h / 2;
    label(elapsed, 24, timelineY, 0);
    label(remaining, 296, timelineY, TEXT_XRIGHT);
    label("Speed", 24, 185, 0);

    vec2_t mouse;
    bool const hovering = Menu_DemoPlayerHover(mouse);
    for (int i = 0; i < int(ARRAY_SIZE(buttons)); ++i)
    {
        Button const &button = buttons[i];
        Bounds const &box = button.bounds;
        bool const disabled = !enabled(i, state);
        bool const selected = !disabled && (i == focus || (hovering && box.contains(mouse)));
        bool const current = !disabled && i >= FirstSpeed && state.speed == button.speed;
        palette_t const color = selected || current ? accent : disabled ? shaded : border;
        if (i != Timeline)
        {
            outline(box, color);
            const char *text = button.label;
            if (i == TogglePlayback)
                text = isPlaying(state) ? "Pause" : "Play";
            else if (i == ToggleCamera)
                text = cameraLabels[int(nextCamera())];
            label(text, box.center(), box.y + box.h / 2, TEXT_XCENTER, selected || current, disabled);
            continue;
        }

        int const start = box.x + 2, end = box.x + box.w - 2, y = box.y + box.h / 2;
        int const thumb = state.duration ? start + int(double(end - start) * position / state.duration) : start;
        if (selected)
            outline(box, color);
        line(start, y, end, y, color);
        if (!disabled)
        {
            line(start, y, thumb, y, accent);
            line(start, y + 1, thumb, y + 1, accent);
            line(thumb, y - 4, thumb, y + 5, accent);
        }
    }
}
}
