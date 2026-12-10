// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <vector>
#include "netassets.h"

// Call after resources, base ART and definitions are loaded, before any map.
// The cached fingerprint covers effective game content, never installation paths.
uint32_t netContentCRC();

struct NetContentCompatibility
{
    netassets::Digest gameplay;
    // Tile 836, tiles 4608–5631, and the crosshair, in this order.
    std::array<netassets::Digest, 3> conditionalArt;
};

// Visual palette indices are ignored where they do not affect hitscan.
// The conditional tile groups still require a map compatibility check.
const NetContentCompatibility& netContentCompatibility();
bool netContentUsesStockArtRules();

// Names, byte sizes and MD5s of the selected content behind the fingerprint.
// Semantic keys identify archive/resource slots independently of install paths.
const std::vector<netassets::Asset>& netContentManifest();
std::vector<netassets::Issue> netContentDifferences(const std::vector<netassets::Asset>& required);
bool netContentKnownEquivalent(const netassets::Asset* a, const netassets::Asset* b);

// Register additional files successfully loaded by ART/DEF initialization.
// Tracking ends when netContentCRC freezes the effective startup content.
void netContentTrackFile(const char* path, bool searchMod = false);
void netContentTrackDefinition(const char* path);
