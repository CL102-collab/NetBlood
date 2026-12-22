// SPDX-License-Identifier: GPL-2.0-or-later
#include "rnet_social.h"
#include "rnet_social_model.h"
#include "rnet.h"
#include "duke3d.h"
#include "demoplayer.h"
#include "input.h"
#include "rnet_presence.h"
#include "rnet_rules.h"
#include "sbar.h"
#include "screens.h"
#include "osd.h"
#include "timer.h"
#include "../../blood/src/netcountry.h"
#include "../../blood/src/netlag.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>

extern char smalltextfont[2048];

namespace rnet { namespace social {
namespace {
enum : uint8_t { RosterMessage = SocialFirst, ChatRequest, ChatDisplay, VoteRequest,
                 BallotRequest, VoteState, ProfileRequest, KillMessage };
enum : uint8_t { MapVote, NextVote, RestartVote, ShuffleVote };
enum class KillNoticeKind : uint8_t { Kill, KilledBy, SelfDeath };
constexpr uint32_t KillNoticeDurationMs = 3000;
struct KillNotice
{
    std::string text;
    uint32_t map = 0, expires = 0;
};
KillNotice killNotice, deathNotice;
struct Row
{
    bool present = false;
    uint8_t team = 0;
    uint16_t country = 0;
    uint32_t ping = 0, seconds = 0;
    int32_t score = 0, lives = 0;
    std::string name;
};
std::array<Row, MAXPLAYERS> rows{}, finalRows{};
std::array<uint32_t, MAXPLAYERS> generations{}, chatTime{};
std::array<uint64_t, MAXPLAYERS> joinOrder{};
std::array<netvote::Cooldown, MAXPLAYERS> cooldown{};
netvote::BasicVote<MAXPLAYERS> vote;
uint32_t generation = 0, rosterSent = 0, snapshotSequence = 0, snapshotTime = 0;
uint32_t snapshotMap = 0, snapshotTick = 0;
double snapshotSpacing = 0;
uint64_t order = 0;
bool chatTeam = false, haveSnapshot = false, frozen = false, forceScores = false;
bool drawScores = false, drawScoreboardHint = false;
double scoreboardHintUntil = 0;
bool voteRunning = false;
int32_t autoBalance = 1;
uint8_t voteAction = 0;
std::string voteArgument, voteLabel;
uint32_t voteUntil = 0;
unsigned voteYes = 0, voteNo = 0, voteEligible = 0;
uint32_t voteEligibleMask = 0, voteVotedMask = 0;

struct Writer
{
    std::vector<uint8_t> data;
    void byte(uint8_t value) { data.push_back(value); }
    void number(uint32_t value) { for (int shift = 24; shift >= 0; shift -= 8) byte(value >> shift); }
    void text(const std::string& value) { byte(uint8_t(value.size())); data.insert(data.end(), value.begin(), value.end()); }
};
struct Reader
{
    const std::vector<uint8_t>& data;
    size_t at = 0;
    bool valid = true;
    explicit Reader(const std::vector<uint8_t>& bytes) : data(bytes) {}
    uint8_t byte() { if (at == data.size()) { valid = false; return 0; } return data[at++]; }
    uint32_t number() { uint32_t value = 0; for (int i = 0; i < 4; ++i) value = (value << 8) | byte(); return value; }
    std::string text(size_t maximum)
    {
        size_t count = byte();
        if (!valid || count > maximum || count > data.size() - at) { valid = false; return {}; }
        std::string value(data.begin() + at, data.begin() + at + count); at += count;
        if (cleanText(value, maximum) != value) valid = false;
        return value;
    }
    bool done() const { return valid && at == data.size(); }
};

bool playerSlot(int player) { return unsigned(player) < MAXPLAYERS; }
bool member(int player) { return playerSlot(player) && connected(player) && generations[player]; }

bool scoreboardAvailable()
{
    int const player = localPlayer();
    if (!playerSlot(player) || !g_player[player].ps || OSD_GetRowsCur() > 0) return false;
    constexpr int blockedModes = MODE_MENU | MODE_TYPE | MODE_SENDTOWHOM;
    return (g_player[player].ps->gm & (MODE_GAME | blockedModes)) == MODE_GAME;
}

void notice(const std::string& message)
{
    // The legacy HUD quote buffer is 178 bytes and G_AddUserQuote uses strcpy.
    // A long map vote can exceed that even though ordinary chat cannot.
    if (!dedicated()) G_AddUserQuote(cleanText(message,177).c_str());
    if (dedicated() || message.size() > 177) OSD_Printf("%s\n", message.c_str());
}

void announce(const std::string& message, int player = -1)
{
    Writer out;
    out.text(cleanText(message, 250));
    if (player < 0) { broadcast(ChatDisplay, out.data); notice(message); }
    else if (player == localPlayer() && !dedicated()) notice(message);
    else send(player, ChatDisplay, out.data);
}

void showKillNotice(KillNoticeKind kind, const std::string& name)
{
    auto& notice = kind == KillNoticeKind::Kill ? killNotice : deathNotice;
    switch (kind)
    {
        case KillNoticeKind::Kill: notice.text = "You killed " + name; break;
        case KillNoticeKind::KilledBy: notice.text = "You have been killed by " + name; break;
        case KillNoticeKind::SelfDeath: notice.text = "You have killed yourself"; break;
    }
    notice.map = mapSerial();
    notice.expires = timerGetTicks() + KillNoticeDurationMs;
}

void sendKillNotice(int player, KillNoticeKind kind, const char* name = "")
{
    auto const cleanName = cleanText(name, 31);
    if (kind != KillNoticeKind::SelfDeath && cleanName.empty()) return;
    if (player == localPlayer()) showKillNotice(kind, cleanName);

    Writer out;
    out.byte(static_cast<uint8_t>(kind));
    out.text(cleanName);
    send(player, KillMessage, out.data);
}

void drawKillNotice(const KillNotice& notice, int y, int pal, uint32_t now)
{
    if (notice.map != mapSerial() || int32_t(notice.expires - now) <= 0) return;

    auto const& font = MF_Bluefont;
    auto const* text = notice.text.c_str();
    constexpr int x = 160<<16;
    constexpr int maxWidth = 304<<16;
    constexpr int rotatespriteFlags = 2 | 8 | 16 | ROTATESPRITE_FULL16;
    int const textFlags = font.textflags | TEXT_XCENTER | TEXT_YCENTER | TEXT_LITERALESCAPE;
    int const width = G_ScreenTextSize(font.tilenum, x, y, font.zoom, 0, text, rotatespriteFlags,
        font.emptychar.x, font.emptychar.y, font.between.x, font.between.y, textFlags, 0, 0, xdim-1, ydim-1).x;
    int const zoom = width > maxWidth ? mulscale16(font.zoom, divscale16(maxWidth, width)) : font.zoom;
    G_ScreenText(font.tilenum, x, y, zoom, 0, 0, text, 0, pal, rotatespriteFlags, 0,
        font.emptychar.x, font.emptychar.y, font.between.x, font.between.y, textFlags, 0, 0, xdim-1, ydim-1);
    pub = pus = NUMPAGES;
}

std::array<netteams::Member, MAXPLAYERS> teamRoster(int excluded = -1)
{
    std::array<netteams::Member, MAXPLAYERS> result{};
    for (int player = 0; player < MAXPLAYERS; ++player)
    {
        result[player].active = member(player) && player != excluded;
        result[player].team = unsigned(g_player[player].pteam) & 1;
        result[player].joinOrder = joinOrder[player];
    }
    return result;
}

void team(int player, unsigned value)
{
    g_player[player].pteam = value;
    if (player == localPlayer()) ud.team = value;
    if (g_player[player].ps)
    {
        auto* ps = g_player[player].ps;
        ps->team = value;
        ps->palookup = g_player[player].pcolor = G_GetTeamPalette(value);
        if (playing(player) && unsigned(ps->i) < MAXSPRITES && sprite[ps->i].statnum != MAXSTATUS)
            sprite[ps->i].pal = ps->palookup;
    }
}

void balance(int excluded = -1)
{
    if (!server() || !autoBalance || !rules::teams()) return;
    for (int attempt = 0; attempt < MAXPLAYERS; ++attempt)
    {
        auto roster = teamRoster(excluded);
        int player = netteams::selectBalancePlayer(roster);
        if (player < 0) break;
        team(player, 1 - roster[player].team);
        announce(std::string(g_player[player].user_name) + " moved to " +
                 (g_player[player].pteam ? "RED" : "BLUE") + " for team balance");
    }
}

void updateRows()
{
    const uint32_t now = timerGetTicks();
    for (int player = 0; player < MAXPLAYERS; ++player)
    {
        Row& row = rows[player];
        row.present = member(player);
        if (!row.present) continue;
        row.name = cleanText(g_player[player].user_name, 31);
        row.team = unsigned(g_player[player].pteam) & 1;
        row.ping = std::min<uint32_t>(60000, ping(player));
        row.seconds = (now - connectedSince(player)) / 1000;
        row.score = rules::score(player);
        row.lives = rules::lives(player);
    }
}

std::vector<uint8_t> encodeRows()
{
    if (server()) updateRows();
    if (rules::intermission() && !frozen) { finalRows = rows; frozen = true; }
    const auto& source = frozen ? finalRows : rows;
    Writer out;
    out.number(mapSerial());
    out.byte(frozen);
    unsigned count = 0;
    for (const auto& row : source) count += row.present;
    out.byte(count);
    for (int player = 0; player < MAXPLAYERS; ++player)
    {
        const Row& row = source[player];
        if (!row.present) continue;
        out.byte(player); out.byte(row.team); out.number(row.country);
        out.number(row.ping); out.number(row.seconds); out.number(row.score);
        out.number(row.lives); out.text(row.name);
    }
    return out.data;
}

void sendRows(int recipient = -1)
{
    auto data = encodeRows();
    if (recipient < 0) broadcast(RosterMessage, data);
    else send(recipient, RosterMessage, data);
    rosterSent = timerGetTicks();
}

void sendVote(int recipient = -1)
{
    Writer out;
    uint32_t remaining = vote.remaining(timerGetTicks());
    out.number(remaining); out.byte(vote.yesCount()); out.byte(vote.noCount());
    out.byte(vote.eligibleCount());
    voteEligibleMask = voteVotedMask = 0;
    for (int i = 0; i < MAXPLAYERS; ++i)
    {
        if (vote.eligible(i,generations[i])) voteEligibleMask |= 1u << i;
        if (vote.hasVoted(i,generations[i])) voteVotedMask |= 1u << i;
    }
    out.number(voteEligibleMask); out.number(voteVotedMask); out.text(voteLabel);
    voteUntil = timerGetTicks() + remaining;
    voteRunning = remaining != 0;
    voteYes = vote.yesCount(); voteNo = vote.noCount(); voteEligible = vote.eligibleCount();
    if (recipient < 0) broadcast(VoteState, out.data);
    else send(recipient, VoteState, out.data);
}

void callVote(int player, uint8_t action, const std::string& argument)
{
    if (!member(player) || !playing(player)) return;
    if (vote.active()) { announce("A vote is already in progress", player); return; }
    if (rules::intermission()) { announce("Wait until the next map to call a vote", player); return; }
    uint32_t now = timerGetTicks();
    if (!cooldown[player].ready(now))
    {
        announce("Vote cooldown: " + std::to_string((cooldown[player].remaining(now) + 999) / 1000) + " seconds", player);
        return;
    }
    if (action > ShuffleVote || (action == MapVote && !rules::validMap(argument)) ||
        (action == ShuffleVote && !rules::teams()))
    { announce("That vote is not available", player); return; }
    std::array<uint32_t, MAXPLAYERS> eligible{};
    for (int i = 0; i < MAXPLAYERS; ++i) if (member(i) && playing(i) && !bot(i)) eligible[i] = generations[i];
    if (!vote.start(now, eligible, player, generations[player])) return;
    cooldown[player].accept(now);
    voteAction = action; voteArgument = argument;
    static const char* labels[] = { "Map: ", "Next map", "Restart map", "Shuffle teams" };
    voteLabel = labels[action];
    if (action == MapVote) voteLabel += argument;
    announce(std::string(g_player[player].user_name) + " called a vote: " + voteLabel);
    sendVote();
}

void castVote(int player, bool yes)
{
    if (member(player) && vote.cast(timerGetTicks(), player, generations[player], yes)) sendVote();
}

void chat(int player, const std::string& text, bool toTeam)
{
    if (!member(player) || text.empty()) return;
    uint32_t now = timerGetTicks();
    if (chatTime[player] && uint32_t(now - chatTime[player]) < 500) return;
    chatTime[player] = now;
    if (toTeam && !rules::teams()) { announce("Team chat is available in team games", player); return; }
    const std::string message = (toTeam ? "(TEAM) " : "") +
        std::string(g_player[player].user_name) + ": " + text;
    if (!toTeam) { announce(message); return; }
    // Identity and recipients are selected exclusively from the server roster.
    Writer out; out.text(message);
    for (int i = 0; i < MAXPLAYERS; ++i)
        if (member(i) && g_player[i].pteam == g_player[player].pteam)
        {
            if (i == localPlayer() && !dedicated()) notice(message);
            else send(i, ChatDisplay, out.data, true, false);
        }
}

void changeProfile(int player, const std::string& name, unsigned requestedTeam)
{
    if (!member(player)) return;
    std::string normalized = normalizeName(player, name);
    Bstrncpyz(g_player[player].user_name, normalized.c_str(), sizeof(g_player[player].user_name));
    if (rules::teams()) { team(player, requestedTeam & 1); balance(); }
    sendRows();
}

int command(osdcmdptr_t args)
{
    const std::string name = args->name;
    if (name == "scores") { forceScores = !forceScores; return OSDCMD_OK; }
    if (!active() || playback()) { OSD_Printf("No live multiplayer connection\n"); return OSDCMD_OK; }
    if (name == "net_socialstatus")
    {
        if (server()) updateRows();
        for (int i = 0; i < MAXPLAYERS; ++i) if (rows[i].present)
        {
            const auto& row = rows[i];
            OSD_Printf("NET social slot=%d name=%s team=%u ping=%u seconds=%u score=%d lives=%d country=%c%c final=%d\n",
                i,row.name.c_str(),row.team,row.ping,row.seconds,row.score,row.lives,
                row.country ? row.country >> 8 : '-',row.country ? row.country & 255 : '-',frozen);
        }
        int32_t remaining = int32_t(voteUntil - timerGetTicks());
        bool running = voteRunning && remaining > 0 && remaining <= int32_t(netvote::DurationMs);
        OSD_Printf("NET vote active=%d yes=%u no=%u eligible=%u required=%u remaining=%u eligible_mask=%u voted_mask=%u\n",
            running,voteYes,voteNo,voteEligible,(voteEligible*51+99)/100,running ? unsigned(remaining) : 0,
            voteEligibleMask,voteVotedMask);
    }
    else if (name == "say" || name == "say_team")
    {
        if (!args->numparms) return OSDCMD_SHOWHELP;
        std::string text;
        for (int i = 0; i < args->numparms; ++i) { if (i) text += ' '; text += args->parms[i]; }
        sendChat(text.c_str(), name == "say_team");
    }
    else if (name == "vote")
    {
        if (args->numparms != 1 || (Bstrcasecmp(args->parms[0], "yes") && Bstrcasecmp(args->parms[0], "no")))
            return OSDCMD_SHOWHELP;
        castBallot(!Bstrcasecmp(args->parms[0], "yes"));
    }
    else if (name == "callvote")
    {
        if (!args->numparms) return OSDCMD_SHOWHELP;
        std::string action = args->parms[0], argument;
        if (action == "map" && args->numparms == 2) argument = cleanText(args->parms[1], 200);
        else if ((action == "next" || action == "restart" || action == "shuffle") && args->numparms == 1) {}
        else return OSDCMD_SHOWHELP;
        requestVote(action, argument);
    }
    return OSDCMD_OK;
}

palette_t color(uint32_t rgb)
{
    static std::unordered_map<uint32_t, palette_t> colors;
    auto found = colors.find(rgb);
    if (found != colors.end()) return found->second;
    int red = (rgb >> 16) & 255, green = (rgb >> 8) & 255, blue = rgb & 255;
    int nearest = 0, distance = 0x7fffffff;
    for (int i = 0; i < 256; ++i)
    {
        int r = int(uint8_t(curpalette[i].r)) - red, g = int(uint8_t(curpalette[i].g)) - green;
        int b = int(uint8_t(curpalette[i].b)) - blue;
        int d = r*r + g*g + b*b;
        if (d < distance) distance = d, nearest = i;
    }
    palette_t result = {char(red), char(green), char(blue), char(nearest)};
    colors.emplace(rgb, result);
    return result;
}

void rect(int x, int y, int width, int height, uint32_t rgb)
{
    auto c = color(rgb);
    for (int row = 0; row < height; ++row)
        drawlinergb(x << 12, (y + row) << 12, (x + width) << 12, (y + row) << 12, c);
}

void text(int x, int y, int scale, const std::string& value, uint32_t rgb = 0xffffff)
{
    for (unsigned char c : value)
    {
        for (int row = 0; row < 8; ++row)
            for (int col = 0; col < 4; ++col)
                if (uint8_t(smalltextfont[c * 8 + row]) & (1 << (6 - col)))
                    rect(x + col * scale, y + row * scale, scale, scale, rgb);
        x += 4 * scale;
    }
}

void endpointText(int x, int y, int scale, const std::string& value, uint32_t portColor)
{
    size_t const colon = value.rfind(':');
    size_t const prefixLength = colon == std::string::npos ? value.size() : colon + 1;
    text(x, y, scale, value.substr(0, prefixLength));
    text(x + 4 * int(prefixLength) * scale, y, scale, value.substr(prefixLength), portColor);
}

void scoreboard(const std::string& endpoint, uint32_t portColor)
{
    const auto& source = frozen ? finalRows : rows;
    std::vector<int> order;
    for (int i = 0; i < MAXPLAYERS; ++i) if (source[i].present) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        if (rules::teams() && source[a].team != source[b].team) return source[a].team < source[b].team;
        return source[a].score > source[b].score;
    });
    int scale = std::max(1, std::min(xdim / 320, ydim / 220));
    int width = 316 * scale, height = (32 + int(order.size()) * 10 + (endpoint.empty() ? 0 : 4)) * scale;
    int x = (xdim - width) / 2, y = (ydim - height) / 2;
    rect(x, y, width, height, 0x121820);
    bool const intermission = rules::intermission();
    text(x + 8*scale, y + 3*scale, scale, intermission ? "FINAL SCORES" : "SCOREBOARD", 0xffcc44);
    if (int const limit = rules::scoreLimit())
        text(x + 104*scale, y + 3*scale, scale, "SCORE LIMIT " + std::to_string(limit));
    int const seconds = rules::matchSecondsRemaining();
    if (intermission)
        text(x + 192*scale, y + 3*scale, scale, "NEXT MAP IN " + std::to_string(rules::remainingSeconds()));
    else if (seconds >= 0)
    {
        char timer[32];
        std::snprintf(timer, sizeof(timer), "TIME LEFT %d:%02d", seconds / 60, seconds % 60);
        text(x + 192*scale, y + 3*scale, scale, timer, 0xffcc44);
    }
    int rowY = y + 14*scale;
    text(x+8*scale,rowY,scale,"LOC"); text(x+24*scale,rowY,scale,"PING");
    text(x+48*scale,rowY,scale,"TIME"); text(x+80*scale,rowY,scale,"NAME");
    text(x+212*scale,rowY,scale,"TEAM"); text(x+244*scale,rowY,scale,"SCORE");
    text(x+284*scale,rowY,scale,"LIVES");
    rowY += 11*scale;
    for (int player : order)
    {
        const auto& row = source[player];
        const uint32_t rgb = player == localPlayer() ? 0xffcc44 : 0xffffff;
        drawCountryFlag(netCountryFlag(row.country), x + 9*scale, rowY + scale, 8*scale, 6*scale);
        text(x+24*scale,rowY,scale,std::to_string(row.ping),rgb);
        char elapsed[16]; std::snprintf(elapsed,sizeof(elapsed),"%u:%02u",std::min(999u,row.seconds/60),row.seconds%60);
        text(x+48*scale,rowY,scale,elapsed,rgb); text(x+80*scale,rowY,scale,row.name,rgb);
        text(x+212*scale,rowY,scale,rules::teams() ? (row.team ? "RED" : "BLUE") : "-", row.team ? 0xff7070 : 0x80b8ff);
        text(x+244*scale,rowY,scale,std::to_string(row.score),rgb);
        text(x+284*scale,rowY,scale,row.lives < 0 ? "-" : std::to_string(row.lives),rgb);
        rowY += 10*scale;
    }
    if (!endpoint.empty())
        endpointText(x + width - (8 + 4 * int(endpoint.size())) * scale, y + height - 10 * scale,
                     scale, endpoint, portColor);
}

bool hostingAlone()
{
    int const player = localPlayer();
    if (!inGame() || !playing(player) || (g_player[player].ps->gm & MODE_MENU) || OSD_GetRowsCur() > 0) return false;
    for (int other = 0; other < MAXPLAYERS; ++other)
        if (other != player && connected(other) && !bot(other)) return false;
    return true;
}

void drawMatchOverlay(bool showScores)
{
    if (xdim < 320 || ydim < 200) return;
    unsigned portChanges = 0;
    const char* listenEndpoint = presence::stunEndpoint(portChanges);
    const char* localEndpoint = nullptr;
#ifdef __EMSCRIPTEN__
    localEndpoint = presence::localListenEndpoint();
    if (listenEndpoint && localEndpoint && !Bstrcmp(listenEndpoint, localEndpoint)) localEndpoint = nullptr;
#endif
    if (!showScores && ((!listenEndpoint && !localEndpoint) || !hostingAlone())) return;

    constexpr std::array<uint32_t, 8> colors = {
        0xffdf75, 0x8ab7ff, 0x9de875, 0xff8585, 0xd5a2ff, 0x77eddf, 0xffad6b, 0xff89dc,
    };
    uint32_t const portColor = colors[portChanges % colors.size()];

    // Draw the overlay across the whole screen, including margins outside the 3D view.
    const int32_t oldWx1 = wx1, oldWy1 = wy1, oldWx2 = wx2, oldWy2 = wy2;
    auto oldUpper = startumost, oldLower = startdmost;
    std::vector<int16_t> upper(xdim, 0), lower(xdim, ydim);
    wx1 = wy1 = 0; wx2 = xdim << 12; wy2 = ydim << 12;
    startumost = upper.data(); startdmost = lower.data();
    if (showScores)
    {
        std::string endpoint = listenEndpoint ? listenEndpoint : presence::connectedServerEndpoint();
#ifdef __EMSCRIPTEN__
        if (listenEndpoint)
            endpoint.insert(0, "Public UDP ");
        else if (localEndpoint)
            endpoint = std::string("Local UDP ") + localEndpoint;
#endif
        scoreboard(endpoint, portColor);
    }
    else
    {
        int const scale = std::max(1, std::min(xdim / 320, ydim / 200));
        int const margin = 4 * scale;
        int const right = xdim - margin;
        int const miniHudBottom = ud.screen_size == 4 && ud.althud && ud.hudontop ? sbarsc(::scale(42, ydim, 200)) : 0;
        int const hudBottom = std::max({::scale(ydim, fragbarheight(), 200), miniHudBottom, G_FpsDisplayBottom()});
        int const y = std::max(12 * scale, hudBottom + margin);
        auto drawAddress = [right, scale](const std::string& message, int lineY, uint32_t color)
        {
            int const x = right - 4 * int(message.size()) * scale;
            text(x + scale, lineY + scale, scale, message, 0x101010);
            endpointText(x, lineY, scale, message, color);
            // A reduced viewport can leave the address on the frame border.
            if (x < windowxy1.x || right + scale > windowxy2.x + 1 || lineY < windowxy1.y) pub = pus = NUMPAGES;
        };
#ifdef __EMSCRIPTEN__
        int const lineSpacing = 12 * scale;
        if (listenEndpoint) drawAddress(std::string("Public UDP ") + listenEndpoint, y, portColor);
        if (localEndpoint)
            drawAddress(std::string("Local UDP ") + localEndpoint, y + (listenEndpoint ? lineSpacing : 0), colors[0]);
#else
        drawAddress(std::string("Listening at ") + listenEndpoint, y, portColor);
#endif
    }
    wx1 = oldWx1; wy1 = oldWy1; wx2 = oldWx2; wy2 = oldWy2;
    startumost = oldUpper; startdmost = oldLower;
}
} // namespace

