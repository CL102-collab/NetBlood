#pragma once

class CGameMenu;

namespace BloodDemoPlayer
{
enum class Camera { FirstPerson, DemoCam, ThirdPerson };

void setup();
CGameMenu *menu();
bool isOpen();
bool isToolbarHidden();
bool isHiddenPacketPlayback();
bool isMapOverlay();
Camera camera();
}
