// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "player.h"
#include <vector>

namespace rnet
{
bool canPredictMovement(int player);
int predictionInterpolationFraction();
void resetPrediction(bool preserveInterpolation = false);

struct AutomapView
{
    vec2_t position;
    fix16_t angle;
};
AutomapView predictedAutomapView(double now);
void reconcileAutomapView(AutomapView const& previous, double now);

// Predict camera movement only. After apply() resets to authoritative movement,
// replay the unacknowledged input queue in sequence using this same operation.
// Weapons, inventory, actors, RNG and world simulation remain server-owned.
void predict(const input_t& input, bool replay);

void clearWeaponPrediction();
void suspendWeaponProjection();
void resetWeaponPrediction(uint32_t lastInput, uint32_t acknowledgedInput);
void predictWeapon(const input_t& input, uint32_t sequence, bool replay);
const DukePlayer_t* predictedWeaponPlayer(int player);

void predictProjectile(uspritetype const& shot, uint32_t sequence);
void clearProjectilePresentation();
void beginProjectileSnapshot(double now, bool continuous);
void updateProjectileSnapshot(int localPlayer, uint32_t lastInput, uint32_t acknowledgedInput, unsigned tickSpan, double now);
void finishProjectileReplay(double now);
bool projectilePresentationPose(int index, vec3_t& pos, int16_t& sector);

class ProjectileRenderScope
{
public:
    explicit ProjectileRenderScope(int player);
    ~ProjectileRenderScope();
    void restore();

    ProjectileRenderScope(ProjectileRenderScope const&) = delete;
    ProjectileRenderScope& operator=(ProjectileRenderScope const&) = delete;

private:
    struct SpriteState
    {
        int16_t index;
        int16_t previousSectorLink;
        int16_t nextSectorLink;
        uspritetype sprite;
        actor_t actor;
        spriteext_t extension;
        spritesmooth_t smoothing;
    };
    std::vector<SpriteState> temporary;
    double previousFrameTime;
};
}