void drawCountryFlag(const uint8_t* pixels, int x, int y, int width, int height)
{
    for (int row = 0; row < 6; ++row)
        for (int col = 0; col < 8; ++col)
        {
            const auto pixel = pixels + ((row * 2) * kNetCountryFlagWidth + col * 2) * 3;
            const int left = width * col / 8;
            const int top = height * row / 6;
            const int pixelWidth = width * (col + 1) / 8 - left;
            const int pixelHeight = height * (row + 1) / 6 - top;
            if (pixelWidth && pixelHeight)
                rect(x + left, y + top, pixelWidth, pixelHeight,
                     (uint32_t(pixel[0]) << 16) | (uint32_t(pixel[1]) << 8) | pixel[2]);
        }
}

std::string normalizeName(int player, const std::string& requested)
{
    std::array<std::string, MAXPLAYERS> names{};
    for (int i = 0; i < MAXPLAYERS; ++i) if (connected(i)) names[i] = g_player[i].user_name;
    return playerName(requested, playerSlot(player) ? player : 0, names);
}

std::vector<std::pair<uint8_t, std::vector<uint8_t>>> demoState()
{
    Writer out;
    uint32_t remaining = voteRunning && int32_t(voteUntil - timerGetTicks()) > 0 ? voteUntil - timerGetTicks() : 0;
    out.number(remaining); out.byte(voteYes); out.byte(voteNo); out.byte(voteEligible);
    out.number(voteEligibleMask); out.number(voteVotedMask); out.text(voteLabel);
    return {{RosterMessage, encodeRows()}, {VoteState, out.data}};
}

