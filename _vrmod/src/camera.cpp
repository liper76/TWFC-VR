// VR camera: applies the headset eye pose to the engine's final point of view (game thread).
// Stereo is alternate-eye (AFR): every game frame renders one eye; vr.cpp pairs the frames up.
//
// Eye-pair sync: the body position and yaw are latched on the left-eye frame and reused for the right-eye
// frame, so both eyes of a stereo pair see the world from the same body pose (otherwise moving or turning
// between the two frames makes the eyes disagree, which is nauseating).
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "sdk.h"
#include "vrmath.h"
#include <atomic>
#include <mutex>
#include <unordered_map>

static DWORD g_lastCameraTick;
static std::atomic<void*> g_fpPawn{ nullptr };
static float g_bodyYaw;          // own body yaw in UE rotator units (main mode): right stick turns it
static bool g_bodyInit;
static bool g_snapLatched;
static float g_latchYaw;         // body yaw latched for the current eye pair
static Vec3f g_latchBase;        // body/eye base position latched for the current eye pair
static Vec3f g_latchPawn;        // pawn position when the eye pair was latched (AFR chase delta fallback)
static bool g_latchValid;
static volatile float g_turnInput;   // right stick X (-1..1) seen by the XInput proxy
float g_debugViewOffset[4];          // debug.cpp "viewoffset"
int g_debugTurret;                   // debug.cpp "turretdbg <0|1|2>": log the turret aim once a second (2: its traces)
static Vec3f g_latchHead;            // head position in the room (body frame; z: height vs the start) latched for the eye pair
static float g_latchHeadYaw;         // head yaw relative to the body (radians) latched for the eye pair
static float g_moveYawDelta;         // head yaw - aim yaw (radians), for the left stick
static float g_vehicleSteer;         // vehicle form: right stick that turns the vehicle towards the aim (-1..1)
static volatile DWORD g_vehicleSteerTick;
static bool CameraVehicleAimFresh() { return GetTickCount() - g_vehicleSteerTick < 250; }
static DWORD g_moveTick;
static bool g_chaseValid;            // the latched base is a chase camera position (smoothed)
static float g_baseFwd, g_baseUp;    // eye base relative to the pawn (forward, up), gliding when transforming
static bool g_baseInit;
static float g_turretLift;           // on a mounted turret: eyes raised by (Unreal units, gliding)
static float g_seat;                 // on a mounted turret: how far the eyes are seated on the gun (0..1, gliding)
static float g_seatPitch, g_seatYaw; // the pawn's rotation there (radians)
static bool g_seatValid;             // ... read on this turret
static float g_vehSeatLock;          // in vehicle cockpit: smooth 0..1 hull-yaw lock
static std::atomic<float> g_destAimYawRad{ 0.0f }, g_destAimPitchRad{ 0.0f };
static std::atomic<DWORD> g_destAimTick{ 0 };
static std::atomic<float> g_tankTurretYawRad{ 0.0f }, g_tankTurretPitchRad{ 0.0f };
static std::atomic<DWORD> g_tankTurretTick{ 0 };
static float g_vehHullYaw;           // vehicle hull yaw (radians)
static bool  g_jetAnchorValid;       // anchored jet camera follows jet pitch cleanly
static bool  g_jetChaseMode;
static float g_jetHullPitch;         // smoothed jet hull pitch (radians)
static std::atomic<int> g_cubemapFace{ -1 };   // debug "cubecap": -1 off, 0..5 = +X,-X,+Y,-Y,+Z,-Z
static int g_cubemapBaseYaw = 0;

void CameraSetCubemapFace(int faceIdx)
{
    if (faceIdx >= 0 && faceIdx < 6 && g_cubemapFace.load() < 0)
        g_cubemapBaseYaw = (int)g_latchYaw & 0xFFFF;
    g_cubemapFace.store((faceIdx >= 0 && faceIdx < 6) ? faceIdx : -1, std::memory_order_relaxed);
}

bool CameraCubemapOverride(int& faceIdx)
{
    int f = g_cubemapFace.load(std::memory_order_relaxed);
    faceIdx = f;
    return f >= 0 && f < 6;
}

// Smooth 3D hull pitch & roll follow:
// - Vehicle slopes/dives/banks follow ImmersiveVehicle=1 (FoC 232db68 gains & zero yaw leakage)
// - On-foot / robot flips follow ImmersiveHeadRot=1 (0 = comfort level horizon)
static Mat3 g_immTiltWorld = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static float g_immPitchRad = 0.0f, g_immRollRad = 0.0f;

static void UpdateVehicleHullTilt(bool vehicle, bool isJet, bool chase, bool gotRot, const int rot[3], float dt)
{
    (void)vehicle; (void)isJet; (void)chase; (void)gotRot; (void)rot; (void)dt;
    // Immersive vehicle/head pitch-roll tilt removed; keep a rock-solid level horizon
    g_immPitchRad = 0.0f;
    g_immRollRad  = 0.0f;
    g_immTiltWorld = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
}

static std::atomic<float> g_effWorldScale{ 200.0f };
float CameraEffectiveWorldScale() { float s = g_effWorldScale.load(std::memory_order_relaxed); return s > 10.0f ? s : g_cfg.worldScale; }

static std::atomic<bool>  g_xformActA{ false }, g_xformToVehA{ false }, g_xformOutsideA{ false };
static std::atomic<float> g_xformProgA{ 0.0f };
bool CameraTransformState(bool& active, float& progress, bool& toVehicle)
{
    active = g_xformActA.load(std::memory_order_relaxed);
    progress = g_xformProgA.load(std::memory_order_relaxed);
    toVehicle = g_xformToVehA.load(std::memory_order_relaxed);
    return active;
}
bool CameraTransformOutside() { return g_xformOutsideA.load(std::memory_order_relaxed); }

