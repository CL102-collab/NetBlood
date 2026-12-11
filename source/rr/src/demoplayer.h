#pragma once

namespace demoPlayer
{
void enter();
void close();
bool open(const char *path);
bool hidden();
void toggleUi();
bool packetPlaybackMenu();
bool showScoreboard();
bool useFirstPersonView();
bool useThirdPersonView();
void input();
void draw();
}