void init()
{
    killNotice = {}; deathNotice = {};
    rows = {}; finalRows = {}; generations = {}; chatTime = {}; joinOrder = {}; cooldown = {};
    vote = {}; generation = rosterSent = snapshotSequence = snapshotTime = snapshotMap = 0; order = 0;
    chatTeam = haveSnapshot = frozen = forceScores = false;
    scoreboardHintUntil = 0;
    voteRunning = false;
    voteLabel.clear(); voteArgument.clear(); voteUntil = 0;
    voteYes = voteNo = voteEligible = 0;
    voteEligibleMask = voteVotedMask = 0;
    netLagReset();
}

void join(int player)
{
    if (!server() || !playerSlot(player)) return;
    generations[player] = ++generation;
    if (!generations[player]) generations[player] = ++generation;
    joinOrder[player] = ++order;
    cooldown[player] = {}; chatTime[player] = 0;
    std::string name = normalizeName(player, g_player[player].user_name);
    Bstrncpyz(g_player[player].user_name, name.c_str(), sizeof(g_player[player].user_name));
#ifndef NETCODE_DISABLE
    rows[player].country = peer(player) ? netCountryLookupIPv6(peer(player)->address.host.s6_addr) : 0;
#endif
    if (rules::teams())
    {
        unsigned count[2] = {};
        for (int i = 0; i < MAXPLAYERS; ++i) if (i != player && member(i)) ++count[unsigned(g_player[i].pteam)&1];
        team(player, autoBalance || bot(player) ? (count[1] < count[0] ? 1 : 0) : unsigned(g_player[player].pteam)&1);
    }
    sendRows();
    if (vote.active()) sendVote(player);
}