// ---- Stage 3: Boneworks / Bonelab Physical Locomotion, Crouch, Climbing & Hand Collisions ----
static Vec3 CAdd(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static Vec3 CSub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static Vec3 CScl(Vec3 a, float k) { return { a.x * k, a.y * k, a.z * k }; }
static float CDot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Vec3 CCross(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float CLen(Vec3 a) { return sqrtf(CDot(a, a)); }
static Vec3 CNrm(Vec3 a) { float l = CLen(a); return l > 1e-6f ? CScl(a, 1.0f / l) : Vec3{ 1, 0, 0 }; }

static Mat3 RotateVec(const Mat3& R, Vec3 axisUnit, float ang)
{
    const float c = cosf(ang), s = sinf(ang), ic = 1.0f - c;
    auto rotV = [&](Vec3 v) -> Vec3 {
        Vec3 kxv = CCross(axisUnit, v);
        float kdv = CDot(axisUnit, v);
        return CAdd(CScl(v, c), CAdd(CScl(kxv, s), CScl(axisUnit, kdv * ic)));
    };
    Vec3 x = CNrm(rotV(R.col(0)));
    Vec3 y0 = rotV(R.col(1));
    Vec3 y = CNrm(CSub(y0, CScl(x, CDot(y0, x))));
    Vec3 z = CCross(x, y);
    Mat3 out;
    out.m[0][0] = x.x; out.m[1][0] = x.y; out.m[2][0] = x.z;
    out.m[0][1] = y.x; out.m[1][1] = y.y; out.m[2][1] = y.z;
    out.m[0][2] = z.x; out.m[1][2] = z.y; out.m[2][2] = z.z;
    return out;
}

static Mat3 RotateBasisToward(const Mat3& R, Vec3 wantFwdUnit, float alpha)
{
    if (alpha <= 1e-4f) return R;
    Vec3 cur = CNrm(R.col(0)), dst = CNrm(wantFwdUnit);
    float d = fminf(fmaxf(CDot(cur, dst), -1.0f), 1.0f);
    float ang = acosf(d) * fminf(fmaxf(alpha, 0.0f), 1.0f);
    if (ang <= 1e-4f) return R;
    Vec3 k = CCross(cur, dst);
    float kl = CLen(k);
    if (kl < 1e-4f) {
        Vec3 hint = fabsf(cur.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 0, 1, 0 };
        k = CCross(cur, hint);
        kl = CLen(k);
        if (kl < 1e-4f) return R;
    }
    return RotateVec(R, CScl(k, 1.0f / kl), ang);
}

static bool IsMovablePropActor(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static std::unordered_map<uintptr_t, bool> s_cache;
    auto it = s_cache.find(cls);
    if (it != s_cache.end()) return it->second;
    if (s_cache.size() > 4096) s_cache.clear();
    char cn[96] = {};
    bool ok = ObjName(cls, cn, sizeof cn) &&
              (strstr(cn, "KActor") || strstr(cn, "SpawnedChunk") || strstr(cn, "FracturedStaticMeshPart") ||
               strstr(cn, "Pickup") || strstr(cn, "TnThrowable") || strstr(cn, "RigidBody") || strstr(cn, "RB_"));
    s_cache[cls] = ok;
    return ok;
}

static bool IsSmallNonBlockingProp(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static std::unordered_map<uintptr_t, bool> s_cache;
    auto it = s_cache.find(cls);
    if (it != s_cache.end()) return it->second;
    if (s_cache.size() > 4096) s_cache.clear();
    char cn[96] = {};
    bool ok = ObjName(cls, cn, sizeof cn) &&
              (strstr(cn, "Pickup") || strstr(cn, "SpawnedChunk") ||
               strstr(cn, "FracturedStaticMeshPart") || strstr(cn, "TnThrowable"));
    s_cache[cls] = ok;
    return ok;
}

static bool IsPawnActor(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static uintptr_t s_pawnCls = 0;
    if (!s_pawnCls && EngineReady()) s_pawnCls = FindObject("Engine.Pawn");
    if (s_pawnCls && IsA(actor, s_pawnCls)) return true;
    char cn[96] = {};
    return ObjName(cls, cn, sizeof cn) && strstr(cn, "Pawn") != nullptr;
}

static int g_wallDbg = 0;
void CameraWallDebug(int on) { g_wallDbg = on; Log("debug: walldbg %d", on); }

static struct PhysHandState {
    bool valid = false;
    uintptr_t pawn = 0;
    Vec3 pos = {};
    Vec3 pushOff = {};
    Vec3 wallN = { 0, 0, 1 };
    float pressM = 0.0f;
    bool touching = false;
    uintptr_t hitActor = 0;
    Vec3 lastSlideAt = {};
    DWORD lastTick = 0, lastSlideTick = 0, lastImpactTick = 0, touchHoldUntil = 0;
    Vec3 deflectDir = { 1, 0, 0 };
    float deflectAmt = 0.0f;
} g_physHand[2];

static struct SelfBodyState {
    bool valid = false;
    uintptr_t pawn = 0;
    Vec3 off[2] = {};
    Vec3 wallN[2] = { { 0,0,1 }, { 0,0,1 } };
    float pressM[2] = {};
    bool touching[2] = {};
    Vec3 prevRaw[2] = {};
    bool hasPrevRaw[2] = {};
    const char* kind[2] = { "none", "none" };
    DWORD torsoImpactTick[2] = {};
    DWORD forearmImpactTick[2] = {};
    DWORD handImpactTick = 0, gunImpactTick = 0, lastTick = 0;
} g_selfCol;

struct PhysClimbHand {
    bool grabbed = false, isTop = false;
    Vec3 anchorW = {}, anchorN = { 0, 0, 1 };
    DWORD grabbedAt = 0, releasedAt = 0;
};

static std::atomic<float> g_plLegTuck01{ 0.0f };
static std::atomic<float> g_plLandDipUU{ 0.0f };
static std::atomic<float> g_plCylCenterDeltaUU{ 0.0f };
static std::atomic<float> g_baseVertShiftUU{ 0.0f };
static std::atomic<float> g_plHeadDropUU{ 0.0f };
static volatile DWORD g_aimHitTick;
static std::atomic<bool>  g_plClimbing{ false };
static std::atomic<bool>  g_plClimbHand[2] = { false, false };
static std::atomic<bool>  g_tightWallActive{ false };

struct ClimbVelSample { DWORD tick; Vec3 vel; };

static struct PhysLocState {
    PhysClimbHand hand[2];
    Vec3 wantHandW[2] = {};
    Vec3 wantHandBody[2] = {};
    Mat3 wantHandRot[2] = {};
    bool wantHandValid[2] = {};
    Vec3 climbVel = {};
    ClimbVelSample climbHist[12] = {};
    int climbHistHead = 0, climbHistCount = 0;
    Vec3 prevClimbHandLocal[2] = {};
    bool prevClimbHandValid[2] = { false, false };
    DWORD climbReleasedAt = 0;
    Vec3 pendingFlingVel = {};
    int pendingFlingTicks = 0;
    bool climbWas = false, climbPhysActive = false;
    float stickCrouchM = 0.0f;
    float crouchBaseShiftUU = 0.0f;
    float crouchFrac01 = 0.0f, crouchDropUU = 0.0f;
    float peakCrouchRecent = 0.0f;
    DWORD peakCrouchAt = 0;
    float peakFallSpeed = 0.0f, landDip = 0.0f, landVel = 0.0f, legTuck = 0.0f, cylDelta = 0.0f;
    uint8_t prevPhys = 1;
    uintptr_t pawn = 0, pawnCls = 0;
    uint32_t pawnName = 0;
    float origGroundSpeed = 0.0f, origAccelRate = 0.0f, origJumpZ = 0.0f;
    float curCylR = 40.0f, curCylH = 0.0f, savedCylH = 0.0f;
    bool cylResizing = false;
    float standFloorOff = 0.0f, airCylLift = 0.0f;
    Vec3 jumpTakeoffVelXY = {};
    bool jumpMomentumActive = false;
    float prevPhysHeadZ = 0.0f, physHeadVelZ = 0.0f, prevVelZ = 0.0f;
    float prevHp = -1.0f;
    DWORD lastDamageTick = 0;
    DWORD lastTick = 0, footHapticAt = 0;
    int footSide = 0;
    LARGE_INTEGER lastQpc = {}, qpcFreq = {};
    // Debug overrides (`physloc ...`)
    float dbgSprint01 = -1.0f, dbgTuck01 = -1.0f, dbgCrouchFrac = -1.0f, dbgLandImpulse = 0.0f;
    int dbgClimbTest = 0;
} g_pl;

void* CameraFirstPersonPawn() { return g_fpPawn.load(std::memory_order_relaxed); }
float CameraLegTuck01()       { return g_plLegTuck01.load(std::memory_order_relaxed); }
float CameraLandDipUU()       { return g_plLandDipUU.load(std::memory_order_relaxed); }
float CameraCylCenterDeltaUU(){ return g_plCylCenterDeltaUU.load(std::memory_order_relaxed); }
float CameraBaseVerticalShiftUU(){ return g_baseVertShiftUU.load(std::memory_order_relaxed); }
float CameraHeadDropUU()      { return g_plHeadDropUU.load(std::memory_order_relaxed); }
bool  CameraIsClimbing()      { return g_plClimbing.load(std::memory_order_relaxed); }
bool  CameraTightWallActive() { return g_tightWallActive.load(std::memory_order_relaxed); }
bool  CameraClimbHandActive(int hand) { return (hand == 0 || hand == 1) && g_plClimbHand[hand].load(std::memory_order_relaxed); }
bool  CameraClimbHandWorld(int hand, float posOut[3])
{
    if (hand < 0 || hand > 1 || !g_pl.hand[hand].grabbed || !posOut) return false;
    posOut[0] = g_pl.hand[hand].anchorW.x; posOut[1] = g_pl.hand[hand].anchorW.y; posOut[2] = g_pl.hand[hand].anchorW.z;
    return true;
}
bool CameraHandWallContact(int hand, float normalWorld[3], float& pressDepthM)
{
    if (hand < 0 || hand > 1 || !normalWorld) return false;
    const DWORD now = GetTickCount();
    const PhysHandState& st = g_physHand[hand];
    if (st.valid && st.pressM > 0.004f && now - st.lastTick <= 250) {
        normalWorld[0] = st.wallN.x; normalWorld[1] = st.wallN.y; normalWorld[2] = st.wallN.z;
        pressDepthM = st.pressM;
        return true;
    }
    if (g_selfCol.valid && g_selfCol.pressM[hand] > 0.004f && now - g_selfCol.lastTick <= 250) {
        normalWorld[0] = g_selfCol.wallN[hand].x; normalWorld[1] = g_selfCol.wallN[hand].y; normalWorld[2] = g_selfCol.wallN[hand].z;
        pressDepthM = g_selfCol.pressM[hand];
        return true;
    }
    return false;
}

void CameraDebugPhysLoc(const char* arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) ++arg;
    char cmd[32] = {};
    float val = 0.0f;
    int n = arg ? sscanf_s(arg, "%31s %f", cmd, 32u, &val) : 0;
    if (n <= 0 || !_stricmp(cmd, "status")) {
        Log("physloc: enabled=%d climb=%d bonelabSprint=%d pushback=%d tight=%d handCol=%d weight=%.2f | sprint01=%.2f(dbg=%.2f) crouch=%.2f(stick=%.3fm) tuck=%.2f landDip=%.1f cylR=%.1f cylH=%.1f/%.1f cylDelta=%.1f climbing=%d(%d,%d) selfCol=%s/%.1f,%s/%.1f origGS=%.0f origAcc=%.0f",
            g_cfg.physLocomotion, g_cfg.physClimb, g_cfg.bonelabSprint, g_cfg.physPushback, g_cfg.tightWallApproach, g_cfg.handCollision, g_cfg.physWeight,
            VRBonelabSprint01(), g_pl.dbgSprint01, g_pl.crouchFrac01, g_pl.stickCrouchM, g_pl.legTuck, g_pl.landDip,
            g_pl.curCylR, g_pl.curCylH, g_pl.savedCylH, g_pl.cylDelta,
            g_plClimbing.load() ? 1 : 0, g_pl.hand[0].grabbed ? 1 : 0, g_pl.hand[1].grabbed ? 1 : 0,
            g_selfCol.kind[0], CLen(g_selfCol.off[0]), g_selfCol.kind[1], CLen(g_selfCol.off[1]),
            g_pl.origGroundSpeed, g_pl.origAccelRate);
    } else if (!_stricmp(cmd, "crouch")) {
        g_pl.dbgCrouchFrac = (n >= 2) ? fminf(fmaxf(val, -1.0f), 1.0f) : -1.0f;
        Log("physloc: dbgCrouchFrac -> %.2f", g_pl.dbgCrouchFrac);
    } else if (!_stricmp(cmd, "tuck")) {
        g_pl.dbgTuck01 = (n >= 2) ? fminf(fmaxf(val, -1.0f), 1.0f) : -1.0f;
        Log("physloc: dbgTuck01 -> %.2f", g_pl.dbgTuck01);
    } else if (!_stricmp(cmd, "sprint")) {
        g_pl.dbgSprint01 = (n >= 2) ? fminf(fmaxf(val, -1.0f), 1.0f) : -1.0f;
        Log("physloc: dbgSprint01 -> %.2f", g_pl.dbgSprint01);
    } else if (!_stricmp(cmd, "land")) {
        g_pl.dbgLandImpulse = (n >= 2) ? fmaxf(val, 0.0f) : 650.0f;
        Log("physloc: dbgLandImpulse -> %.1f", g_pl.dbgLandImpulse);
    } else if (!_stricmp(cmd, "climb")) {
        g_pl.dbgClimbTest = (n >= 2) ? (int)val : 0;
        Log("physloc: dbgClimbTest -> %d", g_pl.dbgClimbTest);
    } else if (!_stricmp(cmd, "reset")) {
        g_pl.dbgSprint01 = g_pl.dbgTuck01 = g_pl.dbgCrouchFrac = -1.0f;
        g_pl.dbgLandImpulse = 0.0f; g_pl.dbgClimbTest = 0;
        g_pl.stickCrouchM = 0.0f;
        Log("physloc: debug overrides cleared");
    }
}

// Per-character / per-vehicle-form seat & chase profile from twfcvr.ini ([Vehicle.<Veh>@<Char>] / [Vehicle.<Veh>])
static void QueryVehicleCameraOffsets(bool chase, float& outFwd, float& outUp)
{
    std::wstring veh = IKVehicleName();
    std::wstring ch  = IKCharacter();
    static std::wstring s_lastKey;
    static bool s_hasSeat = false, s_hasChase = false;
    static float s_seat[3] = {}, s_chase[3] = {};
    std::wstring key = veh + L"@" + ch;
    if (key != s_lastKey) {
        s_lastKey = key;
        s_hasSeat = s_hasChase = false;
        if (!veh.empty()) {
            std::wstring ini = ModDir() + L"twfcvr.ini";
            std::wstring secs[2] = { L"Vehicle." + veh + L"@" + ch, L"Vehicle." + veh };
            for (int si = 0; si < 2; ++si) {
                if (si == 0 && ch.empty()) continue;
                wchar_t b[128] = {};
                if (!s_hasSeat) {
                    GetPrivateProfileStringW(secs[si].c_str(), L"Seat", L"", b, 128, ini.c_str());
                    if (swscanf_s(b, L"%f %f %f", &s_seat[0], &s_seat[1], &s_seat[2]) == 3) s_hasSeat = true;
                }
                if (!s_hasChase) {
                    GetPrivateProfileStringW(secs[si].c_str(), L"Chase", L"", b, 128, ini.c_str());
                    if (swscanf_s(b, L"%f %f %f", &s_chase[0], &s_chase[1], &s_chase[2]) == 3) s_hasChase = true;
                }
            }
        }
    }
    if (chase) {
        if (s_hasChase) { outFwd = s_chase[0]; outUp = s_chase[1]; return; }
        if (IKIsDestroyer() || BossModeLocalIsBoss()) { outFwd = -1450.0f; outUp = 720.0f; return; }
        outFwd = -g_cfg.chaseDistance;
        outUp  = g_cfg.chaseHeight;
        return;
    }
    if (s_hasSeat) { outFwd = s_seat[0]; outUp = s_seat[1]; return; }
    if (IKIsDestroyer() || BossModeLocalIsBoss()) { outFwd = -180.0f; outUp = 620.0f; return; }
    // Smart default for flying jets/seekers vs ground cars/tanks (close dorsal cockpit, no long nose lever arm)
    if (IKVehicleIsJet()) { outFwd = 45.0f; outUp = 95.0f; return; }
    outFwd = g_cfg.vehicleEyeForward;
    outUp  = g_cfg.vehicleEyeHeight;
}

// Alyx-style 3D hand & weapon wall collision (MoveAndSlide via WorldHandSweep, controller-relative smoothing).
static Vec3 SolveHandWallStop(int h, uintptr_t pawn, const Vec3& headW, const Vec3& target, const Mat3& handRot,
                              bool gun, float dt, Mat3* outRot)
{
    PhysHandState& st = g_physHand[h];
    const DWORD now = GetTickCount();
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    const bool needReset = !st.valid || st.pawn != pawn || (now - st.lastTick > 250) || CLen(CSub(target, st.pos)) > 1.2f * ws;
    Vec3 prevPos = needReset ? target : st.pos;
    if (needReset) { st.pushOff = {}; st.deflectAmt = 0.0f; }

    const float halfExt = gun ? (0.040f * ws) : (0.044f * ws);
    const float kSkin = fmaxf(0.008f * ws, 1.5f);
    auto sweepW = [&](Vec3 a, Vec3 b, float ext, Vec3& hp, Vec3& hn, float& ht, uintptr_t& ha) -> bool {
        float af[3] = { a.x, a.y, a.z }, bf[3] = { b.x, b.y, b.z };
        float hpf[3] = {}, hnf[3] = {};
        if (!WorldHandSweep(pawn, af, bf, ext, hpf, hnf, &ht, &ha)) return false;
        if (IsMovablePropActor(ha) || IsPawnActor(ha)) return false;
        hp = { hpf[0], hpf[1], hpf[2] };
        hn = { hnf[0], hnf[1], hnf[2] };
        return true;
    };

    // Start MoveAndSlide from head-side safe origin toward target
    Vec3 cur = headW;
    Vec3 rem = CSub(target, headW);
    bool inWall = false, tipWall = false, haveN = false;
    Vec3 bestN = { 0, 0, 1 };
    uintptr_t what = 0, what2 = 0;

    for (int iter = 0; iter < 3; ++iter) {
        float remLen = CLen(rem);
        if (remLen < 0.5f) break;
        Vec3 dst = CAdd(cur, rem);
        Vec3 hp = {}, hn = {};
        float ht = 1.0f;
        uintptr_t ha = 0;
        if (!sweepW(cur, dst, halfExt, hp, hn, ht, ha)) {
            cur = dst;
            break;
        }
        inWall = true;
        what = ha;
        float safeT = fmaxf(ht - kSkin / remLen, 0.0f);
        cur = CAdd(cur, CScl(rem, safeT));
        if (ht < 0.01f) cur = CAdd(cur, CScl(hn, kSkin * 0.65f));
        rem = CScl(rem, 1.0f - safeT);
        float into = CDot(rem, hn);
        if (into < 0.0f) rem = CSub(rem, CScl(hn, into));
        if (!haveN || hn.z > bestN.z) { bestN = hn; haveN = true; }
    }

    // 3D held weapon barrel collision with capped 32 deg deflection
    Mat3 curRot = handRot;
    if (gun) {
        const float fwd = 0.34f * ws * fmaxf(g_cfg.weaponScale, 0.45f);
        const float back = 0.06f * ws;
        const float tipExt = fmaxf(0.024f * ws, 2.5f);
        for (int pass = 0; pass < 2; ++pass) {
            Vec3 F = CNrm(curRot.col(0));
            Vec3 bp = {}, bn = {}; float bt = 1.0f; uintptr_t ba = 0;
            if (sweepW(cur, CSub(cur, CScl(F, back)), tipExt, bp, bn, bt, ba)) {
                float rPen = back * (1.0f - bt) + kSkin * 0.7f;
                Vec3 rWant = CAdd(cur, CScl(bn, fminf(rPen, back)));
                Vec3 rhp = {}, rhn = {}; float rht = 1.0f; uintptr_t rha = 0;
                if (sweepW(cur, rWant, halfExt, rhp, rhn, rht, rha)) {
                    Vec3 rd = CSub(rWant, cur);
                    cur = CAdd(cur, CScl(rd, fmaxf(rht - kSkin / fmaxf(CLen(rd), 1.0f), 0.0f)));
                } else cur = rWant;
            }
            Vec3 tp = {}, tn = {}; float tt = 1.0f; uintptr_t ta = 0;
            if (!sweepW(cur, CAdd(cur, CScl(F, fwd)), tipExt, tp, tn, tt, ta) || tt >= 0.992f) break;
            tipWall = true; what2 = ta;
            if (!haveN) { bestN = tn; haveN = true; }
            float pen = fwd * (1.0f - tt) + kSkin;
            float dDotN = CDot(F, tn);
            float outDist = fminf(fmaxf(-dDotN * pen, 0.35f * pen), fwd * 0.95f);
            Vec3 wanted = CAdd(cur, CAdd(CScl(tn, outDist * 0.72f), CScl(F, -pen * 0.30f)));
            Vec3 chp = {}, chn = {}; float cht = 1.0f; uintptr_t cha = 0;
            if (sweepW(cur, wanted, halfExt, chp, chn, cht, cha)) {
                Vec3 sd = CSub(wanted, cur);
                cur = CAdd(cur, CScl(sd, fmaxf(cht - kSkin / fmaxf(CLen(sd), 1.0f), 0.0f)));
            } else cur = wanted;
            Vec3 fTan = CSub(F, CScl(tn, dDotN));
            if (CLen(fTan) > 0.16f) {
                Vec3 wantDir = CNrm(CAdd(CNrm(fTan), CScl(tn, 0.25f)));
                float alpha = fminf(fmaxf(pen / fmaxf(fwd * 0.95f, 6.0f), 0.08f), 0.38f);
                curRot = RotateBasisToward(curRot, wantDir, alpha);
            }
        }
    }

    const bool rawTouch = inWall || tipWall;
    if (rawTouch) st.touchHoldUntil = now + 75;
    const bool touch = rawTouch || (now < st.touchHoldUntil);

    Vec3 rawPush = CSub(cur, target);
    if (!needReset) {
        Vec3 diff = CSub(rawPush, st.pushOff);
        if (touch) {
            if (CLen(diff) >= 0.0018f * ws) st.pushOff = CAdd(st.pushOff, CScl(diff, 1.0f - expf(-dt / 0.018f)));
        } else if (CLen(st.pushOff) > 0.15f) {
            st.pushOff = CAdd(st.pushOff, CScl(diff, 1.0f - expf(-dt / 0.014f)));
            if (CLen(st.pushOff) < 0.15f) st.pushOff = {};
        } else {
            st.pushOff = {};
        }
    } else st.pushOff = rawPush;
    cur = CAdd(target, st.pushOff);

    if (gun && tipWall) {
        Vec3 targetDir = CNrm(curRot.col(0));
        float sm = 1.0f - expf(-dt / 0.055f);
        st.deflectDir = (st.deflectAmt <= 0.01f) ? targetDir : CNrm(CAdd(CScl(st.deflectDir, 1.0f - sm), CScl(targetDir, sm)));
        st.deflectAmt = fminf(1.0f, st.deflectAmt + dt / 0.055f);
    } else {
        st.deflectAmt = fmaxf(0.0f, st.deflectAmt - dt / 0.090f);
    }
    if (outRot) *outRot = (gun && st.deflectAmt > 0.005f) ? RotateBasisToward(handRot, st.deflectDir, st.deflectAmt) : handRot;

    st.valid = true; st.pawn = pawn; st.hitActor = inWall ? what : 0; st.pos = cur; st.lastTick = now;
    if (inWall && haveN && !gun) {
        float intoUU = -CDot(CSub(target, cur), bestN);
        float rawPressM = fminf(fmaxf(intoUU / ws, 0.016f), 0.16f);
        if (st.pressM <= 0.004f) st.wallN = bestN;
        else st.wallN = CNrm(CAdd(CScl(st.wallN, 1.0f - (1.0f - expf(-dt / 0.050f))), CScl(bestN, 1.0f - expf(-dt / 0.050f))));
        st.pressM += (rawPressM - st.pressM) * (1.0f - expf(-dt / 0.045f));
    } else if (!touch) {
        st.pressM = fmaxf(0.0f, st.pressM - dt * 0.65f);
    }

    // Debounced tactile wall contact haptics
    if (rawTouch && !st.touching) {
        float appSpd = CLen(CSub(target, prevPos)) / fmaxf(dt * ws, 0.01f);
        if (now - st.lastImpactTick >= 240 && appSpd >= 0.45f) {
            VRHaptic(h, fminf(fmaxf(0.14f + (appSpd - 0.45f) * 0.14f, 0.14f), 0.36f), 0.022f);
            st.lastImpactTick = now;
        }
        st.lastSlideAt = cur; st.lastSlideTick = now;
    } else if (rawTouch && now - st.lastSlideTick >= 85) {
        float movedM = CLen(CSub(cur, st.lastSlideAt)) / ws;
        if (movedM > 0.035f) {
            VRHaptic(h, fminf(0.045f + movedM * 0.9f, 0.11f), 0.012f);
            st.lastSlideAt = cur; st.lastSlideTick = now;
        }
    }
    st.touching = touch;

    if (g_wallDbg && touch) {
        static DWORD told[2];
        if (now - told[h] > 400) {
            told[h] = now;
            Log("walls: hand %d%s%s slide=%.0f uu N=(%.2f,%.2f,%.2f) press=%.3fm",
                h, inWall ? " wall" : "", tipWall ? " barrel" : "",
                CLen(CSub(cur, target)), st.wallN.x, st.wallN.y, st.wallN.z, st.pressM);
        }
    }
    return CSub(cur, target);
}

// Analytical self-body, hand-to-hand & bare-hand-to-weapon collision (zero pawn velocity coupling, wall-safe).
static void SolveSelfBodyCollision(uintptr_t pawn, const Vec3& headW, const Vec3& headFwd, float bodyYawRad,
                                   Vec3 handW[2], const Mat3 handRot[2], const bool handValid[2])
{
    const DWORD now = GetTickCount();
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    const float dt = (g_selfCol.lastTick && now > g_selfCol.lastTick)
        ? fminf((float)(now - g_selfCol.lastTick) * 0.001f, 0.08f) : 0.016f;
    if (!g_selfCol.valid || g_selfCol.pawn != pawn) {
        g_selfCol = {};
        g_selfCol.pawn = pawn;
        g_selfCol.wallN[0] = g_selfCol.wallN[1] = { 0, 0, 1 };
        g_selfCol.kind[0] = g_selfCol.kind[1] = "none";
    }

    Vec3 F = { cosf(bodyYawRad), sinf(bodyYawRad), 0.0f };
    Vec3 U = { 0.0f, 0.0f, 1.0f };
    Vec3 R = { -F.y, F.x, 0.0f };

    Vec3 neckW = CSub(headW, CAdd(CScl(headFwd, 0.08f * ws), CScl(U, 0.10f * ws)));
    Vec3 torsoTop = CSub(neckW, CAdd(CScl(F, 0.02f * ws), CScl(U, 0.09f * ws)));
    const float segLen = 0.44f * ws;
    Vec3 torsoBot = CSub(torsoTop, CScl(U, segLen));
    Vec3 headC = CAdd(CSub(headW, CScl(F, 0.045f * ws)), CScl(U, 0.015f * ws));
    const float halfSh = 0.5f * fmaxf(g_cfg.shoulderWidth, 0.30f) * ws;
    Vec3 shoulderW[2] = {
        CAdd(CSub(neckW, CScl(F, 0.02f * ws)), CAdd(CScl(R, -halfSh), Vec3{ 0, 0, -0.06f * ws })),
        CAdd(CSub(neckW, CScl(F, 0.02f * ws)), CAdd(CScl(R,  halfSh), Vec3{ 0, 0, -0.06f * ws }))
    };

    const bool twoHand = VRTwoHanded();
    const int gunH = VRGunHand();
    bool active[2] = {}, isGun[2] = {};
    Vec3 preP[2] = {}, p[2] = {}, velW[2] = {};
    for (int h = 0; h < 2; ++h) {
        active[h] = handValid[h] && !g_pl.hand[h].grabbed;
        isGun[h] = (h == gunH && !VRRightEmpty());
        preP[h] = p[h] = handW[h];
        if (active[h]) {
            if (g_selfCol.hasPrevRaw[h] && dt > 0.002f) {
                Vec3 dv = CSub(preP[h], g_selfCol.prevRaw[h]);
                if (CLen(dv) < 0.65f * ws) velW[h] = CScl(dv, 1.0f / dt);
            }
            g_selfCol.prevRaw[h] = preP[h]; g_selfCol.hasPrevRaw[h] = true;
        } else g_selfCol.hasPrevRaw[h] = false;
    }

    bool hitAny[2] = {};
    Vec3 bestN[2] = { { 0,0,1 }, { 0,0,1 } };
    float bestPen[2] = {};
    const char* hitKind[2] = { "none", "none" };
    auto noteHit = [&](int h, const Vec3& n, float penUU, const char* kind) {
        hitAny[h] = true;
        if (penUU >= bestPen[h]) { bestPen[h] = penUU; bestN[h] = n; hitKind[h] = kind; }
    };

    // 1) Torso ellipsoidal capsule + bare-hand helmet sphere
    const float chestRy = fmaxf(g_cfg.shoulderWidth * 0.44f, 0.165f) * ws;
    for (int h = 0; h < 2; ++h) {
        if (!active[h] || (twoHand && h != gunH)) continue;
        const float rHand = isGun[h] ? (0.036f * ws) : (0.044f * ws);
        float t = fminf(fmaxf((p[h].z - torsoBot.z) / fmaxf(segLen, 1.0f), 0.0f), 1.0f);
        Vec3 Q = { torsoBot.x, torsoBot.y, torsoBot.z + t * segLen };
        float rx = (0.112f + 0.026f * t) * ws * (isGun[h] ? 0.86f : 1.0f);
        float ry = (0.128f * ws + (chestRy - 0.128f * ws) * t) * (isGun[h] ? 0.90f : 1.0f);
        float rz = 0.105f * ws;
        float ax = rx + rHand, ay = ry + rHand, az = rz + rHand;
        Vec3 d = CSub(p[h], Q);
        float lx = CDot(d, F), ly = CDot(d, R), lz = d.z;
        float ux = lx / ax, uy = ly / ay, uz = lz / az;
        float k2 = ux * ux + uy * uy + uz * uz;
        if (k2 < 1.0f) {
            Vec3 surfP, nW;
            if (k2 < 1e-6f) { surfP = CAdd(Q, CScl(F, ax)); nW = F; }
            else {
                float invK = 1.0f / sqrtf(k2);
                surfP = CAdd(Q, CAdd(CScl(F, lx * invK), CAdd(CScl(R, ly * invK), CScl(U, lz * invK))));
                nW = CNrm(CAdd(CScl(F, ux / ax), CAdd(CScl(R, uy / ay), CScl(U, uz / az))));
            }
            float pen = CLen(CSub(surfP, p[h]));
            p[h] = surfP;
            noteHit(h, nW, pen, "chest");
            if (!g_selfCol.touching[h] && now - g_selfCol.torsoImpactTick[h] >= 260) {
                float app = -CDot(velW[h], nW) / ws;
                if (app >= 0.22f) { VRHaptic(h, fminf(0.12f + (app - 0.22f) * 0.14f, 0.30f), 0.020f); g_selfCol.torsoImpactTick[h] = now; }
            }
        }
        if (!isGun[h] && GrenadeHand() != h) {
            Vec3 dh = CSub(p[h], headC);
            float dist = CLen(dh), minD = 0.105f * ws + rHand;
            if (dist < minD) {
                Vec3 nW = dist > 1e-3f ? CScl(dh, 1.0f / dist) : F;
                p[h] = CAdd(headC, CScl(nW, minD));
                noteHit(h, nW, minD - dist, "head");
            }
        }
    }

    // 2) Hand-to-Hand & Bare-Hand-to-Weapon OBB + Bare-Hand-to-Forearm capsule
    // Skip hand-to-hand / hand-to-forearm shove while interacting with the left-wrist dock so tapping never jitters the watch!
    if (active[0] && active[1] && !twoHand && !VRWristWatchActive()) {
        if (!isGun[0] && !isGun[1]) {
            Vec3 d = CSub(p[1], p[0]);
            float dist = CLen(d), minD = 0.088f * ws;
            if (dist < minD) {
                Vec3 n01 = dist > 1e-3f ? CScl(d, 1.0f / dist) : R;
                float pen = minD - dist;
                p[0] = CSub(p[0], CScl(n01, 0.5f * pen));
                p[1] = CAdd(p[1], CScl(n01, 0.5f * pen));
                noteHit(0, CScl(n01, -1.0f), 0.5f * pen, "hand");
                noteHit(1, n01, 0.5f * pen, "hand");
                if (now - g_selfCol.handImpactTick >= 240 && (!g_selfCol.touching[0] || !g_selfCol.touching[1])) {
                    float cl = CDot(CSub(velW[0], velW[1]), n01) / ws;
                    if (cl >= 0.24f) {
                        float amp = fminf(0.15f + (cl - 0.24f) * 0.18f, 0.38f);
                        VRHaptic(0, amp, 0.022f); VRHaptic(1, amp, 0.022f);
                        g_selfCol.handImpactTick = now;
                    }
                }
            }
        } else if (isGun[1] && !isGun[0]) {
            const float rH = 0.038f * ws;
            const float minX = -0.06f * ws - rH, maxX = 0.28f * ws * fmaxf(g_cfg.weaponScale, 0.5f) + rH;
            const float minY = -0.048f * ws - rH, maxY = 0.048f * ws + rH;
            const float minZ = -0.055f * ws - rH, maxZ = 0.070f * ws + rH;
            Vec3 wF = CNrm(handRot[1].col(0)), wR = CNrm(handRot[1].col(1)), wU = CNrm(handRot[1].col(2));
            Vec3 d = CSub(p[0], p[1]);
            float lx = CDot(d, wF), ly = CDot(d, wR), lz = CDot(d, wU);
            if (lx > minX && lx < maxX && ly > minY && ly < maxY && lz > minZ && lz < maxZ) {
                float pen[6] = { lx - minX, maxX - lx, ly - minY, maxY - ly, lz - minZ, maxZ - lz };
                int bf = 0; for (int k = 1; k < 6; ++k) if (pen[k] < pen[bf]) bf = k;
                Vec3 nW = bf == 0 ? CScl(wF, -1.0f) : bf == 1 ? wF : bf == 2 ? CScl(wR, -1.0f) : bf == 3 ? wR : bf == 4 ? CScl(wU, -1.0f) : wU;
                p[0] = CAdd(p[0], CScl(nW, pen[bf]));
                noteHit(0, nW, pen[bf], "gun");
            }
        }
        // Opposite forearm capsule
        for (int h = 0; h < 2; ++h) {
            if (isGun[h]) continue;
            int o = 1 - h;
            Vec3 faDir = CNrm(CSub(p[o], shoulderW[o]));
            Vec3 c0 = CSub(p[o], CScl(faDir, 0.055f * ws)), c1 = CSub(p[o], CScl(faDir, 0.28f * ws));
            Vec3 ab = CSub(c1, c0);
            float ab2 = CDot(ab, ab);
            if (ab2 > 1.0f) {
                float u = fminf(fmaxf(CDot(CSub(p[h], c0), ab) / ab2, 0.0f), 1.0f);
                Vec3 Q = CAdd(c0, CScl(ab, u));
                Vec3 df = CSub(p[h], Q);
                float dist = CLen(df), minD = 0.086f * ws;
                if (dist < minD) {
                    Vec3 nW = dist > 1e-3f ? CScl(df, 1.0f / dist) : U;
                    p[h] = CAdd(Q, CScl(nW, minD));
                    noteHit(h, nW, minD - dist, "forearm");
                }
            }
        }
    }

    // 3) Wall-priority safety clamp + smoothing
    const float maxOffUU = 0.28f * ws, halfExt = 0.044f * ws;
    for (int h = 0; h < 2; ++h) {
        Vec3 rawOff = active[h] ? CSub(p[h], preP[h]) : Vec3{};
        float offLen = CLen(rawOff);
        if (offLen > maxOffUU) { rawOff = CScl(rawOff, maxOffUU / offLen); offLen = maxOffUU; }
        if (offLen > 1.0f) {
            float a[3] = { preP[h].x, preP[h].y, preP[h].z };
            float b[3] = { preP[h].x + rawOff.x, preP[h].y + rawOff.y, preP[h].z + rawOff.z };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            if (WorldHandSweep(pawn, a, b, halfExt, hp, hn, &ht, &ha) && ht < 0.99f && !IsMovablePropActor(ha))
                rawOff = CScl(rawOff, fmaxf(ht - 1.5f / offLen, 0.0f));
        }
        Vec3 diff = CSub(rawOff, g_selfCol.off[h]);
        if (hitAny[h]) {
            if (CLen(diff) >= 0.0015f * ws) g_selfCol.off[h] = CAdd(g_selfCol.off[h], CScl(diff, 1.0f - expf(-dt / 0.016f)));
        } else {
            g_selfCol.off[h] = CAdd(g_selfCol.off[h], CScl(diff, 1.0f - expf(-dt / 0.024f)));
            if (CLen(g_selfCol.off[h]) < 0.15f) g_selfCol.off[h] = {};
        }
        if (hitAny[h] && !isGun[h]) {
            float rawPress = fminf(fmaxf(bestPen[h] / ws, 0.015f), 0.12f);
            g_selfCol.wallN[h] = (g_selfCol.pressM[h] <= 0.004f) ? bestN[h]
                : CNrm(CAdd(CScl(g_selfCol.wallN[h], 1.0f - (1.0f - expf(-dt / 0.045f))), CScl(bestN[h], 1.0f - expf(-dt / 0.045f))));
            g_selfCol.pressM[h] += (rawPress - g_selfCol.pressM[h]) * (1.0f - expf(-dt / 0.040f));
        } else {
            g_selfCol.pressM[h] = fmaxf(0.0f, g_selfCol.pressM[h] - dt * 0.70f);
        }
        g_selfCol.touching[h] = hitAny[h];
        g_selfCol.kind[h] = hitKind[h];
        if (active[h] && CLen(g_selfCol.off[h]) > 0.05f) handW[h] = CAdd(handW[h], g_selfCol.off[h]);
    }
    g_selfCol.valid = true;
    g_selfCol.lastTick = now;
}

namespace {
struct PawnCylOffsets {
    bool init = false;
    int colComp = -1, cylComp = -1, colCtrl = -1, ctrlCyl = -1, ctrlRadPad = -1;
    int rad = -1, h = -1, crouchRad = -1;
    int loc = -1, vel = -1, phys = -1, base = -1, accel = -1;
    int gs = -1, acc = -1, jumpZ = -1, hp = -1;
    int forceNet = -1, netDirty = -1;
    uint32_t mForceNet = 0, mNetDirty = 0;

    void Ensure() {
        if (init || !EngineReady()) return;
        init = true;
        colComp    = PropOffset("Engine.Actor.CollisionComponent");
        cylComp    = PropOffset("Engine.Pawn.CylinderComponent");
        colCtrl    = PropOffset("TransGame.TnPawn._CollisionController");
        ctrlCyl    = PropOffset("TransGame.TnPawnCollisionController._PawnCylinderComponent");
        ctrlRadPad = PropOffset("TransGame.TnPawnCollisionController.PawnCylinderRadiusPadding");
        crouchRad  = PropOffset("Engine.Pawn.CrouchRadius");
        rad        = PropOffset("Engine.CylinderComponent.CollisionRadius");
        h          = PropOffset("Engine.CylinderComponent.CollisionHeight");
        loc        = PropOffset("Engine.Actor.Location");
        vel        = PropOffset("Engine.Actor.Velocity");
        phys       = PropOffset("Engine.Actor.Physics");
        base       = PropOffset("Engine.Actor.Base");
        accel      = PropOffset("Engine.Actor.Acceleration");
        gs         = PropOffset("Engine.Pawn.GroundSpeed");
        acc        = PropOffset("Engine.Pawn.AccelRate");
        jumpZ      = PropOffset("Engine.Pawn.JumpZ");
        hp         = PropOffset("Engine.Pawn.Health");
        forceNet   = PropOffset("Engine.Actor.bForceNetUpdate", &mForceNet);
        netDirty   = PropOffset("Engine.Actor.bNetDirty", &mNetDirty);
        Log("physloc: WFC offsets col+%X cyl+%X ctrl+%X(+%X pad+%X) rad+%X h+%X loc+%X vel+%X phys+%X base+%X gs+%X acc+%X jumpZ+%X hp+%X",
            colComp, cylComp, colCtrl, ctrlCyl, ctrlRadPad, rad, h, loc, vel, phys, base, gs, acc, jumpZ, hp);
    }
} g_cylO;

inline bool SameLiveObj(uintptr_t obj, uintptr_t cls, uint32_t fn)
{
    return obj && cls && IsLiveObject(obj) && ObjClass(obj) == cls && ReadU32(obj + 4) == fn;
}

inline float CylReadF(uintptr_t a, float fallback)
{
    float v = fallback;
    return (ReadMem(a, &v, 4) && isfinite(v)) ? v : fallback;
}

inline void CylWriteF(uintptr_t a, float v)
{
    SIZE_T w = 0; WriteProcessMemory(GetCurrentProcess(), (LPVOID)a, &v, 4, &w);
}

inline void CylWriteVec(uintptr_t a, const Vec3& v)
{
    float f[3] = { v.x, v.y, v.z };
    SIZE_T w = 0; WriteProcessMemory(GetCurrentProcess(), (LPVOID)a, f, 12, &w);
}

inline void SetActorBit(uintptr_t actor, int off, uint32_t mask)
{
    if (!actor || off < 0 || !mask) return;
    bool ok = false;
    uint32_t v = ReadU32(actor + off, &ok);
    if (ok && !(v & mask)) {
        v |= mask;
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(actor + off), &v, 4, &w);
    }
}

// Probe APawn::GetCylinderRadius (vt +0x1DC) and GetCylinderHeight (vt +0x1E0)
int ProbePawnCylGetter(uintptr_t p, uint32_t vtOff)
{
    if (!p || !IsLiveObject(p)) return -1;
    uint32_t vt = ReadU32(p);
    if (!vt) return -1;
    uint32_t fn = ReadU32(vt + vtOff);
    if (!fn) return -1;
    uint8_t code[7] = {};
    if (!ReadMem(fn, code, sizeof(code))) return -1;
    // fld dword ptr [ecx + disp32] (D9 81 xx xx xx xx); ret (C3)
    if (code[0] == 0xD9 && code[1] == 0x81 && code[6] == 0xC3) {
        uint32_t disp = 0;
        memcpy(&disp, code + 2, 4);
        if (disp >= 0x40 && disp < 0x1000) return (int)disp;
    }
    return -1;
}

void ApplyPawnCylSizeAll(uintptr_t targetPawn, uintptr_t comp, float r, float h)
{
    g_cylO.Ensure();
    if (targetPawn && IsLiveObject(targetPawn)) {
        EngineSetPawnCollisionSize(targetPawn, r, h);
        uintptr_t c1 = comp ? comp : ((g_cylO.colComp > 0) ? ReadU32(targetPawn + g_cylO.colComp) : 0);
        if (c1) EngineSetCylinderSize(c1, r, h);
        uintptr_t c2 = (g_cylO.cylComp > 0) ? ReadU32(targetPawn + g_cylO.cylComp) : 0;
        if (c2 && c2 != c1) EngineSetCylinderSize(c2, r, h);
        if (g_cylO.colCtrl > 0 && g_cylO.ctrlCyl > 0) {
            uintptr_t cc = ReadU32(targetPawn + g_cylO.colCtrl);
            uintptr_t c3 = (cc && IsLiveObject(cc)) ? ReadU32(cc + g_cylO.ctrlCyl) : 0;
            if (c3 && c3 != c1 && c3 != c2) EngineSetCylinderSize(c3, r, h);
        }
        if (g_cylO.crouchRad > 0) CylWriteF(targetPawn + g_cylO.crouchRad, r);
        int pR = ProbePawnCylGetter(targetPawn, 0x1DC);
        int pH = ProbePawnCylGetter(targetPawn, 0x1E0);
        if (pR > 0) CylWriteF(targetPawn + pR, r);
        if (pH > 0) CylWriteF(targetPawn + pH, h);
    } else if (comp) {
        EngineSetCylinderSize(comp, r, h);
    }
}

struct RemotePawnSync {
    uintptr_t comp = 0, compCls = 0, pawnCls = 0;
    uint32_t compName = 0, pawnName = 0;
    float savedRadius = 0.0f, savedHeight = 0.0f, savedRadPad = -1.0f;
    float savedPawnCylR = 0.0f, savedPawnCylH = 0.0f;
    int savedPawnCylROff = -1, savedPawnCylHOff = -1;
    bool tightApplied = false;
    bool climbApplied = false;
    DWORD lastSeenTick = 0;
};
std::unordered_map<uintptr_t, RemotePawnSync> g_remotePawnSync;

void RestoreRemotePawnSync(uintptr_t remotePawn, RemotePawnSync& st)
{
    if (st.tightApplied && st.savedRadius > 0.0f && SameLiveObj(remotePawn, st.pawnCls, st.pawnName)) {
        if (SameLiveObj(st.comp, st.compCls, st.compName)) {
            ApplyPawnCylSizeAll(remotePawn, st.comp, st.savedRadius, st.savedHeight > 10.0f ? st.savedHeight : st.savedRadius);
        }
        if (st.savedPawnCylROff > 0 && st.savedPawnCylR > 1.0f) CylWriteF(remotePawn + st.savedPawnCylROff, st.savedPawnCylR);
        if (st.savedPawnCylHOff > 0 && st.savedPawnCylH > 1.0f) CylWriteF(remotePawn + st.savedPawnCylHOff, st.savedPawnCylH);
        if (st.savedRadPad >= 0.0f && g_cylO.colCtrl > 0 && g_cylO.ctrlRadPad > 0) {
            uintptr_t cc = ReadU32(remotePawn + g_cylO.colCtrl);
            if (cc && IsLiveObject(cc)) CylWriteF(cc + g_cylO.ctrlRadPad, st.savedRadPad);
        }
    }
    if (st.climbApplied && g_cylO.phys > 0 && SameLiveObj(remotePawn, st.pawnCls, st.pawnName)) {
        uint8_t falling = 2;
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_cylO.phys), &falling, 1, &w);
    }
    st.tightApplied = false;
    st.climbApplied = false;
    st.comp = 0;
    st.savedRadius = st.savedHeight = 0.0f;
    st.savedRadPad = -1.0f;
    st.savedPawnCylR = st.savedPawnCylH = 0.0f;
    st.savedPawnCylROff = st.savedPawnCylHOff = -1;
}
}   // namespace

void CameraApplyPawnCylSizeAll(uintptr_t pawn, float r, float h)
{
    ApplyPawnCylSizeAll(pawn, 0, r, h);
}

void CameraSyncRemotePawnState(uintptr_t remotePawn, bool wantTightCol, bool climbing, bool inVehicle, const float remoteLoc[3])
{
    (void)remoteLoc;
    g_cylO.Ensure();
    if (!g_cylO.init || !remotePawn || !IsLiveObject(remotePawn)) return;
    if ((uintptr_t)g_fpPawn.load(std::memory_order_relaxed) == remotePawn || remotePawn == g_pl.pawn) return;
    if (g_cylO.colComp < 0 || g_cylO.rad < 0 || g_cylO.h < 0) return;

    const DWORD now = GetTickCount();
    if (g_remotePawnSync.find(remotePawn) == g_remotePawnSync.end() && g_remotePawnSync.size() >= 32) return;
    RemotePawnSync& st = g_remotePawnSync[remotePawn];
    st.lastSeenTick = now;

    uintptr_t curComp = ReadU32(remotePawn + g_cylO.colComp);
    if (!curComp && g_cylO.cylComp > 0) curComp = ReadU32(remotePawn + g_cylO.cylComp);

    const uint32_t pName = ReadU32(remotePawn + 4);
    const uintptr_t pCls = ObjClass(remotePawn);
    if (st.pawnCls && !SameLiveObj(remotePawn, st.pawnCls, st.pawnName)) {
        st = RemotePawnSync{};
        st.lastSeenTick = now;
    }
    st.pawnCls = pCls;
    st.pawnName = pName;

    // 1) Mirror peer's 28 uu TightWallApproach collision cylinder so both clients agree on contact radius
    // (Skip giant pawns like Destroyer with CollisionRadius >= 90 uu so a Boss peer stays giant.)
    if (wantTightCol && !inVehicle && curComp && IsLiveObject(curComp)) {
        if (!st.tightApplied || curComp != st.comp || !SameLiveObj(st.comp, st.compCls, st.compName)) {
            if (st.tightApplied) RestoreRemotePawnSync(remotePawn, st);
            float r = CylReadF(curComp + g_cylO.rad, 0.0f);
            float h = CylReadF(curComp + g_cylO.h, r);
            if (r >= 8.0f && r < 90.0f && h >= 10.0f && h <= 2000.0f && h >= 120.0f) {
                st.comp = curComp;
                st.compCls = ObjClass(curComp);
                st.compName = ReadU32(curComp + 4);
                st.savedRadius = r;
                st.savedHeight = h;
                st.savedPawnCylROff = ProbePawnCylGetter(remotePawn, 0x1DC);
                st.savedPawnCylHOff = ProbePawnCylGetter(remotePawn, 0x1E0);
                float pr = (st.savedPawnCylROff > 0) ? CylReadF(remotePawn + st.savedPawnCylROff, 0.0f) : 0.0f;
                float ph = (st.savedPawnCylHOff > 0) ? CylReadF(remotePawn + st.savedPawnCylHOff, 0.0f) : 0.0f;
                st.savedPawnCylR = (pr >= 8.0f && pr <= 900.0f) ? pr : 0.0f;
                st.savedPawnCylH = (ph >= 10.0f && ph <= 2000.0f) ? ph : 0.0f;
                st.savedRadPad = -1.0f;
                if (g_cylO.colCtrl > 0 && g_cylO.ctrlRadPad > 0) {
                    uintptr_t cc = ReadU32(remotePawn + g_cylO.colCtrl);
                    if (cc && IsLiveObject(cc)) {
                        float pad = CylReadF(cc + g_cylO.ctrlRadPad, -1.0f);
                        if (pad >= 0.0f && pad < 500.0f) {
                            st.savedRadPad = pad;
                            CylWriteF(cc + g_cylO.ctrlRadPad, 0.0f);
                        }
                    }
                }
                const float want = fminf(r, 28.0f);
                if (r > want + 0.5f || pr > want + 0.5f) {
                    ApplyPawnCylSizeAll(remotePawn, curComp, want, h);
                    Log("physloc: remote %08X Boneworks hitbox ON (%.1f -> %.1f uu, pawn+0x%X %.1f)",
                        (unsigned)remotePawn, r, want, st.savedPawnCylROff > 0 ? st.savedPawnCylROff : 0, pr);
                }
                st.tightApplied = true;
            }
        } else {
            const float want = fminf(st.savedRadius, 28.0f);
            float curR = CylReadF(curComp + g_cylO.rad, 0.0f);
            float curPR = (st.savedPawnCylROff > 0) ? CylReadF(remotePawn + st.savedPawnCylROff, 0.0f) : 0.0f;
            float curH = CylReadF(curComp + g_cylO.h, st.savedHeight);
            if ((st.savedRadius > want + 0.5f || st.savedPawnCylR > want + 0.5f) &&
                (curR > want + 1.0f || curPR > want + 1.0f)) {
                ApplyPawnCylSizeAll(remotePawn, curComp, want, curH > 10.0f ? curH : st.savedHeight);
            }
        }
    } else if (st.tightApplied) {
        Log("physloc: remote %08X Boneworks hitbox OFF (restored %.1f uu)", (unsigned)remotePawn, st.savedRadius);
        bool keepClimb = st.climbApplied;
        RestoreRemotePawnSync(remotePawn, st);
        st.climbApplied = keepClimb;
    }

    // 2) Keep climbing SimulatedProxy pawns in PHYS_Flying with zero velocity so gravity never sags/jitters them
    if (climbing && !inVehicle) {
        if (g_cylO.phys > 0) {
            uint8_t curPhys = 0;
            if (!ReadMem(remotePawn + g_cylO.phys, &curPhys, 1) || curPhys != 4) {
                uint8_t flying = 4;
                SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_cylO.phys), &flying, 1, &w);
            }
        }
        if (g_cylO.vel > 0) CylWriteVec(remotePawn + g_cylO.vel, { 0.0f, 0.0f, 0.0f });
        if (g_cylO.accel > 0) CylWriteVec(remotePawn + g_cylO.accel, { 0.0f, 0.0f, 0.0f });
        st.climbApplied = true;
    } else if (st.climbApplied) {
        if (g_cylO.phys > 0) {
            uint8_t falling = 2;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_cylO.phys), &falling, 1, &w);
        }
        st.climbApplied = false;
    }
}

