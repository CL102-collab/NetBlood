#pragma once

#include <cstdint>

namespace demoPlayer
{
void enter();
void close();
bool open(const char *path);
bool hidden();
uint16_t &automapZoom(uint16_t &playerZoom);
void toggleUi();
bool packetPlaybackMenu();
bool showScoreboard();
bool useFirstPersonView();
bool useThirdPersonView();
void input();
void draw();
}