void leave(int player, bool announceDeparture)
{
    if (!server() || !playerSlot(player)) return;
    generations[player] = 0; rows[player].present = false;
    if (announceDeparture) announce(std::string(g_player[player].user_name) + " left the server.");
    balance(player); sendRows();
    if (vote.active()) sendVote();
}

void ready(int player, bool firstJoin)
{
    if (!server() || !member(player)) return;
    sendRows(player);
    if (vote.active()) sendVote(player);
    if (firstJoin) announce(std::string(g_player[player].user_name) + " joined the server.");
}

void shuffle()
{
    if (!server() || !rules::teams()) return;
    auto assignments = netteams::shuffleTeams(teamRoster(), timerGetTicks());
    for (int i = 0; i < MAXPLAYERS; ++i) if (assignments[i] >= 0) team(i, assignments[i]);
    announce("Teams shuffled"); sendRows();
}

void tick()
{
    if (!active()) return;
    if (server())
    {
        uint32_t now = timerGetTicks();
        if (uint32_t(now - rosterSent) >= 1000) { balance(); sendRows(); }
        if (vote.active() && rules::intermission())
        {
            vote.cancel(true); sendVote(); announce("Vote cancelled: match ended");
        }
        auto result = vote.poll(now);
        if (result != netvote::Result::NoResult)
        {
            sendVote();
            announce(result == netvote::Result::Passed ? "Vote passed" : "Vote failed");
            if (result == netvote::Result::Passed)
            {
                if (voteAction == MapVote) queueMap(voteArgument);
                else if (voteAction == NextVote) rules::nextMap();
                else if (voteAction == RestartVote) queueMap(mapName(), true);
                else shuffle();
            }
        }
    }
    if (rules::intermission() && !frozen)
    {
        if (server()) { updateRows(); sendRows(); }
        finalRows = rows; frozen = true;
    }
    else if (!rules::intermission()) frozen = false;
}