void CameraPruneRemotePawnStates()
{
    if (g_remotePawnSync.empty()) return;
    const DWORD now = GetTickCount();
    for (auto it = g_remotePawnSync.begin(); it != g_remotePawnSync.end(); ) {
        if (now - it->second.lastSeenTick > 650u || !SameLiveObj(it->first, it->second.pawnCls, it->second.pawnName)) {
            RestoreRemotePawnSync(it->first, it->second);
            it = g_remotePawnSync.erase(it);
        } else {
            ++it;
        }
    }
}

// Boneworks/Bonelab physical locomotion & hitbox controller (Stage 3.4 - 3.8):
//   - Narrow robot wall hitbox (28 uu) + telescopic crouch/leg-tuck capsule via EngineSetPawnCollisionSize
//   - Hand climbing & auto-mantling on solid ledges/walls (PHYS_Flying + collision-checked FarMoveActor + vault fling)
//   - Crouch-jump & IRL spring takeoff boost + mid-air inertia + critically-damped landing knee-spring
//   - Bonelab sprint via GroundSpeed + weighty AccelRate inertia + subtle horizontal wall pushback
static void UpdateBoneworksLocomotion(uintptr_t pawn, bool robotForm, bool onTurret)
{
    static uintptr_t savedComp = 0, savedPawn = 0, savedCompCls = 0, savedPawnCls = 0;
    static uint32_t savedCompName = 0, savedPawnName = 0;
    static float savedRadius = 0.0f, savedHeight = 0.0f, savedTarget = 0.0f, savedRadPad = -1.0f;
    static float savedPawnCylR = 0.0f, savedPawnCylH = 0.0f;
    static int savedPawnCylROff = -1, savedPawnCylHOff = -1;
    g_cylO.Ensure();
    const int oColComp = g_cylO.colComp, oCylComp = g_cylO.cylComp, oColCtrl = g_cylO.colCtrl;
    const int oCtrlCyl = g_cylO.ctrlCyl, oCtrlRadPad = g_cylO.ctrlRadPad, oRad = g_cylO.rad;
    const int oH = g_cylO.h, oCrouchRad = g_cylO.crouchRad;
    const int oLoc = g_cylO.loc, oVel = g_cylO.vel, oPhys = g_cylO.phys, oBase = g_cylO.base;
    const int oAccel = g_cylO.accel, oGS = g_cylO.gs, oAcc = g_cylO.acc, oJumpZ = g_cylO.jumpZ, oHp = g_cylO.hp;
    auto sameObj = SameLiveObj;
    auto probePawnCylGetter = ProbePawnCylGetter;
    auto readF = CylReadF;
    auto writeF = CylWriteF;
    auto writeVec = CylWriteVec;
    auto setCyl = ApplyPawnCylSizeAll;

    const DWORD now = GetTickCount();
    static bool s_prevRobot = false;
    static DWORD s_robotSince = 0;
    if (robotForm && !s_prevRobot) s_robotSince = now;
    s_prevRobot = robotForm;

    const bool wantTight = pawn && g_cfg.tightWallApproach && robotForm && !onTurret
                        && !IKIsDestroyer() && !BossModeLocalIsBoss();
    uintptr_t curComp = (pawn && oColComp > 0) ? ReadU32(pawn + oColComp) : 0;
    if (!curComp && pawn && oCylComp > 0) curComp = ReadU32(pawn + oCylComp);

    // 1) Maintain narrow robot capsule radius (28 uu) on CylinderComponent AND APawn extent (+0x218/+0x214)
    if (wantTight && curComp && oRad > 0 && oH > 0) {
        if (curComp != savedComp || pawn != savedPawn) {
            if (savedComp && savedRadius > 0.0f && sameObj(savedComp, savedCompCls, savedCompName) &&
                sameObj(savedPawn, savedPawnCls, savedPawnName)) {
                setCyl(savedPawn, savedComp, savedRadius, savedHeight > 10.0f ? savedHeight : readF(savedComp + oH, savedRadius));
                if (savedPawnCylROff > 0 && savedPawnCylR > 1.0f) writeF(savedPawn + savedPawnCylROff, savedPawnCylR);
                if (savedPawnCylHOff > 0 && savedPawnCylH > 1.0f) writeF(savedPawn + savedPawnCylHOff, savedPawnCylH);
                if (savedRadPad >= 0.0f && oColCtrl > 0 && oCtrlRadPad > 0) {
                    uintptr_t cc = ReadU32(savedPawn + oColCtrl);
                    if (cc && IsLiveObject(cc)) writeF(cc + oCtrlRadPad, savedRadPad);
                }
            }
            savedRadPad = -1.0f;
            savedPawnCylR = savedPawnCylH = 0.0f;
            savedPawnCylROff = savedPawnCylHOff = -1;
            float r = readF(curComp + oRad, 0.0f);
            float h = readF(curComp + oH, r);
            // Wait briefly after vehicle->robot transform if cylinder height is still interpolating (<130 uu;
            // MP Scout/Scientist/Air Raid pawns have robot height ~152..169 uu).
            if (r >= 8.0f && r <= 900.0f && h >= 10.0f && h <= 2000.0f &&
                (h >= 130.0f || now - s_robotSince >= 950)) {
                savedComp = curComp; savedPawn = pawn;
                savedCompCls = ObjClass(curComp); savedCompName = ReadU32(curComp + 4);
                savedPawnCls = ObjClass(pawn);    savedPawnName = ReadU32(pawn + 4);
                savedRadius = r; savedHeight = h;
                savedPawnCylROff = probePawnCylGetter(pawn, 0x1DC);
                savedPawnCylHOff = probePawnCylGetter(pawn, 0x1E0);
                float initPawnR = (savedPawnCylROff > 0) ? readF(pawn + savedPawnCylROff, 0.0f) : 0.0f;
                float initPawnH = (savedPawnCylHOff > 0) ? readF(pawn + savedPawnCylHOff, 0.0f) : 0.0f;
                savedPawnCylR = (initPawnR >= 8.0f && initPawnR <= 900.0f) ? initPawnR : 0.0f;
                savedPawnCylH = (initPawnH >= 10.0f && initPawnH <= 2000.0f) ? initPawnH : 0.0f;
                g_pl.savedCylH = h; g_pl.curCylH = h;
                const float want = fminf(r, 28.0f);
                savedTarget = want; g_pl.curCylR = want;
                if (oColCtrl > 0 && oCtrlRadPad > 0) {
                    uintptr_t cc = ReadU32(pawn + oColCtrl);
                    if (cc && IsLiveObject(cc)) {
                        float pad = readF(cc + oCtrlRadPad, -1.0f);
                        if (pad >= 0.0f && pad < 500.0f) {
                            savedRadPad = pad;
                            writeF(cc + oCtrlRadPad, 0.0f);
                        }
                    }
                }
                if (r > want + 0.5f || initPawnR > want + 0.5f) {
                    setCyl(pawn, curComp, want, h);
                    float actualR = readF(curComp + oRad, -1.0f);
                    float actualH = readF(curComp + oH, -1.0f);
                    float actualPawnR = (savedPawnCylROff > 0) ? readF(pawn + savedPawnCylROff, -1.0f) : -1.0f;
                    Log("physloc: Boneworks hitbox ON (CollisionRadius %.1f -> %.1f uu [comp %.1f, pawn+0x%X %.1f->%.1f], height %.1f -> %.1f)",
                        r, want, actualR, savedPawnCylROff > 0 ? savedPawnCylROff : 0, initPawnR, actualPawnR, h, actualH);
                }
            } else {
                savedComp = savedPawn = 0; savedRadius = savedHeight = savedTarget = 0.0f;
                savedPawnCylR = savedPawnCylH = 0.0f; savedPawnCylROff = savedPawnCylHOff = -1;
            }
        } else {
            const float want = fminf(savedRadius, 28.0f);
            g_pl.curCylR = want; g_pl.savedCylH = savedHeight;
            float cur = readF(curComp + oRad, 0.0f);
            float cur2 = 0.0f, cur3 = 0.0f;
            uintptr_t c2 = (oCylComp > 0) ? ReadU32(pawn + oCylComp) : 0;
            if (c2 && c2 != curComp) cur2 = readF(c2 + oRad, 0.0f);
            if (oColCtrl > 0 && oCtrlCyl > 0) {
                uintptr_t cc = ReadU32(pawn + oColCtrl);
                uintptr_t c3 = (cc && IsLiveObject(cc)) ? ReadU32(cc + oCtrlCyl) : 0;
                if (c3 && c3 != curComp && c3 != c2) cur3 = readF(c3 + oRad, 0.0f);
            }
            float curPawnR = (savedPawnCylROff > 0) ? readF(pawn + savedPawnCylROff, 0.0f) : 0.0f;
            if ((savedRadius > want + 0.5f || savedPawnCylR > want + 0.5f) &&
                (cur > want + 1.0f || cur2 > want + 1.0f || cur3 > want + 1.0f || curPawnR > want + 1.0f)) {
                setCyl(pawn, curComp, want, g_pl.curCylH > 10.0f ? g_pl.curCylH : savedHeight);
            }
        }
    } else if (savedComp && savedRadius > 0.0f) {
        if (robotForm && sameObj(savedComp, savedCompCls, savedCompName) && sameObj(savedPawn, savedPawnCls, savedPawnName)) {
            setCyl(savedPawn, savedComp, savedRadius, savedHeight > 10.0f ? savedHeight : savedRadius);
            if (savedPawnCylROff > 0 && savedPawnCylR > 1.0f) writeF(savedPawn + savedPawnCylROff, savedPawnCylR);
            if (savedPawnCylHOff > 0 && savedPawnCylH > 1.0f) writeF(savedPawn + savedPawnCylHOff, savedPawnCylH);
            if (savedRadPad >= 0.0f && oColCtrl > 0 && oCtrlRadPad > 0) {
                uintptr_t cc = ReadU32(savedPawn + oColCtrl);
                if (cc && IsLiveObject(cc)) writeF(cc + oCtrlRadPad, savedRadPad);
            }
            Log("physloc: Boneworks hitbox restored (%.1f, %.1f, pawnExt %.1f/%.1f)",
                savedRadius, savedHeight, savedPawnCylR, savedPawnCylH);
        } else if (!robotForm && sameObj(savedPawn, savedPawnCls, savedPawnName)) {
            if (savedPawnCylROff > 0 && savedPawnCylR > 1.0f) writeF(savedPawn + savedPawnCylROff, savedPawnCylR);
            if (savedPawnCylHOff > 0 && savedPawnCylH > 1.0f) writeF(savedPawn + savedPawnCylHOff, savedPawnCylH);
        }
        savedComp = savedPawn = 0; savedRadius = savedHeight = savedTarget = 0.0f; savedRadPad = -1.0f;
        savedPawnCylR = savedPawnCylH = 0.0f; savedPawnCylROff = savedPawnCylHOff = -1;
        g_pl.curCylH = g_pl.savedCylH = 0.0f;
    }
    g_tightWallActive.store(wantTight && savedComp != 0, std::memory_order_relaxed);

    if (!g_pl.qpcFreq.QuadPart) QueryPerformanceFrequency(&g_pl.qpcFreq);
    LARGE_INTEGER qpcNow; QueryPerformanceCounter(&qpcNow);
    const float dt = (g_pl.lastQpc.QuadPart && g_pl.qpcFreq.QuadPart && qpcNow.QuadPart > g_pl.lastQpc.QuadPart)
        ? fminf(fmaxf((float)((qpcNow.QuadPart - g_pl.lastQpc.QuadPart) / (double)g_pl.qpcFreq.QuadPart), 0.001f), 0.05f)
        : 0.016f;
    g_pl.lastQpc = qpcNow; g_pl.lastTick = now;

    auto restorePawnMove = [&]() {
        if (g_pl.pawn && sameObj(g_pl.pawn, g_pl.pawnCls, g_pl.pawnName)) {
            if (oGS > 0 && g_pl.origGroundSpeed > 50.0f) writeF(g_pl.pawn + oGS, g_pl.origGroundSpeed);
            if (oAcc > 0 && g_pl.origAccelRate > 50.0f) writeF(g_pl.pawn + oAcc, g_pl.origAccelRate);
            if (g_pl.climbPhysActive && oPhys > 0) {
                uint8_t falling = 2; SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(g_pl.pawn + oPhys), &falling, 1, &w);
            }
        }
        g_pl.climbPhysActive = false;
        g_pl.pendingFlingTicks = 0;
        g_pl.climbHistHead = g_pl.climbHistCount = 0;
        g_pl.prevClimbHandValid[0] = g_pl.prevClimbHandValid[1] = false;
        g_pl.hand[0].grabbed = g_pl.hand[1].grabbed = false;
        g_plClimbHand[0] = g_plClimbHand[1] = false;
        g_plClimbing = false;
    };

    const bool isBossDest = IKIsDestroyer() || BossModeLocalIsBoss();
    const bool canPhysLoc = pawn && !isBossDest && g_cfg.physLocomotion && robotForm && !onTurret && oLoc > 0;
    if (!canPhysLoc) {
        if (g_pl.pawn) { restorePawnMove(); g_pl.pawn = 0; g_pl.origGroundSpeed = g_pl.origAccelRate = g_pl.origJumpZ = 0.0f; }
        g_plLegTuck01 = 0.0f; g_plLandDipUU = 0.0f; g_plCylCenterDeltaUU = 0.0f;
        if (isBossDest) {
            // Keep climbing disabled for Destroyer, but preserve StickCrouch / IRL crouch state
            g_plClimbing = false; g_plClimbHand[0] = g_plClimbHand[1] = false;
        }
        return;
    }

    if (pawn != g_pl.pawn) {
        restorePawnMove();
        g_pl.pawn = pawn; g_pl.pawnCls = ObjClass(pawn); g_pl.pawnName = ReadU32(pawn + 4);
        g_pl.origGroundSpeed = (oGS > 0) ? readF(pawn + oGS, 0.0f) : 0.0f;
        g_pl.origAccelRate   = (oAcc > 0) ? readF(pawn + oAcc, 0.0f) : 0.0f;
        g_pl.origJumpZ       = (oJumpZ > 0) ? readF(pawn + oJumpZ, 0.0f) : 0.0f;
        if (g_pl.origGroundSpeed < 100.0f || g_pl.origGroundSpeed > 3000.0f) g_pl.origGroundSpeed = 0.0f;
        if (g_pl.origAccelRate < 100.0f || g_pl.origAccelRate > 20000.0f) g_pl.origAccelRate = 0.0f;
        if (g_pl.origJumpZ < 100.0f || g_pl.origJumpZ > 4000.0f) g_pl.origJumpZ = 0.0f;
        g_pl.prevPhys = 1; g_pl.prevHp = -1.0f;
        Log("physloc: active on pawn %08X (GroundSpeed=%.0f AccelRate=%.0f JumpZ=%.0f cylH=%.1f)",
            (unsigned)pawn, g_pl.origGroundSpeed, g_pl.origAccelRate, g_pl.origJumpZ, savedHeight);
    }

    // Track damage taken for brief hit-slowdown
    if (oHp > 0) {
        float hp = readF(pawn + oHp, -1.0f);
        if (hp >= 0.0f) {
            if (g_pl.prevHp > 0.0f && hp < g_pl.prevHp - 1.0f) g_pl.lastDamageTick = now;
            g_pl.prevHp = hp;
        }
    }

    float locF[3] = {}, velF[3] = {};
    if (!ReadMem(pawn + oLoc, locF, 12)) return;
    if (oVel > 0) ReadMem(pawn + oVel, velF, 12);
    uint8_t phys = 1;
    if (oPhys > 0) ReadMem(pawn + oPhys, &phys, 1);
    const bool onGround = (phys == 1), inAir = (phys == 2);
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    const float effRad = g_pl.curCylR > 5.0f ? g_pl.curCylR : 40.0f;
    const float effH = (g_pl.curCylH > 10.0f) ? g_pl.curCylH : (savedHeight > 10.0f ? savedHeight : 120.0f);
    Vec3 pawnLoc = { locF[0], locF[1], locF[2] };

    auto movePawnSafe = [&](Vec3& ioLoc, const Vec3& delta, bool allowClimbLift, const Vec3* climbOutN = nullptr) -> bool {
        Vec3 cur = ioLoc;
        bool movedAny = false;
        const float skin = 3.0f;
        const float hExt = fmaxf(effRad, 16.0f);

        auto sweepCapsuleHoriz = [&](const Vec3& base, const Vec3& step, float ext, float& bestT, float bestN[3]) -> bool {
            const float sl = hypotf(step.x, step.y);
            const float dx = sl > 1e-4f ? step.x / sl : 1.0f;
            const float dy = sl > 1e-4f ? step.y / sl : 0.0f;
            const float px = -dy, py = dx;
            const float zCenter[5] = {
                base.z - effH * 0.80f, base.z - effH * 0.40f, base.z,
                base.z + effH * 0.40f, base.z + effH * 0.80f
            };
            const float zSide[3] = { base.z - effH * 0.68f, base.z, base.z + effH * 0.68f };
            const float lat = effRad * 0.72f;
            const float edgeExt = fmaxf(effRad * 0.35f, 8.0f);
            bool anyHit = false;
            bestT = 2.0f;
            auto testRay = [&](float ox, float oy, float oz, float rExt) {
                float pa[3] = { ox, oy, oz };
                float pb[3] = { ox + step.x, oy + step.y, oz };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                if (!WorldWallSweep(pawn, pa, pb, rExt, hp, hn, &ht, &ha) ||
                    IsSmallNonBlockingProp(ha) || IsPawnActor(ha)) return;
                {
                    if (!anyHit || ht < bestT) {
                        anyHit = true; bestT = ht;
                        bestN[0] = hn[0]; bestN[1] = hn[1]; bestN[2] = hn[2];
                    }
                }
            };
            for (int bi = 0; bi < 5; ++bi) testRay(base.x, base.y, zCenter[bi], ext);
            for (int bi = 0; bi < 3; ++bi) {
                testRay(base.x + px * lat, base.y + py * lat, zSide[bi], edgeExt);
                testRay(base.x - px * lat, base.y - py * lat, zSide[bi], edgeExt);
            }
            return anyHit;
        };

        auto tryCheckedMove = [&](const Vec3& basePos, const float cand[3], Vec3& outLoc) -> bool {
            if (!EngineActorMoveTo(pawn, cand, false)) return false;
            if (!ReadMem(pawn + oLoc, locF, 12)) {
                outLoc = { cand[0], cand[1], cand[2] };
                return true;
            }
            float rev[3] = { basePos.x, basePos.y, basePos.z };
            float dhErr = hypotf(locF[0] - cand[0], locF[1] - cand[1]);
            float dzErr = fabsf(locF[2] - cand[2]);
            if (dhErr > 10.0f || dzErr > 10.0f) {
                EngineActorMoveTo(pawn, rev, true);
                return false;
            }
            if (hypotf(locF[0] - basePos.x, locF[1] - basePos.y) > 0.5f) {
                const float checkZ[2] = { locF[2], locF[2] + effH * 0.45f };
                for (int ci = 0; ci < 2; ++ci) {
                    float pA[3] = { basePos.x, basePos.y, checkZ[ci] };
                    float pB[3] = { locF[0], locF[1], checkZ[ci] };
                    float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                    if (WorldWallSweep(pawn, pA, pB, 2.0f, hp, hn, &ht, &ha) &&
                        !IsSmallNonBlockingProp(ha) && ht > 0.01f && ht < 0.99f && fabsf(hn[2]) < 0.75f) {
                        EngineActorMoveTo(pawn, rev, true);
                        return false;
                    }
                }
            }
            outLoc = { locF[0], locF[1], locF[2] };
            return true;
        };

        // 1) Sub-stepped vertical displacement (up to 6 steps of <= 10 uu, zero noclip fallback)
        const float totZ = fminf(fmaxf(delta.z, -0.28f * ws), 0.28f * ws);
        if (fabsf(totZ) > 0.25f) {
            const float sign = totZ > 0.0f ? 1.0f : -1.0f;
            const float absZ = fabsf(totZ);
            const int nZ = std::max(1, std::min(6, (int)ceilf(absZ / 10.0f)));
            const float stepZMag = absZ / (float)nZ;
            const float capR = effRad * 0.65f;
            const float vExt = fminf(effRad * 0.45f, 12.0f);
            const float zCapOff[5][2] = { {0,0}, {capR,0}, {-capR,0}, {0,capR}, {0,-capR} };
            for (int si = 0; si < nZ; ++si) {
                float sz = sign * stepZMag;
                const float zStartOff = sign * 4.0f;
                const float zSpanOff = effH + skin;
                for (int ci = 0; ci < 5; ++ci) {
                    float pa[3] = { cur.x + zCapOff[ci][0], cur.y + zCapOff[ci][1], cur.z + zStartOff };
                    float pb[3] = { pa[0], pa[1], cur.z + sz + sign * zSpanOff };
                    float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                    if (WorldWallSweep(pawn, pa, pb, vExt, hp, hn, &ht, &ha) &&
                        !IsSmallNonBlockingProp(ha) && (hn[2] * sign < -0.25f)) {
                        float clearDist = (ht <= 0.005f) ? 0.0f : fmaxf(ht * fabsf(pb[2] - pa[2]) - (zSpanOff - 4.0f), 0.0f);
                        sz = sign * fminf(fabsf(sz), clearDist);
                    }
                }
                if (fabsf(sz) <= 0.15f) break;
                float dst[3] = { cur.x, cur.y, cur.z + sz };
                Vec3 nextLoc = cur;
                bool zOk = tryCheckedMove(cur, dst, nextLoc);
                if (!zOk && allowClimbLift && sz > 0.25f && climbOutN) {
                    float nLen = hypotf(climbOutN->x, climbOutN->y);
                    if (nLen > 0.2f) {
                        const float nx = climbOutN->x / nLen, ny = climbOutN->y / nLen;
                        const float nudges[2] = { 3.0f, 6.0f };
                        for (int ni = 0; ni < 2 && !zOk; ++ni) {
                            Vec3 nVec = { nx * nudges[ni], ny * nudges[ni], 0.0f };
                            float dtDummy = 1.0f, dnDummy[3] = {};
                            if (!sweepCapsuleHoriz(cur, nVec, hExt, dtDummy, dnDummy)) {
                                float nDst[3] = { cur.x + nVec.x, cur.y + nVec.y, cur.z + sz };
                                if (tryCheckedMove(cur, nDst, nextLoc)) zOk = true;
                            }
                        }
                    }
                }
                if (!zOk) break;
                cur = nextLoc;
                movedAny = true;
            }
        }

        // 2) Sub-stepped horizontal displacement (max step <= 7.5 uu, dense capsule sweep + bNoCheck=false)
        float hLen = hypotf(delta.x, delta.y);
        if (hLen > 0.25f) {
            const float maxHoriz = 0.24f * ws;
            float hx = delta.x, hy = delta.y;
            if (hLen > maxHoriz) { float s = maxHoriz / hLen; hx *= s; hy *= s; hLen = maxHoriz; }
            const float stepMax = fminf(effRad * 0.40f, 7.5f);
            const int nH = std::max(1, std::min(10, (int)ceilf(hLen / stepMax)));
            const Vec3 subDelta = { hx / (float)nH, hy / (float)nH, 0.0f };
            for (int si = 0; si < nH; ++si) {
                Vec3 rem = subDelta;
                Vec3 stepMove = { 0.0f, 0.0f, 0.0f };
                bool subBlocked = false;
                for (int it = 0; it < 2; ++it) {
                    float rl = hypotf(rem.x, rem.y);
                    if (rl < 0.20f) break;
                    Vec3 probeBase = { cur.x + stepMove.x, cur.y + stepMove.y, cur.z };
                    float ht = 1.0f, hn[3] = {};
                    if (!sweepCapsuleHoriz(probeBase, rem, hExt, ht, hn)) {
                        stepMove.x += rem.x; stepMove.y += rem.y;
                        rem = { 0.0f, 0.0f, 0.0f };
                        break;
                    }
                    float nLen = hypotf(hn[0], hn[1]);
                    float nx = nLen > 0.05f ? hn[0] / nLen : 0.0f;
                    float ny = nLen > 0.05f ? hn[1] / nLen : 0.0f;
                    if (ht <= 0.005f) {
                        float into = rem.x * nx + rem.y * ny;
                        if (into < 0.0f && nLen > 0.05f) {
                            rem.x -= nx * into; rem.y -= ny * into;
                            continue;
                        }
                        subBlocked = true;
                        break;
                    }
                    float safeT = fmaxf(ht - skin / rl, 0.0f);
                    if (safeT > 0.001f) {
                        stepMove.x += rem.x * safeT; stepMove.y += rem.y * safeT;
                    }
                    rem.x *= (1.0f - safeT); rem.y *= (1.0f - safeT);
                    if (nLen > 0.05f) {
                        float into = rem.x * nx + rem.y * ny;
                        if (into < 0.0f) { rem.x -= nx * into; rem.y -= ny * into; }
                    }
                }
                if (hypotf(stepMove.x, stepMove.y) < 0.15f) break;
                float dst[3] = { cur.x + stepMove.x, cur.y + stepMove.y, cur.z };
                Vec3 nextLoc = cur;
                bool ok = tryCheckedMove(cur, dst, nextLoc);
                if (!ok) {
                    const float ax = fabsf(stepMove.x), ay = fabsf(stepMove.y);
                    Vec3 cands[2] = { { stepMove.x, 0.0f, 0.0f }, { 0.0f, stepMove.y, 0.0f } };
                    if (ay > ax) std::swap(cands[0], cands[1]);
                    for (int ai = 0; ai < 2 && !ok; ++ai) {
                        if (hypotf(cands[ai].x, cands[ai].y) < 0.25f) continue;
                        float htA = 1.0f, hnA[3] = {};
                        if (!sweepCapsuleHoriz(cur, cands[ai], hExt, htA, hnA)) {
                            float aDst[3] = { cur.x + cands[ai].x, cur.y + cands[ai].y, cur.z };
                            if (tryCheckedMove(cur, aDst, nextLoc)) ok = true;
                        }
                    }
                }
                if (!ok) break;
                cur = nextLoc;
                movedAny = true;
                if (subBlocked) break;
            }
        }
        if (movedAny) ioLoc = cur;
        return movedAny;
    };

    // ---- A) Stage 3.7: Edge-Triggered Physical Hand Climbing & Auto-Mantling ----
    auto isForbiddenClimbActor = [](uintptr_t act) -> bool {
        if (!act || !IsLiveObject(act)) return false;
        uintptr_t cls = ObjClass(act);
        if (!cls) return false;
        char cn[96] = {};
        if (!ObjName(cls, cn, sizeof cn)) return false;
        return strstr(cn, "Interact") || strstr(cn, "Lever") || strstr(cn, "Volume") || strstr(cn, "Trigger") ||
               strstr(cn, "Pickup") || strstr(cn, "Pawn") || strstr(cn, "Weapon") || strstr(cn, "Projectile") ||
               IsMovablePropActor(act);
    };
    auto probeClimb = [&](int h, const Vec3& wantW, Vec3& outP, Vec3& outN, bool& outTop) -> bool {
        if (g_pl.dbgClimbTest == 1 && h == 0) {
            outP = { wantW.x, wantW.y, wantW.z + 0.10f * ws };
            outN = { 0, 0, 1 }; outTop = true; return true;
        }
        const float floorRejectZ = pawnLoc.z - effH * 0.72f;
        auto isOwnFloor = [&](const float hp[3], const float hn[3]) { return onGround && hn[2] > 0.78f && hp[2] < floorRejectZ; };
        auto tryLipSnap = [&](const Vec3& hitPt, const Vec3& hitN, Vec3& lipP, Vec3& lipN) -> bool {
            Vec3 iw = { -hitN.x, -hitN.y, 0.0f };
            float il = hypotf(iw.x, iw.y);
            if (il < 0.1f) return false;
            iw.x /= il; iw.y /= il;
            float pa[3] = { hitPt.x + iw.x * 0.14f * ws, hitPt.y + iw.y * 0.14f * ws, hitPt.z + 0.38f * ws };
            float pb[3] = { pa[0], pa[1], hitPt.z - 0.10f * ws };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            if (WorldHandSweep(pawn, pa, pb, 0.050f * ws, hp, hn, &ht, &ha) && ht >= 0.0f && hn[2] >= 0.45f &&
                !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                lipP = { hitPt.x + iw.x * 0.05f * ws, hitPt.y + iw.y * 0.05f * ws, hp[2] };
                lipN = { hn[0], hn[1], hn[2] };
                return true;
            }
            return false;
        };
        const PhysHandState& st = g_physHand[h];
        if (st.valid && st.touching && st.pressM > 0.004f && now - st.lastTick < 160 && !isForbiddenClimbActor(st.hitActor)) {
            float shp[3] = { st.pos.x, st.pos.y, st.pos.z }, shn[3] = { st.wallN.x, st.wallN.y, st.wallN.z };
            if (!isOwnFloor(shp, shn)) {
                if (st.wallN.z >= 0.45f) { outP = st.pos; outN = st.wallN; outTop = true; return true; }
                if (tryLipSnap(st.pos, st.wallN, outP, outN)) { outTop = true; return true; }
                outP = st.pos; outN = st.wallN; outTop = false; return true;
            }
        }
        {
            float pa[3] = { wantW.x, wantW.y, wantW.z + 0.18f * ws }, pb[3] = { wantW.x, wantW.y, wantW.z - 0.22f * ws };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            if (WorldHandSweep(pawn, pa, pb, 0.065f * ws, hp, hn, &ht, &ha) && ht >= 0.0f && hn[2] >= 0.48f &&
                !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                outP = { hp[0], hp[1], hp[2] }; outN = { hn[0], hn[1], hn[2] }; outTop = true; return true;
            }
        }
        {
            float hy = g_latchYaw * kUURotToRad + g_latchHeadYaw;
            Vec3 headFwd = { cosf(hy), sinf(hy), 0.0f }, headRgt = { -headFwd.y, headFwd.x, 0.0f };
            Vec3 palmFwd = CNrm(g_pl.wantHandRot[h].col(0));
            Vec3 dirs[5] = { palmFwd, headFwd, headRgt, { -headRgt.x, -headRgt.y, 0.0f }, { 0, 0, 1 } };
            float bestT = 2.0f; Vec3 bestHit = {}, bestNrm = {}; bool found = false;
            const float reachUU = 0.26f * ws;
            for (int di = 0; di < 5; ++di) {
                Vec3 d = dirs[di];
                float pa[3] = { wantW.x - d.x * 0.03f * ws, wantW.y - d.y * 0.03f * ws, wantW.z - d.z * 0.03f * ws };
                float pb[3] = { wantW.x + d.x * reachUU, wantW.y + d.y * reachUU, wantW.z + d.z * reachUU };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                if (WorldHandSweep(pawn, pa, pb, 0.055f * ws, hp, hn, &ht, &ha) && ht >= 0.0f && ht < bestT &&
                    !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                    bestT = ht; bestHit = { hp[0], hp[1], hp[2] }; bestNrm = { hn[0], hn[1], hn[2] }; found = true;
                }
            }
            if (found) {
                if (bestNrm.z >= 0.45f) { outP = bestHit; outN = bestNrm; outTop = true; return true; }
                if (tryLipSnap(bestHit, bestNrm, outP, outN)) { outTop = true; return true; }
                outP = bestHit; outN = bestNrm; outTop = false; return true;
            }
        }
        return false;
    };

    static bool s_prevClimbGrip[2] = {};
    static DWORD s_climbPressAt[2] = {}, s_climbHoverAt[2] = {};
    static bool s_climbHoverOn[2] = {};
    if (g_cfg.physClimb > 0) {
        for (int h = 0; h < 2; ++h) {
            const bool dbgClimb = (g_pl.dbgClimbTest == 1 && h == 0);
            const bool wantGrab = VRClimbGripHeld(h) || dbgClimb;
            const bool justPressed = wantGrab && !s_prevClimbGrip[h];
            s_prevClimbGrip[h] = wantGrab;
            if (!g_pl.hand[h].grabbed && g_pl.wantHandValid[h] && !wantGrab && now - s_climbHoverAt[h] >= 55u) {
                s_climbHoverAt[h] = now;
                Vec3 hP = {}, hN = {}; bool hTop = false;
                bool hovNow = probeClimb(h, g_pl.wantHandW[h], hP, hN, hTop);
                if (hovNow && !s_climbHoverOn[h]) VRHaptic(h, 0.12f, 0.015f);
                s_climbHoverOn[h] = hovNow;
            } else if (g_pl.hand[h].grabbed || wantGrab) {
                s_climbHoverOn[h] = false;
            }
            if (justPressed) s_climbPressAt[h] = now ? now : 1;
            if (!wantGrab) {
                s_climbPressAt[h] = 0;
                if (g_pl.hand[h].grabbed) { g_pl.hand[h].grabbed = false; g_pl.hand[h].releasedAt = now; }
            } else {
                const bool freshEdge = dbgClimb || (s_climbPressAt[h] != 0 && (now - s_climbPressAt[h] <= 280));
                if (!g_pl.hand[h].grabbed && freshEdge && (g_pl.wantHandValid[h] || dbgClimb) && now - g_pl.hand[h].releasedAt > 120) {
                    Vec3 aP = {}, aN = {}; bool isTop = false;
                    Vec3 probeAt = g_pl.wantHandValid[h] ? g_pl.wantHandW[h] : pawnLoc;
                    if (probeClimb(h, probeAt, aP, aN, isTop)) {
                        g_pl.hand[h].grabbed = true; g_pl.hand[h].anchorW = aP; g_pl.hand[h].anchorN = aN;
                        g_pl.hand[h].isTop = isTop; g_pl.hand[h].grabbedAt = now;
                        s_climbPressAt[h] = 0;
                        VRHaptic(h, 0.40f, 0.035f);
                        Log("physloc: hand %d grabbed %s at (%.0f %.0f %.0f) N=(%.2f %.2f %.2f)", h, isTop ? "ledge/top" : "wall", aP.x, aP.y, aP.z, aN.x, aN.y, aN.z);
                    }
                }
            }
        }
    } else {
        s_prevClimbGrip[0] = s_prevClimbGrip[1] = false;
        g_pl.hand[0].grabbed = g_pl.hand[1].grabbed = false;
    }

    int grabN = 0, topN = 0, wallNCount = 0;
    Vec3 pullSum = {}, topAvg = {}, wallOutSum = {};
    bool wallOverlap = false;
    for (int h = 0; h < 2; ++h) {
        g_plClimbHand[h].store(g_pl.hand[h].grabbed, std::memory_order_relaxed);
        if (!g_pl.hand[h].grabbed) continue;
        if (!g_pl.wantHandValid[h] && g_pl.dbgClimbTest == 0) {
            g_pl.hand[h].grabbed = false; g_plClimbHand[h].store(false, std::memory_order_relaxed); continue;
        }
        Vec3 curW = g_pl.wantHandValid[h] ? g_pl.wantHandW[h] : pawnLoc;
        Vec3 d = CSub(g_pl.hand[h].anchorW, curW);
        if (CLen(d) > 1.05f * ws) {
            g_pl.hand[h].grabbed = false; g_plClimbHand[h].store(false, std::memory_order_relaxed);
            g_pl.hand[h].releasedAt = now; continue;
        }
        pullSum = CAdd(pullSum, d); ++grabN;
        if (g_pl.hand[h].isTop) {
            topAvg = CAdd(topAvg, g_pl.hand[h].anchorW); ++topN;
        } else {
            float nL = hypotf(g_pl.hand[h].anchorN.x, g_pl.hand[h].anchorN.y);
            if (nL > 0.25f) {
                wallOutSum.x += g_pl.hand[h].anchorN.x / nL;
                wallOutSum.y += g_pl.hand[h].anchorN.y / nL;
                ++wallNCount;
                if (pawnLoc.z - effH < g_pl.hand[h].anchorW.z) wallOverlap = true;
            }
        }
    }

    const bool climbing = (grabN > 0);
    g_plClimbing.store(climbing, std::memory_order_relaxed);
    if (climbing) {
        if (!g_pl.climbWas) {
            g_pl.climbHistHead = g_pl.climbHistCount = 0;
            g_pl.prevClimbHandValid[0] = g_pl.prevClimbHandValid[1] = false;
            g_pl.pendingFlingTicks = 0;
        }
        Vec3 handThrowSum = {};
        int handThrowN = 0;
        const float climbYawRad = g_latchYaw * kUURotToRad;
        const float cy = cosf(climbYawRad), sy = sinf(climbYawRad);
        for (int h = 0; h < 2; ++h) {
            if (!g_pl.hand[h].grabbed || !g_pl.wantHandValid[h]) {
                g_pl.prevClimbHandValid[h] = false;
                continue;
            }
            if (g_pl.prevClimbHandValid[h] && dt > 0.002f) {
                Vec3 dLoc = CSub(g_pl.prevClimbHandLocal[h], g_pl.wantHandBody[h]);
                Vec3 vW = {
                    (dLoc.x * cy - dLoc.y * sy) / dt,
                    (dLoc.x * sy + dLoc.y * cy) / dt,
                    dLoc.z / dt
                };
                float vl = CLen(vW);
                if (vl > 2600.0f) vW = CScl(vW, 2600.0f / vl);
                handThrowSum = CAdd(handThrowSum, vW);
                ++handThrowN;
            }
            g_pl.prevClimbHandLocal[h] = g_pl.wantHandBody[h];
            g_pl.prevClimbHandValid[h] = true;
        }

        Vec3 delta = CScl(pullSum, 1.0f / (float)grabN);
        float dMag = CLen(delta), deadUU = 0.012f * ws;
        if (dMag <= deadUU) delta = {};
        else delta = CScl(delta, (fminf(dMag - deadUU, 0.36f * ws) / dMag) * fminf(dt * 28.0f, 0.72f));
        if (topN > 0 && g_pl.dbgClimbTest == 0) {
            topAvg = CScl(topAvg, 1.0f / (float)topN);
            float lsX = 0.0f, lsY = 0.0f; VRGetLeftStick(lsX, lsY);
            if ((delta.z > 0.03f * ws || lsY > 0.25f) && (pawnLoc.z + effH * 0.45f >= topAvg.z)) {
                Vec3 toL = { topAvg.x - pawnLoc.x, topAvg.y - pawnLoc.y, 0.0f };
                float tl = hypotf(toL.x, toL.y);
                if (tl > 4.0f && tl < 0.85f * ws) {
                    float glide = fminf(dt * 4.8f, 0.42f);
                    delta.x += (toL.x / tl) * fminf(tl, 0.34f * ws) * glide;
                    delta.y += (toL.y / tl) * fminf(tl, 0.34f * ws) * glide;
                }
            }
        }
        Vec3 climbOutN = {};
        float outLen = (wallNCount > 0) ? hypotf(wallOutSum.x, wallOutSum.y) : 0.0f;
        const bool hasWallOut = (outLen > 0.25f);
        if (hasWallOut) { climbOutN.x = wallOutSum.x / outLen; climbOutN.y = wallOutSum.y / outLen; }
        if (hasWallOut && wallOverlap) {
            float into = delta.x * climbOutN.x + delta.y * climbOutN.y;
            if (into < 0.0f) {
                float probeD = effRad + 16.0f;
                float pa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
                float pb[3] = { pawnLoc.x - climbOutN.x * probeD, pawnLoc.y - climbOutN.y * probeD, pawnLoc.z };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                if (WorldWallSweep(pawn, pa, pb, fminf(effRad * 0.75f, 16.0f), hp, hn, &ht, &ha) && !IsSmallNonBlockingProp(ha)) {
                    delta.x -= climbOutN.x * into;
                    delta.y -= climbOutN.y * into;
                }
            }
        }
        if (oPhys > 0 && phys != 4) {
            uint8_t flying = 4; SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oPhys), &flying, 1, &w);
            phys = 4;
        }
        if (oBase > 0) { uint32_t zb = 0; SIZE_T w = 0; WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oBase), &zb, 4, &w); }
        g_pl.climbPhysActive = true;
        Vec3 before = pawnLoc;
        const bool isMpClimb = EngineIsMultiplayer(pawn);
        bool movedOk = false;
        if (CLen(delta) >= (isMpClimb ? 0.20f : 0.05f)) {
            movedOk = movePawnSafe(pawnLoc, delta, true, hasWallOut ? &climbOutN : nullptr);
        }
        if (isMpClimb) {
            SetActorBit(pawn, g_cylO.forceNet, g_cylO.mForceNet);
            SetActorBit(pawn, g_cylO.netDirty, g_cylO.mNetDirty);
        }
        Vec3 actual = CSub(pawnLoc, before);
        if (g_cfg.logFps) {
            static DWORD s_lastClimbLog = 0;
            if (now - s_lastClimbLog >= 250) {
                s_lastClimbLog = now;
                Log("physloc: climb move ok=%d req=(%.1f %.1f %.1f) actual=(%.1f %.1f %.1f) z=%.1f phys=%u",
                    movedOk ? 1 : 0, delta.x, delta.y, delta.z, actual.x, actual.y, actual.z, pawnLoc.z, (unsigned)phys);
            }
        }
        if (dt > 0.002f) {
            Vec3 instV = CScl(actual, 1.0f / dt);
            Vec3 sampleV = instV;
            if (handThrowN > 0) {
                Vec3 handThrowV = CScl(handThrowSum, 1.45f / (float)handThrowN);
                if (CLen(handThrowV) >= CLen(instV)) sampleV = handThrowV;
            }
            g_pl.climbVel = CAdd(g_pl.climbVel, CScl(CSub(sampleV, g_pl.climbVel), fminf(dt / 0.055f, 1.0f)));
            g_pl.climbHist[g_pl.climbHistHead] = { now, sampleV };
            g_pl.climbHistHead = (g_pl.climbHistHead + 1) % 12;
            if (g_pl.climbHistCount < 12) g_pl.climbHistCount++;
        }
        if (oVel > 0) writeVec(pawn + oVel, { 0, 0, 0 });
        if (oAccel > 0) writeVec(pawn + oAccel, { 0, 0, 0 });
        velF[0] = velF[1] = velF[2] = 0.0f;
        g_pl.jumpMomentumActive = false;
    } else {
        g_pl.prevClimbHandValid[0] = g_pl.prevClimbHandValid[1] = false;
        if (g_pl.climbPhysActive && oPhys > 0) {
            uint8_t falling = 2; SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oPhys), &falling, 1, &w);
            phys = 2; g_pl.climbPhysActive = false;
        }
        if (g_pl.climbWas) {
            g_pl.climbReleasedAt = now;
            Vec3 fling = g_pl.climbVel;
            float bestSpd = -1.0f;
            for (int i = 0; i < g_pl.climbHistCount; ++i) {
                const auto& e = g_pl.climbHist[i];
                if (now - e.tick <= 175u) {
                    float sp = CLen(e.vel);
                    if (sp > bestSpd) { bestSpd = sp; fling = e.vel; }
                }
            }
            if (fling.z < 0.0f) fling.z = 0.0f;
            float hFl = hypotf(fling.x, fling.y);
            if (hFl > 220.0f && fling.z < fminf(hFl * 0.30f, 380.0f))
                fling.z = fminf(hFl * 0.30f, 380.0f);
            float maxFlingZ = fmaxf(g_pl.origJumpZ > 150.0f ? g_pl.origJumpZ * 1.15f : 1650.0f, 3.8f * ws);
            float maxFling = fmaxf(g_pl.origGroundSpeed > 150.0f ? g_pl.origGroundSpeed * 1.55f : 1900.0f, 4.5f * ws);
            if (fling.z > maxFlingZ) fling.z = maxFlingZ;
            float fl = CLen(fling);
            if (fl > maxFling) fling = CScl(fling, maxFling / fl);
            fl = CLen(fling);
            if (oVel > 0 && fl > 85.0f) {
                writeVec(pawn + oVel, fling);
                velF[0] = fling.x; velF[1] = fling.y; velF[2] = fling.z;
                g_pl.jumpTakeoffVelXY = { fling.x, fling.y, 0.0f };
                g_pl.jumpMomentumActive = (hypotf(fling.x, fling.y) > 120.0f);
                g_pl.pendingFlingVel = fling;
                g_pl.pendingFlingTicks = 2;
                Log("physloc: climb released (fling %.0f %.0f %.0f)", fling.x, fling.y, fling.z);
            }
            g_pl.climbVel = {};
            g_pl.climbHistHead = g_pl.climbHistCount = 0;
        } else if (g_pl.pendingFlingTicks > 0) {
            g_pl.pendingFlingTicks--;
            if (inAir && oVel > 0) {
                float curSpd = sqrtf(velF[0] * velF[0] + velF[1] * velF[1] + velF[2] * velF[2]);
                float wantSpd = CLen(g_pl.pendingFlingVel);
                if (wantSpd > 85.0f && curSpd < wantSpd * 0.35f) {
                    Vec3 reapply = g_pl.pendingFlingVel;
                    writeVec(pawn + oVel, reapply);
                    velF[0] = reapply.x; velF[1] = reapply.y; velF[2] = reapply.z;
                }
            } else {
                g_pl.pendingFlingTicks = 0;
            }
        }
    }
    g_pl.climbWas = climbing;

    // ---- B) Stage 3.4: Telescopic Crouch / Leg-Tuck Capsule (Ground Top-Down + Air/Climb Bottom-Up) ----
    const bool postClimbVault = (!climbing && inAir && g_pl.climbReleasedAt && (now - g_pl.climbReleasedAt < 260u));
    const float wantTuck = climbing ? 0.88f
                         : (g_pl.dbgTuck01 >= 0.0f) ? g_pl.dbgTuck01
                         : postClimbVault ? fmaxf(0.60f, g_pl.crouchFrac01)
                         : (inAir ? g_pl.crouchFrac01 : 0.0f);
    g_pl.legTuck += (wantTuck - g_pl.legTuck) * fminf(dt / 0.10f, 1.0f);
    if (g_pl.legTuck < 0.004f && wantTuck == 0.0f) g_pl.legTuck = 0.0f;
    g_plLegTuck01.store(g_pl.legTuck, std::memory_order_relaxed);

    if (savedComp && savedComp == curComp && savedHeight > 30.0f) {
        const bool bottomUp = (climbing || inAir) && (g_pl.legTuck > 0.02f || (!onGround && g_pl.airCylLift > 0.5f));
        float targetShrink = 0.0f;
        if (bottomUp) targetShrink = savedHeight * 0.48f * fminf(g_pl.legTuck, 1.0f);
        else if (onGround && g_pl.crouchDropUU >= 0.28f * ws)
            targetShrink = fminf((g_pl.crouchDropUU - 0.28f * ws) * 0.65f, savedHeight * 0.44f);
        float wantH = savedHeight - targetShrink;
        if (g_pl.curCylH < 10.0f) g_pl.curCylH = savedHeight;

        static float s_lastGndZ = 0.0f;
        static Vec3 s_lastGndXY = {};
        static uintptr_t s_lastGndPawn = 0;
        static DWORD s_lastGndAt = 0;
        float groundHitZ = s_lastGndZ;
        bool hasGroundHit = (onGround && s_lastGndPawn == pawn && s_lastGndAt != 0 && (now - s_lastGndAt) <= 180u &&
                             fabsf(pawnLoc.x - s_lastGndXY.x) < 60.0f && fabsf(pawnLoc.y - s_lastGndXY.y) < 60.0f &&
                             fabsf((pawnLoc.z - g_pl.curCylH) - s_lastGndZ) <= 32.0f);
        const bool steadyFull = (fabsf(g_pl.curCylH - savedHeight) < 1.0f && fabsf(wantH - savedHeight) < 1.0f);
        if (onGround && !bottomUp && (!steadyFull || !hasGroundHit || (now - s_lastGndAt) >= 120u)) {
            float pa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z }, pb[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z - savedHeight - 60.0f };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            if (WorldWallSweep(pawn, pa, pb, 8.0f, hp, hn, &ht, &ha) && ht > 0.02f && hn[2] >= 0.70f && hp[2] <= pawnLoc.z - 10.0f) {
                groundHitZ = hp[2]; hasGroundHit = true;
                s_lastGndZ = groundHitZ; s_lastGndXY = pawnLoc; s_lastGndPawn = pawn; s_lastGndAt = now;
                if (fabsf(g_pl.curCylH - savedHeight) < 1.0f) {
                    float obs = pawnLoc.z - groundHitZ;
                    if (obs >= savedHeight * 0.85f && obs <= savedHeight * 1.15f)
                        g_pl.standFloorOff = (g_pl.standFloorOff > 10.0f)
                            ? (g_pl.standFloorOff + (obs - g_pl.standFloorOff) * fminf(dt / 0.10f, 1.0f)) : obs;
                }
            }
        }
        // Ceiling clearance guard before expanding back toward standing height
        if (wantH > g_pl.curCylH + 1.0f && !bottomUp) {
            float floorZ = hasGroundHit ? groundHitZ : (pawnLoc.z - g_pl.curCylH);
            float pa[3] = { pawnLoc.x, pawnLoc.y, floorZ + g_pl.curCylH * 0.5f };
            float pb[3] = { pawnLoc.x, pawnLoc.y, floorZ + savedHeight * 2.0f + 12.0f };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            if (WorldWallSweep(pawn, pa, pb, fminf(effRad * 0.85f, 16.0f), hp, hn, &ht, &ha) && !IsMovablePropActor(ha)) {
                float availH = (hp[2] - floorZ - 6.0f) * 0.5f;
                wantH = fminf(wantH, fmaxf(availH, savedHeight * 0.50f));
            }
        }
        const bool isMpNow = EngineIsMultiplayer(pawn);
        const float startThresh = (bottomUp && isMpNow && climbing) ? 5.0f : (bottomUp ? 3.0f : 14.0f);
        if (fabsf(wantH - g_pl.curCylH) >= startThresh ||
            (wantH >= savedHeight - 0.5f && fabsf(g_pl.curCylH - savedHeight) >= 0.5f))
            g_pl.cylResizing = true;
        float newH = g_pl.curCylH;
        if (g_pl.cylResizing) {
            float maxStep = 900.0f * dt;
            newH = g_pl.curCylH + fminf(fmaxf(wantH - g_pl.curCylH, -maxStep), maxStep);
            if (fabsf(wantH - newH) < 1.5f) { newH = wantH; g_pl.cylResizing = false; }
        }
        if (fabsf(newH - g_pl.curCylH) >= ((isMpNow && climbing) ? 1.5f : 0.25f)) {
            float oldH = g_pl.curCylH, oldZ = pawnLoc.z;
            Vec3 preLoc = pawnLoc;
            auto safeCylMove = [&](float dstZ) {
                float dst[3] = { pawnLoc.x, pawnLoc.y, dstZ };
                if (!EngineActorMoveTo(pawn, dst, false)) return false;
                if (ReadMem(pawn + oLoc, locF, 12)) {
                    if (locF[2] > fmaxf(dstZ, preLoc.z) + 12.0f || hypotf(locF[0] - dst[0], locF[1] - dst[1]) > 24.0f) {
                        float rev[3] = { preLoc.x, preLoc.y, preLoc.z };
                        EngineActorMoveTo(pawn, rev, true);
                        return false;
                    }
                    pawnLoc = { locF[0], locF[1], locF[2] };
                } else pawnLoc.z = dstZ;
                return true;
            };
            float dH = oldH - newH;
            if (dH < 0.0f) {
                float grow = -dH;
                float dstZ = pawnLoc.z + (bottomUp ? -grow : grow);
                if (!bottomUp && hasGroundHit) dstZ = fmaxf(dstZ, groundHitZ + newH + 2.0f);
                // Always probe floor/ledge below so expanding legs NEVER push down into an object or floor!
                float fpa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
                float fpb[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z - newH - 18.0f };
                float fhp[3] = {}, fhn[3] = {}, fht = 1.0f; uintptr_t fha = 0;
                bool hitFloorBelow = (WorldWallSweep(pawn, fpa, fpb, fminf(effRad * 0.85f, 20.0f), fhp, fhn, &fht, &fha) &&
                                      !IsMovablePropActor(fha) && fhp[2] < pawnLoc.z);
                if (hitFloorBelow) {
                    float minCenterZ = fhp[2] + newH + 3.0f;
                    float cpa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
                    float cpb[3] = { pawnLoc.x, pawnLoc.y, fmaxf(dstZ, minCenterZ) + newH + 8.0f };
                    float chp[3] = {}, chn[3] = {}, cht = 1.0f; uintptr_t cha = 0;
                    if (WorldWallSweep(pawn, cpa, cpb, fminf(effRad * 0.85f, 16.0f), chp, chn, &cht, &cha) && !IsMovablePropActor(cha)) {
                        float maxSafeH = (chp[2] - fhp[2] - 8.0f) * 0.5f;
                        if (newH > maxSafeH) {
                            newH = fmaxf(oldH, maxSafeH);
                            minCenterZ = fhp[2] + newH + 3.0f;
                        }
                    }
                    dstZ = fmaxf(dstZ, minCenterZ);
                }
                dstZ = fminf(dstZ, pawnLoc.z + 32.0f);
                bool canExpand = true;
                if (dstZ > pawnLoc.z + 0.2f) {
                    if (!safeCylMove(dstZ) && hitFloorBelow) canExpand = false;
                }
                if (canExpand && newH > oldH + 0.1f) {
                    setCyl(pawn, curComp, effRad, newH);
                    g_pl.curCylH = newH;
                    if (bottomUp && !hitFloorBelow && dstZ < pawnLoc.z - 0.2f) safeCylMove(dstZ);
                }
            } else {
                setCyl(pawn, curComp, effRad, newH);
                g_pl.curCylH = newH;
                if (bottomUp) {
                    float dstZ = fminf(pawnLoc.z + dH, pawnLoc.z + 32.0f);
                    float cpa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z + oldH * 0.5f }, cpb[3] = { pawnLoc.x, pawnLoc.y, dstZ + newH + 6.0f };
                    float chp[3] = {}, chn[3] = {}, cht = 1.0f; uintptr_t cha = 0;
                    if (WorldWallSweep(pawn, cpa, cpb, fminf(effRad * 0.85f, 16.0f), chp, chn, &cht, &cha) && !IsMovablePropActor(cha))
                        dstZ = fminf(dstZ, chp[2] - newH - 4.0f);
                    if (dstZ > pawnLoc.z + 0.25f) safeCylMove(dstZ);
                } else if (hasGroundHit) {
                    float dstZ = fmaxf(pawnLoc.z - dH, groundHitZ + newH + 2.0f);
                    if (fabsf(dstZ - pawnLoc.z) > 0.5f) safeCylMove(dstZ);
                }
            }
            if (bottomUp) g_pl.airCylLift = fminf(fmaxf(g_pl.airCylLift + (pawnLoc.z - oldZ), 0.0f), fmaxf(savedHeight - g_pl.curCylH, 0.0f));
        }
        float shrinkNow = fmaxf(savedHeight - g_pl.curCylH, 0.0f);
        float targetDelta = 0.0f;
        if (bottomUp) { g_pl.airCylLift = fminf(fmaxf(g_pl.airCylLift, 0.0f), shrinkNow); targetDelta = g_pl.airCylLift; }
        else {
            g_pl.airCylLift = 0.0f;
            if (shrinkNow > 0.5f && hasGroundHit) {
                float refOff = (g_pl.standFloorOff > 10.0f) ? g_pl.standFloorOff : savedHeight;
                targetDelta = fminf(fmaxf(pawnLoc.z - (groundHitZ + refOff), -shrinkNow), 0.0f);
            }
        }
        g_pl.cylDelta = fabsf(targetDelta) < 0.2f ? 0.0f : targetDelta;
        g_plCylCenterDeltaUU.store(g_pl.cylDelta, std::memory_order_relaxed);
    }

    // ---- C) Stage 3.6: Crouch-Jump Spring, Mid-Air Momentum & Critically-Damped Landing Knee-Spring ----
    if (onGround) {
        g_pl.jumpMomentumActive = false;
        if (g_pl.crouchFrac01 >= g_pl.peakCrouchRecent || now - g_pl.peakCrouchAt > 520) {
            g_pl.peakCrouchRecent = g_pl.crouchFrac01; g_pl.peakCrouchAt = now;
        }
    }
    if (g_pl.prevPhys == 1 && inAir && !climbing && velF[2] > 100.0f && g_cfg.physWeight > 0.05f) {
        float lvx = velF[0], lvy = velF[1], lvz = velF[2];
        float irlSpring = fmaxf(g_pl.physHeadVelZ - 0.50f, 0.0f) * 0.45f;
        float charge = fminf(g_pl.peakCrouchRecent + irlSpring, 1.0f);
        if (charge >= 0.15f) {
            float maxVZ = g_pl.origJumpZ > 150.0f ? (g_pl.origJumpZ * 1.38f) : (velF[2] * 1.36f);
            lvz = fminf(velF[2] + (135.0f + 225.0f * charge) * fminf(g_cfg.physWeight, 1.3f), maxVZ);
        }
        g_pl.jumpTakeoffVelXY = { lvx, lvy, 0.0f };
        g_pl.jumpMomentumActive = (hypotf(lvx, lvy) > 120.0f);
        if (oVel > 0 && lvz > velF[2] + 5.0f) {
            writeVec(pawn + oVel, { lvx, lvy, lvz });
            Log("physloc: crouch-jump boost (charge=%.2f, velZ %.0f -> %.0f)", charge, velF[2], lvz);
            velF[0] = lvx; velF[1] = lvy; velF[2] = lvz;
        }
        float jAmp = fminf(0.20f + 0.20f * charge, 0.40f);
        VRHaptic(0, jAmp, 0.032f); VRHaptic(1, jAmp, 0.032f);
        g_pl.landVel += 95.0f * fminf(g_cfg.physWeight, 1.2f);
        g_pl.peakCrouchRecent = 0.0f;
    }
    if (inAir && !climbing && g_pl.jumpMomentumActive && oVel > 0 && g_cfg.physWeight > 0.05f) {
        if (velF[2] > g_pl.prevVelZ + 220.0f) g_pl.jumpMomentumActive = false;
        else {
            float lsX = 0.0f, lsY = 0.0f; VRGetLeftStick(lsX, lsY);
            float lsMag = hypotf(lsX, lsY), curH = hypotf(velF[0], velF[1]);
            float tkH = hypotf(g_pl.jumpTakeoffVelXY.x, g_pl.jumpTakeoffVelXY.y);
            if (curH < tkH * 0.25f) g_pl.jumpMomentumActive = false;
            else if (lsMag < 0.25f && curH < tkH * 0.94f) {
                float bl = fminf(dt * 8.0f, 0.45f);
                float nvx = velF[0] + (g_pl.jumpTakeoffVelXY.x * 0.88f - velF[0]) * bl;
                float nvy = velF[1] + (g_pl.jumpTakeoffVelXY.y * 0.88f - velF[1]) * bl;
                writeVec(pawn + oVel, { nvx, nvy, velF[2] });
                velF[0] = nvx; velF[1] = nvy;
            } else if (lsMag >= 0.25f) {
                float st = fminf(dt * 2.2f, 0.20f);
                g_pl.jumpTakeoffVelXY.x += (velF[0] - g_pl.jumpTakeoffVelXY.x) * st;
                g_pl.jumpTakeoffVelXY.y += (velF[1] - g_pl.jumpTakeoffVelXY.y) * st;
            }
        }
    }
    g_pl.prevVelZ = velF[2];

    if (inAir && !climbing && -velF[2] > g_pl.peakFallSpeed) g_pl.peakFallSpeed = -velF[2];
    if (((g_pl.prevPhys == 2 && onGround && g_pl.peakFallSpeed > 210.0f) || g_pl.dbgLandImpulse > 50.0f) && g_cfg.physWeight > 0.05f) {
        float impSpd = (g_pl.dbgLandImpulse > 50.0f) ? g_pl.dbgLandImpulse : g_pl.peakFallSpeed;
        g_pl.dbgLandImpulse = 0.0f; g_pl.peakFallSpeed = 0.0f;
        g_pl.landVel += fminf((impSpd - 160.0f) * 0.62f * fminf(g_cfg.physWeight, 1.5f), 520.0f);
        float hAmp = fminf(fmaxf(0.20f + (impSpd - 200.0f) / 1100.0f, 0.20f), 0.72f);
        VRHaptic(0, hAmp, 0.055f); VRHaptic(1, hAmp, 0.055f);
        Log("physloc: landing spring impact (fall=%.0f uu/s, hAmp=%.2f)", impSpd, hAmp);
    } else if (onGround) g_pl.peakFallSpeed = 0.0f;

    if (g_pl.landDip > 0.05f || fabsf(g_pl.landVel) > 0.5f) {
        const float k = 135.0f, c = 21.5f;
        g_pl.landVel += (-k * g_pl.landDip - c * g_pl.landVel) * dt;
        g_pl.landDip += g_pl.landVel * dt;
        if (g_pl.landDip < 0.0f) { g_pl.landDip = 0.0f; if (g_pl.landVel < 0.0f) g_pl.landVel = 0.0f; }
        if (g_pl.landDip > 82.0f) { g_pl.landDip = 82.0f; if (g_pl.landVel > 0.0f) g_pl.landVel = 0.0f; }
    } else { g_pl.landDip = g_pl.landVel = 0.0f; }
    g_plLandDipUU.store(g_pl.landDip, std::memory_order_relaxed);
    g_pl.prevPhys = phys;

    // ---- D) Stage 3.5: Bonelab Progressive Sprint & Tactical Walk Speed via GroundSpeed / AccelRate ----
    // Never exceed the game's native running speed (origGroundSpeed): walk starts at 78% and sprints up to 100%.
    const float hSpd = hypotf(velF[0], velF[1]);
    const float spVal = fminf(fmaxf((g_pl.dbgSprint01 >= 0.0f) ? g_pl.dbgSprint01 : (g_cfg.bonelabSprint ? VRBonelabSprint01() : 0.0f), 0.0f), 1.0f);
    if (!climbing && g_pl.origGroundSpeed > 100.0f && oGS > 0) {
        const bool combatSlow = VRCombatSlow() && (g_pl.dbgSprint01 < 0.05f);
        const DWORD hitEl = now - g_pl.lastDamageTick;
        const float hitSlow = (g_pl.lastDamageTick && hitEl < 500u) ? (0.66f + 0.34f * ((float)hitEl / 500.0f)) : 1.0f;
        const float baseMul = g_cfg.bonelabSprint ? (0.78f + 0.22f * spVal) : 1.0f;
        const float speedMul = fminf((combatSlow ? fminf(baseMul, 0.76f) : baseMul) * hitSlow, 1.0f);
        const float targetGS = g_pl.origGroundSpeed * speedMul;
        writeF(pawn + oGS, targetGS);
        float lsX = 0.0f, lsY = 0.0f; VRGetLeftStick(lsX, lsY);
        const bool movingStick = (hypotf(lsX, lsY) > 0.25f) || (g_pl.dbgSprint01 > 0.1f);
        if (onGround && oVel > 0 && movingStick) {
            if (!combatSlow && spVal > 0.2f && hitSlow > 0.99f && hSpd > g_pl.origGroundSpeed * 0.45f && hSpd < targetGS - 8.0f) {
                float sc = (hSpd + (targetGS - hSpd) * fminf(dt / 0.12f, 0.55f)) / hSpd;
                writeVec(pawn + oVel, { velF[0] * sc, velF[1] * sc, velF[2] });
            } else if ((combatSlow || hitSlow < 0.99f || g_cfg.bonelabSprint) && hSpd > targetGS + 15.0f) {
                float sc = (hSpd + (targetGS - hSpd) * fminf(dt / 0.10f, 0.55f)) / hSpd;
                writeVec(pawn + oVel, { velF[0] * sc, velF[1] * sc, velF[2] });
            }
        }
        if (onGround && !combatSlow && spVal > 0.45f && hSpd > g_pl.origGroundSpeed * 0.88f && now - g_pl.footHapticAt >= 330) {
            g_pl.footHapticAt = now; g_pl.footSide ^= 1;
            VRHaptic(g_pl.footSide, 0.06f, 0.015f);
        }
    }
    if (oAcc > 0 && g_pl.origAccelRate > 100.0f) {
        if (climbing || g_cfg.physWeight <= 0.05f) writeF(pawn + oAcc, g_pl.origAccelRate);
        else writeF(pawn + oAcc, fmaxf(g_pl.origAccelRate / (1.0f + 0.42f * fminf(g_cfg.physWeight, 1.5f)), 420.0f));
    }

    // ---- E) Stage 3.8: Subtle Horizontal Wall Pushback from Bare Hands ----
    if (!climbing && onGround && g_cfg.physPushback && g_cfg.handCollision) {
        Vec3 push = {};
        for (int h = 0; h < 2; ++h) {
            const PhysHandState& st = g_physHand[h];
            if (!st.valid || !st.touching || now - st.lastTick > 120 || st.pressM <= 0.045f) continue;
            if (IsPawnActor(st.hitActor)) continue;
            if (h == VRGunHand() && !VRRightEmpty()) continue;
            if (fabsf(st.wallN.z) > 0.65f) continue;   // horizontal walls only
            float excess = fminf(st.pressM - 0.045f, 0.12f) * ws;
            push.x += st.wallN.x * excess * fminf(dt * 12.0f, 0.35f);
            push.y += st.wallN.y * excess * fminf(dt * 12.0f, 0.35f);
        }
        if (hypotf(push.x, push.y) > 0.35f) movePawnSafe(pawnLoc, push, false);
    }
}

