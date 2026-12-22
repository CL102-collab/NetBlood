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
#include <vector>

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
constexpr char mapCommand[] = "gamefunc_Map";
constexpr char coopViewCommand[] = "gamefunc_See_Coop_View";
constexpr char enlargeCommand[] = "gamefunc_Enlarge_Screen";
constexpr char shrinkCommand[] = "gamefunc_Shrink_Screen";
#ifdef __EMSCRIPTEN__
constexpr char scoreboardCommand[] = "gamefunc_Show_DukeMatch_Scores";
#endif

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
bool scoreboardVisible = false;
#ifndef __EMSCRIPTEN__
bool scoreboardKeyHeld = false;
#endif
uint64_t lastKeyPress = 0;
uint16_t viewerMapZoom = 0;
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

void resetAutomap()
{
    bool const mapVisible = ud.overhead_on != 0;
    ud.overhead_on = ud.last_overhead = ud.scrollmode = 0;
    if (mapVisible)
        G_UpdateScreenArea();
}

void stop()
{
    scoreboardVisible = false;
    viewerMapZoom = 0;
    resetAutomap();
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

struct ToolbarColors
{
    palette_t shadow = uiColor(18, 22, 24);
    palette_t bevel = uiColor(59, 68, 72);
    palette_t steel = uiColor(116, 133, 140);
    palette_t brass = uiColor(176, 120, 55);
    palette_t amber = uiColor(255, 195, 91);
};

void outline(const Bounds &box, palette_t color)
{
    int const right = box.x + box.w - 1, bottom = box.y + box.h - 1;
    line(box.x, box.y, right, box.y, color);
    line(right, box.y, right, bottom, color);
    line(right, bottom, box.x, bottom, color);
    line(box.x, bottom, box.x, box.y, color);
}

void surface(const Bounds &box, int translucency)
{
    // Use the same shaded tile as Duke's file selector, clipped in screen
    // pixels so the fill follows the frame and mouse bounds at any aspect ratio.
    constexpr int tile = 0;
    if (tilesiz[tile].x <= 0 || tilesiz[tile].y <= 0)
        return;

    vec2_t const top = screenPoint(box.x, box.y);
    vec2_t const bottom = screenPoint(box.x + box.w, box.y + box.h);
    int const left = top.x >> 12, right = bottom.x >> 12;
    int const upper = top.y >> 12, lower = bottom.y >> 12;
    int const zoom = std::max(divscale16(right - left + 1, tilesiz[tile].x),
                              divscale16(lower - upper + 1, tilesiz[tile].y));
    rotatesprite_(left * 65536, upper * 65536, zoom, 0, tile, 127, ud.shadow_pal,
                  RS_NOCLIP | RS_TOPLEFT | translucency, 0, 0, left, upper, right - 1, lower - 1);
}

void panel(const Bounds &box, const ToolbarColors &colors)
{
    surface(box, RS_TRANS1);
    outline(box, colors.shadow);
    outline({ box.x + 1, box.y + 1, box.w - 2, box.h - 2 }, colors.bevel);

    int const left = box.x + 3, right = box.x + box.w - 4;
    int const top = box.y + 3, bottom = box.y + box.h - 4;
    line(left, top + 6, left, top + 2, colors.steel);
    line(left, top + 2, left + 2, top, colors.steel);
    line(left + 2, top, left + 17, top, colors.brass);
    line(right, top + 6, right, top + 2, colors.steel);
    line(right, top + 2, right - 2, top, colors.steel);
    line(right - 2, top, right - 17, top, colors.brass);
    line(left, bottom - 4, left, bottom, colors.steel);
    line(left, bottom, left + 9, bottom, colors.steel);
    line(right, bottom - 4, right, bottom, colors.steel);
    line(right, bottom, right - 9, bottom, colors.steel);
}

constexpr int labelOrientation = RS_AUTO | RS_NOCLIP | RS_TOPLEFT | ROTATESPRITE_FULL16;
constexpr int labelFlags = TEXT_YCENTER | TEXT_YOFFSETZERO | TEXT_LITERALESCAPE;

void label(const char *text, int x, int y, int align = TEXT_XCENTER, bool selected = false, bool disabled = false,
           int zoom = MF_Minifont.zoom)
{
    auto const &font = MF_Minifont;
    int const palette = disabled ? font.pal_disabled : selected ? font.pal_selected : font.pal_deselected;
    int const shade = disabled ? font.shade_disabled + 12 : selected ? -8 : font.shade_deselected;
    G_ScreenTextShadow(1 << 16, 1 << 16, font.tilenum, x << 16, y << 16, zoom, 0, 0, text, shade, palette,
                       labelOrientation, 0, font.emptychar.x, font.emptychar.y, font.between.x, font.emptychar.y,
                       font.textflags | align | labelFlags, 0, 0, xdim - 1, ydim - 1);
}

int labelWidth(const std::string &text)
{
    auto const &font = MF_Minifont;
    vec2_t const size = G_ScreenTextSize(font.tilenum, 0, 0, font.zoom, 0, text.c_str(), labelOrientation,
                                       font.emptychar.x, font.emptychar.y, font.between.x, font.emptychar.y,
                                       font.textflags | labelFlags | TEXT_XCENTER, 0, 0, xdim - 1, ydim - 1);
    return (size.x + 65535) >> 16;
}

void drawMessage(const char *message, const ToolbarColors &colors)
{
    constexpr int maxWidth = 288, horizontalPadding = 32;
    std::vector<std::string> lines;
    std::string line;
    for (auto p = message; *p; ++p)
    {
        line += *p == '\n' ? ' ' : *p;
        if (labelWidth(line) <= maxWidth - horizontalPadding)
            continue;

        // Prefer a word boundary. Paths can contain a word wider than the panel.
        size_t const space = line.rfind(' ');
        size_t const end = space == std::string::npos ? line.size() - 1 : space;
        lines.push_back(line.substr(0, end));
        line.erase(0, end + (space != std::string::npos));
    }
    lines.push_back(line);

    int width = 132;
    for (auto const &text : lines)
        width = std::max(width, labelWidth(text) + horizontalPadding);

    // Keep multiline errors between the header and the playback controls.
    constexpr int lineSpacing = 8;
    int const gaps = int(lines.size()) - 1;
    int const spacing = std::min(lineSpacing, 48 / std::max(1, gaps));
    int const zoom = scale(MF_Minifont.zoom, spacing, lineSpacing);
    int const extraHeight = gaps * spacing;
    panel({ 160 - width / 2, 84 - extraHeight / 2, width, 21 + extraHeight }, colors);
    int y = 94 - extraHeight / 2;
    for (auto const &text : lines)
    {
        label(text.c_str(), 160, y, TEXT_XCENTER, false, false, zoom);
        y += spacing;
    }
}

void clockReadout(const Bounds &box, const char *text, const ToolbarColors &colors)
{
    surface(box, 0);
    outline(box, colors.bevel);
    label(text, box.center(), box.y + box.h / 2);
}

void drawTimeline(const Bounds &box, const Playback &state, bool selected, const ToolbarColors &colors)
{
    int const start = box.x + 3, end = box.x + box.w - 4, y = box.y + box.h / 2;
    Bounds const channel { start - 1, y - 2, end - start + 3, 5 };
    surface(channel, 0);
    outline(channel, colors.bevel);

    for (int i = 0; i <= 4; ++i)
    {
        int const tick = start + (end - start) * i / 4;
        line(tick, y + 3, tick, y + 5, colors.steel);
    }

    if (selected)
        outline(box, colors.amber);
    if (!state.duration)
        return;

    int const thumb = start + int(double(end - start) * state.position / state.duration);
    line(start, y, thumb, y, colors.brass);
    line(start, y + 1, thumb, y + 1, colors.brass);
    line(thumb - 1, y - 3, thumb - 1, y + 4, colors.brass);
    line(thumb, y - 4, thumb, y + 5, colors.amber);
    line(thumb + 1, y - 3, thumb + 1, y + 4, colors.brass);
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

uint16_t &automapZoom(uint16_t &playerZoom)
{
    if (!uiHidden || source == Source::Idle || g_currentMenu != MENU_DEMOPLAYER)
        return playerZoom;

    // Keep viewer zoom across snapshot updates and demo seeks.
    if (viewerMapZoom == 0)
        viewerMapZoom = playerZoom;
    return viewerMapZoom;
}

void toggleUi()
{
    uiHidden = !uiHidden;
#ifndef __EMSCRIPTEN__
    scoreboardKeyHeld = KB_KeyPressed(sc_F11);
#endif
    lastKeyPress = keyGetPressSequence();
    if (!uiHidden)
    {
        scoreboardVisible = false;
        resetAutomap();
    }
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
#ifndef __EMSCRIPTEN__
    bool const scoreboardKeyDown = KB_KeyPressed(sc_F11);
    bool const scoreboardKeyPressed = scoreboardKeyDown && !scoreboardKeyHeld;
    scoreboardKeyHeld = scoreboardKeyDown;
#endif
    uint64_t const previousKeyPress = lastKeyPress;
    lastKeyPress = keyGetPressSequence();
    if (OSD_GetRowsCur() > 0)
        return;

    bool const packetReady = packetPlaybackMenu() && rnet::inGame();
    if (packetReady)
    {
        ControlInfo unused;
        CONTROL_GetInput(&unused);
        if (BUTTON(gamefunc_See_Coop_View) || CONTROL_BoundKeyPressed(coopViewCommand, previousKeyPress))
        {
            CONTROL_ClearButton(gamefunc_See_Coop_View);
            rnet::cycleDemoView();
        }
        lastKeyPress = keyGetPressSequence();
    }

    if (uiHidden)
    {
        bool const demoReady = packetReady || (source == Source::Offline && Demo_PlayerIsActive());
        bool const mapKeyPressed = demoReady && CONTROL_BoundKeyPressed(mapCommand, previousKeyPress);
        bool const enlarge = demoReady && CONTROL_BoundKeyPressed(enlargeCommand, previousKeyPress);
        bool const shrink = demoReady && CONTROL_BoundKeyPressed(shrinkCommand, previousKeyPress);
#ifdef __EMSCRIPTEN__
        bool const scoreboardKeyPressed = packetReady && CONTROL_BoundKeyPressed(scoreboardCommand, previousKeyPress);
#endif
        if (mapKeyPressed)
            G_CycleAutomap();
        else if (enlarge || shrink)
        {
            if (ud.overhead_on)
                G_ZoomAutomap(automapZoom(g_player[screenpeek].ps->zoom), enlarge, shrink, TICSPERFRAME);
            else if (!ALT_IS_PRESSED)
                G_AdjustViewport(enlarge, shrink);
        }
        else if (scoreboardKeyPressed && packetReady)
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
    // The toolbar covers the full screen even when the 3D view is reduced.
    // Give its line art the same clip as the RS_NOCLIP sprites.
    vec4_t const oldClip { wx1, wy1, wx2, wy2 };
    auto const oldUpper = startumost, oldLower = startdmost;
    std::vector<int16_t> upper, lower;
    if (wx1 != 0 || wy1 != 0 || wx2 != (xdim << 12) || wy2 != (ydim << 12))
    {
        upper.resize(xdim, 0);
        lower.resize(xdim, ydim);
        wx1 = wy1 = 0;
        wx2 = xdim << 12;
        wy2 = ydim << 12;
        startumost = upper.data();
        startdmost = lower.data();
    }

    Playback const state = playback();
    ToolbarColors const colors;
    Bounds constexpr header { 16, 8, 288, 49 }, footer { 16, 129, 288, 68 };
    panel(header, colors);
    panel(footer, colors);
    line(24, 34, 296, 34, colors.bevel);
    line(24, 173, 296, 173, colors.bevel);
    menutext_center(27, "Play Demo");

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
        drawMessage(message, colors);

    char elapsed[32], remaining[32];
    uint32_t const tickRate = state.tickRate ? state.tickRate : REALGAMETICSPERSEC;
    formatTime(elapsed, state.position, tickRate);
    formatTime(remaining, state.duration - state.position, tickRate);
    Bounds const &timeline = buttons[Timeline].bounds;
    clockReadout({ 22, timeline.y, 43, timeline.h }, elapsed, colors);
    clockReadout({ 255, timeline.y, 43, timeline.h }, remaining, colors);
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
        if (i == Timeline)
        {
            drawTimeline(box, state, selected, colors);
            continue;
        }

        if (!disabled)
            surface(box, selected || current ? RS_TRANS1 : RS_TRANS_MASK);
        palette_t const edge = disabled ? colors.bevel : selected ? colors.amber
                             : current || i == TogglePlayback ? colors.brass : colors.steel;
        outline(box, edge);
        if (current)
            line(box.x + 4, box.y + box.h - 3, box.x + box.w - 4, box.y + box.h - 3, colors.amber);

        const char *text = button.label;
        if (i == TogglePlayback)
            text = isPlaying(state) ? "Pause" : "Play";
        else if (i == ToggleCamera)
            text = cameraLabels[int(nextCamera())];
        label(text, box.center(), box.y + box.h / 2, TEXT_XCENTER, selected || current, disabled);
    }

    wx1 = oldClip.x;
    wy1 = oldClip.y;
    wx2 = oldClip.z;
    wy2 = oldClip.w;
    startumost = oldUpper;
    startdmost = oldLower;
}
}