void profile()
{
    if (!active() || playback()) return;
    if (server()) changeProfile(localPlayer(), szPlayerName, ud.team);
    else
    {
        Writer out; out.text(cleanText(szPlayerName,31)); out.byte(unsigned(ud.team)&1);
        send(-1, ProfileRequest, out.data);
    }
}

void sendChat(const char* message, bool toTeam)
{
    if (!active() || playback() || !message) return;
    std::string value = cleanText(message, 120);
    if (value.empty()) return;
    if (server() && dedicated())
    {
        if (!toTeam) announce("SERVER: " + value);
        else notice("The dedicated server has no team; use say for public announcements");
    }
    else if (server()) chat(localPlayer(), value, toTeam);
    else { Writer out; out.byte(toTeam); out.text(value); send(-1, ChatRequest, out.data); }
}

void playerFragged(int victim, int killer)
{
    if (!server() || !playing(victim) || !playerSlot(killer)) return;
    if (victim == killer)
        sendKillNotice(victim, KillNoticeKind::SelfDeath);
    else
    {
        sendKillNotice(victim, KillNoticeKind::KilledBy, g_player[killer].user_name);
        if (playing(killer)) sendKillNotice(killer, KillNoticeKind::Kill, g_player[victim].user_name);
    }
}

void chatInput()
{
    if (KB_KeyPressed(sc_Tab)) { chatTeam = !chatTeam; KB_ClearKeyDown(sc_Tab); }
    if (!rules::teams()) chatTeam = false;
    minitext(12, 142, chatTeam ? "TEAM CHAT (TAB: PUBLIC)" : "PUBLIC CHAT (TAB: TEAM)", 0, 2|8|16);
    int result = I_EnterText(typebuf, 120, 0);
    mpgametext(12<<16,155<<16,typebuf,0,2|8|16|ROTATESPRITE_FULL16,0,TEXT_LITERALESCAPE);
    if (result)
    {
        if (result > 0) sendChat(typebuf, chatTeam);
        typebuf[0] = 0;
        g_player[myconnectindex].ps->gm &= ~(MODE_TYPE|MODE_SENDTOWHOM);
        KB_ClearKeyDown(sc_Enter);
    }
}