void CameraBaseOffset(float& forward, float& up)
{
    forward = g_baseInit ? g_baseFwd : g_cfg.eyeForward;
    up = (g_baseInit ? g_baseUp : g_cfg.eyeHeight) + g_turretLift;
}

float CameraTurretLift() { return g_turretLift; }

// The eye base for a pawn position (Unreal units): forward and up from the pawn in the body's yaw. On a mounted turret
// the game seats the robot on the gun's back end - it swings round the gun's pivot and pitches with the gun (pawn
// Rotation = the gun's) - and the eyes go with it as if seated: their offset turns with the gun's yaw and pitch, so
// the gun stays where it was in view (the head still looks where it looks, the room keeps the body's yaw).
Vec3f CameraEyeBase(const Vec3f& pawn, float bodyYaw)
{
    float fwd, up;
    CameraBaseOffset(fwd, up);
    float yaw = bodyYaw + remainderf(g_seatYaw - bodyYaw, 6.2831853f) * g_seat;
    if (g_vehSeatLock > 0.001f && g_seat < 0.001f)
        yaw = bodyYaw + remainderf(g_vehHullYaw - bodyYaw, 6.2831853f) * g_vehSeatLock;
    Vec3 o = { cosf(yaw) * fwd, sinf(yaw) * fwd, up };
    if (g_seat > 0.0f) {
        float p = g_seatPitch * g_seat, cy = cosf(g_seatYaw), sy = sinf(g_seatYaw);
        float f = o.x * cy + o.y * sy, r = o.y * cy - o.x * sy, u = o.z;
        float f2 = f * cosf(p) - u * sinf(p);
        u = f * sinf(p) + u * cosf(p);
        o = { f2 * cy - r * sy, f2 * sy + r * cy, u };
    } else if (g_jetAnchorValid) {
        // Anchor jet camera onto fuselage/dorsal frame so nose-up climb never swings the nose into the player's view
        float p = g_jetHullPitch;
        float cy = cosf(g_vehHullYaw), sy = sinf(g_vehHullYaw);
        float f = o.x * cy + o.y * sy, r = o.y * cy - o.x * sy, u = o.z;
        if (g_jetChaseMode) {
            float pCam = p * 0.45f;
            float uEff = u + fmaxf(0.0f, sinf(p)) * fabsf(f) * 0.35f;
            float f2 = f * cosf(pCam) - uEff * sinf(pCam);
            float u2 = fmaxf(u * 0.65f, f * sinf(pCam) + uEff * cosf(pCam));
            o = { f2 * cy - r * sy, f2 * sy + r * cy, u2 };
        } else {
            float uEff = u + fmaxf(0.0f, sinf(p)) * 45.0f;
            float f2 = f * cosf(p) - uEff * sinf(p);
            float u2 = f * sinf(p) + uEff * cosf(p);
            o = { f2 * cy - r * sy, f2 * sy + r * cy, u2 };
        }
    }
    return { pawn.x + o.x, pawn.y + o.y, pawn.z + o.z };
}

