#pragma once
#include <stdint.h>

struct VrNetBossPkt;

// Host-authoritative 1 vs 4 Destroyer Boss Mode controller (VR & -flat PC)
enum BossPhase : uint8_t {
    kBossOff = 0,
    kBossWaiting = 1,
    kBossActive = 2,
    kBossHuntersWin = 3,
    kBossDestroyerWin = 4,
};

void BossModeInstall();
void BossModeTick(void* viewTarget, void* pc, float dt);
void BossModeDebugCommand(const char* sub);

bool BossModeIsMatchActive();
bool BossModeLocalIsBoss();
bool BossModeIsDestroyerPawn(uintptr_t pawn);
bool BossModeIsInTank();
bool BossModeReverseTfActive();
bool BossModeStompProgress(float& t01Out);
bool BossModeBossIsAutobot();
uint8_t BossModeArmorIntactMask();
bool BossModeTankLockoutActive(float* outRemSec = nullptr);

bool BossModeGetHudState(VrNetBossPkt& out, bool& outIsBoss);
bool BossModeGetAbilityHud(float& outAb0Cd, float& outAb0Max, float& outAb1Cd, float& outAb1Max,
                           bool& outBarrageActive, float& outBarrageRemSec, float& outBarrageMaxSec);
bool BossModeShouldForceThirdPerson(uintptr_t pawn);
bool BossModeDebugTPose();
bool BossModeDebugCam3P(float& outDist, float& outCamZ, float& outYawDeg, float& outLookZ);
bool BossModeDebugArmorMask(uint8_t& outMask);

// VR Grab & Throw hooks for Destroyer Robot form (called by pull.cpp)
bool BossModeCanGrabHunters();
bool BossModeTryGrabHunter(uintptr_t hunterPawn, const float grabPos[3]);
void BossModeUpdateHeldHunter(const float holdPos[3], const float vel[3], bool stillHeld);
bool BossModeLocalIsGrabbedHunter(float outPos[3]);
bool BossModeIsGrabbingHunterNow();
bool BossModeGetGrabQteHud(float& outProgress, int& outWantDir);

// PC (-flat) melee boost helper
bool BossModeWantMeleeBoost(float& outDamage, float& outKnockback);