void input()
{
    if (!active() || playback() || dedicated() || !playerSlot(localPlayer())) return;
    int32_t left = int32_t(voteUntil - timerGetTicks());
    uint32_t bit = 1u << localPlayer();
    if (!voteRunning || left <= 0 || left > int32_t(netvote::DurationMs) || !(voteEligibleMask & bit) || (voteVotedMask & bit)) return;
    auto ps = g_player[localPlayer()].ps;
    if (!ps || (ps->gm & (MODE_MENU|MODE_TYPE|MODE_SENDTOWHOM)) || SHIFTS_IS_PRESSED || ALT_IS_PRESSED || WIN_IS_PRESSED) return;
    bool yes = KB_UnBoundKeyPressed(sc_F1);
    bool no = KB_UnBoundKeyPressed(sc_F2);
    if (!yes && !no) return;
    KB_ClearKeyDown(sc_F1); KB_ClearKeyDown(sc_F2);
    castBallot(yes);
}

void requestVote(const std::string& action, const std::string& map)
{
    if (!active() || playback()) return;
    uint8_t kind;
    if (action == "map") kind = MapVote;
    else if (action == "next") kind = NextVote;
    else if (action == "restart") kind = RestartVote;
    else if (action == "shuffle") kind = ShuffleVote;
    else return;
    const auto argument = cleanText(map,200);
    if (server()) callVote(localPlayer(),kind,argument);
    else { Writer out; out.byte(kind); out.text(argument); send(-1,VoteRequest,out.data); }
}