// On a mounted turret: the gun as it is, relative to the room (LOCAL: yaw + = left, pitch + = up; radians) and how far
// the eyes are seated on it (0..1) - its handrails (vr.cpp) are drawn turned by this times seated, as the eyes are.
bool CameraTurretSeat(float& yaw, float& pitch, float& seated)
{
    if (!g_seatValid) return false;
    yaw = -remainderf(g_seatYaw - g_latchYaw * kUURotToRad, 6.2831853f);
    pitch = g_seatPitch;
    seated = g_seat;
    return true;
}

// An aim relative to the room (as above) kept within how far the turret's gun turns.
void CameraTurretClamp(float& yaw, float& pitch)
{
    float lim[4];
    int bp, by;
    if (!WeaponsTurretLimits(lim, bp, by)) return;
    const float d = 0.0174533f, body = g_latchYaw * kUURotToRad, baseYaw = by * kUURotToRad;
    float basePitch = (short)(uint16_t)bp * kUURotToRad;
    float ry = remainderf(body - yaw - baseYaw, 6.2831853f), rp = pitch - basePitch;   // (the world's yaw: + = right)
    ry = fminf(fmaxf(ry, lim[0] * d), lim[1] * d);
    rp = fminf(fmaxf(rp, lim[2] * d), lim[3] * d);
    yaw = remainderf(body - baseYaw - ry, 6.2831853f);
    pitch = basePitch + rp;
}
static void UpdateAimHit(void* pc, float ox, float oy, float oz);
static volatile float g_aimHitMeters;   // UpdateAimHit
static Vec3 g_aimHitWorld;
static volatile DWORD g_vehicleAimTick;   // last camera update in vehicle form with gaze aiming

bool CameraInGameplay()
{
    return GetTickCount() - g_lastCameraTick < 250 && !GameMoviePlaying();
}

static volatile DWORD g_playerViewTick;
bool CameraPlayerView() { return GetTickCount() - g_playerViewTick < 250; }

static float g_gameFov, g_normalFov;
static volatile bool g_zoomed;

bool CameraGameZoom(float& fov)
{
    fov = g_gameFov;
    return g_zoomed && CameraPlayerView();
}

// Main mode owns turning (the game's own turning would also follow aim assist and the hand-aim rotation).
bool CameraOwnsTurning()
{
    return g_cfg.ownTurning && g_cfg.aimMode == 1 && CameraInGameplay() && VRIsRunningOrFake();
}

void CameraSetTurnInput(float x) { g_turnInput = x; }

void CameraSnapTurn(int units)
{
    g_bodyYaw = fmodf(g_bodyYaw + units + 65536.0f, 65536.0f);
}

// Pawn.Controller == Camera.PCOwner: the camera looks at the pawn the local player controls.
static bool IsPlayerPawn(void* viewTarget, void* pc)
{
    if (!viewTarget || !pc) return false;
    __try {
        return *(void**)((uint8_t*)viewTarget + 0x1D4) == pc;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The controller has a pawn (PlayerController.Pawn): in a level, not in the main menu.
static bool ControllerHasPawn(void* pc)
{
    if (!pc) return false;
    __try {
        return *(void**)((uint8_t*)pc + 0x1C8) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static unsigned VTableOf(void* obj)
{
    if (!obj) return 0;
    __try {
        return *(unsigned*)obj;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void LogStats(TPOV* pov, void* viewTarget, float dt)
{
    if (g_cfg.logCameraSeq > 0) {
        g_cfg.logCameraSeq--;
        Vec3f t = {};
        ReadActorLocation(viewTarget, t);
        Log("seq: --- UpdateViewTarget done (pov %.1f %.1f %.1f, target %p at %.1f %.1f %.1f) ---", pov->x, pov->y, pov->z,
            viewTarget, t.x, t.y, t.z);
    }
    static void* lastTarget;
    if (viewTarget != lastTarget) {
        Log("camera: view target %p vt %08X", viewTarget, VTableOf(viewTarget));
        lastTarget = viewTarget;
    }
    if (!g_cfg.logFps) return;
    static DWORD t0 = GetTickCount();
    static long calls;
    calls++;
    DWORD now = GetTickCount();
    if (now - t0 >= 5000) {
        static long f0;
        long f = GameFrameCount();
        Log("camera: %.1f view updates/s, %.1f frame waits/s (dt %.4f) target %p vt %08X", calls * 1000.0f / (now - t0),
            (f - f0) * 1000.0f / (now - t0), dt, viewTarget, VTableOf(viewTarget));
        f0 = f;
        t0 = now;
        calls = 0;
    }
}

// Orientation of a hand's aim in OpenXR space. (The gun hand's is already as the gun is held: turned onto the front
// hand with both hands, a virtual stock, smoothed - vr.cpp's GunPose.)
static Mat3 HandAimXR(const VREyeView& eye, int h)
{
    const auto& a = eye.aim[h];
    return QuatToMat(a.qx, a.qy, a.qz, a.qw);
}

// Cutscenes and other non-player views: like the classic mode (game camera yaw + head), no aim.
static void ApplyHeadOnly(TPOV* pov, const VREyeView& eye)
{
    Mat3 body = RotatorToMat(g_cfg.keepStickPitch ? pov->pitch : 0, pov->yaw, 0);
    Mat3 view = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
    MatToRotator(view, pov->pitch, pov->yaw, pov->roll);
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    float s = CameraEffectiveWorldScale();
    Vec3 w = Mul(body, Vec3{ off.x * s, off.y * s, off.z * s });
    pov->x += w.x; pov->y += w.y; pov->z += w.z;
    pov->fov = eye.renderFovDeg;
}

// ---- Stage 4.7: Stereo PostProcess (MotionBlurEffect off + Near/Cutscene DOF off) & Cutscene Exit Glide ----
static struct {
    uintptr_t lastLp = 0;
    uintptr_t lastChain = 0;
    int lastMbCfg = -1;
    int lastDofCfg = -1;
    bool loggedNear = false, loggedScene = false;
    int mbCount = 0, mbOff = 0, dofClamped = 0;
    float lastNearBlur = 0.0f;
} g_pp;

static void UpdateStereoPostProcess(void* pc, bool inCutscene)
{
    static int oPlayer = -2, oPPChain = -1, oEffects = -1, oShow = -1, oEffNear = -1;
    static int oCurPP = -1, oDofNear = -1, oDofFar = -1, oDofKern = -1, oDofEn = -1;
    static uint32_t mShow = 0, mDofEn = 0;
    if (oPlayer == -2) {
        if (!EngineReady() || ObjCount() < 1000) return;
        oPlayer  = PropOffset("Engine.PlayerController.Player");
        oPPChain = PropOffset("Engine.LocalPlayer.PlayerPostProcess");
        oEffects = PropOffset("Engine.PostProcessChain.Effects");
        oShow    = PropOffset("Engine.PostProcessEffect.bShowInGame", &mShow);
        oEffNear = PropOffset("Engine.DOFEffect.MaxNearBlurAmount");
        oCurPP   = PropOffset("Engine.LocalPlayer.CurrentPPInfo");
        oDofNear = PropOffset("Engine.Camera.PostProcessSettings.DOF_MaxNearBlurAmount");
        oDofFar  = PropOffset("Engine.Camera.PostProcessSettings.DOF_MaxFarBlurAmount");
        oDofKern = PropOffset("Engine.Camera.PostProcessSettings.DOF_BlurKernelSize");
        oDofEn   = PropOffset("Engine.Camera.PostProcessSettings.bEnableDOF", &mDofEn);
        Log("camera: stereo PP offsets player+%X chain+%X curPP+%X dofEn+%X/%X near+%X far+%X kern+%X effNear+%X",
            oPlayer, oPPChain, oCurPP, oDofEn, mDofEn, oDofNear, oDofFar, oDofKern, oEffNear);
    }
    if (!pc || oPlayer < 0) return;
    uintptr_t lp = ReadU32((uintptr_t)pc + oPlayer);
    if (!lp || !IsLiveObject(lp)) return;
    if (lp != g_pp.lastLp) { g_pp.lastLp = lp; g_pp.loggedNear = false; g_pp.loggedScene = false; }

    // 1) Neutralize near-field DOF blur every frame (and full cutscene DOF blur when inCutscene)
    if (g_cfg.disableDof && oCurPP >= 0) {
        if (!inCutscene) g_pp.loggedScene = false;
        if (oDofNear >= 0) {
            float nv = 0.0f;
            if (ReadMem(lp + oCurPP + oDofNear, &nv, 4) && isfinite(nv)) {
                g_pp.lastNearBlur = nv;
                if (nv > 0.001f) {
                    float zero = 0.0f;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(lp + oCurPP + oDofNear), &zero, 4, nullptr);
                    g_pp.lastNearBlur = 0.0f;
                    if (!g_pp.loggedNear) {
                        g_pp.loggedNear = true;
                        Log("camera: stereo PP: clamped near-field DOF blur %.2f -> 0.00 (scene=%d)", nv, inCutscene ? 1 : 0);
                    }
                }
            }
        }
        if (inCutscene && oDofEn >= 0 && mDofEn) {
            bool ok = false;
            uint32_t ev = ReadU32(lp + oCurPP + oDofEn, &ok);
            if (ok && (ev & mDofEn)) {
                uint32_t nv = ev & ~mDofEn;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(lp + oCurPP + oDofEn), &nv, 4, nullptr);
                float zero = 0.0f;
                if (oDofKern >= 0) WriteProcessMemory(GetCurrentProcess(), (LPVOID)(lp + oCurPP + oDofKern), &zero, 4, nullptr);
                if (oDofFar  >= 0) WriteProcessMemory(GetCurrentProcess(), (LPVOID)(lp + oCurPP + oDofFar),  &zero, 4, nullptr);
                if (!g_pp.loggedScene) {
                    g_pp.loggedScene = true;
                    Log("camera: stereo PP: cutscene close DOF disabled (crisp 1P stereo)");
                }
            }
        }
    }

    // 2) Toggle MotionBlurEffect (e.g., MotionBlurEffect_1) & clamp DOFEffect MaxNearBlurAmount in PlayerPostProcess
    if (oPPChain < 0 || oEffects < 0 || oShow < 0 || !mShow) return;
    uintptr_t chain = ReadU32(lp + oPPChain);
    if (!chain || !IsLiveObject(chain)) return;
    const int wantShow = g_cfg.motionBlur ? 1 : 0;
    const int wantNoDof = g_cfg.disableDof ? 1 : 0;
    if (chain == g_pp.lastChain && wantShow == g_pp.lastMbCfg && wantNoDof == g_pp.lastDofCfg) return;
    uintptr_t data = ReadU32(chain + oEffects);
    uint32_t cnt = ReadU32(chain + oEffects + 4);
    if (!data || cnt > 24) return;
    int mbTot = 0, mbDisabled = 0, dofZ = 0, changed = 0;
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t e = ReadU32(data + i * 4);
        if (!e || !IsLiveObject(e)) continue;
        char cls[64] = "";
        if (!ObjName(ObjClass(e), cls, sizeof cls)) continue;
        if (!strcmp(cls, "MotionBlurEffect")) {
            mbTot++;
            bool ok = false;
            uint32_t v = ReadU32(e + oShow, &ok);
            if (!ok) continue;
            uint32_t nv = wantShow ? (v | mShow) : (v & ~mShow);
            if (nv != v) {
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(e + oShow), &nv, 4, nullptr);
                changed++;
            }
            if (!(nv & mShow)) mbDisabled++;
        } else if (wantNoDof && oEffNear >= 0 && (strstr(cls, "DOF") || !strcmp(cls, "UberPostProcessEffect"))) {
            float nb = 0.0f;
            if (ReadMem(e + oEffNear, &nb, 4) && isfinite(nb) && nb > 0.001f) {
                float zero = 0.0f;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(e + oEffNear), &zero, 4, nullptr);
                dofZ++;
            }
        }
    }
    g_pp.lastChain = chain;
    g_pp.lastMbCfg = wantShow;
    g_pp.lastDofCfg = wantNoDof;
    g_pp.mbCount = mbTot;
    g_pp.mbOff = mbDisabled;
    g_pp.dofClamped += dofZ;
    if (changed > 0 || dofZ > 0) {
        Log("camera: stereo PP: MotionBlurEffect %s (%d/%d off), DOFEffect near-blur zeroed (%d)",
            wantShow ? "ON (game default)" : "OFF (crisp VR stereo)", mbDisabled, mbTot, dofZ);
    }
}

void CameraDebugPostProcess()
{
    Log("ppstatus: motionBlurCfg=%d disableDofCfg=%d chain=%08X mbEffects=%d(off=%d) dofClamped=%d curNearBlur=%.3f cutsceneMode=%d exitGlide=%d",
        g_cfg.motionBlur, g_cfg.disableDof, (unsigned)g_pp.lastChain, g_pp.mbCount, g_pp.mbOff,
        g_pp.dofClamped, g_pp.lastNearBlur, g_cfg.cutsceneMode, g_cfg.cutsceneExitGlide);
}

static struct {
    bool wasCutscene = false, was3P = false;
    Vec3 lastEyeCenter = {};
    int lastYaw = 0;
    DWORD lastTick = 0;
    int frames = 0;
} g_cutTrack;

static struct {
    bool active = false, was3P = false, outsideWas = false;
    float elapsed = 0.0f, duration = 0.6f;
    Vec3 startPos = {};
    float startYaw = 0.0f, targetYaw = 0.0f, curYaw = 0.0f;
    Vec3 curBase = {};
    float curDist = 0.0f;
    DWORD lastTick = 0, bodyFadeStart = 0;
} g_cutGlide;

bool CameraCutsceneGlideOutside()
{
    return g_cutGlide.active && g_cutGlide.was3P && g_cutGlide.curDist > 65.0f && (GetTickCount() - g_cutGlide.lastTick < 250);
}

float CameraCutsceneGlideBodyWeight()
{
    if (CameraCutsceneGlideOutside()) return 0.0f;
    if (!g_cutGlide.bodyFadeStart) return 1.0f;
    float age = (GetTickCount() - g_cutGlide.bodyFadeStart) * 0.001f;
    if (age >= 0.24f) { g_cutGlide.bodyFadeStart = 0; return 1.0f; }
    float t = age / 0.24f;
    return t * t * (3.0f - 2.0f * t);
}

static void NoteCutsceneFrame(const Vec3& eyeCenter, int baseYaw, bool is3P)
{
    g_cutTrack.wasCutscene = true;
    g_cutTrack.was3P = is3P;
    g_cutTrack.lastEyeCenter = eyeCenter;
    g_cutTrack.lastYaw = baseYaw & 0xFFFF;
    g_cutTrack.lastTick = GetTickCount();
    g_cutTrack.frames++;
    g_cutGlide.active = false;
    g_cutGlide.bodyFadeStart = 0;
}

static void UpdateCutsceneExitGlide(uintptr_t pawn, const Vec3& targetBase, const Vec3& headOffLocal, float targetBodyYaw, float dt, bool isEye0)
{
    if (!isEye0) return;
    DWORD now = GetTickCount();
    if (!g_cfg.cutsceneExitGlide) {
        g_cutTrack = {}; g_cutGlide.active = false; g_cutGlide.bodyFadeStart = 0;
        return;
    }
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    Mat3 targetYawMat = RotatorToMat(0, (int)targetBodyYaw & 0xFFFF, 0);
    Vec3 targetHeadOff = Mul(targetYawMat, Vec3{ headOffLocal.x * ws, headOffLocal.y * ws, headOffLocal.z * ws });
    Vec3 targetEye = CAdd(targetBase, targetHeadOff);

    if (g_cutTrack.wasCutscene) {
        bool fresh = g_cutTrack.frames >= 3 && (now - g_cutTrack.lastTick) < 1500;
        bool was3P = g_cutTrack.was3P;
        Vec3 fromPos = g_cutTrack.lastEyeCenter;
        int fromYaw = g_cutTrack.lastYaw;
        g_cutTrack = {};
        if (fresh) {
            float rawDist = CLen(CSub(targetEye, fromPos));
            bool usedFallback = false;
            auto makeRearSwoop = [&]() {
                Vec3 fwd = targetYawMat.col(0);
                Vec3 ideal = { targetEye.x - fwd.x * 420.0f, targetEye.y - fwd.y * 420.0f, targetEye.z + 110.0f };
                float pa[3] = { targetEye.x, targetEye.y, targetEye.z }, pb[3] = { ideal.x, ideal.y, ideal.z }, tHit = 1.0f;
                if (WorldWallHit(pawn, pa, pb, &tHit)) {
                    float safeT = fmaxf(tHit - 0.12f, 0.28f);
                    fromPos = CAdd(targetEye, CScl(CSub(ideal, targetEye), safeT));
                } else fromPos = ideal;
                usedFallback = true;
            };
            if (rawDist > 3200.0f) makeRearSwoop();
            else if (was3P && rawDist > 180.0f) {
                float pa[3] = { targetEye.x, targetEye.y, targetEye.z }, pb[3] = { fromPos.x, fromPos.y, fromPos.z }, tHit = 1.0f;
                if (WorldWallHit(pawn, pa, pb, &tHit) && tHit < 0.88f) {
                    if (tHit > 0.28f) fromPos = CAdd(targetEye, CScl(CSub(fromPos, targetEye), fmaxf(tHit - 0.06f, 0.25f)));
                    else makeRearSwoop();
                }
            }
            float dist = CLen(CSub(targetEye, fromPos));
            if (dist >= 12.0f) {
                g_cutGlide.active = true;
                g_cutGlide.was3P = was3P;
                g_cutGlide.elapsed = 0.0f;
                g_cutGlide.duration = fminf(fmaxf(0.42f + sqrtf(dist) * 0.017f, 0.45f), 1.35f);
                g_cutGlide.startPos = fromPos;
                g_cutGlide.startYaw = (was3P && !usedFallback) ? (float)fromYaw : targetBodyYaw;
                g_cutGlide.targetYaw = targetBodyYaw;
                g_cutGlide.curYaw = g_cutGlide.startYaw;
                g_cutGlide.curDist = dist;
                g_cutGlide.outsideWas = was3P && dist > 65.0f;
                g_cutGlide.bodyFadeStart = 0;
                g_cutGlide.lastTick = now;
                Log("camera: cutscene exit glide started (%.0f uu over %.2f s, %s%s)",
                    dist, g_cutGlide.duration, was3P ? "3P" : "1P", usedFallback ? " rear-swoop" : "");
            }
        }
    }
    if (!g_cutGlide.active) return;
    g_cutGlide.targetYaw = targetBodyYaw;
    g_cutGlide.elapsed += fminf(fmaxf(dt, 0.0f), 0.1f);
    g_cutGlide.lastTick = now;
    float u = fminf(g_cutGlide.elapsed / fmaxf(g_cutGlide.duration, 0.05f), 1.0f);
    float ease = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
    float dYaw = remainderf(g_cutGlide.targetYaw - g_cutGlide.startYaw, 65536.0f);
    g_cutGlide.curYaw = fmodf(g_cutGlide.startYaw + dYaw * ease + 65536.0f, 65536.0f);
    Vec3 curEye = CAdd(g_cutGlide.startPos, CScl(CSub(targetEye, g_cutGlide.startPos), ease));
    Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_cutGlide.curYaw & 0xFFFF, 0),
                          Vec3{ headOffLocal.x * ws, headOffLocal.y * ws, headOffLocal.z * ws });
    g_cutGlide.curBase = CSub(curEye, curHeadOff);
    g_cutGlide.curDist = CLen(CSub(targetEye, curEye));
    bool outsideNow = g_cutGlide.was3P && g_cutGlide.curDist > 65.0f;
    if (g_cutGlide.outsideWas && !outsideNow) {
        g_cutGlide.bodyFadeStart = now;
        Log("camera: cutscene exit glide entered visor (%.0f uu left)", g_cutGlide.curDist);
    }
    g_cutGlide.outsideWas = outsideNow;
    if (u >= 1.0f) {
        g_cutGlide.active = false;
        g_cutGlide.curDist = 0.0f;
        Log("camera: cutscene exit glide complete");
    }
}

