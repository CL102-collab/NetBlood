// SPDX-License-Identifier: GPL-2.0-or-later
#include "build.h"
#include "../../build/src/engine_priv.h"
#include "common_game.h"
#include "crc32.h"
#include "globals.h"
#include "levels.h"
#include "resource.h"
#include "sound.h"
#include "tile.h"
#include "netcontent.h"
#include "view.h"
#include <algorithm>
#include <string>
#include <vector>

extern char *pUserRFF, *pUserSoundRFF, *pUserTiles;

namespace {
constexpr uint32_t kContentFingerprintVersion = 9;
bool contentFrozen = false;
std::vector<netassets::Asset> contentManifest;
NetContentCompatibility contentCompatibility;
bool stockArtRules = false;

struct KnownFile
{
    const char* key;
    uint64_t size;
    const char* md5;
};

// Verify the exact bytes from the three releases. DOS 1.21 and Fresh Supply
// ship the same INI, and only Refreshed Supply has TILES018.ART.
constexpr KnownFile knownVariants[] = {
    { "ini:episode", 13092, "8976521c7480efa7a9d79c8307ceedae" },
    { "ini:episode", 16768, "8aefda357a1f9e42c27cda8c15650506" },
    { "art:3", 960629, "c83d5817354b21e9731f3a3fd9607d8a" },
    { "art:3", 960629, "8758a7f754585a910676f1be4d1bfdd0" },
    { "art:18", 4758033, "7572d32f66bf9265800e1e15b8d5cbbc" },
};

bool matchesFile(const netassets::Asset& asset, const KnownFile& known)
{
    return asset.key == known.key && asset.size == known.size && netassets::hex(asset.md5) == known.md5;
}

bool isKnownVariant(const netassets::Asset& asset)
{
    return std::any_of(std::begin(knownVariants), std::end(knownVariants),
        [&](const KnownFile& known) { return matchesFile(asset, known); });
}

std::string canonicalName(std::string name)
{
    for (auto& ch : name)
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    return name;
}

// Expose a useful game-relative filename, never an absolute server install path
// or a path that could be interpreted as a console escape by the receiving UI.
std::string displayName(const char* path)
{
    std::string name = path ? path : "";
    std::replace(name.begin(), name.end(), '\\', '/');
    while (name.compare(0, 2, "./") == 0) name.erase(0, 2);
    if ((!name.empty() && name[0] == '/') || name.find(':') != std::string::npos ||
        name.compare(0, 3, "../") == 0 || name.find("/../") != std::string::npos)
        name.erase(0, name.find_last_of('/') + 1);
    for (auto& ch : name)
        if (uint8_t(ch) < 32 || uint8_t(ch) == 127) ch = '?';
    return name;
}

bool cinematicVideoType(const char* type)
{
    return type && (!Bstrcasecmp(type, "SMK") || !Bstrcasecmp(type, "OGV"));
}

bool sameCinematicFile(const char* path, const std::string& declared)
{
    if (!path || !*path || declared.empty()) return false;
    auto name = canonicalName(displayName(path));
    auto expected = canonicalName(displayName(declared.c_str()));
    // Movie lookup also searches a basename under movie/, movies/, video/,
    // and videos/, including old DOS absolute paths in installed INI files.
    name.erase(0, name.find_last_of('/') + 1);
    expected.erase(0, expected.find_last_of('/') + 1);
    return name == expected;
}

std::vector<LevelCinematic> cinematicAudio()
{
    std::vector<LevelCinematic> scenes;
    for (int episode = 0; episode < gEpisodeCount; ++episode)
    {
        auto const& info = gEpisodeInfo[episode];
        if (info.nLevels > 0)
        {
            LevelCinematic outro;
            if (levelGetOutroCinematic(episode, 0, outro)) scenes.push_back(std::move(outro));
        }
        for (int level = 0; level < info.nLevels; ++level)
            levelCollectIntroCinematics(episode, level, scenes, true);
    }
    return scenes;
}

bool optionalCinematicFile(const char* path)
{
    const char* extension = path ? Bstrrchr(path, '.') : nullptr;
    if (!extension) return false;
    if (cinematicVideoType(extension + 1)) return true;
    if (Bstrcasecmp(extension + 1, "WAV")) return false;
    for (auto const& scene : cinematicAudio())
    {
        if (sameCinematicFile(path, scene.audio)) return true;
        if (scene.audioResource <= 0) continue;
        for (unsigned i = 0; i < gSoundRes.count; ++i)
        {
            auto const& node = gSoundRes.dict[i];
            if (node.id != unsigned(scene.audioResource) || !node.type || !node.name || Bstrcasecmp(node.type, "WAV")) continue;
            auto const name = std::string(node.name) + ".WAV";
            if (sameCinematicFile(path, name) || (node.path && sameCinematicFile(path, node.path))) return true;
        }
    }
    return false;
}

bool optionalCinematicResource(const DICTNODE& node, const char* domain)
{
    if (cinematicVideoType(node.type)) return true;
    // RAW samples and gameplay metadata remain mandatory, even when their
    // filenames or numeric IDs coincide with a movie's WAV accompaniment.
    if (!node.type || Bstrcasecmp(node.type, "WAV")) return false;
    auto const name = std::string(node.name) + ".WAV";
    if (optionalCinematicFile(name.c_str()) || (node.path && optionalCinematicFile(node.path))) return true;
    if (!std::strcmp(domain, "sound"))
        for (auto const& scene : cinematicAudio())
            if (scene.audioResource > 0 && node.id == unsigned(scene.audioResource)) return true;
    return false;
}

void rememberAsset(std::string key, const char* path, uint64_t size, const netassets::Digest& md5)
{
    netassets::Asset asset;
    asset.key = std::move(key);
    asset.name = displayName(path);
    asset.size = size;
    asset.md5 = md5;
    if (asset.name.empty()) return;
    auto existing = std::find_if(contentManifest.begin(), contentManifest.end(),
        [&](const netassets::Asset& entry) { return entry.key == asset.key; });
    if (existing == contentManifest.end()) contentManifest.push_back(std::move(asset));
    else *existing = std::move(asset);
}

bool readAsset(const char* path, bool searchMod, netassets::Asset& asset)
{
    auto const file = searchMod ? kopen4loadfrommod(path, 0) : kopen4load(path, 0);
    if (file == buildvfs_kfd_invalid) return false;
    auto const size = kfilelength(file);
    netassets::MD5 md5;
    uint64_t bytes = 0;
    uint8_t buffer[65536];
    int count;
    while ((count = kread(file, buffer, sizeof(buffer))) > 0)
    {
        md5.update(buffer, count);
        bytes += count;
    }
    kclose(file);
    if (size < 0 || bytes != uint64_t(size)) return false;
    asset.name = displayName(path);
    asset.size = bytes;
    asset.md5 = md5.finish();
    return true;
}

bool safeRelativeName(const std::string& name)
{
    if (name.empty() || name[0] == '/' || name[0] == '\\' || name.find(':') != std::string::npos)
        return false;
    size_t pos = 0;
    while (pos < name.size())
    {
        auto const end = name.find_first_of("/\\", pos);
        auto const component = name.substr(pos, end == std::string::npos ? end : end - pos);
        if (component.empty() || component == "." || component == "..") return false;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return name.back() != '/' && name.back() != '\\';
}

void addNumber(uint32_t& crc, uint32_t value)
{
    uint8_t bytes[4] = {uint8_t(value), uint8_t(value >> 8), uint8_t(value >> 16), uint8_t(value >> 24)};
    crc = Bcrc32(bytes, sizeof(bytes), crc);
}
void addText(uint32_t& crc, const char* text)
{
    addNumber(crc, uint32_t(Bstrlen(text)));
    crc = Bcrc32(text, Bstrlen(text), crc);
}
void addFile(uint32_t& crc, const char* path, const std::string& key)
{
    const auto file = kopen4loadfrommod(path, 0);
    if (file == buildvfs_kfd_invalid) { addNumber(crc, 0); return; }
    addNumber(crc, 1);
    const auto size = kfilelength(file);
    addNumber(crc, size);
    netassets::MD5 md5;
    uint64_t bytes = 0;
    uint8_t buffer[65536];
    int count;
    while ((count = kread(file, buffer, sizeof(buffer))) > 0)
    {
        crc = Bcrc32(buffer, count, crc);
        md5.update(buffer, count);
        bytes += count;
    }
    kclose(file);
    if (size >= 0 && bytes == uint64_t(size)) rememberAsset(key, path, bytes, md5.finish());
}
void addOverrides(uint32_t& crc, Resource& resources, const char* domain)
{
    std::vector<DICTNODE*> nodes;
    for (unsigned i = 0; i < resources.count; ++i)
    {
        auto* node = &resources.dict[i];
        if (!node->name || !node->type || !(node->flags & (DICT_EXTERNAL | DICT_BUFFER))) continue;
        // Maps are identified separately at each level change. Only resources
        // that affect simulation or event interpretation belong in this set.
        if (!Bstrcasecmp(node->type, "QAV") || !Bstrcasecmp(node->type, "SEQ") ||
            !Bstrcasecmp(node->type, "DAT") || !Bstrcasecmp(node->type, "SFX")) nodes.push_back(node);
    }
    std::sort(nodes.begin(), nodes.end(), [](const DICTNODE* a, const DICTNODE* b) {
        int order = Bstrcasecmp(a->type, b->type);
        if (!order) order = Bstrcasecmp(a->name, b->name);
        return order ? order < 0 : a->id < b->id;
    });
    addNumber(crc, nodes.size());
    for (auto* node : nodes)
    {
        std::string name = std::string(node->name) + "." + node->type;
        for (auto& ch : name) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        addText(crc, name.c_str()); addNumber(crc, node->id); addNumber(crc, node->size);
        std::vector<uint8_t> original(node->size);
        // Cached QAVs contain mutable drawing fields. Read original resource
        // bytes instead, without disturbing cache locks or gameplay state.
        if (node->size) { resources.Read(node, original.data()); crc = Bcrc32(original.data(), original.size(), crc); }
        netassets::MD5 md5;
        md5.update(original.data(), original.size());
        rememberAsset(std::string("resource:") + domain + ":" + canonicalName(displayName(name.c_str())) + ":" + std::to_string(node->id),
                      node->path ? node->path : name.c_str(), node->size, md5.finish());
    }
}

void addOtherOverrides(Resource& resources, const char* domain)
{
    for (unsigned i = 0; i < resources.count; ++i)
    {
        auto* node = &resources.dict[i];
        if (!node->name || !node->type || !(node->flags & (DICT_EXTERNAL | DICT_BUFFER))) continue;
        // Maps use the separate on-demand download protocol. These other
        // resources include RAW sound samples and palette/voxel replacements.
        if (!Bstrcasecmp(node->type, "MAP") || !Bstrcasecmp(node->type, "QAV") ||
            !Bstrcasecmp(node->type, "SEQ") || !Bstrcasecmp(node->type, "DAT") ||
            !Bstrcasecmp(node->type, "SFX") || optionalCinematicResource(*node, domain)) continue;
        auto const name = canonicalName(std::string(node->name) + (node->type[0] ? "." : "") + node->type);
        std::vector<uint8_t> original(node->size);
        if (node->size) resources.Read(node, original.data());
        netassets::MD5 md5;
        md5.update(original.data(), original.size());
        rememberAsset(std::string("resource:") + domain + ":" + canonicalName(displayName(name.c_str())) + ":" + std::to_string(node->id),
                      node->path ? node->path : name.c_str(), node->size, md5.finish());
    }
}

void addDeferredOverrides(Resource& resources, const char* domain)
{
    for (unsigned i = 0; i < resources.count; ++i)
    {
        auto const* node = &resources.dict[i];
        if (!node->name || !node->type || (node->flags & (DICT_EXTERNAL | DICT_BUFFER)) ||
            !Bstrcasecmp(node->type, "MAP") || optionalCinematicResource(*node, domain)) continue;
        // Name-based Resource::Lookup will prefer this loose file when first
        // used, potentially after the startup manifest has been frozen. Probe
        // with the same VFS precedence without changing the resource index.
        auto const name = std::string(node->name) + (node->type[0] ? "." : "") + node->type;
        netassets::Asset asset;
        if (readAsset(name.c_str(), true, asset))
            rememberAsset(std::string("resource:") + domain + ":" + canonicalName(displayName(name.c_str())) + ":" + std::to_string(node->id),
                          name.c_str(), asset.size, asset.md5);
    }
}

bool isBaseArt(const netassets::Asset& asset)
{
    return asset.key.compare(0, 4, "art:") == 0;
}

void addDigestNumber(netassets::MD5& digest, uint64_t value)
{
    uint8_t bytes[8];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(value >> (i * 8));
    digest.update(bytes, sizeof(bytes));
}

void addDigestText(netassets::MD5& digest, const std::string& text)
{
    addDigestNumber(digest, text.size());
    digest.update(text.data(), text.size());
}

void addDigestAsset(netassets::MD5& digest, const netassets::Asset& asset)
{
    addDigestText(digest, asset.key);
    addDigestNumber(digest, asset.size);
    digest.update(asset.md5.data(), asset.md5.size());
}

void addCampaignGameplay(netassets::MD5& digest)
{
    // Episode settings drive map ordering, vote eligibility and level exits.
    // Titles, messages, weather, music and cinematic paths are presentation.
    addDigestNumber(digest, gEpisodeCount);
    for (int episode = 0; episode < gEpisodeCount; ++episode)
    {
        const auto& info = gEpisodeInfo[episode];
        addDigestNumber(digest, info.nLevels);
        addDigestNumber(digest, info.bloodbath);
        for (int level = 0; level < info.nLevels; ++level)
        {
            const auto& map = info.levelsInfo[level];
            addDigestText(digest, canonicalName(std::string(map.Filename, strnlen(map.Filename, sizeof(map.Filename)))));
            addDigestNumber(digest, uint32_t(map.EndingA));
            addDigestNumber(digest, uint32_t(map.EndingB));
        }
    }
}

netassets::MD5& tileDigest(int tile, netassets::MD5& gameplay, std::array<netassets::MD5, 3>& conditional)
{
    if (tile == 836) return conditional[0];
    if (tile >= 4608 && tile <= 5631) return conditional[1];
    if (tile == kCrosshairTile) return conditional[2];
    return gameplay;
}

void addTileGameplay(netassets::MD5& gameplay, std::array<netassets::MD5, 3>& conditional)
{
    std::vector<uint8_t> pixels;
    bool complete = true;
    for (int i = 0; i < MAXTILES; ++i)
    {
        auto& digest = tileDigest(i, gameplay, conditional);
        const auto& size = tilesiz[i];
        const auto& animation = picanm[i];
        const uint8_t metadata[] = {
            uint8_t(i), uint8_t(i >> 8),
            uint8_t(size.x), uint8_t(uint16_t(size.x) >> 8),
            uint8_t(size.y), uint8_t(uint16_t(size.y) >> 8),
            animation.num, uint8_t(animation.xofs), uint8_t(animation.yofs),
            animation.sf, animation.extra, animation.tileflags, uint8_t(surfType[i]),
        };
        digest.update(metadata, sizeof(metadata));
        if (!size.x || !size.y)
            continue;

        const int area = int(size.x) * size.y;
        // Avoid unbounded allocation and generated rotations that write to the
        // engine cache. An uninspected tile requires identical raw ART below.
        if (size.x < 0 || size.y < 0 || area > 16 * 1024 * 1024 || rottile[i].owner >= 0)
        {
            complete = false;
            continue;
        }

        pixels.assign(area, 255);
        tileLoadData(i, area, reinterpret_cast<char*>(pixels.data()));
        // Masked hitscan samples palette index 255. Color changes within the
        // same transparency mask leave both collision and hitscan unaffected.
        for (auto& pixel : pixels)
            pixel = pixel == 255;
        digest.update(pixels.data(), pixels.size());
    }
    addDigestNumber(gameplay, complete);
    if (!complete)
        for (const auto& asset : contentManifest)
            if (isBaseArt(asset))
                addDigestAsset(gameplay, asset);
}

bool verifyStockArtRules()
{
    netassets::Asset surface;
    if (!readAsset("SURFACE.DAT", true, surface))
        return false;
    const auto surfaceDigest = netassets::hex(surface.md5);
    if ((surface.size != 4096 || surfaceDigest != "400fe5973ef1feff140cfa6f7ac549bf") &&
        (surface.size != 5172 || surfaceDigest != "8f37053a165f3f7bd9d96eba61e949c5"))
        return false;

    constexpr KnownFile stockSystem { "rff:system", 9570681, "50e921649a91b2f707af8ef89141e468" };
    constexpr KnownFile stockDef { "source:BLOOD.DEF", 28, "36a369a2b1b0f442f181841594efc6aa" };
    constexpr KnownFile widescreenDef { "source:BLOOD_WIDESCREEN.DEF", 3490, "6024f4998e86b5dd5260f8b0cb9be2ee" };
    constexpr char bundledQav[] = "resource:system:NEWCANDOWN2.QAV:";
    bool haveStockSystem = false;
    for (const auto& asset : contentManifest)
    {
        if (matchesFile(asset, stockSystem))
            haveStockSystem = true;
        if (asset.key.compare(0, 7, "source:") == 0)
        {
            const auto extension = asset.key.find_last_of('.');
            if (extension != std::string::npos && (asset.key.compare(extension, std::string::npos, ".DEF") == 0 ||
                                                   asset.key.compare(extension, std::string::npos, ".RFS") == 0) &&
                !matchesFile(asset, stockDef) && !matchesFile(asset, widescreenDef))
                return false;
        }
        if (asset.key.compare(0, 9, "resource:") == 0)
        {
            // Sequence pictures can introduce tiles that were absent from the
            // original map. The official bundled QAV only draws weapon HUD art.
            if (asset.key.find(".SEQ:") != std::string::npos || asset.key.find(".DAT:") != std::string::npos ||
                asset.key.find(".SFX:") != std::string::npos)
                return false;
            if (asset.key.find(".QAV:") != std::string::npos &&
                (asset.key.compare(0, sizeof(bundledQav)-1, bundledQav) != 0 ||
                 asset.size != 1464 || netassets::hex(asset.md5) != "0e14e1b6f10dc92648af791bfb490442"))
                return false;
        }
    }
    return haveStockSystem;
}

void freezeCompatibility()
{
    netassets::MD5 gameplay;
    static constexpr char version[] = "NBlood gameplay compatibility v1";
    gameplay.update(version, sizeof(version));
    for (const auto& asset : contentManifest)
        if (!isBaseArt(asset) && asset.key != "ini:episode")
            addDigestAsset(gameplay, asset);
    addCampaignGameplay(gameplay);

    std::array<netassets::MD5, 3> conditional;
    addTileGameplay(gameplay, conditional);
    contentCompatibility.gameplay = gameplay.finish();
    for (size_t i = 0; i < conditional.size(); ++i)
        contentCompatibility.conditionalArt[i] = conditional[i].finish();
    stockArtRules = verifyStockArtRules();
}
}

uint32_t netContentCRC()
{
    static uint32_t fingerprint = 0;
    if (contentFrozen) return fingerprint;
    // Resource scripts may have tracked loose audio before levelLoadDefaults
    // established which files accompany cinematics. Reclassify those sources
    // now, while keeping complete archives and gameplay resources mandatory.
    contentManifest.erase(std::remove_if(contentManifest.begin(), contentManifest.end(),
        [](const netassets::Asset& asset) {
            return asset.key.compare(0, 7, "source:") == 0 && optionalCinematicFile(asset.name.c_str());
        }), contentManifest.end());
    uint32_t crc = 0;
    addText(crc, "NBlood authoritative content v2");
    // Keep the content fingerprint stable across player-capacity protocol changes
    // so old packet demos can still verify their gameplay assets.
    addNumber(crc, kContentFingerprintVersion);
    // The INI selects episode progression, map names and cinematics. Matching
    // resource archives alone must not allow clients to use another campaign.
    addFile(crc, BloodIniFile, "ini:episode");
    addFile(crc, pUserRFF ? pUserRFF : "BLOOD.RFF", "rff:system");
    addFile(crc, pUserSoundRFF ? pUserSoundRFF : "SOUNDS.RFF", "rff:sound");
    for (unsigned index = 0; index < MAXARTFILES_BASE; ++index)
    {
        char path[BMAX_PATH];
        Bsnprintf(path, sizeof(path), "%s%03u.ART", pUserTiles ? pUserTiles : "TILES", index);
        addNumber(crc, index); addFile(crc, path, "art:" + std::to_string(index));
    }
    addOverrides(crc, gSysRes, "system"); addOverrides(crc, gSoundRes, "sound");
    addOtherOverrides(gSysRes, "system"); addOtherOverrides(gSoundRes, "sound");
    addDeferredOverrides(gSysRes, "system"); addDeferredOverrides(gSoundRes, "sound");
    // Include effective collision/animation metadata after ART/DEF overrides.
    for (int i = 0; i < MAXTILES; ++i)
    {
        addNumber(crc, uint16_t(tilesiz[i].x)); addNumber(crc, uint16_t(tilesiz[i].y));
        addNumber(crc, picanm[i].num); addNumber(crc, uint8_t(picanm[i].xofs));
        addNumber(crc, uint8_t(picanm[i].yofs)); addNumber(crc, picanm[i].sf);
    }
    crc = Bcrc32(surfType, sizeof(surfType), crc);
    std::sort(contentManifest.begin(), contentManifest.end(),
        [](const netassets::Asset& a, const netassets::Asset& b) { return a.key < b.key; });
    freezeCompatibility();
    fingerprint = crc; contentFrozen = true;
    return fingerprint;
}

const NetContentCompatibility& netContentCompatibility()
{
    netContentCRC();
    return contentCompatibility;
}

bool netContentUsesStockArtRules()
{
    netContentCRC();
    return stockArtRules;
}

bool netContentKnownEquivalent(const netassets::Asset* a, const netassets::Asset* b)
{
    if (a && b)
        return a->key == b->key && isKnownVariant(*a) && isKnownVariant(*b);
    const auto* present = a ? a : b;
    return present && present->key == "art:18" && isKnownVariant(*present);
}

const std::vector<netassets::Asset>& netContentManifest()
{
    netContentCRC();
    return contentManifest;
}

void netContentTrackFile(const char* path, bool searchMod)
{
    if (contentFrozen || !path || !*path || optionalCinematicFile(path)) return;
    auto const key = "source:" + canonicalName(displayName(path));
    if (std::any_of(contentManifest.begin(), contentManifest.end(),
            [&](const netassets::Asset& entry) { return entry.key == key; })) return;
    netassets::Asset asset;
    if (readAsset(path, searchMod, asset)) rememberAsset(key, path, asset.size, asset.md5);
}

void netContentTrackDefinition(const char* path)
{
    netContentTrackFile(path);
}

std::vector<netassets::Issue> netContentDifferences(const std::vector<netassets::Asset>& required)
{
    auto issues = netassets::compareManifest(required, netContentManifest());
    for (auto& issue : issues)
    {
        if (issue.kind != netassets::IssueKind::Missing || !safeRelativeName(issue.required.name)) continue;
        netassets::Asset local;
        // Only probe names from recognized asset slots, never arbitrary remote
        // keys. No bytes or hashes from these probes are returned to the server.
        auto const& key = issue.required.key;
        bool const source = key.compare(0, 7, "source:") == 0;
        if (!source && key.compare(0, 4, "ini:") != 0 && key.compare(0, 4, "rff:") != 0 && key.compare(0, 4, "art:") != 0 &&
            key.compare(0, 9, "resource:") != 0) continue;
        if (!readAsset(issue.required.name.c_str(), !source, local)) continue;
        local.key = key;
        issue.kind = local.size == issue.required.size && local.md5 == issue.required.md5
            ? netassets::IssueKind::NotLoaded : netassets::IssueKind::Mismatch;
        issue.local = std::move(local);
    }
    return issues;
}