void castBallot(bool yes)
{
    if (!active() || playback()) return;
    if (server()) castVote(localPlayer(),yes);
    else
    {
        send(-1,BallotRequest,{uint8_t(yes)});
        if (playerSlot(localPlayer())) voteVotedMask |= 1u << localPlayer();
    }
}

bool handle(int sender, uint8_t type, const std::vector<uint8_t>& payload)
{
    if (type < RosterMessage || type > KillMessage) return false;
    Reader in(payload);
    if (server())
    {
        if (!member(sender)) return true;
        if (type == ChatRequest)
        {
            uint8_t toTeam = in.byte(); auto value = in.text(120);
            if (in.done() && toTeam <= 1) chat(sender, value, toTeam);
        }
        else if (type == VoteRequest)
        {
            uint8_t action = in.byte(); auto argument = in.text(200);
            if (in.done()) callVote(sender, action, argument);
        }
        else if (type == BallotRequest)
        {
            uint8_t yes = in.byte(); if (in.done() && yes <= 1) castVote(sender, yes);
        }
        else if (type == ProfileRequest)
        {
            auto name = in.text(31); unsigned desiredTeam = in.byte();
            if (in.done() && desiredTeam < 2) changeProfile(sender,name,desiredTeam);
        }
        return true;
    }
    if (sender != -1) return true;
    if (type == ChatDisplay)
    {
        auto value = in.text(250); if (in.done()) notice(value);
    }
    else if (type == KillMessage)
    {
        auto const kind = static_cast<KillNoticeKind>(in.byte());
        auto const name = in.text(31);
        if (in.done() && kind <= KillNoticeKind::SelfDeath && (kind == KillNoticeKind::SelfDeath) == name.empty())
            showKillNotice(kind, name);
    }
    else if (type == RosterMessage)
    {
        std::array<Row, MAXPLAYERS> incoming{};
        uint32_t serial = in.number();
        uint8_t final = in.byte();
        unsigned count = in.byte();
        if (count > MAXPLAYERS || final > 1 || serial != mapSerial()) return true;
        for (unsigned i = 0; i < count; ++i)
        {
            unsigned slot = in.byte();
            if (!in.valid || slot >= MAXPLAYERS || incoming[slot].present) return true;
            Row& row = incoming[slot]; row.present = true; row.team = in.byte();
            uint32_t country = in.number(); row.country = country;
            row.ping = in.number(); row.seconds = in.number(); row.score = int32_t(in.number());
            row.lives = int32_t(in.number()); row.name = in.text(31);
            if (row.team > 1 || country > 65535 || row.ping > 60000 || row.name.empty()) return true;
        }
        if (in.done())
        {
            rows = std::move(incoming);
            if (final) { finalRows = rows; frozen = true; }
            for (int i = 0; i < MAXPLAYERS; ++i) if (rows[i].present)
            {
                Bstrncpyz(g_player[i].user_name,rows[i].name.c_str(),sizeof(g_player[i].user_name));
                if (rules::teams()) team(i,rows[i].team);
            }
        }
    }
    else if (type == VoteState)
    {
        uint32_t remaining = in.number(); unsigned yes = in.byte(), no = in.byte(), eligible = in.byte();
        uint32_t eligibleMask = in.number(), votedMask = in.number();
        auto label = in.text(250);
        if (in.done() && remaining <= netvote::DurationMs && eligible <= MAXPLAYERS && yes+no <= eligible &&
            eligibleMask < (1u << MAXPLAYERS) && !(votedMask & ~eligibleMask))
        {
            voteUntil = timerGetTicks() + remaining; voteYes = yes; voteNo = no;
            voteRunning = remaining != 0;
            voteEligible = eligible; voteLabel = std::move(label);
            voteEligibleMask = eligibleMask; voteVotedMask = votedMask;
        }
    }
    return true;
}

void snapshot(uint32_t sequence, unsigned pending, bool rateDelayed)
{
    if (snapshotMap != mapSerial())
    {
        snapshotMap = mapSerial(); haveSnapshot = false; frozen = false;
        netLagReset();
    }
    uint32_t gap = haveSnapshot ? sequence - snapshotSequence : 1;
    if (haveSnapshot && (gap == 0 || gap > 0x7fffffffu)) return;
    auto const tick = rnet::tick();
    auto const span = tick - snapshotTick;
    if (!haveSnapshot) snapshotSpacing = 0;
    else if (span && span <= TickRate) {
        double const spacing = std::max(1.0, double(span) / gap);
        snapshotSpacing = snapshotSpacing > 0 ? (7 * snapshotSpacing + spacing) / 8 : spacing;
    }
    netLagometerSnapshot(ping(localPlayer()), int(gap - 1), rateDelayed, tick, TickRate);
    netLagometerCommandAck(pending);
    snapshotSequence = sequence; snapshotTime = timerGetTicks(); snapshotTick = tick; haveSnapshot = true;
}

void frame(int timingOffsetMs) { netLagFrame(timingOffsetMs); }

void scoreboardInput()
{
    if (BUTTONJUSTPRESSED(gamefunc_Show_DukeMatch_Scores) && !ud.pause_on
        && !rules::intermission() && scoreboardAvailable())
        forceScores = !forceScores;
}