// ---- Stage 5.1 / 5.6: player health, damage vignette tracking & world->VR direction transform ----
static std::atomic<float> g_hpFrac{ 1.0f };
static std::atomic<DWORD> g_lastDmgTick{ 0 };
static std::atomic<float> g_lastDmgFrac{ 0.0f };

static void UpdatePlayerHealth(uintptr_t pawn)
{
    static int oHp = -2, oHpMax = -2;
    if (oHp == -2 && EngineReady()) {
        oHp    = PropOffset("Engine.Pawn.Health");
        oHpMax = PropOffset("Engine.Pawn.HealthMax");
    }
    if (!pawn || oHp <= 0) return;
    static uintptr_t s_hpPawn = 0;
    static float s_prevHp = -1.0f;
    static float s_maxHp = 100.0f;
    // WFC Engine.Pawn.Health is an int32 (or float in some derived pawns); probe safely.
    int32_t hpInt = 0;
    float hpF = 0.0f;
    if (!ReadMem(pawn + oHp, &hpInt, 4)) return;
    memcpy(&hpF, &hpInt, 4);
    float hp = 0.0f;
    if (hpInt > 0 && hpInt <= 50000) hp = (float)hpInt;
    else if (isfinite(hpF) && hpF > 0.0f && hpF <= 50000.0f) hp = hpF;
    else if (hpInt == 0) hp = 0.0f;
    else return;

    float maxHp = s_maxHp;
    if (oHpMax > 0) {
        int32_t mInt = 0;
        float mF = 0.0f;
        if (ReadMem(pawn + oHpMax, &mInt, 4)) {
            memcpy(&mF, &mInt, 4);
            if (mInt >= 50 && mInt <= 50000) maxHp = (float)mInt;
            else if (isfinite(mF) && mF >= 50.0f && mF <= 50000.0f) maxHp = mF;
        }
    }
    if (pawn != s_hpPawn) {
        s_hpPawn = pawn;
        s_maxHp = fmaxf(maxHp, fmaxf(hp, 100.0f));
        s_prevHp = hp;
    } else {
        if (hp > s_maxHp) s_maxHp = hp;
        if (s_prevHp > 0.0f && hp < s_prevHp - 0.5f && hp >= 0.0f) {
            float drop = fminf(1.0f, (s_prevHp - hp) / fmaxf(s_maxHp, 100.0f));
            g_lastDmgTick.store(GetTickCount() | 1, std::memory_order_relaxed);
            g_lastDmgFrac.store(drop, std::memory_order_relaxed);
            if (g_cfg.logFps) Log("camera: player damage %.1f -> %.1f / %.1f (frac %.2f)", s_prevHp, hp, s_maxHp, drop);
        }
        s_prevHp = hp;
    }
    float frac = s_maxHp > 1.0f ? fminf(1.0f, fmaxf(0.0f, hp / s_maxHp)) : 1.0f;
    g_hpFrac.store(frac, std::memory_order_relaxed);
}

float CameraHealthFraction() { return g_hpFrac.load(std::memory_order_relaxed); }
DWORD CameraLastDamageTick() { return g_lastDmgTick.load(std::memory_order_relaxed); }
float CameraLastDamageFrac() { return g_lastDmgFrac.load(std::memory_order_relaxed); }

void CameraDebugDamageFlash(float frac)
{
    float f = fminf(1.0f, fmaxf(0.05f, frac));
    g_lastDmgFrac.store(f, std::memory_order_relaxed);
    g_lastDmgTick.store(GetTickCount() | 1, std::memory_order_relaxed);
    Log("camera: synthetic damage flash triggered (frac=%.2f, hp=%.2f)", f, CameraHealthFraction());
}

static float g_headGazePos[3] = {}, g_headGazeFwd[3] = { 1, 0, 0 };
static DWORD g_headGazeTick = 0;

struct RenderedPovRec {
    bool valid = false;
    DWORD tick = 0;
    float loc[3] = {};
    int rot[3] = {};
    float fovDeg = 90.0f;
};
static std::mutex g_renderedPovMu;
static RenderedPovRec g_renderedPov[3];
static int g_lastRenderedSlot = 2;

void CameraRecordRenderedPov(int slot, const float loc[3], const int rot[3], float fovDeg)
{
    if (slot < 0 || slot > 2 || !loc || !rot) return;
    if (!isfinite(loc[0]) || !isfinite(loc[1]) || !isfinite(loc[2])) return;
    g_lastRenderedSlot = slot;
    std::lock_guard<std::mutex> lk(g_renderedPovMu);
    RenderedPovRec& r = g_renderedPov[slot];
    r.valid = true;
    r.tick = GetTickCount();
    r.loc[0] = loc[0]; r.loc[1] = loc[1]; r.loc[2] = loc[2];
    r.rot[0] = rot[0]; r.rot[1] = rot[1]; r.rot[2] = rot[2];
    r.fovDeg = (isfinite(fovDeg) && fovDeg >= 10.0f && fovDeg <= 170.0f) ? fovDeg : 90.0f;
}

bool CameraGetLastRenderedPov(int slot, float outLoc[3], int outRot[3], float& outFovDeg)
{
    if (slot < 0 || slot > 2) return false;
    std::lock_guard<std::mutex> lk(g_renderedPovMu);
    const RenderedPovRec& r = g_renderedPov[slot];
    if (!r.valid || (GetTickCount() - r.tick) > 1000u) return false;
    if (outLoc) { outLoc[0] = r.loc[0]; outLoc[1] = r.loc[1]; outLoc[2] = r.loc[2]; }
    if (outRot) { outRot[0] = r.rot[0]; outRot[1] = r.rot[1]; outRot[2] = r.rot[2]; }
    outFovDeg = r.fovDeg;
    return true;
}

int CameraLastRenderedSlot() { return g_lastRenderedSlot; }

bool CameraHeadGaze(float posOut[3], float fwdOut[3])
{
    if (!g_headGazeTick || GetTickCount() - g_headGazeTick > 250) return false;
    for (int i = 0; i < 3; ++i) {
        if (posOut) posOut[i] = g_headGazePos[i];
        if (fwdOut) fwdOut[i] = g_headGazeFwd[i];
    }
    return true;
}

bool CameraWorldDirToVR(const float dirWorld[3], float dirLocal[3])
{
    if (!g_latchValid || !dirWorld || !dirLocal) return false;
    float yawRad = g_latchYaw * kUURotToRad;
    float c = cosf(yawRad), s = sinf(yawRad);
    // World -> body frame (inverse yaw rotation)
    float bx =  dirWorld[0] * c + dirWorld[1] * s;
    float by = -dirWorld[0] * s + dirWorld[1] * c;
    float bz =  dirWorld[2];
    // Body UE (+X fwd, +Y right, +Z up) -> OpenXR LOCAL (+X right, +Y up, -Z fwd)
    dirLocal[0] = by;
    dirLocal[1] = bz;
    dirLocal[2] = -bx;
    float l = sqrtf(dirLocal[0] * dirLocal[0] + dirLocal[1] * dirLocal[1] + dirLocal[2] * dirLocal[2]);
    if (l < 1e-4f) return false;
    dirLocal[0] /= l; dirLocal[1] /= l; dirLocal[2] /= l;
    return true;
}