void prepareDraw()
{
    bool const showScores = active() && inGame() && !demoPlayer::packetPlaybackMenu()
        && (rules::intermission() || (forceScores && scoreboardAvailable()));
    bool showScoreboardHint = false;
    if (client() && inGame() && !showScores && !rules::intermission()
        && !rules::cinematicPlaying() && scoreboardAvailable())
    {
        auto const now = timerGetFractionalTicks();
        if (scoreboardHintUntil == 0) scoreboardHintUntil = now + 3000;
        showScoreboardHint = now < scoreboardHintUntil;
    }
    // The classic renderer can leave old pixels where no world geometry is drawn.
    if (((drawScores && !showScores) || (drawScoreboardHint && !showScoreboardHint))
        && videoGetRenderMode() == REND_CLASSIC)
        videoClearScreen(0);
    drawScores = showScores;
    drawScoreboardHint = showScoreboardHint;
}

void draw()
{
    if (!active() || dedicated()) return;
    if (!rules::intermission()) frozen = false;
    if (client() && !playback() && haveSnapshot)
    {
        uint32_t age = timerGetTicks() - snapshotTime;
        // A fractional server cadence can alternate between tick intervals.
        // Round up to allow the longer normal gap before showing a late frame.
        unsigned const ticks = snapshotSpacing > 0 ? unsigned(std::ceil(snapshotSpacing - 0.01)) : 2;
        int const expectedMs = (ticks * 1000 + TickRate - 1) / TickRate;
        netLagFrame(int(std::min(age, 60000u)) - expectedMs);
        bool const expectingSnapshots = inGame() && !rules::intermission() && !rules::cinematicPlaying();
        netLagometerSnapshotAge(expectingSnapshots ? age : 0);
        netLagDraw(scale(ydim, fragbarheight(), 200));
    }
    // The toolbar handles input after prepareDraw, and can be revealed in this frame.
    bool const showScores = demoPlayer::packetPlaybackMenu() ? inGame() && demoPlayer::showScoreboard() : drawScores;
    drawMatchOverlay(showScores);
    // The scoreboard can cover the frame and status bar outside the 3D view.
    if (showScores) pub = pus = NUMPAGES;
    // Recorded kill notices are addressed to the recording's viewpoint.
    bool const viewReceivesNotices = !playback() || screenpeek == localPlayer();
    if (viewReceivesNotices && hud_killmessages && inGame() && !showScores && !rules::cinematicPlaying() && scoreboardAvailable())
    {
        auto const now = timerGetTicks();
        drawKillNotice(killNotice, 50<<16, MF_Bluefont.pal, now);
        drawKillNotice(deathNotice, 150<<16, G_GetTeamPalette(1), now);
    }
    int const labelY = std::max(25, fragbarheight() + 1);
    if (drawScoreboardHint)
    {
#ifdef __EMSCRIPTEN__
        for (auto const key : ud.config.KeyboardKeys[gamefunc_Show_DukeMatch_Scores])
        {
            if (!key || key == 0xff || !CONTROL_KeyIsBound(key))
                continue;
            auto const &binding = CONTROL_KeyBinds[key];
            if (!OSD_CommandListContains(binding.cmdstr, "gamefunc_Show_DukeMatch_Scores"))
                continue;
            char hint[64];
            Bsnprintf(hint, sizeof(hint), "Press %s for scoreboard", binding.key);
            mpgametext(8<<16, (labelY + 16)<<16, hint, 0, 0, 0, TEXT_LITERALESCAPE);
            break;
        }
#else
        gametext(8, labelY + 16, "Press F11 for scoreboard");
#endif
        pub = pus = NUMPAGES;
    }
    int32_t left = int32_t(voteUntil - timerGetTicks());
    if (left <= 0) voteRunning = false;
    if (voteRunning && left > 0 && left <= int32_t(netvote::DurationMs))
    {
        minitext(8,labelY,voteLabel.c_str(),0,2|8|16);
        char label[100];
        uint32_t bit = playerSlot(localPlayer()) ? 1u << localPlayer() : 0;
        const char* prompt = !(voteEligibleMask & bit) ? "SPECTATING VOTE" :
            (voteVotedMask & bit) ? "VOTE RECORDED" : "F1 YES / F2 NO";
        std::snprintf(label,sizeof(label),"YES %u  NO %u  NEED %u/%u  %ds  %s",voteYes,voteNo,
                      (voteEligible*51+99)/100,voteEligible,(left+999)/1000,prompt);
        minitext(8,labelY+8,label,0,2|8|16);
    }
}

void registerCommands()
{
    static osdcvardata_t vars[] = {
        {"cl_lagometer","show network latency and snapshot loss",&gNetLagometer,CVAR_BOOL,0,1},
        {"net_lagometer","show network latency and snapshot loss",&gNetLagometer,CVAR_BOOL,0,1},
        {"sv_autoteambalance","keep team sizes within one player",&autoBalance,CVAR_BOOL,0,1},
    };
    for (auto& var : vars) OSD_RegisterCvar(&var, osdcmd_cvar_set);
    OSD_RegisterFunction("say","say <message>: public chat",command);
    OSD_RegisterFunction("say_team","say_team <message>: chat with your team",command);
    OSD_RegisterFunction("scores","scores: toggle multiplayer scoreboard",command);
    OSD_RegisterFunction("net_socialstatus","net_socialstatus: print trusted scoreboard and current vote",command);
    OSD_RegisterFunction("callvote","callvote <map MAP|next|restart|shuffle>: start a 30-second vote",command);
    OSD_RegisterFunction("vote","vote <yes|no>: cast your ballot",command);
}
} }