static void CameraOnUpdateImpl(TPOV* pov, void* viewTarget, void* pc, float dt);
void CameraOnUpdate(TPOV* pov, void* viewTarget, void* pc, float dt)
{
    PerfScope pfView(kPerfView);
    CameraOnUpdateImpl(pov, viewTarget, pc, dt);
}
static void CameraOnUpdateImpl(TPOV* pov, void* viewTarget, void* pc, float dt)
{
    bool player = IsPlayerPawn(viewTarget, pc);
    // a scripted walk with the player's pawn still the view target (Prison Break's start: the camera follows the
    // animated robots, the pawns wait far off in the dark): the game's camera far from the pawn - shown as a cutscene
    // (its camera + the head), not from the pawn. (A few frames in a row, back below 10 m: no flicker on a teleport.)
    static int scriptedFrames;
    static bool scripted;
    Vec3f at;
    if (player && ReadActorLocation(viewTarget, at)) {
        float dx = pov->x - at.x, dy = pov->y - at.y, dz = pov->z - at.z;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        scriptedFrames = d > 1500.0f ? scriptedFrames + 1 : 0;
        bool was = scripted;
        if (scriptedFrames >= 3) scripted = true;
        else if (d < 1000.0f) scripted = false;
        if (scripted != was) Log("camera: %s (the game's camera %.0f from the pawn)", scripted ? "scripted view far from the pawn - shown as a cutscene" : "back to the pawn", d);
    }   // (other view targets leave it be: the game may update a cutscene camera and the pawn's in the same frame)
    if (scripted) player = false;
    // the main menu's backdrop camera stays on the virtual screen; cutscenes use the same camera class, but there
    // the controller has a pawn: they are shown in 3D (head tracked, like the classic mode)
    // (cutscenes on the screen too unless Cutscenes3D: their staging depends on the game's camera)
    bool menu = GfxOverlayMenuActive() || (!player && (!g_cfg.cutscenes3D || (VTableOf(viewTarget) == g_cfg.menuCameraVTable && !ControllerHasPawn(pc))));
    if (EngineReady()) {
        static bool s_netCdoTuned = false;
        if (!s_netCdoTuned) {
            s_netCdoTuned = true;
            NetTuneEngineRates(true);
        }
        NetTuneEngineRates(false);
        BossModeTick(viewTarget, pc, dt);
        SdkOnFrameTick();
    }
    if (!menu && EngineReady()) {
        static long s_lastPropFrame = -1;
        const long gf = GameFrameCount();
        if (!g_cfg.vrEnabled || gf != s_lastPropFrame) {
            s_lastPropFrame = gf;
            PullApplyRemoteProps();
        }
    }
    if (!menu && player && !g_cfg.vrEnabled && viewTarget && pov) {
        float grabPos[3];
        if (BossModeLocalIsGrabbedHunter(grabPos)) {
            pov->x = grabPos[0]; pov->y = grabPos[1]; pov->z = grabPos[2];
        } else if (BossModeShouldForceThirdPerson((uintptr_t)viewTarget)) {
            Vec3f bp;
            if (ReadActorLocation(viewTarget, bp)) {
                const float yawR = pov->yaw * kUURotToRad;
                const float cYaw = cosf(yawR), sYaw = sinf(yawR);
                const bool inTank = BossModeIsInTank();
                const float backDist = inTank ? 720.0f : 850.0f;
                const float upOff = inTank ? 240.0f : 280.0f;
                float start[3] = { bp.x, bp.y, bp.z + (inTank ? 160.0f : 240.0f) };
                float want[3] = { bp.x - cYaw * backDist, bp.y - sYaw * backDist, bp.z + upOff };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                if (WorldWallSweep((uintptr_t)viewTarget, start, want, 16.0f, hp, hn, &ht) && ht < 0.99f) {
                    float safe = fmaxf(ht - 0.05f, 0.08f);
                    pov->x = start[0] + (want[0] - start[0]) * safe;
                    pov->y = start[1] + (want[1] - start[1]) * safe;
                    pov->z = start[2] + (want[2] - start[2]) * safe;
                } else {
                    pov->x = want[0]; pov->y = want[1]; pov->z = want[2];
                }
            }
        }
    }
    if (!g_cfg.vrEnabled) {
        if (!menu && pov) CameraRecordRenderedPov(2, &pov->x, &pov->pitch, pov->fov);
        if (!menu) g_lastCameraTick = GetTickCount();
        return;
    }
    if (player && g_cfg.cameraMode == 1) {
        g_fpPawn.store(viewTarget, std::memory_order_relaxed);
        UpdatePlayerHealth((uintptr_t)viewTarget);
    } else if (!CameraPlayerView()) {
        g_fpPawn.store(nullptr, std::memory_order_relaxed);
    }
    LogStats(pov, viewTarget, dt);
    { LARGE_INTEGER t0 = PerfNow(); WeaponsUpdate(player && g_cfg.cameraMode == 1 ? viewTarget : nullptr); PerfAddSince(kPerfWeapons, t0); }
    {
        LARGE_INTEGER t0 = PerfNow();
        PullUpdate(player && g_cfg.cameraMode == 1 ? viewTarget : nullptr);
        PerfAddSince(kPerfPullGren, t0);
    }
    if (menu) {
        GrenadesUpdate(nullptr);
        if (!CameraPlayerView()) UpdateBoneworksLocomotion(0, false, false);
        return;                      // main menu backdrop: stays on the virtual screen
    }
    g_lastCameraTick = GetTickCount();

    // both eyes per game frame (the frame is drawn twice: game.cpp) or one eye per frame, alternating
    VREyeView eye, eye2;
    bool pair = g_cfg.stereoPerFrame != 0;
    if (pair ? !VRBeginStereoPair(eye, eye2) : !VRBeginGameFrame(eye)) return;
    // the scripted walk: the right stick turns the view where the game's camera stands (snap or smooth, as in
    // play), so the player can face the robots when they turn; the game's camera does not take the stick there
    static float scriptYaw;
    static bool scriptSnapLatched;
    if (!scripted) scriptYaw = 0.0f;
    else if (eye.eye == 0 && g_cfg.ownTurning && g_cfg.aimMode == 1) {
        float x = g_turnInput;
        if (g_cfg.snapTurnDeg > 0) {
            if (fabsf(x) > 0.7f && !scriptSnapLatched) {
                scriptYaw += g_cfg.snapTurnDeg * 65536.0f / 360.0f * (x > 0 ? 1 : -1);
                scriptSnapLatched = true;
            } else if (fabsf(x) < 0.3f) {
                scriptSnapLatched = false;
            }
        } else {
            float pairDt = pair || GameTimeFrozenForRightEye() ? dt : dt * 2.0f;
            scriptYaw += x * g_cfg.smoothTurnDegPerSec * 65536.0f / 360.0f * pairDt;
        }
        scriptYaw = fmodf(scriptYaw + 65536.0f, 65536.0f);
    }
    if (!player) {
        UpdateStereoPostProcess(pc, true);
        IKSetPawn(nullptr, nullptr);
        if (!CameraPlayerView()) UpdateBoneworksLocomotion(0, false, false);
        g_latchValid = false;
        if (scripted) pov->yaw = (int)(pov->yaw + scriptYaw) & 0xFFFF;
        int cutBaseYaw = pov->yaw;
        TPOV right = *pov;
        ApplyHeadOnly(pov, eye);
        if (pair) { ApplyHeadOnly(&right, eye2); GameSetRightEyeView(right); }
        Vec3 eyeMid = pair ? Vec3{ 0.5f * (pov->x + right.x), 0.5f * (pov->y + right.y), 0.5f * (pov->z + right.z) }
                           : Vec3{ pov->x, pov->y, pov->z };
        NoteCutsceneFrame(eyeMid, cutBaseYaw, true);
        return;
    }

    UpdateStereoPostProcess(pc, false);
    g_playerViewTick = GetTickCount();
    // the game zooms (fine aim with a scoped weapon) by narrowing its FOV - VR keeps the headset's, so the zoom is
    // noticed here and shown in the scope lens instead
    g_gameFov = pov->fov;
    g_normalFov = fmaxf(g_gameFov, g_normalFov - dt * 2.0f);
    g_zoomed = g_gameFov < g_normalFov * 0.85f;

    // ---- body pose for this eye pair (latched on the left eye) ----
    bool ownTurn = g_cfg.ownTurning && g_cfg.aimMode == 1;
    const bool isDestroyer = IKIsDestroyer() || BossModeLocalIsBoss();
    static bool s_debVehInit = false, s_debVehState = false, s_debPendState = false;
    static DWORD s_debPendAt = 0;
    bool rawVehicle = isDestroyer ? (IKPawnIsVehicle() || BossModeIsInTank()) : IKPawnIsVehicle();
    if (!s_debVehInit || !isDestroyer) {
        s_debVehInit = true;
        s_debVehState = s_debPendState = rawVehicle;
        s_debPendAt = 0;
    } else if (rawVehicle != s_debVehState) {
        if (BossModeIsInTank() == rawVehicle) {
            // Authoritative BossMode form transition commits immediately
            s_debVehState = s_debPendState = rawVehicle;
            s_debPendAt = 0;
        } else {
            DWORD nwD = GetTickCount();
            if (rawVehicle != s_debPendState) {
                s_debPendState = rawVehicle;
                s_debPendAt = nwD ? nwD : 1;
            } else if (nwD - s_debPendAt >= 150u) {
                s_debVehState = rawVehicle;
                s_debPendAt = 0;
            }
        }
    } else {
        s_debPendState = rawVehicle;
        s_debPendAt = 0;
    }
    bool curVehicle = s_debVehState;
    bool curIsJet = curVehicle && IKVehicleIsJet();
    bool curOnTurret = !curVehicle && WeaponsOnTurret();
    float pairDtCur = pair || GameTimeFrozenForRightEye() ? dt : dt * 2.0f;

    // Transformation transition envelope + FloorMatchScale + VehicleHeadLeash
    static bool  s_xformInit = false, s_prevVehXform = false, s_xformActive = false, s_xformToVeh = false, s_xformLogged = false;
    static DWORD s_xformAt = 0;
    static float s_xformProg = 0.0f;
    static Vec3  s_vehRef = {};
    static bool  s_leashWas = false;
    static float s_curScale = 0.0f, s_floorDist = 0.0f, s_toldFloorScale = 0.0f, s_lastDestRobotScale = 0.0f;
    static uintptr_t s_floorPawn = 0, s_toldFloorPawn = 0;
    static DWORD s_floorProbeAt = 0;
    static bool s_wasDestGiant = false;
    const bool destGiant = !curVehicle && isDestroyer;
    float effEyeUp = g_cfg.eyeHeight, effEyeFwd = g_cfg.eyeForward;
    float floorStandM = 1.65f, stageBiasM = 0.0f;
    VRFloorCalibration(floorStandM, stageBiasM);
    if (eye.eye == 0 || !g_latchValid) {
        DWORD nwX = GetTickCount();
        const float kXformDur = s_xformToVeh ? (isDestroyer ? 1.45f : 1.85f) : 1.25f;
        if (!s_xformInit) { s_xformInit = true; s_prevVehXform = curVehicle; }
        else if (curVehicle != s_prevVehXform) {
            s_prevVehXform = curVehicle;
            s_xformActive = true;
            s_xformToVeh = curVehicle;
            s_xformAt = nwX ? nwX : 1;
            s_xformProg = 0.0f;
            s_xformLogged = false;
        }
        if (s_xformActive) {
            float el = (float)(nwX - s_xformAt) * 0.001f;
            const float activeDur = s_xformToVeh ? (isDestroyer ? 1.45f : 1.85f) : 1.25f;
            if (el >= activeDur) { s_xformActive = false; s_xformProg = 1.0f; }
            else s_xformProg = fminf(fmaxf(el / activeDur, 0.0f), 1.0f);
        } else {
            s_xformProg = 0.0f;
        }
        g_xformActA.store(s_xformActive, std::memory_order_relaxed);
        g_xformProgA.store(s_xformProg, std::memory_order_relaxed);
        g_xformToVehA.store(s_xformToVeh, std::memory_order_relaxed);
        if (!s_xformActive) g_xformOutsideA.store(false, std::memory_order_relaxed);
        (void)kXformDur;

        // FloorMatchScale: compute 1:1 floor-to-eye scale from live downward WorldWallSweep + OpenXR STAGE calibration
        const bool hasStage = VRFloorCalibration(floorStandM, stageBiasM);
        uintptr_t pU = (uintptr_t)viewTarget;
        const bool snapFloorNow = (pU != s_floorPawn) || (destGiant != s_wasDestGiant) || (s_floorDist < 20.0f);
        if (snapFloorNow) {
            s_floorPawn = pU;
            s_wasDestGiant = destGiant;
            s_floorDist = destGiant ? 500.0f : ((g_pl.savedCylH > 20.0f) ? g_pl.savedCylH : 92.0f);
            s_floorProbeAt = 0;
        }
        if (!curVehicle && pU && (snapFloorNow || nwX - s_floorProbeAt >= 200)) {
            s_floorProbeAt = nwX;
            Vec3f pL = {};
            if (ReadActorLocation(viewTarget, pL) && fabsf(g_plCylCenterDeltaUU.load(std::memory_order_relaxed)) < 1.0f &&
                g_plLegTuck01.load(std::memory_order_relaxed) < 0.02f && g_pl.crouchDropUU < 10.0f) {
                const float maxProbe = destGiant ? 1400.0f : 420.0f;
                const float minValid = destGiant ? 45.0f : 55.0f;
                const float maxValid = destGiant ? 1050.0f : 360.0f;
                float pA[3] = { pL.x, pL.y, pL.z }, pB[3] = { pL.x, pL.y, pL.z - maxProbe };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                if (WorldFloorSweep(pU, pA, pB, 14.0f, hp, hn, &ht) && ht > 0.03f && ht < 0.98f) {
                    float d = pL.z - hp[2];
                    if (d >= minValid && d <= maxValid) {
                        if (snapFloorNow) s_floorDist = d;
                        else s_floorDist += (d - s_floorDist) * 0.35f;
                    }
                }
            }
        }
        // True Destroyer head height above feet -> eyes sit right at Destroyer's actual live visor
        if (destGiant) {
            float liveH = IKRobotLiveStandingHeadAboveFeet();
            float standEyeH = (liveH > 500.0f) ? (liveH + 25.0f) : 1480.0f;
            effEyeUp = fminf(fmaxf(standEyeH - s_floorDist, 500.0f), 1780.0f);
            effEyeFwd = fmaxf(g_cfg.eyeForward * 2.5f, 145.0f);
        } else if (!curVehicle && g_cfg.floorMatchScale) {
            float skelH = IKRobotHeadAboveFeet();
            if (skelH > 120.0f && skelH < 900.0f) {
                float userTrim = g_cfg.eyeHeight - 190.0f;
                float standEyeH = skelH + userTrim;
                effEyeUp = fminf(fmaxf(standEyeH - s_floorDist, 60.0f), 450.0f);
            }
        }
        float eyeToFloorUU = s_floorDist + effEyeUp;
        const float safeStandM = fmaxf(floorStandM, 1.42f);
        float floorScale = fminf(fmaxf(eyeToFloorUU / safeStandM, 130.0f), destGiant ? 1680.0f : 290.0f);
        if (destGiant) s_lastDestRobotScale = floorScale;
        const float wantScale = (curVehicle && isDestroyer)
            ? fminf(fmaxf(s_lastDestRobotScale > 250.0f ? s_lastDestRobotScale * 0.65f : g_cfg.worldScale * 2.0f, 340.0f), 520.0f)
            : (!curVehicle && g_cfg.floorMatchScale && !g_cfg.autoScale) ? floorScale
            : (destGiant && g_cfg.worldScale < 350.0f) ? fmaxf(g_cfg.worldScale * 3.0f, 750.0f)
            : g_cfg.worldScale;
        if (s_curScale <= 0.0f || snapFloorNow) s_curScale = wantScale;
        s_curScale += (wantScale - s_curScale) * (1.0f - expf(-fminf(fmaxf(pairDtCur, 0.001f), 0.1f) / 0.25f));
        if (fabsf(wantScale - s_curScale) < 0.5f) s_curScale = wantScale;
        g_effWorldScale.store(s_curScale, std::memory_order_relaxed);
        if (!curVehicle && g_cfg.floorMatchScale && !g_cfg.autoScale &&
            (s_toldFloorPawn != pU || fabsf(floorScale - s_toldFloorScale) > 12.0f)) {
            s_toldFloorPawn = pU;
            s_toldFloorScale = floorScale;
            Log("camera: floor-matched VR scale %.0f uu/m (eye %.0f + floor %.0f = %.0f uu / %.2f m, STAGE=%d bias=%.2f m)",
                floorScale, effEyeUp, s_floorDist, eyeToFloorUU, floorStandM, hasStage ? 1 : 0, stageBiasM);
        }
    }
    if (eye.eye == 0 || !g_latchValid) {
        int jetRot[3] = {};
        bool gotJetRot = curVehicle && ReadActorRotation(viewTarget, jetRot);
        static bool s_wasJet = false;
        static int s_prevJetYaw = 0;
        if (ownTurn) {
            if (!g_bodyInit) { g_bodyYaw = (float)pov->yaw; g_bodyInit = true; }
            float x = g_turnInput;
            const bool jetCockpitLock = curIsJet && g_cfg.jetCameraLock && gotJetRot;
            if (!jetCockpitLock) {
                if (g_cfg.snapTurnDeg > 0) {
                    if (fabsf(x) > 0.7f && !g_snapLatched) {
                        CameraSnapTurn((int)(g_cfg.snapTurnDeg * 65536.0f / 360.0f) * (x > 0 ? 1 : -1));
                        g_snapLatched = true;
                    } else if (fabsf(x) < 0.3f) {
                        g_snapLatched = false;
                    }
                } else {
                    // smooth turn; dt covers one eye frame, the pair spans two (unless the left-eye frame already
                    // carries the whole pair's time, see GameTimeFrozenForRightEye)
                    g_bodyYaw = fmodf(g_bodyYaw + x * g_cfg.smoothTurnDegPerSec * 65536.0f / 360.0f * pairDtCur + 65536.0f, 65536.0f);
                }
            }
            // Jet Camera Lock: cockpit follows jet hull yaw without reading head-look back into flight steering (no spin loop).
            if (jetCockpitLock) {
                int jYaw = jetRot[1] & 0xFFFF;
                if (!s_wasJet) {
                    s_wasJet = true;
                    s_prevJetYaw = jYaw;
                    Log("camera: jet cockpit lock engaged (hull yaw %.0f deg)", jYaw * 360.0f / 65536.0f);
                } else {
                    float dHull = (float)(short)(uint16_t)((jYaw - s_prevJetYaw) & 0xFFFF);
                    s_prevJetYaw = jYaw;
                    g_bodyYaw = fmodf(g_bodyYaw + dHull + 65536.0f, 65536.0f);
                    float err = (float)(short)(uint16_t)((jYaw - (int)g_bodyYaw) & 0xFFFF);
                    float kLock = 1.0f - expf(-fminf(fmaxf(pairDtCur, 0.001f), 0.08f) / 0.28f);
                    g_bodyYaw = fmodf(g_bodyYaw + err * kLock + 65536.0f, 65536.0f);
                }
            } else {
                s_wasJet = false;
            }
            g_latchYaw = g_bodyYaw;
        } else {
            g_bodyInit = false;
            s_wasJet = false;
            g_latchYaw = (float)pov->yaw;
        }
        UpdateVehicleHullTilt(curVehicle, curIsJet, curVehicle && g_cfg.vehicleCamera == 1, gotJetRot, jetRot, pairDtCur);
        // where the head is in the room (body frame) and which way it looks: needed for crouch & body IK
        Vec3 head = XrToUE({ eye.px, eye.py, eye.pz });
        const float ws = CameraEffectiveWorldScale();
        if (curVehicle && g_cfg.vehicleHeadLeash >= 0.0f) {
            Vec3 flat = { head.x, head.y, 0.0f };
            if (!s_leashWas) s_vehRef = flat;
            Vec3 delta = CSub(flat, s_vehRef);
            float dlen = sqrtf(delta.x * delta.x + delta.y * delta.y);
            if (dlen > g_cfg.vehicleHeadLeash)
                s_vehRef = CAdd(s_vehRef, CScl(delta, 1.0f - g_cfg.vehicleHeadLeash / dlen));
            s_leashWas = true;
        } else {
            s_vehRef = CScl(s_vehRef, expf(-fminf(fmaxf(pairDtCur, 0.001f), 0.1f) / 0.1f));
            if (fabsf(s_vehRef.x) + fabsf(s_vehRef.y) < 0.002f) s_vehRef = {};
            s_leashWas = false;
        }
        g_latchHead = { head.x * ws, head.y * ws, head.z * ws };
        Vec3 look = XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)).col(0);
        g_latchHeadYaw = atan2f(look.y, look.x);

        Vec3f pawn;
        if (g_cfg.cameraMode == 1 && ReadActorLocation(viewTarget, pawn)) {
            bool vehicle = curVehicle;
            bool chase = vehicle && g_cfg.vehicleCamera == 1;
            float height = effEyeUp, forward = effEyeFwd;
            if (vehicle) {
                QueryVehicleCameraOffsets(chase, forward, height);
                // VehicleRoofClamp: pull seat/chase camera down below low tunnel ceilings
                if (g_cfg.vehicleRoofClamp && height > 40.0f) {
                    static float s_roofUp = -1.0f;
                    float ra[3] = { pawn.x, pawn.y, pawn.z + 10.0f };
                    float rb[3] = { pawn.x, pawn.y, pawn.z + height + 30.0f };
                    float rt = 1.0f;
                    float up = height;
                    if (WorldWallHit((uintptr_t)viewTarget, ra, rb, &rt))
                        up = fminf(height, fmaxf(10.0f + rt * (height + 20.0f) - 30.0f, 30.0f));
                    if (up < height - 1.0f) {
                        static DWORD s_roofTold = 0;
                        DWORD nwR = GetTickCount();
                        if (nwR - s_roofTold > 5000) {
                            s_roofTold = nwR;
                            Log("camera: a low roof over the vehicle - eyes down to %.0f uu (of %.0f)", up, height);
                        }
                    }
                    float kr = 1.0f - expf(-fminf(fmaxf(pairDtCur, 0.001f), 0.1f) / 0.30f);
                    if (s_roofUp < 0.0f || up < s_roofUp) s_roofUp = up;
                    else { s_roofUp += (up - s_roofUp) * kr; if (fabsf(up - s_roofUp) < 0.5f) s_roofUp = up; }
                    height = s_roofUp;
                }
            }
            float pdt = fminf(fmaxf(pairDtCur, 0.001f), 0.08f);
            // transforming moves the eyes (robot head <-> vehicle seat / chase camera): glide there instead of
            // jumping (about half a second)
            if (!g_baseInit) { g_baseFwd = forward; g_baseUp = height; g_baseInit = true; }
            bool adjusting = VRCameraAdjusting();   // (placed by hand in the menu: follows the hand, no glide)
            float kb = adjusting ? 1.0f : 1.0f - expf(-pdt / 0.12f);
            g_baseFwd += (forward - g_baseFwd) * kb;
            g_baseUp += (height - g_baseUp) * kb;
            if (fabsf(forward - g_baseFwd) < 0.5f) g_baseFwd = forward;
            if (fabsf(height - g_baseUp) < 0.5f) g_baseUp = height;
            // on a mounted turret the robot sits low behind it: eyes (and body, ik.cpp) go up to see over it, and
            // are seated on the gun (CameraEyeBase)
            bool onTurret = curOnTurret;
            float lift = onTurret ? g_cfg.turretEyeUp * ws : 0.0f;
            float kt = 1.0f - expf(-pdt / 0.25f);
            g_turretLift += (lift - g_turretLift) * kt;
            if (fabsf(lift - g_turretLift) < 0.5f) g_turretLift = lift;
            g_seat += ((onTurret ? 1.0f : 0.0f) - g_seat) * kt;
            if (fabsf((onTurret ? 1.0f : 0.0f) - g_seat) < 0.002f) g_seat = onTurret ? 1.0f : 0.0f;
            int rot[3];
            bool gotRot = ReadActorRotation(viewTarget, rot);
            g_seatValid = onTurret && gotRot;
            if (g_seatValid) {
                g_seatPitch = (short)(uint16_t)rot[0] * kUURotToRad;
                g_seatYaw = rot[1] * kUURotToRad;
            }
            // Ground cars/tanks in 1P cockpit: smooth hull-yaw lock. Flying jets: keep rock-solid horizon-locked
            // camera with ZERO hull-yaw/pitch lever-arm swing (prevents jet camera spin feedback loop!).
            float wantVehLock = (vehicle && !chase && !curIsJet && !adjusting) ? 1.0f : 0.0f;
            g_vehSeatLock += (wantVehLock - g_vehSeatLock) * kt;
            if (fabsf(wantVehLock - g_vehSeatLock) < 0.002f) g_vehSeatLock = wantVehLock;
            if (vehicle && gotRot) g_vehHullYaw = rot[1] * kUURotToRad;
            g_jetAnchorValid = false;
            g_jetHullPitch = 0.0f;

            // Stage 3.3: Physical HMD + right-stick virtual crouch (TFOC-style stageBiasM + stickCrouchM; enabled for Destroyer too)
            if (!vehicle && !onTurret && !g_plClimbing.load(std::memory_order_relaxed)) {
                const float eyeToFloorNow = fmaxf(s_floorDist + effEyeUp, 180.0f);
                const float standHeightM = fminf(fmaxf(eyeToFloorNow / fmaxf(ws, 50.0f), 1.15f), 2.20f);
                const float minRelM = -standHeightM * 0.72f;
                const float crouchStageBiasM = g_cfg.floorMatchScale ? stageBiasM : 0.0f;
                const float physRelM = head.z + crouchStageBiasM;
                g_pl.physHeadVelZ = (physRelM - g_pl.prevPhysHeadZ) / pdt;
                g_pl.prevPhysHeadZ = physRelM;
                if (g_cfg.stickCrouch) {
                    float stickAxis = VRCrouchStickAxis();
                    if (fabsf(stickAxis) > 0.05f) {
                        g_pl.stickCrouchM += stickAxis * (standHeightM * 2.10f) * pdt;
                    }
                    const float stickMax = fmaxf(0.0f, -physRelM);
                    const float stickMin = fminf(0.0f, minRelM - physRelM);
                    g_pl.stickCrouchM = fminf(fmaxf(g_pl.stickCrouchM, stickMin), stickMax);
                } else if (g_pl.stickCrouchM < -0.001f) {
                    g_pl.stickCrouchM = fminf(0.0f, g_pl.stickCrouchM + standHeightM * 2.5f * pdt);
                }
                // 9 cm standing deadzone so standing normally or looking down at your legs produces ZERO crouch bend
                const float effPhysRelM = fminf(physRelM + 0.09f, 0.0f);
                float clampedRelM = fminf(fmaxf(effPhysRelM + g_pl.stickCrouchM, minRelM), 0.0f);
                if (g_pl.dbgCrouchFrac >= 0.0f) clampedRelM = -g_pl.dbgCrouchFrac * standHeightM * 0.72f;
                const float dropM = fmaxf(-clampedRelM, 0.0f);
                g_pl.crouchFrac01 = fminf(fmaxf(dropM / fmaxf(standHeightM * 0.72f, 0.25f), 0.0f), 1.0f);
                g_pl.crouchDropUU = dropM * ws;
                g_pl.crouchBaseShiftUU = (clampedRelM - head.z) * ws;
                g_plHeadDropUU.store(g_pl.crouchDropUU, std::memory_order_relaxed);
            } else if (vehicle || onTurret) {
                g_pl.stickCrouchM = 0.0f;
                g_pl.crouchBaseShiftUU = 0.0f;
                g_pl.crouchFrac01 = 0.0f;
                g_pl.crouchDropUU = 0.0f;
                g_plHeadDropUU.store(0.0f, std::memory_order_relaxed);
            }

            Vec3f want = CameraEyeBase(pawn, g_latchYaw * kUURotToRad);
            if (curVehicle && (fabsf(s_vehRef.x) > 1e-4f || fabsf(s_vehRef.y) > 1e-4f)) {
                Mat3 bodyL = RotatorToMat(0, (int)g_latchYaw & 0xFFFF, 0);
                Vec3 refW = Mul(bodyL, Vec3{ s_vehRef.x * ws, s_vehRef.y * ws, 0.0f });
                want.x -= refW.x; want.y -= refW.y;
            }
            if (!vehicle && !onTurret) {
                const float plCylDelta = g_plCylCenterDeltaUU.load(std::memory_order_relaxed);
                const float plLandDip  = g_plLandDipUU.load(std::memory_order_relaxed);
                float baseShiftZ = (-plCylDelta) + g_pl.crouchBaseShiftUU - plLandDip * 0.68f;
                want.z += baseShiftZ;
                // Ceiling head collision: only true flat overhead ceilings (chn[2] < -0.82), tight 4 uu ray from shoulder height
                // so slanted wall bevels/pipes near walls NEVER squish the character into the floor!
                {
                    const float headMargin = isDestroyer ? 55.0f : 18.0f;
                    const float sweepR = 4.0f;
                    const float startZ = pawn.z + (isDestroyer ? 380.0f : 30.0f);
                    const float minAllowedEyeZ = pawn.z + (isDestroyer ? 350.0f : 35.0f);
                    const float rawEyeZ = want.z + head.z * ws;
                    if (rawEyeZ > startZ + 10.0f) {
                        float cA[3] = { want.x, want.y, startZ };
                        float cB[3] = { want.x, want.y, rawEyeZ + headMargin };
                        float chp[3] = {}, chn[3] = {}, cht = 1.0f;
                        if (WorldWallSweep((uintptr_t)viewTarget, cA, cB, sweepR, chp, chn, &cht) &&
                            cht < 0.99f && chn[2] < -0.82f) {
                            const float maxEyeZ = fmaxf(chp[2] - headMargin, minAllowedEyeZ);
                            const float excess = rawEyeZ - maxEyeZ;
                            if (excess > 0.0f) {
                                want.z -= excess;
                                baseShiftZ -= excess;
                                g_pl.crouchDropUU += excess;
                                g_plHeadDropUU.store(g_pl.crouchDropUU, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                g_baseVertShiftUU.store(baseShiftZ, std::memory_order_relaxed);
            } else {
                g_baseVertShiftUU.store(0.0f, std::memory_order_relaxed);
            }
            // TransformMode choreography (1 = 1P Limbs ceiling-swept arc, 2 = 3P Orbit pull-back with hold & C2 return)
            bool xformOutsideNow = false;
            if (s_xformActive && g_cfg.transformMode >= 1 && !VRCameraAdjusting()) {
                Mat3 hw = Mul(RotatorToMat(0, (int)g_latchYaw & 0xFFFF, 0), XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
                float liveYaw = atan2f(hw.col(0).y, hw.col(0).x);
                if (g_cfg.transformMode == 1 && !chase) {
                    float bell = sinf(s_xformProg * 3.14159265f);
                    Vec3 delta = { cosf(liveYaw) * 0.08f * ws * bell, sinf(liveYaw) * 0.08f * ws * bell, 0.16f * ws * bell };
                    float pa[3] = { want.x, want.y, want.z }, pb[3] = { want.x + delta.x, want.y + delta.y, want.z + delta.z };
                    float tHit = 1.0f;
                    float safe = (WorldWallHit((uintptr_t)viewTarget, pa, pb, &tHit) && tHit < 0.99f) ? fmaxf(tHit - 0.08f, 0.0f) : 1.0f;
                    want.x += delta.x * safe; want.y += delta.y * safe; want.z += delta.z * safe;
                    if (!s_xformLogged) { s_xformLogged = true; Log("camera: 1P limb-morph transform active (mode=1, toVeh=%d)", s_xformToVeh ? 1 : 0); }
                } else if (g_cfg.transformMode == 2) {
                    const float kXformDur = s_xformToVeh ? (isDestroyer ? 1.45f : 1.85f) : 1.25f;
                    const float tOut = s_xformToVeh ? 0.24f : 0.22f;
                    const float tHoldEnd = s_xformToVeh ? (isDestroyer ? 1.05f : 1.35f) : 0.82f;
                    const float tRet = kXformDur - tHoldEnd;
                    const float el = s_xformProg * kXformDur;
                    auto sm = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * (3.0f - 2.0f * u); };
                    auto q5 = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f); };
                    float rawW = el < tOut ? sm(el / tOut) : (el <= tHoldEnd ? 1.0f : (1.0f - q5((el - tHoldEnd) / tRet)));
                    const float pullBack = isDestroyer ? 1200.0f : (2.55f * ws);
                    const float pullUp = isDestroyer ? fminf(0.55f * ws, 260.0f) : (0.55f * ws);
                    Vec3 goal = (isDestroyer && vehicle)
                        ? Vec3{ pawn.x - cosf(liveYaw) * (pullBack + 280.0f), pawn.y - sinf(liveYaw) * (pullBack + 280.0f),
                                pawn.z + pullUp + height * 0.45f }
                        : Vec3{ pawn.x - cosf(liveYaw) * pullBack, pawn.y - sinf(liveYaw) * pullBack,
                                pawn.z + pullUp + (vehicle ? height : effEyeUp) * 0.50f };
                    float pa[3] = { want.x, want.y, want.z }, pb[3] = { goal.x, goal.y, goal.z };
                    float tHit = 1.0f;
                    float safe = (WorldWallHit((uintptr_t)viewTarget, pa, pb, &tHit) && tHit < 0.99f) ? fmaxf(tHit - 0.05f, 0.0f) : 1.0f;
                    float wOrbit = rawW * safe;
                    Vec3 delta = { (goal.x - want.x) * wOrbit, (goal.y - want.y) * wOrbit, (goal.z - want.z) * wOrbit };
                    float distOut = sqrtf(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
                    want.x += delta.x; want.y += delta.y; want.z += delta.z;
                    xformOutsideNow = (distOut > 65.0f) || (rawW > 0.25f);
                    if (!s_xformLogged) { s_xformLogged = true; Log("camera: 3P orbit transform active (mode=2, dur=%.2fs, toVeh=%d)", kXformDur, s_xformToVeh ? 1 : 0); }
                }
            }
            g_xformOutsideA.store(xformOutsideNow, std::memory_order_relaxed);
            if (chase && g_chaseValid) {
                // chase camera (vehicle form): behind and above, catching up smoothly; the horizon stays level and
                // it never turns with the vehicle (the vehicle steers towards the aim)
                float k = adjusting ? 1.0f : 1.0f - expf(-pdt / 0.15f);
                g_latchBase = { g_latchBase.x + (want.x - g_latchBase.x) * k, g_latchBase.y + (want.y - g_latchBase.y) * k,
                                g_latchBase.z + (want.z - g_latchBase.z) * k };
            } else {
                g_latchBase = want;
            }
            {
                float grabPos[3];
                if (BossModeLocalIsGrabbedHunter(grabPos))
                    g_latchBase = { grabPos[0], grabPos[1], grabPos[2] };
            }
            g_latchPawn = pawn;
            g_chaseValid = chase;
        } else {
            g_latchBase = { pov->x, pov->y, pov->z };
            g_baseVertShiftUU.store(0.0f, std::memory_order_relaxed);
        }
        // Stage 4.7: Smooth C2 exit glide from cutscene camera straight into the player's eyes
        UpdateCutsceneExitGlide((uintptr_t)viewTarget, { g_latchBase.x, g_latchBase.y, g_latchBase.z }, head, g_latchYaw, pairDtCur, eye.eye == 0);
        if (g_cutGlide.active) {
            g_latchBase = { g_cutGlide.curBase.x, g_cutGlide.curBase.y, g_cutGlide.curBase.z };
            g_latchYaw  = g_cutGlide.curYaw;
        }
        g_latchValid = true;
    } else if (g_cfg.cameraMode == 1) {
        // right eye (AFR fallback): yaw and head stay those of the pair, but the base follows any pawn motion
        // (lifts, platforms, or a PhysX step in vehicle chase view) so the vehicle/body never jumps between eyes
        Vec3f pawn;
        if (ReadActorLocation(viewTarget, pawn)) {
            if (g_chaseValid) {
                g_latchBase.x += pawn.x - g_latchPawn.x;
                g_latchBase.y += pawn.y - g_latchPawn.y;
                g_latchBase.z += pawn.z - g_latchPawn.z;
            } else {
                Vec3f want = CameraEyeBase(pawn, g_latchYaw * kUURotToRad);
                if (!curVehicle && !curOnTurret) {
                    const float plCylDelta = g_plCylCenterDeltaUU.load(std::memory_order_relaxed);
                    const float plLandDip  = g_plLandDipUU.load(std::memory_order_relaxed);
                    const float baseShiftZ = (-plCylDelta) + g_pl.crouchBaseShiftUU - plLandDip * 0.68f;
                    want.z += baseShiftZ;
                    g_baseVertShiftUU.store(baseShiftZ, std::memory_order_relaxed);
                } else {
                    g_baseVertShiftUU.store(0.0f, std::memory_order_relaxed);
                }
                g_latchBase = want;
            }
            g_latchPawn = pawn;
        }
    }
    float headOffset[3] = { g_latchHead.x, g_latchHead.y, g_latchHead.z + g_pl.crouchBaseShiftUU };   // (z: IRL + stick crouch bends the legs)
    // the skeleton is posed before the next view: with both eyes per frame that is always a new pair (eye 1 ->
    // the next pose is a left-eye pose)
    IKSetFrame(pair ? 1 : eye.eye, headOffset, g_latchYaw * kUURotToRad, g_latchHeadYaw);

    int basePitch = (!ownTurn && g_cfg.keepStickPitch) ? pov->pitch : 0;
    Mat3 bodyLevel = RotatorToMat(basePitch, (int)g_latchYaw & 0xFFFF, 0);
    Mat3 body = bodyLevel;
    Mat3 view = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
    MatToRotator(view, pov->pitch, pov->yaw, pov->roll);

    float s = CameraEffectiveWorldScale();
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    Vec3 w = Mul(body, Vec3{ off.x * s, off.y * s, off.z * s });
    pov->x = g_latchBase.x + w.x;
    pov->y = g_latchBase.y + w.y;
    pov->z = g_latchBase.z + w.z;
    const float minEyeZ = (g_latchPawn.z - s_floorDist) + 0.25f * s;
    if (destGiant && g_cfg.cameraMode == 1 && !CameraTransformOutside() && pov->z < minEyeZ) {
        pov->z = minEyeZ;   // prevent Destroyer camera from ever sinking under the floor while allowing crouch
    }
    pov->fov = eye.renderFovDeg;
    TPOV rightPov = *pov;
    if (pair) {
        // the right eye: same body, its own eye pose; drawn by the second drawing of this frame
        MatToRotator(Mul(body, XrRotToUE(QuatToMat(eye2.qx, eye2.qy, eye2.qz, eye2.qw))), rightPov.pitch, rightPov.yaw, rightPov.roll);
        Vec3 o2 = XrToUE({ eye2.px, eye2.py, eye2.pz });
        Vec3 w2 = Mul(body, Vec3{ o2.x * s, o2.y * s, o2.z * s });
        rightPov.x = g_latchBase.x + w2.x;
        rightPov.y = g_latchBase.y + w2.y;
        rightPov.z = g_latchBase.z + w2.z;
        if (destGiant && g_cfg.cameraMode == 1 && !CameraTransformOutside() && rightPov.z < minEyeZ) {
            rightPov.z = minEyeZ;
        }
        rightPov.fov = eye2.renderFovDeg;
    }

    // ---- hands for the arm IK + Stage 3.8 wall/self collision + Stage 3.4-3.7 Boneworks locomotion ----
    float viewPos[3] = { pair ? (pov->x + rightPov.x) * 0.5f : pov->x,
                         pair ? (pov->y + rightPov.y) * 0.5f : pov->y,
                         pair ? (pov->z + rightPov.z) * 0.5f : pov->z };
    IKSetPawn(g_cfg.cameraMode == 1 ? viewTarget : nullptr, viewPos);
    Vec3 handBodyPos[2] = {}, handW[2] = {};
    Mat3 handBodyRot[2] = {}, handWorldRot[2] = {};
    bool handValid[2] = {};
    const bool robotActive = (g_cfg.cameraMode == 1 && !curVehicle && !curOnTurret);
    const int gunH = VRGunHand();

    for (int h = 0; h < 2; h++) {
        const auto& a = eye.aim[h];
        const auto& g = eye.grip[h].valid ? eye.grip[h] : a;
        handValid[h] = a.valid;
        if (a.valid) {
            handBodyRot[h] = Mul(RotatorToMat(basePitch, 0, 0), XrRotToUE(HandAimXR(eye, h)));
            Vec3 hp = XrToUE({ g.px, g.py, g.pz });
            handBodyPos[h] = {
                hp.x * s + g_cfg.handOffset[0] * 0.01f * s,
                hp.y * s + g_cfg.handOffset[1] * 0.01f * s,
                hp.z * s + g_cfg.handOffset[2] * 0.01f * s
            };
            Vec3 hw = Mul(body, handBodyPos[h]);
            handW[h] = { g_latchBase.x + hw.x, g_latchBase.y + hw.y, g_latchBase.z + hw.z };
            handWorldRot[h] = Mul(body, XrRotToUE(HandAimXR(eye, h)));
        }
        g_pl.wantHandValid[h] = handValid[h];
        g_pl.wantHandW[h] = handW[h];
        g_pl.wantHandBody[h] = handBodyPos[h];
        g_pl.wantHandRot[h] = handWorldRot[h];
    }

    // Run Boneworks locomotion / hitbox / climbing once per stereo pair on eye 0
    if (eye.eye == 0) {
        UpdateBoneworksLocomotion(g_cfg.cameraMode == 1 ? (uintptr_t)viewTarget : 0, !curVehicle, curOnTurret);
    }

    // Stage 3.8: Hand/weapon wall stop (robot form only, skips actively climbing hands)
    {
        Vec3 headFwd = CNrm(view.col(0));
        g_headGazePos[0] = viewPos[0]; g_headGazePos[1] = viewPos[1]; g_headGazePos[2] = viewPos[2];
        g_headGazeFwd[0] = headFwd.x;  g_headGazeFwd[1] = headFwd.y;  g_headGazeFwd[2] = headFwd.z;
        g_headGazeTick = GetTickCount() | 1;
    }
    bool gunDeflected = false;
    Mat3 gunDeflectedWorldRot = {};
    if (robotActive && g_cfg.handCollision) {
        const float colDt = fminf(fmaxf(pairDtCur, 0.002f), 0.05f);
        Vec3 headW = { viewPos[0], viewPos[1], viewPos[2] };
        for (int h = 0; h < 2; ++h) {
            if (!handValid[h] || g_plClimbHand[h].load(std::memory_order_relaxed)) continue;
            bool isGun = (h == gunH && !VRRightEmpty());
            Mat3 outWRot = handWorldRot[h];
            Vec3 push = SolveHandWallStop(h, (uintptr_t)viewTarget, headW, handW[h], handWorldRot[h], isGun, colDt, &outWRot);
            handW[h] = CAdd(handW[h], push);
            if (isGun && g_physHand[h].deflectAmt > 0.005f) {
                gunDeflected = true;
                gunDeflectedWorldRot = outWRot;
                handWorldRot[h] = outWRot;
            }
        }
        // Self-body & hand-to-hand collision disabled (matching FoC: let hands pass freely through chest & each other)
        // Transform adjusted world hand poses back to body frame for IKSetHand
        for (int h = 0; h < 2; ++h) {
            if (!handValid[h]) continue;
            Vec3 d = { handW[h].x - g_latchBase.x, handW[h].y - g_latchBase.y, handW[h].z - g_latchBase.z };
            handBodyPos[h] = {
                body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z,
                body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z,
                body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z
            };
            if (gunDeflected && h == gunH) {
                Mat3 bodyT;
                for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) bodyT.m[r][c] = body.m[c][r];
                handBodyRot[h] = Mul(bodyT, handWorldRot[h]);
            }
        }
    }

    if (eye.eye == 0) {
        g_destAimTick.store(0, std::memory_order_relaxed);
    }

    for (int h = 0; h < 2; h++) {
        float pos[3] = {}, axes[3][3] = {};
        if (handValid[h]) {
            pos[0] = handBodyPos[h].x; pos[1] = handBodyPos[h].y; pos[2] = handBodyPos[h].z;
            for (int k = 0; k < 3; k++) { Vec3 c = handBodyRot[h].col(k); axes[k][0] = c.x; axes[k][1] = c.y; axes[k][2] = c.z; }
        }
        IKSetHand(h, handValid[h], pos, axes);
    }
    if (eye.eye == 0) {
        float headAx[3][3] = {};
        for (int k = 0; k < 3; ++k) {
            Vec3 c = view.col(k);
            headAx[k][0] = c.x; headAx[k][1] = c.y; headAx[k][2] = c.z;
        }
        IKSetHeadPose(headAx, g_pl.crouchFrac01);
        IKPublishPose();
    }
    if (eye.eye == 0) {
        LARGE_INTEGER tG = PerfNow();
        GrenadesUpdate(player && g_cfg.cameraMode == 1 ? viewTarget : nullptr);
        PerfAddSince(kPerfPullGren, tG);
    }

    // ---- the pickup a squeeze would pull (pull.cpp): where it is in the room, for the ring drawn there (vr.cpp) ----
    float pickup[3], pickupR;
    if (g_cfg.cameraMode == 1 && PullMarkWorld(pickup, pickupR)) {
        Vec3 d = { pickup[0] - g_latchBase.x, pickup[1] - g_latchBase.y, pickup[2] - g_latchBase.z };
        Vec3 b = { body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z,   // body^T: world -> body frame
                   body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z,
                   body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z };
        float local[3] = { b.y / s, b.z / s, -b.x / s };   // (XrToUE inverted)
        VRSetPullMark(true, local, pickupR / s);
    } else {
        VRSetPullMark(false, nullptr, 0.0f);
    }

    int headYaw = pov->yaw, headPitch = pov->pitch;

    // debug: look at the body from elsewhere without moving the hands ("viewoffset <fwd> <right> <up> <yawDeg>")
    if (g_debugViewOffset[0] || g_debugViewOffset[1] || g_debugViewOffset[2] || g_debugViewOffset[3]) {
        Vec3 o = Mul(body, Vec3{ g_debugViewOffset[0], g_debugViewOffset[1], g_debugViewOffset[2] });
        int dy = (int)(g_debugViewOffset[3] * 65536.0f / 360.0f);
        pov->x += o.x; pov->y += o.y; pov->z += o.z;
        pov->yaw = (pov->yaw + dy) & 0xFFFF;
        rightPov.x += o.x; rightPov.y += o.y; rightPov.z += o.z;
        rightPov.yaw = (rightPov.yaw + dy) & 0xFFFF;
    }
    // debug "cubecap": force exact 90-deg square cubemap face orientation (+X,-X,+Y,-Y,+Z,-Z) with zero IPD/head offset
    {
        int cf = -1;
        if (CameraCubemapOverride(cf)) {
            static const int kFacePitch[6] = { 0, 0, 16383, -16383, 0, 0 };
            static const int kFaceYaw[6]   = { 16384, -16384, 0, 0, 0, 32768 };
            int fy = (g_cubemapBaseYaw + kFaceYaw[cf]) & 0xFFFF;
            int fp = kFacePitch[cf] & 0xFFFF;
            pov->x = g_latchBase.x; pov->y = g_latchBase.y; pov->z = g_latchBase.z + 30.0f;
            pov->pitch = fp; pov->yaw = fy; pov->roll = 0; pov->fov = 90.0f;
            rightPov = *pov;
        }
    }
    // debug: studio 3P orbit camera ("boss cam3p <dist> <camZ> <yawDeg> <lookZ>" or "off")
    {
        float camDist = 0.0f, camZ = 0.0f, camYaw = 0.0f, lookZ = 0.0f;
        Vec3f bpLoc = {};
        if (BossModeDebugCam3P(camDist, camZ, camYaw, lookZ) && viewTarget && ReadActorLocation(viewTarget, bpLoc)) {
            int pRotC[3] = {};
            float baseYawR = ReadActorRotation(viewTarget, pRotC) ? (pRotC[1] * kUURotToRad) : (g_latchYaw * kUURotToRad);
            float ang = baseYawR + camYaw * 0.01745329f;
            float cx = bpLoc.x + cosf(ang) * camDist;
            float cy = bpLoc.y + sinf(ang) * camDist;
            float cz = bpLoc.z + camZ;
            float tx = bpLoc.x, ty = bpLoc.y, tz = bpLoc.z + lookZ;
            float dx = tx - cx, dy = ty - cy, dz = tz - cz;
            float hd = fmaxf(sqrtf(dx * dx + dy * dy), 1e-3f);
            float lookYaw = atan2f(dy, dx);
            float lookPitch = atan2f(dz, hd);
            const float radToUU = 65536.0f / 6.2831853f;
            pov->x = cx; pov->y = cy; pov->z = cz;
            pov->yaw = (int)(lookYaw * radToUU) & 0xFFFF;
            pov->pitch = (int)(lookPitch * radToUU) & 0xFFFF;
            pov->roll = 0;
            pov->fov = 75.0f;
            rightPov = *pov;
        }
    }
    if (pair) GameSetRightEyeView(rightPov);

    // ---- weapon aim (applied by game.cpp after the view has been drawn) ----
    // Vehicle form:
    // - Non-tank vehicles (cars, trucks, jets):
    //   * Cruising/flying normally: chassis/flight steering follows HEAD gaze!
    //   * Boosting (LT held, VehicleLeftSteer=1): steering follows LEFT controller (3D cyan gyro-orb arrow)!
    //   * Weapon aiming & shooting: ALWAYS follows the RIGHT controller reticle independently of steering!
    // - Tanks (Megatron, Brawl, Warpath, etc.): RIGHT controller aims & steers turret (or gaze if VehicleHeadAim=1).
    bool vehicleForm = g_cfg.aimMode == 1 && IKPawnIsVehicle();
    static void* s_tankPawn = nullptr;
    static bool  s_tankInit = false;
    static float s_tankTurretYaw = 0.0f, s_tankTurretPitch = 0.0f;
    if (vehicleForm) {
        const bool isTank = IKVehicleIsTank();
        const bool isJet  = IKVehicleIsJet();
        const bool destTank = isTank && (BossModeIsDestroyerPawn((uintptr_t)viewTarget) || isDestroyer);
        const bool boostSteer = !isTank && g_cfg.vehicleLeftSteer && VRVehicleBoostSteering() && eye.aim[0].valid;
        const bool jetCockpitSteer = isJet && g_cfg.jetCameraLock != 0 && !boostSteer;
        const bool headSteer  = (!isTank || destTank) && !boostSteer && !jetCockpitSteer;
        const bool tankGaze   = isTank && !destTank && (g_cfg.vehicleHeadAim != 0 || !eye.aim[1].valid);
        if (tankGaze) g_vehicleAimTick = GetTickCount();

        // 1) Steering direction: LEFT controller while boosting (LT), HEAD gaze outside boost (including Destroyer Tank hull!), or right/gaze for regular tanks
        Vec3 steerRayO, steerDir;
        if (boostSteer) {
            const auto& aL = eye.aim[0];
            Vec3 h = XrToUE({ aL.px, aL.py, aL.pz });
            Vec3 hw = Mul(body, Vec3{ h.x * s, h.y * s, h.z * s });
            steerRayO = { g_latchBase.x + hw.x, g_latchBase.y + hw.y, g_latchBase.z + hw.z };
            steerDir = Mul(body, XrRotToUE(QuatToMat(aL.qx, aL.qy, aL.qz, aL.qw))).col(0);
        } else if (jetCockpitSteer) {
            int jRot[3] = {};
            int jYaw = ReadActorRotation(viewTarget, jRot) ? (jRot[1] & 0xFFFF) : (int)g_latchYaw;
            int stickSteer = (int)(g_turnInput * (50.0f * 65536.0f / 360.0f));
            steerRayO = { viewPos[0], viewPos[1], viewPos[2] };
            steerDir = RotatorToMat(headPitch, (jYaw + stickSteer) & 0xFFFF, 0).col(0);
        } else if (headSteer || tankGaze) {
            steerRayO = { viewPos[0], viewPos[1], viewPos[2] };
            steerDir = RotatorToMat(destTank ? 0 : headPitch, headYaw, 0).col(0);
        } else {
            const auto& aR = eye.aim[1];
            Vec3 h = XrToUE({ aR.px, aR.py, aR.pz });
            Vec3 hw = Mul(body, Vec3{ h.x * s, h.y * s, h.z * s });
            steerRayO = { g_latchBase.x + hw.x, g_latchBase.y + hw.y, g_latchBase.z + hw.z };
            steerDir = Mul(body, XrRotToUE(QuatToMat(aR.qx, aR.qy, aR.qz, aR.qw))).col(0);
        }

        // 2) Independent right-hand weapon aim ray (always right controller when tracked!)
        const bool haveShotHand = eye.aim[1].valid && (destTank || !tankGaze);
        Vec3 shotRayO = steerRayO, shotDir = steerDir;
        if (haveShotHand) {
            const auto& aR = eye.aim[1];
            Vec3 h = XrToUE({ aR.px, aR.py, aR.pz });
            Vec3 hw = Mul(body, Vec3{ h.x * s, h.y * s, h.z * s });
            shotRayO = { g_latchBase.x + hw.x, g_latchBase.y + hw.y, g_latchBase.z + hw.z };
            shotDir = Mul(body, XrRotToUE(QuatToMat(aR.qx, aR.qy, aR.qz, aR.qw))).col(0);
        }
        static float s_tankHullYaw = 0.0f;
        if (destTank) {
            if (eye.eye == 0) {
                float rawTurY = atan2f(shotDir.y, shotDir.x);
                float rawTurP = asinf(fminf(fmaxf(shotDir.z, -0.999f), 0.999f));
                rawTurP = fminf(fmaxf(rawTurP, -18.0f * 0.0174533f), 45.0f * 0.0174533f);
                float rawHullY = atan2f(steerDir.y, steerDir.x);
                if (!s_tankInit || s_tankPawn != viewTarget) {
                    s_tankPawn = viewTarget;
                    s_tankTurretYaw = rawTurY;
                    s_tankTurretPitch = rawTurP;
                    int pRotInit[3] = {};
                    s_tankHullYaw = ReadActorRotation(viewTarget, pRotInit) ? (pRotInit[1] * kUURotToRad) : rawHullY;
                    s_tankInit = true;
                } else {
                    const float dtT = fminf(fmaxf(pairDtCur, 0.001f), 0.1f);
                    // Heavy Tank cannon barrel H + V aiming inertia
                    const float kTur = 1.0f - expf(-dtT / 0.14f);
                    float dTurY = remainderf(rawTurY - s_tankTurretYaw, 6.2831853f) * kTur;
                    float maxTurY = (52.0f * 0.0174533f) * dtT;
                    if (fabsf(dTurY) > maxTurY) dTurY = copysignf(maxTurY, dTurY);
                    s_tankTurretYaw = remainderf(s_tankTurretYaw + dTurY, 6.2831853f);

                    float dTurP = (rawTurP - s_tankTurretPitch) * kTur;
                    float maxTurP = (40.0f * 0.0174533f) * dtT;
                    if (fabsf(dTurP) > maxTurP) dTurP = copysignf(maxTurP, dTurP);
                    s_tankTurretPitch = fminf(fmaxf(s_tankTurretPitch + dTurP, -18.0f * 0.0174533f), 45.0f * 0.0174533f);

                    // Heavy Tank hull/base yaw also rotates slowly toward head gaze (never snaps instantly)
                    const float kHull = 1.0f - expf(-dtT / 0.26f);
                    float dHullY = remainderf(rawHullY - s_tankHullYaw, 6.2831853f) * kHull;
                    float maxHullY = (38.0f * 0.0174533f) * dtT;
                    if (fabsf(dHullY) > maxHullY) dHullY = copysignf(maxHullY, dHullY);
                    s_tankHullYaw = remainderf(s_tankHullYaw + dHullY, 6.2831853f);
                }
                g_tankTurretYawRad.store(s_tankTurretYaw, std::memory_order_relaxed);
                g_tankTurretPitchRad.store(s_tankTurretPitch, std::memory_order_relaxed);
                g_tankTurretTick.store(GetTickCount(), std::memory_order_relaxed);
            }
            if (s_tankInit) {
                shotDir = {
                    cosf(s_tankTurretPitch) * cosf(s_tankTurretYaw),
                    cosf(s_tankTurretPitch) * sinf(s_tankTurretYaw),
                    sinf(s_tankTurretPitch)
                };
            }
        } else if (eye.eye == 0) {
            s_tankInit = false;
            g_tankTurretTick.store(0, std::memory_order_relaxed);
        }

        Vec3f pawn;
        bool hasPawnLoc = ReadActorLocation(viewTarget, pawn);
        Vec3 vehTop = (g_chaseValid && hasPawnLoc) ? Vec3{ pawn.x, pawn.y, pawn.z + g_cfg.vehicleEyeHeight } : shotRayO;
        float topToHand = sqrtf((shotRayO.x - vehTop.x) * (shotRayO.x - vehTop.x) +
                                (shotRayO.y - vehTop.y) * (shotRayO.y - vehTop.y) +
                                (shotRayO.z - vehTop.z) * (shotRayO.z - vehTop.z));

        // Direct world trace along the RIGHT-hand reticle ray so hits/reticle depth & shot target are instantaneous
        // and completely decoupled from vehicle orientation or GameSetAim's non-firing steering state!
        if (eye.eye == 0) {
            if (haveShotHand) {
                uint8_t hitBuf[64] = {};
                float zeroExt[3] = { 0.0f, 0.0f, 0.0f };
                float sPt[3] = { shotRayO.x, shotRayO.y, shotRayO.z };
                float ePt[3] = { shotRayO.x + shotDir.x * 12000.0f, shotRayO.y + shotDir.y * 12000.0f, shotRayO.z + shotDir.z * 12000.0f };
                if (WeaponsWorldLineCheck(hitBuf, viewTarget, ePt, sPt, 0x2286u | 1u, zeroExt) == 0) {
                    const float* hl = (const float*)(hitBuf + 8);
                    float dx = hl[0] - shotRayO.x, dy = hl[1] - shotRayO.y, dz = hl[2] - shotRayO.z;
                    float d = sqrtf(dx * dx + dy * dy + dz * dz);
                    if (d > fmaxf(topToHand + 200.0f, 80.0f) && d < 1e6f) {
                        g_aimHitMeters = d / fmaxf(CameraEffectiveWorldScale(), 50.0f);
                        g_aimHitWorld = { hl[0], hl[1], hl[2] };
                        g_aimHitTick = GetTickCount();
                    }
                }
            } else {
                UpdateAimHit(pc, shotRayO.x, shotRayO.y, shotRayO.z);
            }
        }

        float dHit = CameraAimHitMeters() > 0.0f ? CameraAimHitMeters() * fmaxf(CameraEffectiveWorldScale(), 50.0f) : 5000.0f;
        if (dHit < topToHand + 250.0f) dHit = 5000.0f;

        auto rayToRot = [&](const Vec3& rO, const Vec3& rD, const Vec3& origin, int& outP, int& outY) {
            Vec3 t = { rO.x + rD.x * dHit - origin.x, rO.y + rD.y * dHit - origin.y, rO.z + rD.z * dHit - origin.z };
            float pitch = atan2f(t.z, sqrtf(t.x * t.x + t.y * t.y));
            outP = (int)(pitch / kUURotToRad) & 0xFFFF;
            outY = (int)(atan2f(t.y, t.x) / kUURotToRad) & 0xFFFF;
        };

        int steerP = 0, steerY = 0, shotP = 0, shotY = 0;
        // Extract steering angles DIRECTLY from unit steerDir (never via right-hand dHit parallax, which flips 180 deg near walls!)
        {
            float sFlat = sqrtf(steerDir.x * steerDir.x + steerDir.y * steerDir.y);
            int rawP = (int)(atan2f(steerDir.z, fmaxf(sFlat, 1e-4f)) / kUURotToRad);
            if (isJet) {
                // Clamp jet pitch to [-58, +58] deg so looking up/down never hits UE3 Euler gimbal lock & yaw flip
                if (rawP > 10560) rawP = 10560;
                if (rawP < -10560) rawP = -10560;
            }
            steerP = rawP & 0xFFFF;
            steerY = (int)(atan2f(steerDir.y, steerDir.x) / kUURotToRad) & 0xFFFF;
        }
        rayToRot(shotRayO, shotDir, vehTop, shotP, shotY);

        // Redirect vehicle hitscan traces & dual-barrel projectiles dead onto the exact same world target point
        const float dTarget = destTank ? fmaxf(dHit, 800.0f) : dHit;
        Vec3 shotTarget = { shotRayO.x + shotDir.x * dTarget, shotRayO.y + shotDir.y * dTarget, shotRayO.z + shotDir.z * dTarget };
        Vec3 shotToTarget = { shotTarget.x - vehTop.x, shotTarget.y - vehTop.y, shotTarget.z - vehTop.z };
        WeaponsSetVehicleShot(haveShotHand, &vehTop.x, &shotToTarget.x, &shotTarget.x);

        // Heavy Tank hull follows slow s_tankHullYaw; turret follows slow s_tankTurretYaw/Pitch
        const bool useShotAim = isTank && !destTank;
        int aimP = useShotAim ? shotP : steerP;
        int aimY = (destTank && s_tankInit) ? ((int)(s_tankHullYaw / kUURotToRad) & 0xFFFF)
                                            : (useShotAim ? shotY : steerY);
        if (destTank || (!isTank && !isJet)) {
            aimP = 0;   // keep ground cars & Tank hull level when cruising/boosting/shooting
        }
        GameSetAim(true, aimP, aimY, vehTop.x, vehTop.y, vehTop.z);

        // Boost & vehicle hull steering error (left controller while boosting, head gaze while cruising)
        __try {
            int vyaw = *(int*)((uint8_t*)viewTarget + 0xE8);
            if (boostSteer) {
                static LARGE_INTEGER s_rateAt;
                static int s_rateYaw;
                static float s_rate;
                LARGE_INTEGER nowQ, freqQ;
                QueryPerformanceCounter(&nowQ); QueryPerformanceFrequency(&freqQ);
                float rdt = s_rateAt.QuadPart ? (float)(nowQ.QuadPart - s_rateAt.QuadPart) / (float)freqQ.QuadPart : 1.0f;
                if (rdt > 0.005f) {
                    if (rdt < 0.25f) {
                        float r = (short)(uint16_t)((vyaw - s_rateYaw) & 0xFFFF) * kUURotToRad / rdt;
                        s_rate += (r - s_rate) * fminf(rdt / 0.08f, 1.0f);
                    } else s_rate = 0.0f;
                    s_rateAt = nowQ; s_rateYaw = vyaw;
                }
                float ahead = s_rate * fminf(fmaxf(g_cfg.boostSteerLead, 0.0f), 1.5f);
                float off = remainderf(atan2f(steerDir.y, steerDir.x) - vyaw * kUURotToRad - ahead, 6.2831853f);
                static float s_lastSide = 1.0f;
                if (fabsf(off) < 2.9670597f) s_lastSide = off > 0 ? 1.0f : -1.0f;
                else off = s_lastSide * fabsf(off);
                float flat = steerDir.x * steerDir.x + steerDir.y * steerDir.y;
                g_vehicleSteer = flat < 0.01f ? 0.0f : fminf(fmaxf(off / (25.0f * 0.0174533f), -1.0f), 1.0f);
            } else if (destTank && s_tankInit) {
                int err = (short)(uint16_t)((aimY - vyaw) & 0xFFFF);
                g_vehicleSteer = fminf(fmaxf(err * kUURotToRad / (35.0f * 0.0174533f), -0.38f), 0.38f);
            } else {
                int err = (short)(uint16_t)((steerY - vyaw) & 0xFFFF);
                g_vehicleSteer = fminf(fmaxf(err * kUURotToRad / (25.0f * 0.0174533f), -1.0f), 1.0f);
            }
            g_vehicleSteerTick = GetTickCount();
        } __except (EXCEPTION_EXECUTE_HANDLER) { g_vehicleSteer = 0.0f; }

        // Keep left-stick driving aligned with steerY for ground cars/Destroyer Tank; Jets move natively relative to nose (no L-stick rotation!)
        if (isJet) {
            g_moveYawDelta = 0.0f;
        } else if (destTank) {
            int dHead = (short)(uint16_t)((headYaw - aimY) & 0xFFFF);
            g_moveYawDelta = dHead * kUURotToRad;
        } else if (!isTank) {
            int dSteer = (short)(uint16_t)((steerY - aimY) & 0xFFFF);
            g_moveYawDelta = dSteer * kUURotToRad;
        } else {
            g_moveYawDelta = 0.0f;
        }
        g_moveTick = GetTickCount();
    } else if (g_cfg.aimMode == 1 && eye.aim[VRGunHand() == 0 ? 0 : 1].valid) {
        s_tankInit = false;
        g_tankTurretTick.store(0, std::memory_order_relaxed);
        WeaponsSetVehicleShot(false, nullptr, nullptr);
        int gh = VRGunHand() == 0 ? 0 : 1;   // the gun's hand (the left one when the gun was taken there)
        auto a = eye.aim[gh];
        int ap, ay, ar;
        Vec3 turretDir = {};
        float tq[4], tp[3];
        bool turret = WeaponsOnTurret() && VRTurretAim(tq, tp);
        if (turret) {
            // a mounted turret is aimed with its handrails, held with one hand or both (VRTurretAim)
            a.qx = tq[0]; a.qy = tq[1]; a.qz = tq[2]; a.qw = tq[3];
            a.px = tp[0]; a.py = tp[1]; a.pz = tp[2];
            Mat3 m = Mul(body, XrRotToUE(QuatToMat(a.qx, a.qy, a.qz, a.qw)));
            MatToRotator(m, ap, ay, ar);
            turretDir = m.col(0);
            // the gun turns only so far: the aim stops where it does, so the shots go where the barrel points
            float lim[4];
            int bp, by;
            if (WeaponsTurretLimits(lim, bp, by)) {
                const float u = 65536.0f / 360.0f;
                int ry = (short)(uint16_t)((ay - by) & 0xFFFF), rp = (short)(uint16_t)((ap - bp) & 0xFFFF);
                int cy = ry < (int)(lim[0] * u) ? (int)(lim[0] * u) : ry > (int)(lim[1] * u) ? (int)(lim[1] * u) : ry;
                int cp = rp < (int)(lim[2] * u) ? (int)(lim[2] * u) : rp > (int)(lim[3] * u) ? (int)(lim[3] * u) : rp;
                if (cy != ry || cp != rp) {
                    ay = (by + cy) & 0xFFFF;
                    ap = (bp + cp) & 0xFFFF;
                    float yr = ay * kUURotToRad, pr = (short)(uint16_t)ap * kUURotToRad;
                    turretDir = { cosf(pr) * cosf(yr), cosf(pr) * sinf(yr), sinf(pr) };
                }
            }
        } else if (gunDeflected && gh == gunH) {
            MatToRotator(gunDeflectedWorldRot, ap, ay, ar);
        } else {
            MatToRotator(Mul(body, XrRotToUE(HandAimXR(eye, gh))), ap, ay, ar);
        }
        float sx, sz;
        int hitYaw;
        if (MeleeTargetYaw(hitYaw)) {   // the weapon hit a robot: the game's attack goes at it
            ay = hitYaw;
            ap = 0;
        } else if (VRMeleeSwing(sx, sz)) {
            // melee swing: strike where the hand swung (OpenXR -z forward, x right -> UE yaw in the body frame)
            ay = ((int)g_latchYaw + (int)(atan2f(sx, -sz) / kUURotToRad)) & 0xFFFF;
            ap = 0;
        }
        // shots start at the hand, so they travel along the same ray as the VR crosshair
        Vec3 h = XrToUE({ a.px, a.py, a.pz });
        Vec3 hw = Mul(body, Vec3{ h.x * s, h.y * s, h.z * s });
        Vec3 o = { g_latchBase.x + hw.x, g_latchBase.y + hw.y, g_latchBase.z + hw.z };
        // on a turret the aim trace and the shots (instant hits; the game traces them from the eyes, weapons.cpp moves
        // them here) start past the turret - its gun, base, shield and barrels - or they hit it and burst in its
        // muzzle (the ring still measured from the hands)
        Vec3 start = o;
        if (turret) {
            float of[3] = { o.x, o.y, o.z }, df[3] = { turretDir.x, turretDir.y, turretDir.z };
            float clear = WeaponsTurretClearance(of, df);
            start = { o.x + turretDir.x * clear, o.y + turretDir.y * clear, o.z + turretDir.z * clear };
            float sf[3] = { start.x, start.y, start.z };
            WeaponsTurretShotStart(sf, df);
        }
        GameSetAim(true, ap, ay, start.x, start.y, start.z);
        UpdateAimHit(pc, o.x, o.y, o.z);
        if (turret && g_debugTurret) {
            static DWORD at;
            if (GetTickCount() - at > 1000) {
                at = GetTickCount();
                float of[3] = { o.x, o.y, o.z }, df[3] = { turretDir.x, turretDir.y, turretDir.z };
                Vec3 sv = { start.x - o.x, start.y - o.y, start.z - o.z };
                Log("turretdbg: hands %.0f %.0f %.0f dir %.2f %.2f %.2f start along %.0f, hit at %.0f (%.0f %.0f %.0f)",
                    o.x, o.y, o.z, df[0], df[1], df[2], sv.x * df[0] + sv.y * df[1] + sv.z * df[2],
                    g_aimHitMeters * fmaxf(CameraEffectiveWorldScale(), 50.0f), g_aimHitWorld.x, g_aimHitWorld.y, g_aimHitWorld.z);
                void WeaponsDebugTurretAim(const float o[3], const float dir[3]);
                WeaponsDebugTurretAim(of, df);
            }
        }
        // Left-stick walking direction: 0 = right controller (weapon aim), 1 = head gaze, 2 = left controller direction
        if (g_cfg.moveByHead == 2 && eye.aim[0].valid) {
            Vec3 lDir = Mul(body, XrRotToUE(HandAimXR(eye, 0))).col(0);
            int leftYaw = (int)(atan2f(lDir.y, lDir.x) / kUURotToRad) & 0xFFFF;
            int d = (short)(uint16_t)((leftYaw - ay) & 0xFFFF);
            g_moveYawDelta = d * kUURotToRad;
        } else if (g_cfg.moveByHead == 1) {
            int d = (short)(uint16_t)((headYaw - ay) & 0xFFFF);
            g_moveYawDelta = d * kUURotToRad;
        } else {
            g_moveYawDelta = 0.0f;
        }
        g_moveTick = GetTickCount();
    }
}

// Where the game's aim trace hits (TnPlayerTargeting = PlayerController+0x568, hit location at +0x28), as a distance
// from the aim origin in metres: the VR ring is drawn there, so it sits exactly where shots land.
static void UpdateAimHit(void* pc, float ox, float oy, float oz)
{
    __try {
        uint8_t* targeting = *(uint8_t**)((uint8_t*)pc + 0x568);
        if (!targeting) return;
        const float* hit = (const float*)(targeting + 0x28);
        float dx = hit[0] - ox, dy = hit[1] - oy, dz = hit[2] - oz;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > 1.0f && d < 1e6f) {
            g_aimHitMeters = d / fmaxf(CameraEffectiveWorldScale(), 50.0f);
            g_aimHitWorld = { hit[0], hit[1], hit[2] };
            g_aimHitTick = GetTickCount();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

float CameraAimHitMeters()
{
    return GetTickCount() - g_aimHitTick < 250 ? g_aimHitMeters : 0.0f;
}

bool CameraVehicleAim()
{
    return GetTickCount() - g_vehicleAimTick < 250;
}

float CameraVehicleSteer()
{
    return CameraVehicleAimFresh() ? g_vehicleSteer : 0.0f;
}

float CameraMoveYawDelta()
{
    return GetTickCount() - g_moveTick < 250 ? g_moveYawDelta : 0.0f;
}

bool CameraGetDestroyerTankTurret(float& yawRad, float& pitchRad)
{
    if (GetTickCount() - g_tankTurretTick.load(std::memory_order_relaxed) > 250u) return false;
    yawRad = g_tankTurretYawRad.load(std::memory_order_relaxed);
    pitchRad = g_tankTurretPitchRad.load(std::memory_order_relaxed);
    return true;
}

bool CameraGetDestroyerSlewAim(float& yawRad, float& pitchRad)
{
    if (GetTickCount() - g_destAimTick.load(std::memory_order_relaxed) > 250u) return false;
    yawRad = g_destAimYawRad.load(std::memory_order_relaxed);
    pitchRad = g_destAimPitchRad.load(std::memory_order_relaxed);
    return true;
}
