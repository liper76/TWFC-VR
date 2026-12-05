// Stage 4.4: Physical PhysX pickups, throws, ragdoll part grab, debris strain-rip & Alyx gravity-glove pull.
// Preserves TWFC's original gravity-glove pull (point free hand -> ring + haptic -> squeeze/flick) and upgrades it:
//   - Pickups pulled at full HP/ammo stay physically held in hand, can be transferred Left<->Right, and thrown with
//     real wrist velocity + gravity + multi-bounce WorldHandSweep + enemy/destructible EngineTakeDamage + 1.75 s settle!
//   - Direct close-range physical grab on PhysX KActor / SpawnedChunk / FracturedStaticMeshPart / TnThrowable / RB_ props
//     using WFC's verified PhysX NxActor EngineRB* helpers (zero gravity while held, anti-prop-surfing guard, 90 ms QPC
//     pre-release throw velocity + wrist whip + angular spin).
//   - Dead Tn*Pawn ragdoll part grab: finds exact closest dynamic PhysX bone (EngineFindClosestRBBone) and moves only
//     that bone so the rest of the corpse dangles naturally from the player's fist.
//   - Debris strain-rip on destructible props (TnDestructible / FracturedStaticMeshActor): grip + pull back 0.24 m ->
//     snaps via EngineTakeDamage and catches the newly spawned PhysX debris chunk in a 500 ms window.
#include "common.h"
#include "vrmath.h"
#include "net.h"
#include "bossmode.h"
#include <math.h>
#include <string.h>
#include <algorithm>
#include <atomic>

namespace {

const uintptr_t kGWorld = 0x12B10A9C;
const uintptr_t kGNames = 0x12B2F0F4;
const uintptr_t kFarMoveActor = 0x11689630;   // UWorld::FarMoveActor(actor, &dest, bTest, bNoCheck, bAttachedMove)
const int kWorldLevels = 0x34;
const int kLevelActors = 0x28;
const int kActorLocation = 0xD8;
const int kActorRotation = 0xE4;
const int kActorRotationRate = 0x168;
const int kActorFlags1 = 0x78;                // bit 0: bStatic
const int kActorFlags2 = 0x7C;                // bit 0x2000: movable
const int kPawnHealth = 0x35C;

typedef int(__thiscall* FarMoveFn)(void* world, void* actor, const Vec3f* dest, int test, int noCheck, int attached);

struct Pickup { uint8_t* actor; Vec3f loc, aim; bool factory, weapon; };
volatile long g_grabNow;
volatile long g_grabHand = -1;
volatile bool g_points[2];
DWORD g_interactUntil;
Pickup g_list[64];
int g_count;
DWORD g_scanAt;

uint8_t* g_target;
DWORD g_targetAt;
float g_prevRel[3];
bool g_prevValid;
int g_hand = -1;
LARGE_INTEGER g_prevT, g_qpcFreq;
float g_vel[3];
bool g_debugAim, g_debugFlick;

struct Flight {
    uint8_t* actor;
    Vec3f from, home, landing, drawn;
    bool factory, weapon;
    int hand;
    float t, duration;
    DWORD landedAt, retryAt;
    bool landed, checked, movePawn;
} g_fly;

// ---- Stage 4.4: Physical held/thrown pickup props (when player is full HP/ammo) ----
struct PickupProp {
    uintptr_t actor = 0;
    uintptr_t cls = 0;
    uint32_t name0 = 0;
    bool factory = false;
    Vec3f home = {}, drawn = {}, halfExt = { 16, 16, 16 };
    bool held = false, frozen = false, grounded = false, hasSavedRate = false;
    int hand = 0, bounces = 0;
    float stationarySec = 0.0f;
    Vec3f pos = {}, vel = {}, angVel = {};
    int rot[3] = {}, savedRate[3] = {};
    DWORD stateAt = 0, retryAt = 0, lastNetPub = 0;
};
constexpr int kMaxPickupProps = 12;
PickupProp g_pickupProps[kMaxPickupProps];

// ---- Stage 4.4: QPC hand trajectory ring buffer for natural VR throwing ----
struct HandSample {
    double tSec;
    Vec3f pos;
    Vec3f fwd;
    Vec3f up;
};
constexpr int kHandRingN = 24;
HandSample g_handRing[2][kHandRingN];
int g_handRingHead[2] = {};
int g_handRingCount[2] = {};

// ---- Stage 4.4: Nearby PhysX props, ragdolls, destructibles & live enemies ----
enum PhysKind { kPhysNone = 0, kPhysChunk = 1, kPhysRagdoll = 2, kPhysDestruct = 3, kPhysEnemy = 4 };
struct PhysEntry {
    uintptr_t actor;
    uintptr_t rbComp;
    PhysKind kind;
    Vec3f loc, bOrig, bExt;
    float bRad;
};
constexpr int kMaxPhysNear = 96;
PhysEntry g_physNear[kMaxPhysNear];
int g_physNearN = 0;
DWORD g_physScanAt = 0;

struct HandPropGrab {
    uintptr_t actor = 0;
    uintptr_t cls = 0;
    uint32_t name0 = 0;
    uintptr_t rbComp = 0;
    PhysKind kind = kPhysNone;
    bool isRagdoll = false;
    bool isStrainRip = false;
    bool isRipCatch = false;
    uint32_t grabBoneFN = 0;
    Vec3f localPos = {};
    Mat3  localRot = {};
    bool  hasRot = false;
    Vec3f halfExt = { 20, 20, 20 };
    Vec3f boundsOff = {};
    Vec3f ripAnchor = {}, ripHitPos = {};
    Vec3f netHome = {};
    DWORD grabAt = 0, ripBuzzAt = 0, ripCatchUntil = 0;
    uintptr_t ripPreExisting[48] = {};
    int ripPreN = 0;
};
HandPropGrab g_handGrab[2];

struct ThrownObj {
    uintptr_t actor = 0;
    uintptr_t rbComp = 0;
    bool isRagdoll = false;
    uint32_t boneFN = 0;
    Vec3f home = {}, prevPos = {}, lastVel = {}, halfExt = { 20, 20, 20 };
    float launchSpd = 0.0f;
    DWORD at = 0, stillSince = 0;
};
constexpr int kMaxThrown = 8;
ThrownObj g_thrown[kMaxThrown];

std::atomic<bool> g_holdingFlag[2] = { false, false };

const wchar_t* NameOf(unsigned fname)
{
    uint8_t** names = *(uint8_t***)kGNames;
    int count = *(int*)(kGNames + 4);
    int i = (int)(fname >> 14);
    if (!names || i <= 0 || i >= count || !names[i]) return nullptr;
    return (const wchar_t*)(names[i] + 8);
}

static Mat3 Transpose3(const Mat3& m)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) r.m[i][j] = m.m[j][i];
    return r;
}

static Mat3 QuatToMat3(const float q[4])
{
    return QuatToMat(q[0], q[1], q[2], q[3]);
}

static void Mat3ToQuat(const Mat3& r, float q[4])
{
    float tr = r.m[0][0] + r.m[1][1] + r.m[2][2];
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (r.m[2][1] - r.m[1][2]) / s;
        q[1] = (r.m[0][2] - r.m[2][0]) / s;
        q[2] = (r.m[1][0] - r.m[0][1]) / s;
    } else if (r.m[0][0] > r.m[1][1] && r.m[0][0] > r.m[2][2]) {
        float s = sqrtf(1.0f + r.m[0][0] - r.m[1][1] - r.m[2][2]) * 2.0f;
        q[3] = (r.m[2][1] - r.m[1][2]) / s;
        q[0] = 0.25f * s;
        q[1] = (r.m[0][1] + r.m[1][0]) / s;
        q[2] = (r.m[0][2] + r.m[2][0]) / s;
    } else if (r.m[1][1] > r.m[2][2]) {
        float s = sqrtf(1.0f + r.m[1][1] - r.m[0][0] - r.m[2][2]) * 2.0f;
        q[3] = (r.m[0][2] - r.m[2][0]) / s;
        q[0] = (r.m[0][1] + r.m[1][0]) / s;
        q[1] = 0.25f * s;
        q[2] = (r.m[1][2] + r.m[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + r.m[2][2] - r.m[0][0] - r.m[1][1]) * 2.0f;
        q[3] = (r.m[1][0] - r.m[0][1]) / s;
        q[0] = (r.m[0][2] + r.m[2][0]) / s;
        q[1] = (r.m[1][2] + r.m[2][1]) / s;
        q[2] = 0.25f * s;
    }
    float l = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-6f) { q[0] /= l; q[1] /= l; q[2] /= l; q[3] /= l; }
    else { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
}

static Mat3 HandFrameFromFwd(const float fwd[3])
{
    Vec3 f = { fwd[0], fwd[1], fwd[2] };
    float fl = sqrtf(f.x * f.x + f.y * f.y + f.z * f.z);
    if (fl < 1e-4f) f = { 1, 0, 0 }; else { f.x /= fl; f.y /= fl; f.z /= fl; }
    Vec3 refU = fabsf(f.z) < 0.92f ? Vec3{ 0, 0, 1 } : Vec3{ 1, 0, 0 };
    Vec3 r = { refU.y * f.z - refU.z * f.y, refU.z * f.x - refU.x * f.z, refU.x * f.y - refU.y * f.x };
    float rl = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z);
    if (rl > 1e-4f) { r.x /= rl; r.y /= rl; r.z /= rl; } else r = { 0, 1, 0 };
    // Make right axis point right (+Y in UE LH: up x fwd = right -> r = refU x f already!)
    Vec3 u = { f.y * r.z - f.z * r.y, f.z * r.x - f.x * r.z, f.x * r.y - f.y * r.x };
    Mat3 m;
    m.m[0][0] = f.x; m.m[1][0] = f.y; m.m[2][0] = f.z;
    m.m[0][1] = r.x; m.m[1][1] = r.y; m.m[2][1] = r.z;
    m.m[0][2] = u.x; m.m[1][2] = u.y; m.m[2][2] = u.z;
    return m;
}

static float PointToAABB(const Vec3f& p, const Vec3f& c, const Vec3f& ext)
{
    float dx = fmaxf(fabsf(p.x - c.x) - ext.x, 0.0f);
    float dy = fmaxf(fabsf(p.y - c.y) - ext.y, 0.0f);
    float dz = fmaxf(fabsf(p.z - c.z) - ext.z, 0.0f);
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

bool MoveActor(uint8_t* actor, const Vec3f& dest, bool noCheck)
{
    uint8_t* world = *(uint8_t**)kGWorld;
    if (!world || !actor) return false;
    uint32_t f1 = *(uint32_t*)(actor + kActorFlags1), f2 = *(uint32_t*)(actor + kActorFlags2);
    *(uint32_t*)(actor + kActorFlags1) = f1 & ~1u;
    *(uint32_t*)(actor + kActorFlags2) = f2 | 0x2000;
    int ok = ((FarMoveFn)kFarMoveActor)(world, actor, &dest, 0, noCheck ? 1 : 0, 0);
    *(uint32_t*)(actor + kActorFlags1) = (*(uint32_t*)(actor + kActorFlags1) & ~1u) | (f1 & 1u);
    *(uint32_t*)(actor + kActorFlags2) = (*(uint32_t*)(actor + kActorFlags2) & ~0x2000u) | (f2 & 0x2000u);
    return ok != 0;
}

bool SameActor(uintptr_t actor, uintptr_t cls, uint32_t name0)
{
    if (!actor || !IsLiveObject(actor)) return false;
    if (cls && ObjClass(actor) != cls) return false;
    if (name0 && ReadU32(actor + 4) != name0) return false;
    return true;
}

Vec3f DrawnOffset(uint8_t* a, float* radius = nullptr, Vec3f* outExt = nullptr)
{
    if (radius) *radius = 30.0f;
    if (outExt) *outExt = { 16.0f, 16.0f, 16.0f };
    uint8_t** comps = *(uint8_t***)(a + 0x50);
    int n = *(int*)(a + 0x54);
    const Vec3f& loc = *(Vec3f*)(a + kActorLocation);
    for (int i = 0; comps && i < n && i < 32; i++) {
        uint8_t* c = comps[i];
        const wchar_t* nm = c ? NameOf(*(unsigned*)(c + 4)) : nullptr;
        if (!nm || !wcsstr(nm, L"MeshComponent") || (*(uint32_t*)(c + 0xF0) & 0x4) || !*(void**)(c + 0x40)) continue;
        const float* b = (const float*)(c + 0xBC);
        Vec3f d = { b[0] - loc.x, b[1] - loc.y, b[2] - loc.z };
        if (b[6] > 1.0f && d.x * d.x + d.y * d.y + d.z * d.z < 300.0f * 300.0f) {
            if (radius) *radius = fminf(b[6], 150.0f);
            if (outExt) *outExt = { fminf(fmaxf(fabsf(b[3]), 8.0f), 45.0f),
                                    fminf(fmaxf(fabsf(b[4]), 8.0f), 45.0f),
                                    fminf(fmaxf(fabsf(b[5]), 10.0f), 45.0f) };
            return d;
        }
    }
    return { 0, 0, 0 };
}

bool PickupShown(uint8_t* a)
{
    uint8_t** comps = *(uint8_t***)(a + 0x50);
    int n = *(int*)(a + 0x54);
    for (int i = 0; comps && i < n && i < 32; i++) {
        uint8_t* c = comps[i];
        const wchar_t* nm = c ? NameOf(*(unsigned*)(c + 4)) : nullptr;
        if (!nm || (!wcsstr(nm, L"MeshComponent") && !wcsstr(nm, L"ParticleSystemComponent"))) continue;
        if (!(*(uint32_t*)(c + 0xF0) & 0x4) && *(void**)(c + 0x40)) return true;
    }
    return false;
}

uintptr_t FindActorRBComp(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return 0;
    // Check Pawn.Mesh first ONLY for Pawn subclasses (do not read +0x3F4 on smaller Actors like KActor)
    char cn[64] = "";
    if (ObjName(ObjClass(actor), cn, sizeof cn) && strstr(cn, "Pawn")) {
        uintptr_t mesh = ReadU32(actor + 0x3F4);
        if (mesh && IsLiveObject(mesh) && EngineRBGetBody(mesh)) return mesh;
    }
    static int oComps = -2;
    if (oComps == -2) oComps = PropOffset("Engine.Actor.Components");
    const int offs[2] = { (oComps >= 0) ? oComps : 0x44, 0x50 };
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1 && offs[1] == offs[0]) break;
        uintptr_t data = ReadU32(actor + offs[pass]);
        uint32_t n = ReadU32(actor + offs[pass] + 4);
        if (!data || n > 64) continue;
        for (uint32_t i = 0; i < n && i < 32; ++i) {
            uintptr_t c = ReadU32(data + i * 4);
            if (!c || !IsLiveObject(c)) continue;
            if (EngineRBIsDynamic(c)) return c;
        }
        // Second check: any component with an NxActor (e.g., multi-bone SkeletalMeshComponent ragdoll)
        for (uint32_t i = 0; i < n && i < 32; ++i) {
            uintptr_t c = ReadU32(data + i * 4);
            if (!c || !IsLiveObject(c)) continue;
            if (EngineRBGetBody(c)) return c;
        }
    }
    return 0;
}

bool ActorBounds(uintptr_t actor, Vec3f& orig, Vec3f& ext, float& rad)
{
    Vec3f loc = {};
    if (!ReadActorLocation((void*)actor, loc)) return false;
    orig = loc; ext = { 24.0f, 24.0f, 24.0f }; rad = 32.0f;
    static int oComps = -2;
    if (oComps == -2) oComps = PropOffset("Engine.Actor.Components");
    const int offs[2] = { (oComps >= 0) ? oComps : 0x44, 0x50 };
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1 && offs[1] == offs[0]) break;
        uintptr_t data = ReadU32(actor + offs[pass]);
        uint32_t n = ReadU32(actor + offs[pass] + 4);
        if (!data || n > 64) continue;
        for (uint32_t i = 0; i < n && i < 32; ++i) {
            uintptr_t c = ReadU32(data + i * 4);
            if (!c || !IsLiveObject(c)) continue;
            char cn[64] = {};
            if (!ObjName(ObjClass(c), cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
            float b[7] = {};
            if (ReadMem(c + 0xBC, b, sizeof b) && isfinite(b[0]) && b[6] > 2.0f && b[6] < 600.0f) {
                orig = { b[0], b[1], b[2] };
                ext = { fmaxf(fabsf(b[3]), 8.0f), fmaxf(fabsf(b[4]), 8.0f), fmaxf(fabsf(b[5]), 8.0f) };
                rad = b[6];
                return true;
            }
        }
    }
    return true;
}

void RecordHandSample(int h, const float pos[3], const float fwd[3], double nowSec)
{
    Mat3 m = HandFrameFromFwd(fwd);
    Vec3 u = m.col(2);
    auto& s = g_handRing[h][g_handRingHead[h]];
    s.tSec = nowSec;
    s.pos = { pos[0], pos[1], pos[2] };
    s.fwd = { fwd[0], fwd[1], fwd[2] };
    s.up  = { u.x, u.y, u.z };
    g_handRingHead[h] = (g_handRingHead[h] + 1) % kHandRingN;
    if (g_handRingCount[h] < kHandRingN) g_handRingCount[h]++;
}

// QPC pre-release throw velocity (skips last 18 ms grip-release wobble, averages over 90 ms window + wrist whip)
void ComputeThrowVel(int h, Vec3f& outLin, Vec3f& outAng)
{
    outLin = { 0, 0, 0 };
    outAng = { 0, 0, 0 };
    int cnt = g_handRingCount[h];
    if (cnt < 2) return;
    int latest = (g_handRingHead[h] - 1 + kHandRingN) % kHandRingN;
    const double tNow = g_handRing[h][latest].tSec;
    int iNew = latest;
    for (int k = 0; k < cnt; ++k) {
        int idx = (latest - k + kHandRingN) % kHandRingN;
        if (tNow - g_handRing[h][idx].tSec >= 0.016) { iNew = idx; break; }
    }
    int iOld = iNew;
    for (int k = 1; k < cnt; ++k) {
        int idx = (latest - k + kHandRingN) % kHandRingN;
        double age = g_handRing[h][iNew].tSec - g_handRing[h][idx].tSec;
        if (age >= 0.035) iOld = idx;
        if (age >= 0.090) break;
    }
    double dt = g_handRing[h][iNew].tSec - g_handRing[h][iOld].tSec;
    if (dt < 0.008) {
        iNew = latest;
        iOld = (latest - 1 + kHandRingN) % kHandRingN;
        dt = g_handRing[h][iNew].tSec - g_handRing[h][iOld].tSec;
    }
    if (dt < 0.004) return;
    const auto& a = g_handRing[h][iOld];
    const auto& b = g_handRing[h][iNew];
    const float kThrowGain = 1.45f;
    outLin = {
        (float)((b.pos.x - a.pos.x) / dt) * kThrowGain,
        (float)((b.pos.y - a.pos.y) / dt) * kThrowGain,
        (float)((b.pos.z - a.pos.z) / dt) * kThrowGain
    };
    float sp = sqrtf(outLin.x * outLin.x + outLin.y * outLin.y + outLin.z * outLin.z);
    const float maxSpd = 2800.0f;
    if (sp > maxSpd) { float s = maxSpd / sp; outLin.x *= s; outLin.y *= s; outLin.z *= s; sp = maxSpd; }

    // Throw assist ([Input] ThrowAssist): gentle gaze heading + target ballistic arc magnet (enemy over destructible)
    float headPos[3] = {}, headFwd[3] = {};
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    if (g_cfg.throwAssist && sp >= 1.4f * ws && CameraHeadGaze(headPos, headFwd)) {
        Vec3f dir = { outLin.x / sp, outLin.y / sp, outLin.z / sp };
        const float D2R = 0.0174533f;
        const float dXY = sqrtf(dir.x * dir.x + dir.y * dir.y);
        const float hXY = sqrtf(headFwd[0] * headFwd[0] + headFwd[1] * headFwd[1]);
        if (dXY > 0.2f && hXY > 0.2f) {
            float dot2 = (dir.x * headFwd[0] + dir.y * headFwd[1]) / (dXY * hXY);
            if (dot2 > cosf(24.0f * D2R)) {
                float nx = dir.x * 0.82f + (headFwd[0] / hXY * dXY) * 0.18f;
                float ny = dir.y * 0.82f + (headFwd[1] / hXY * dXY) * 0.18f;
                float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-4f) { dir.x = (nx / nl) * dXY; dir.y = (ny / nl) * dXY; }
            }
            float hp[3] = {}, hf[3] = {}, hr[3] = {};
            void* pawn = CameraFirstPersonPawn();
            if (pawn && IKHandWorld(h, hp, hf, hr)) {
                const float gravUU = 3.6f * ws;
                const float gazePitch = atan2f(headFwd[2], hXY);
                const float throwPitch = atan2f(dir.z, dXY);
                const float cos24 = cosf(24.0f * D2R);
                const float vReach = fminf(1.3f * sp, maxSpd), vReach2 = vReach * vReach;
                float bestCosOf[2] = { cos24, cos24 };
                const PhysEntry* bestOf[2] = { nullptr, nullptr };
                for (int i = 0; i < g_physNearN; ++i) {
                    const PhysEntry& bt = g_physNear[i];
                    if ((bt.kind != kPhysEnemy && bt.kind != kPhysDestruct) || !IsLiveObject(bt.actor)) continue;
                    if (g_handGrab[0].actor == bt.actor || g_handGrab[1].actor == bt.actor) continue;
                    const Vec3f toT = { bt.bOrig.x - hp[0], bt.bOrig.y - hp[1], bt.bOrig.z - hp[2] };
                    const float tH = sqrtf(toT.x * toT.x + toT.y * toT.y);
                    if (tH < 1.4f * ws || tH * tH + toT.z * toT.z > 45.0f * 45.0f * ws * ws) continue;
                    const float cGaze = (toT.x * headFwd[0] + toT.y * headFwd[1]) / (tH * hXY);
                    if (cGaze < cosf(18.0f * D2R)) continue;
                    const float tPitch = atan2f(toT.z, tH);
                    if (fabsf(gazePitch - tPitch) > 35.0f * D2R) continue;
                    const float rel = throwPitch - tPitch;
                    if (rel < -20.0f * D2R || rel > 60.0f * D2R) continue;
                    if (vReach2 * vReach2 - gravUU * (gravUU * tH * tH + 2.0f * toT.z * vReach2) < 0.0f) continue;
                    const float cH = (toT.x * dir.x + toT.y * dir.y) / (tH * dXY);
                    const int k = bt.kind == kPhysEnemy ? 0 : 1;
                    if (cH <= bestCosOf[k]) continue;
                    const float tgt[3] = { bt.bOrig.x, bt.bOrig.y, bt.bOrig.z };
                    if (!WorldLineClear(pawn, hp, tgt, 0x2286)) continue;
                    bestCosOf[k] = cH; bestOf[k] = &bt;
                }
                const int bk = bestOf[0] ? 0 : 1;
                if (const PhysEntry* best = bestOf[bk]) {
                    const Vec3f toT = { best->bOrig.x - hp[0], best->bOrig.y - hp[1], best->bOrig.z - hp[2] };
                    const float tH = sqrtf(toT.x * toT.x + toT.y * toT.y);
                    const float spd0 = sp;
                    float hx = (dir.x / dXY) * 0.72f + (toT.x / tH) * 0.28f;
                    float hy = (dir.y / dXY) * 0.72f + (toT.y / tH) * 0.28f;
                    const float hl = sqrtf(hx * hx + hy * hy);
                    if (hl > 1e-4f) { hx /= hl; hy /= hl; } else { hx = toT.x / tH; hy = toT.y / tH; }
                    float e = throwPitch;
                    const float V2 = sp * sp;
                    const float disc = V2 * V2 - gravUU * (gravUU * tH * tH + 2.0f * toT.z * V2);
                    if (disc >= 0.0f) {
                        const float sq = sqrtf(disc);
                        const float eLo = atanf((V2 - sq) / (gravUU * tH)), eHi = atanf((V2 + sq) / (gravUU * tH));
                        const float eArc = fabsf(eLo - throwPitch) <= fabsf(eHi - throwPitch) ? eLo : eHi;
                        e = throwPitch + 0.28f * (eArc - throwPitch);
                    }
                    const float ce = cosf(e), se = sinf(e);
                    const float den = 2.0f * ce * ce * (tH * (se / fmaxf(ce, 1e-3f)) - toT.z);
                    const float need = den > 1e-3f ? sqrtf(gravUU * tH * tH / den) : 0.0f;
                    if (need > 0.6f * sp && need < 1.6f * sp) sp = fminf(sp + 0.5f * (need - sp), maxSpd);
                    outLin = { hx * ce * sp, hy * ce * sp, se * sp };
                    Log("pullphys: throw assist -> %s %08X (%.1f ws out, spd %.0f -> %.0f uu/s)",
                        best->kind == kPhysEnemy ? "enemy" : "destruct", (unsigned)best->actor, tH / ws, spd0, sp);
                }
            }
        }
    }
    // Angular velocity from forward-vector rotation
    Vec3 cx = { a.fwd.y * b.fwd.z - a.fwd.z * b.fwd.y,
                a.fwd.z * b.fwd.x - a.fwd.x * b.fwd.z,
                a.fwd.x * b.fwd.y - a.fwd.y * b.fwd.x };
    outAng = { (float)(cx.x / dt), (float)(cx.y / dt), (float)(cx.z / dt) };
    float asp = sqrtf(outAng.x * outAng.x + outAng.y * outAng.y + outAng.z * outAng.z);
    if (asp > 3.5f) { float s = 3.5f / asp; outAng.x *= s; outAng.y *= s; outAng.z *= s; }
}

PickupProp* FindPickupProp(uintptr_t actor)
{
    for (int i = 0; i < kMaxPickupProps; ++i)
        if (g_pickupProps[i].actor == actor) return &g_pickupProps[i];
    return nullptr;
}

static uint32_t Fnv1aAscii(const char* s)
{
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        h ^= (uint32_t)tolower(*p);
        h *= 16777619u;
    }
    return h;
}

static void ComputePropIds(uintptr_t actor, uint32_t& outPropId, uint32_t& outClassHash)
{
    outPropId = 0;
    outClassHash = 0;
    if (!actor || !IsLiveObject(actor)) return;
    char an[160] = "", cn[128] = "";
    if (!ObjName(actor, an, sizeof an)) return;
    uintptr_t cls = ObjClass(actor);
    if (cls) ObjName(cls, cn, sizeof cn);
    outClassHash = Fnv1aAscii(cn);
    outPropId = (Fnv1aAscii(an) ^ (outClassHash * 16777619u)) | 1u;
}

static void PublishPropState(uintptr_t actor, uint8_t state, const Vec3f& home, const Vec3f& pos,
                             const Vec3f& vel, const int* rotOpt, uint8_t flags, bool important)
{
    if (!EngineReady() || !actor || !EngineIsMultiplayer(actor)) return;
    uint32_t pid = 0, chash = 0;
    ComputePropIds(actor, pid, chash);
    if (!pid) return;
    VrNetPropPkt pkt = {};
    pkt.magic = kVrPropMagic;
    pkt.version = 1;
    pkt.state = state;
    pkt.propId = pid;
    pkt.classHash = chash;
    pkt.home[0] = home.x; pkt.home[1] = home.y; pkt.home[2] = home.z;
    pkt.pos[0] = pos.x; pkt.pos[1] = pos.y; pkt.pos[2] = pos.z;
    pkt.vel[0] = vel.x; pkt.vel[1] = vel.y; pkt.vel[2] = vel.z;
    int rotTmp[3] = {};
    const int* rp = rotOpt;
    if (!rp) { ReadMem(actor + kActorRotation, rotTmp, 12); rp = rotTmp; }
    for (int k = 0; k < 3; ++k) pkt.rot[k] = (int16_t)(rp[k] & 0xFFFF);
    pkt.flags = flags;
    NetPublishLocalProp(pkt, important);
}

void ReleasePickupProp(PickupProp& pp, bool moveHome)
{
    if (pp.actor && SameActor(pp.actor, pp.cls, pp.name0)) {
        if (pp.hasSavedRate)
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotationRate), pp.savedRate, 12, nullptr);
        if (moveHome && pp.factory) MoveActor((uint8_t*)pp.actor, pp.home, true);
        PublishPropState(pp.actor, kVrPropReset, pp.home, pp.factory ? pp.home : pp.pos, {}, pp.rot,
                         pp.factory ? kVrPropFactory : 0, true);
    }
    pp = {};
}

void Scan(bool log)
{
    int n = 0;
    uint8_t* world = *(uint8_t**)kGWorld;
    uint8_t** levels = world ? *(uint8_t***)(world + kWorldLevels) : nullptr;
    int levelCount = world ? *(int*)(world + kWorldLevels + 4) : 0;
    for (int l = 0; levels && l < levelCount && l < 64; l++) {
        uint8_t* level = levels[l];
        if (!level) continue;
        uint8_t** actors = *(uint8_t***)(level + kLevelActors);
        int count = *(int*)(level + kLevelActors + 4);
        for (int i = 0; actors && i < count && i < 20000 && n < 64; i++) {
            uint8_t* a = actors[i];
            if (!a) continue;
            const wchar_t* name = NameOf(*(unsigned*)(a + 4));
            if (!name || (!wcsstr(name, L"Pickup") && !wcsstr(name, L"Dropped"))) continue;
            bool factory = wcsstr(name, L"Factory") != nullptr;
            if (factory && !PickupShown(a) && !(g_fly.actor == a)) continue;
            Pickup& p = g_list[n++];
            p.actor = a;
            p.loc = *(Vec3f*)(a + kActorLocation);
            Vec3f off = DrawnOffset(a);
            p.aim = { p.loc.x + off.x, p.loc.y + off.y, p.loc.z + off.z };
            p.factory = factory;
            p.weapon = wcsstr(name, L"Weapon") != nullptr;
            if (log) Log("pull: %ls %p at %.0f %.0f %.0f", name, a, p.loc.x, p.loc.y, p.loc.z);
        }
    }
    g_count = n;
    if (log) Log("pull: %d pickups in %d levels", n, levelCount);
}

void ScanPhysNear(uintptr_t pawn, float ws, bool log)
{
    g_physNearN = 0;
    if (!EngineReady() || !pawn) return;
    Vec3f me = {};
    if (!ReadActorLocation((void*)pawn, me)) return;
    const float maxR = fmaxf(6.0f * ws, 900.0f);
    const float maxR2 = maxR * maxR;
    uint8_t* world = *(uint8_t**)kGWorld;
    uint8_t** levels = world ? *(uint8_t***)(world + kWorldLevels) : nullptr;
    int levelCount = world ? *(int*)(world + kWorldLevels + 4) : 0;
    uint8_t* pLevel = world ? *(uint8_t**)(world + 0x40) : nullptr;
    int myTeam = EnginePawnTeamId(pawn);

    uint8_t* scanLevels[65] = {};
    int scanN = 0;
    bool seenP = false;
    for (int l = 0; levels && l < levelCount && scanN < 64; ++l) {
        if (!levels[l]) continue;
        scanLevels[scanN++] = levels[l];
        if (levels[l] == pLevel) seenP = true;
    }
    if (pLevel && !seenP && scanN < 65) scanLevels[scanN++] = pLevel;

    for (int l = 0; l < scanN; ++l) {
        uint8_t* level = scanLevels[l];
        if (!level) continue;
        uint8_t** actors = *(uint8_t***)(level + kLevelActors);
        int count = *(int*)(level + kLevelActors + 4);
        for (int i = 0; actors && i < count && i < 50000 && g_physNearN < kMaxPhysNear; ++i) {
            uintptr_t a = (uintptr_t)actors[i];
            if (!a || a == pawn || !IsLiveObject(a)) continue;
            uint32_t f1 = ReadU32(a + kActorFlags1);
            char cn[96] = {};
            if (!ObjName(ObjClass(a), cn, sizeof cn)) continue;
            const bool isKActor = strstr(cn, "KActor") != nullptr;
            if (f1 & 1u) {
                if (log && isKActor) Log("pullphys: skip KActor %08X (%s) flags1=%08X (bStatic)", (unsigned)a, cn, f1);
                continue;   // skip bStatic
            }
            Vec3f loc = {};
            if (!ReadMem(a + kActorLocation, &loc, 12)) continue;
            float dx = loc.x - me.x, dy = loc.y - me.y, dz = loc.z - me.z;
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > maxR2) {
                if (log && isKActor) {
                    Log("pullphys: skip KActor %08X (%s) dist=%.0f > %.0f loc=(%.0f,%.0f,%.0f) me=(%.0f,%.0f,%.0f)",
                        (unsigned)a, cn, sqrtf(d2), maxR, loc.x, loc.y, loc.z, me.x, me.y, me.z);
                }
                continue;
            }
            if (strstr(cn, "Pickup") || strstr(cn, "Weapon") || strstr(cn, "Volume") ||
                strstr(cn, "Trigger") || strstr(cn, "Camera") || strstr(cn, "Controller")) continue;

            PhysKind kind = kPhysNone;
            uintptr_t rbComp = 0;
            if (strstr(cn, "Pawn")) {
                float hp = 0.0f;
                EngineReadPawnHealth(a, hp);
                if (hp <= 0.0f) {
                    rbComp = FindActorRBComp(a);
                    if (rbComp) kind = kPhysRagdoll;
                } else {
                    int ot = EnginePawnTeamId(a);
                    bool friendly = false;
                    if (myTeam >= 0 && ot >= 0) friendly = (myTeam == ot);
                    else if (strstr(cn, "Player")) friendly = !(EngineIsMultiplayer(pawn) && EngineIsPvpFreeForAll(pawn));
                    if (!friendly) kind = kPhysEnemy;
                }
            } else if (isKActor || strstr(cn, "SpawnedChunk") || strstr(cn, "FracturedStaticMeshPart") ||
                       strstr(cn, "TnThrowable") || strstr(cn, "RigidBody") || strstr(cn, "RB_") || strstr(cn, "KAsset")) {
                rbComp = FindActorRBComp(a);
                bool dyn = rbComp && EngineRBIsDynamic(rbComp);
                if (dyn) kind = kPhysChunk;
                else if (log && isKActor) {
                    Log("pullphys: skip KActor %08X (%s) flags1=%08X dist=%.0f rb=%08X dyn=%d",
                        (unsigned)a, cn, f1, sqrtf(d2), (unsigned)rbComp, dyn ? 1 : 0);
                }
            } else if (strstr(cn, "Destruct") || strstr(cn, "FracturedStaticMeshActor")) {
                kind = kPhysDestruct;
            }
            if (kind == kPhysNone) continue;
            Vec3f bO = loc, bE = { 24, 24, 24 }; float bR = 32.0f;
            ActorBounds(a, bO, bE, bR);
            g_physNear[g_physNearN++] = { a, rbComp, kind, loc, bO, bE, bR };
            if (log) Log("pullphys: near [%d] %08X %-26s dist=%.0f rb=%08X",
                         (int)kind, (unsigned)a, cn, sqrtf(d2), (unsigned)rbComp);
        }
    }
    // Guarantee every live enemy Pawn (Robot or Vehicle form) is included via WorldInfo.PawnList
    {
        static int oWi = -2, oPawnList = -2, oNextPawn = -2, oDel = -2;
        static uint32_t mDel = 0;
        if (oWi == -2) {
            oWi = PropOffset("Engine.Actor.WorldInfo");
            oPawnList = PropOffset("Engine.WorldInfo.PawnList");
            oNextPawn = PropOffset("Engine.Pawn.NextPawn");
            oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
        }
        uintptr_t wi = (oWi >= 0) ? ReadU32(pawn + oWi) : 0;
        if (wi && IsLiveObject(wi) && oPawnList >= 0 && oNextPawn >= 0) {
            int guard = 0;
            for (uintptr_t p = ReadU32(wi + oPawnList); p && guard < 256 && g_physNearN < kMaxPhysNear; p = ReadU32(p + oNextPawn), ++guard) {
                if (p == pawn || !IsLiveObject(p)) continue;
                if (oDel >= 0 && mDel && (ReadU32(p + oDel) & mDel)) continue;
                bool dup = false;
                for (int k = 0; k < g_physNearN; ++k) if (g_physNear[k].actor == p) { dup = true; break; }
                if (dup) continue;
                Vec3f loc = {};
                if (!ReadMem(p + kActorLocation, &loc, 12)) continue;
                float dx = loc.x - me.x, dy = loc.y - me.y, dz = loc.z - me.z;
                if (dx * dx + dy * dy + dz * dz > maxR2) continue;
                float hp = 0.0f;
                EngineReadPawnHealth(p, hp);
                if (hp <= 0.0f) continue;
                int ot = EnginePawnTeamId(p);
                bool friendly = (myTeam >= 0 && ot >= 0) ? (myTeam == ot) : false;
                if (friendly) continue;
                Vec3f bO = loc, bE = { 60, 60, 60 }; float bR = 80.0f;
                ActorBounds(p, bO, bE, bR);
                g_physNear[g_physNearN++] = { p, FindActorRBComp(p), kPhysEnemy, loc, bO, bE, bR };
            }
        }
    }
    if (log) Log("pullphys: scanned %d nearby physical/destructible/enemy actors (levels=%d)", g_physNearN, scanN);
}

bool Listed(uint8_t* a)
{
    for (int i = 0; i < g_count; i++) if (g_list[i].actor == a) return true;
    return false;
}

void ApplyThrownImpactDamage(uintptr_t pawn, uintptr_t target, const float hitPos[3], const Vec3f& vel, float dmg)
{
    if (!EngineReady() || EngineIsNetworkClient(pawn) || !target || !IsLiveObject(target)) return;
    void* pc = GamePlayerController();
    if (!pc) return;
    static uintptr_t s_dt = 0;
    if (!s_dt) { s_dt = FindObject("TransGame.TnDamageTypeMelee"); if (!s_dt) s_dt = FindObject("Engine.DamageType"); }
    float sp = sqrtf(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
    float mom[3] = { sp > 1.0f ? vel.x / sp * 45000.0f : 0.0f,
                     sp > 1.0f ? vel.y / sp * 45000.0f : 0.0f,
                     fmaxf(sp > 1.0f ? vel.z / sp * 45000.0f : 0.0f, 18000.0f) };
    uintptr_t hcomp = ReadU32(target + 0x15C);
    if (EngineTakeDamage(target, (uintptr_t)pc, pawn, hcomp, hitPos, mom, dmg, s_dt)) {
        VRHapticHit();
        Log("pullphys: thrown impact dealt %.0f dmg to %08X (speed=%.0f)", dmg, (unsigned)target, sp);
    }
}

void StartFlight(int i)
{
    const Pickup& p = g_list[i];
    PickupProp* existing = FindPickupProp((uintptr_t)p.actor);
    g_fly = {};
    g_fly.actor = p.actor;
    g_fly.from = *(Vec3f*)(p.actor + kActorLocation);
    g_fly.home = existing ? existing->home : g_fly.from;
    g_fly.factory = p.factory;
    g_fly.weapon = p.weapon;
    g_fly.hand = g_hand;
    g_fly.drawn = DrawnOffset(p.actor);
    if (existing) *existing = {};   // ownership returns cleanly to g_fly
    g_target = nullptr;
    VRHaptic(g_hand < 0 ? 0 : g_hand, 0.6f, 0.08f);
    Log("pull: pulling %p (%s) to hand %d, drawn %.0f %.0f %.0f from its base", p.actor, p.factory ? "factory" : "dropped",
        g_hand, g_fly.drawn.x, g_fly.drawn.y, g_fly.drawn.z);
}

void PromoteFlightToPickupProp(const Flight& f, uint8_t* pawn, DWORD now)
{
    int slot = -1;
    for (int i = 0; i < kMaxPickupProps; ++i) if (g_pickupProps[i].actor == (uintptr_t)f.actor) { slot = i; break; }
    if (slot < 0) for (int i = 0; i < kMaxPickupProps; ++i) if (!g_pickupProps[i].actor) { slot = i; break; }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < kMaxPickupProps; ++i)
            if (g_pickupProps[i].frozen || g_pickupProps[i].stateAt < g_pickupProps[slot].stateAt) slot = i;
        ReleasePickupProp(g_pickupProps[slot], true);
    }
    PickupProp& pp = g_pickupProps[slot];
    pp = {};
    pp.actor = (uintptr_t)f.actor;
    pp.cls = ObjClass(pp.actor);
    pp.name0 = ReadU32(pp.actor + 4);
    pp.factory = f.factory;
    pp.home = f.home;
    float r = 18.0f;
    pp.drawn = DrawnOffset(f.actor, &r, &pp.halfExt);
    pp.hand = (f.hand == 0 || f.hand == 1) ? f.hand : 0;
    pp.held = VRAnyGripHeld(pp.hand);
    pp.pos = *(Vec3f*)(f.actor + kActorLocation);
    float hp[3], hf[3], hr[3];
    if (IKHandWorld(pp.hand, hp, hf, hr))
        pp.pos = { hp[0] + hf[0] * 10.0f - pp.drawn.x, hp[1] + hf[1] * 10.0f - pp.drawn.y, hp[2] + hf[2] * 10.0f - pp.drawn.z };
    ReadMem(pp.actor + kActorRotation, pp.rot, 12);
    if (ReadMem(pp.actor + kActorRotationRate, pp.savedRate, 12)) {
        pp.hasSavedRate = true;
        int zRot[3] = { 0, 0, 0 };
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotationRate), zRot, 12, nullptr);
    }
    pp.vel = { 0, 0, -40.0f };
    pp.angVel = { 0.0f, 0.0f, 0.0f };
    pp.stateAt = now;
    pp.retryAt = now;
    pp.lastNetPub = now;
    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotation), pp.rot, 12, nullptr);
    MoveActor(f.actor, pp.pos, true);
    PublishPropState(pp.actor, pp.held ? kVrPropHeld : kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                     (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
    (void)pawn;
    Log("pull: full HP/ammo -> pickup %08X became physical prop (%s in hand %d)",
        (unsigned)pp.actor, pp.held ? "held" : "dropping", pp.hand);
}

void UpdatePickupProps(uint8_t* pawn, float dt, DWORD now)
{
    static bool s_prevGrip[2] = {};
    bool gripNow[2] = { VRAnyGripHeld(0), VRAnyGripHeld(1) };
    bool gripEdge[2] = { gripNow[0] && !s_prevGrip[0], gripNow[1] && !s_prevGrip[1] };
    s_prevGrip[0] = gripNow[0];
    s_prevGrip[1] = gripNow[1];
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);

    // Close-range re-grab from floor & Left<->Right hand transfer
    for (int h = 0; h < 2; ++h) {
        if (!gripEdge[h] || g_handGrab[h].actor || g_handGrab[h].isRipCatch) continue;
        if (h == 1 && !VRRightEmpty()) continue;
        float hp[3], hf[3], hr[3];
        if (!IKHandWorld(h, hp, hf, hr)) continue;
        int best = -1;
        float bestD2 = (0.28f * ws) * (0.28f * ws);
        for (int i = 0; i < kMaxPickupProps; ++i) {
            const auto& pp = g_pickupProps[i];
            if (!pp.actor || (pp.held && pp.hand == h) || !SameActor(pp.actor, pp.cls, pp.name0)) continue;
            if (pp.factory && !PickupShown((uint8_t*)pp.actor)) continue;
            float dx = pp.pos.x + pp.drawn.x - hp[0], dy = pp.pos.y + pp.drawn.y - hp[1], dz = pp.pos.z + pp.drawn.z - hp[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < bestD2) { bestD2 = d2; best = i; }
        }
        if (best >= 0) {
            auto& pp = g_pickupProps[best];
            bool wasXfer = pp.held && pp.hand != h;
            int oldH = pp.hand;
            pp.held = true; pp.frozen = false; pp.grounded = false; pp.stationarySec = 0.0f;
            pp.hand = h; pp.stateAt = now; pp.retryAt = 0;
            VRHaptic(h, 0.34f, 0.035f);
            if (wasXfer) VRHaptic(oldH, 0.20f, 0.025f);
            Log("pull: %s physical pickup %08X to hand %d", wasXfer ? "transferred" : "picked up", (unsigned)pp.actor, h);
        }
    }

    const float grav = 3.6f * ws;
    for (int i = 0; i < kMaxPickupProps; ++i) {
        PickupProp& pp = g_pickupProps[i];
        if (!pp.actor) continue;
        if (!SameActor(pp.actor, pp.cls, pp.name0) || (pp.factory && !PickupShown((uint8_t*)pp.actor))) {
            ReleasePickupProp(pp, true);
            continue;
        }
        if (pp.frozen) {
            if (now - pp.lastNetPub >= 2500) {
                pp.lastNetPub = now;
                PublishPropState(pp.actor, kVrPropSettled, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
            }
            continue;
        }
        const float propR = fminf(fmaxf(pp.halfExt.z, 12.0f), 42.0f);

        if (pp.held) {
            if (!gripNow[pp.hand]) {
                pp.held = false; pp.grounded = false; pp.stationarySec = 0.0f;
                ComputeThrowVel(pp.hand, pp.vel, pp.angVel);
                float aSp = sqrtf(pp.angVel.x * pp.angVel.x + pp.angVel.y * pp.angVel.y + pp.angVel.z * pp.angVel.z);
                if (aSp > 3.5f) { float s = 3.5f / aSp; pp.angVel = { pp.angVel.x * s, pp.angVel.y * s, pp.angVel.z * s }; }
                pp.bounces = 0; pp.stateAt = now; pp.lastNetPub = now;
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
                VRHaptic(pp.hand, 0.28f, 0.035f);
                VRSound(kSndThrow);
                Log("pull: threw physical pickup %08X (vel %.0f %.0f %.0f)", (unsigned)pp.actor, pp.vel.x, pp.vel.y, pp.vel.z);
                continue;
            }
            float hp[3], hf[3], hr[3];
            if (IKHandWorld(pp.hand, hp, hf, hr)) {
                Vec3f palm = { hp[0] + hf[0] * 10.0f - pp.drawn.x, hp[1] + hf[1] * 10.0f - pp.drawn.y, hp[2] + hf[2] * 10.0f - pp.drawn.z };
                float fa[3] = { palm.x + pp.drawn.x, palm.y + pp.drawn.y, hp[2] + 0.25f * ws };
                float fb[3] = { palm.x + pp.drawn.x, palm.y + pp.drawn.y, hp[2] - 1.50f * ws };
                float fhp[3] = {}, fhn[3] = {}, fht = 1.0f; uintptr_t fha = 0;
                if (WorldHandSweep((uintptr_t)pawn, fa, fb, propR * 0.5f, fhp, fhn, &fht, &fha) && fha != pp.actor && fha != (uintptr_t)pawn && fhn[2] > 0.45f) {
                    float minZ = fhp[2] + propR + 2.0f - pp.drawn.z;
                    if (palm.z < minZ) palm.z = minZ;
                }
                pp.pos = palm;
                MoveActor((uint8_t*)pp.actor, pp.pos, true);
                PublishPropState(pp.actor, kVrPropHeld, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
                if (now - pp.retryAt >= 1200) {
                    Vec3f to = {};
                    if (ReadActorLocation(pawn, to)) {
                        float d2 = (pp.pos.x + pp.drawn.x - to.x) * (pp.pos.x + pp.drawn.x - to.x) +
                                   (pp.pos.y + pp.drawn.y - to.y) * (pp.pos.y + pp.drawn.y - to.y) +
                                   (pp.pos.z + pp.drawn.z - to.z) * (pp.pos.z + pp.drawn.z - to.z);
                        if (d2 < (0.42f * ws) * (0.42f * ws) || CameraHealthFraction() < 0.99f) {
                            pp.retryAt = now;
                            MoveActor((uint8_t*)pp.actor, to, true);
                            MoveActor(pawn, to, false);
                            if (SameActor(pp.actor, pp.cls, pp.name0) && (!pp.factory || PickupShown((uint8_t*)pp.actor)))
                                MoveActor((uint8_t*)pp.actor, pp.pos, true);
                        }
                    }
                }
            }
            continue;
        }

        if (dt <= 0.0005f) continue;
        if (pp.hasSavedRate) {
            int zRot[3] = { 0, 0, 0 };
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotationRate), zRot, 12, nullptr);
        }
        if (!pp.grounded || pp.vel.z > 5.0f) pp.vel.z -= grav * dt;
        float rem = 1.0f;
        bool stepFloor = false;
        for (int it = 0; it < 3 && rem > 1e-4f; ++it) {
            float subDt = dt * rem;
            Vec3f next = { pp.pos.x + pp.vel.x * subDt, pp.pos.y + pp.vel.y * subDt, pp.pos.z + pp.vel.z * subDt };
            float pa[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            float pb[3] = { next.x + pp.drawn.x, next.y + pp.drawn.y, next.z + pp.drawn.z };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
            bool hit = WorldHandSweep((uintptr_t)pawn, pa, pb, propR, hp, hn, &ht, &ha) && ha != pp.actor && ha != (uintptr_t)pawn;
            if (!hit) { pp.pos = next; break; }
            float preSpd = sqrtf(pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z);
            float nl = sqrtf(hn[0] * hn[0] + hn[1] * hn[1] + hn[2] * hn[2]);
            if (nl < 0.1f) { hn[0] = 0; hn[1] = 0; hn[2] = 1; } else { hn[0] /= nl; hn[1] /= nl; hn[2] /= nl; }
            pp.pos = { pa[0] + (pb[0] - pa[0]) * ht + hn[0] * 1.5f - pp.drawn.x,
                       pa[1] + (pb[1] - pa[1]) * ht + hn[1] * 1.5f - pp.drawn.y,
                       pa[2] + (pb[2] - pa[2]) * ht + hn[2] * 1.5f - pp.drawn.z };
            if (pp.bounces == 0 && preSpd > 450.0f && ha) {
                for (int k = 0; k < g_physNearN; ++k) {
                    if (g_physNear[k].actor == ha && (g_physNear[k].kind == kPhysEnemy || g_physNear[k].kind == kPhysDestruct)) {
                        ApplyThrownImpactDamage((uintptr_t)pawn, ha, hp, pp.vel, g_physNear[k].kind == kPhysDestruct ? 280.0f : 90.0f);
                        break;
                    }
                }
            }
            if (hn[2] > 0.65f) stepFloor = true;
            float vn = pp.vel.x * hn[0] + pp.vel.y * hn[1] + pp.vel.z * hn[2];
            if (vn < 0.0f) {
                Vec3f vt = { pp.vel.x - vn * hn[0], pp.vel.y - vn * hn[1], pp.vel.z - vn * hn[2] };
                const float e = (hn[2] > 0.65f && -vn < fmaxf(1.2f * ws, 160.0f)) ? 0.0f : 0.28f;
                const float fric = (e == 0.0f) ? fmaxf(0.0f, 1.0f - 6.0f * subDt) : 0.72f;
                pp.vel = { vt.x * fric - vn * e * hn[0], vt.y * fric - vn * e * hn[1], vt.z * fric - vn * e * hn[2] };
                float angDamp = (e == 0.0f) ? 0.15f : 0.45f;
                pp.angVel = { pp.angVel.x * angDamp, pp.angVel.y * angDamp, pp.angVel.z * angDamp };
            }
            pp.bounces++;
            rem *= (1.0f - ht);
        }
        // Downward floor probe & explicit anti-sink surface clamp
        {
            float fa[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z + 20.0f };
            float fb[3] = { fa[0], fa[1], fa[2] - 20.0f - propR - 6.0f };
            float fp[3] = {}, fn[3] = {}, ft = 1.0f; uintptr_t fA = 0;
            bool ph = WorldHandSweep((uintptr_t)pawn, fa, fb, propR * 0.55f, fp, fn, &ft, &fA) && fA != pp.actor && fA != (uintptr_t)pawn && fn[2] > 0.55f;
            if (ph) {
                float minPosZ = fp[2] + propR + 1.5f - pp.drawn.z;
                if (pp.pos.z < minPosZ) pp.pos.z = minPosZ;
            }
            pp.grounded = stepFloor || ph;
            if (pp.grounded) {
                if (pp.vel.z <= 0.0f) pp.vel.z = 0.0f;
                float sd = fmaxf(0.0f, 1.0f - 7.5f * dt);
                pp.vel.x *= sd; pp.vel.y *= sd;
                float ad = fmaxf(0.0f, 1.0f - 10.0f * dt);
                pp.angVel = { pp.angVel.x * ad, pp.angVel.y * ad, pp.angVel.z * ad };
                float rightK = fminf(dt * 8.0f, 1.0f);
                pp.rot[0] = ((int)((short)(uint16_t)pp.rot[0] * (1.0f - rightK))) & 0xFFFF;
                pp.rot[2] = ((int)((short)(uint16_t)pp.rot[2] * (1.0f - rightK))) & 0xFFFF;
            }
        }
        float linSpd = sqrtf(pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z);
        if (!pp.grounded && (fabsf(pp.angVel.x) + fabsf(pp.angVel.y) + fabsf(pp.angVel.z) > 0.05f)) {
            const float r2u = 65536.0f / 6.2831853f;
            pp.rot[0] = (pp.rot[0] + (int)(pp.angVel.y * dt * r2u)) & 0xFFFF;
            pp.rot[1] = (pp.rot[1] + (int)(pp.angVel.z * dt * r2u)) & 0xFFFF;
            pp.rot[2] = (pp.rot[2] + (int)(pp.angVel.x * dt * r2u)) & 0xFFFF;
        }
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotation), pp.rot, 12, nullptr);
        MoveActor((uint8_t*)pp.actor, pp.pos, true);

        if (pp.grounded && linSpd < 18.0f) {
            pp.stationarySec += dt;
            if (pp.stationarySec >= 1.25f) {
                pp.frozen = true; pp.vel = {}; pp.angVel = {}; pp.lastNetPub = now;
                PublishPropState(pp.actor, kVrPropSettled, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
                Log("pull: physical pickup %08X settled on floor at %.0f %.0f %.0f", (unsigned)pp.actor, pp.pos.x, pp.pos.y, pp.pos.z);
            } else {
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
            }
        } else {
            pp.stationarySec = 0.0f;
            if (now - pp.stateAt >= 6000) {
                float sa[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z + 20.0f };
                float sb[3] = { sa[0], sa[1], sa[2] - 8.0f * ws };
                float sp[3] = {}, sn[3] = {}, st = 1.0f; uintptr_t sA = 0;
                if (!pp.grounded && WorldHandSweep((uintptr_t)pawn, sa, sb, propR * 0.55f, sp, sn, &st, &sA) && sA != pp.actor && sA != (uintptr_t)pawn && sn[2] > 0.55f) {
                    pp.pos.z = sp[2] + propR + 1.5f - pp.drawn.z;
                    pp.rot[0] = 0; pp.rot[2] = 0;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pp.actor + kActorRotation), pp.rot, 12, nullptr);
                    MoveActor((uint8_t*)pp.actor, pp.pos, true);
                    pp.grounded = true; pp.frozen = true; pp.vel = {}; pp.angVel = {}; pp.lastNetPub = now;
                    PublishPropState(pp.actor, kVrPropSettled, pp.home, pp.pos, {}, pp.rot,
                                     (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
                    Log("pull: physical pickup %08X snapped to floor at %.0f %.0f %.0f", (unsigned)pp.actor, pp.pos.x, pp.pos.y, pp.pos.z);
                } else {
                    ReleasePickupProp(pp, true);
                }
            } else {
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
            }
        }
    }
}

void UpdatePhysGrabsAndThrows(uintptr_t pawn, float ws, float dt, DWORD now)
{
    if (!EngineReady() || EngineIsNetworkClient(pawn)) {
        g_handGrab[0] = {}; g_handGrab[1] = {};
        return;
    }
    if (now - g_physScanAt >= 200) {
        g_physScanAt = now;
        ScanPhysNear(pawn, ws, false);
    }

    static bool s_prevGrip[2] = {};
    for (int h = 0; h < 2; ++h) {
        bool canUseHand = (h == 0) ? (!VRTwoHanded() && GrenadeHand() != 0 && WeaponsMeleeHeld() != 0)
                                   : (VRRightEmpty() && GrenadeHand() != 1 && WeaponsMeleeHeld() != 1);
        bool gripHeld = canUseHand && VRAnyGripHeld(h);
        bool gripEdge = gripHeld && !s_prevGrip[h];
        s_prevGrip[h] = gripHeld;
        HandPropGrab& gr = g_handGrab[h];

        float hp[3], hf[3], hr[3];
        bool haveHand = IKHandWorld(h, hp, hf, hr);
        Mat3 hrot = haveHand ? HandFrameFromFwd(hf) : Mat3{};
        Vec3f hpos = { hp[0], hp[1], hp[2] };

        auto attachObj = [&](const PhysEntry& e) {
            gr = {};
            gr.actor = e.actor;
            gr.cls = ObjClass(e.actor);
            gr.name0 = ReadU32(e.actor + 4);
            gr.rbComp = e.rbComp ? e.rbComp : FindActorRBComp(e.actor);
            gr.kind = e.kind;
            gr.halfExt = e.bExt;
            gr.boundsOff = { e.bOrig.x - e.loc.x, e.bOrig.y - e.loc.y, e.bOrig.z - e.loc.z };
            gr.grabAt = now;
            Mat3 hInv = Transpose3(hrot);

            if (e.kind == kPhysEnemy) {
                if (BossModeTryGrabHunter(e.actor, &e.loc.x)) {
                    Vec3f relW = { e.loc.x - hp[0], e.loc.y - hp[1], e.loc.z - hp[2] };
                    Vec3 lp = Mul(hInv, Vec3{ relW.x, relW.y, relW.z });
                    gr.localPos = { lp.x, lp.y, lp.z };
                    gr.rbComp = 0;
                    VRHaptic(h, 0.70f, 0.08f);
                    return;
                }
                gr = {};
                return;
            }
            if (e.kind == kPhysRagdoll && gr.rbComp) {
                uint32_t bFN = 0; float bW[3] = {}, bQ[4] = { 0, 0, 0, 1 }; char bNm[64] = "";
                if (EngineFindClosestRBBone(gr.rbComp, hp, bFN, bW, bQ, bNm, sizeof bNm)) {
                    gr.isRagdoll = true;
                    gr.grabBoneFN = bFN;
                    Vec3f relW = { bW[0] - hp[0], bW[1] - hp[1], bW[2] - hp[2] };
                    float rL = sqrtf(relW.x * relW.x + relW.y * relW.y + relW.z * relW.z);
                    if (rL > 0.12f * ws && rL > 1e-3f) { float s = (0.12f * ws) / rL; relW = { relW.x * s, relW.y * s, relW.z * s }; }
                    Vec3 lp = Mul(hInv, Vec3{ relW.x, relW.y, relW.z });
                    gr.localPos = { lp.x, lp.y, lp.z };
                    gr.localRot = Mul(hInv, QuatToMat3(bQ));
                    gr.hasRot = true;
                    EngineRBWake(gr.rbComp, bFN);
                    EngineRBSetGravityFactor(gr.rbComp, 0.0f, bFN);
                    VRHaptic(h, 0.45f, 0.045f);
                    Log("pullphys: hand %d grabbed ragdoll %08X bone '%s'", h, (unsigned)e.actor, bNm);
                    return;
                }
            }
            if (gr.rbComp) {
                Vec3f relW = { e.loc.x - hp[0], e.loc.y - hp[1], e.loc.z - hp[2] };
                float rL = sqrtf(relW.x * relW.x + relW.y * relW.y + relW.z * relW.z);
                float maxOff = fminf(fmaxf(e.bRad + 0.10f * ws, 0.18f * ws), 0.34f * ws);
                if (rL > maxOff && rL > 1e-3f) { float s = maxOff / rL; relW = { relW.x * s, relW.y * s, relW.z * s }; }
                Vec3 lp = Mul(hInv, Vec3{ relW.x, relW.y, relW.z });
                gr.localPos = { lp.x, lp.y, lp.z };
                gr.netHome = e.loc;
                int aRot[3] = {};
                if (ReadMem(e.actor + kActorRotation, aRot, 12)) {
                    gr.localRot = Mul(hInv, RotatorToMat(aRot[0], aRot[1], aRot[2]));
                    gr.hasRot = true;
                }
                EngineRBWake(gr.rbComp, 0);
                EngineRBSetGravityFactor(gr.rbComp, 0.0f, 0);
                PublishPropState(gr.actor, kVrPropHeld, gr.netHome, e.loc, {}, aRot, kVrPropPhysX, true);
                VRHaptic(h, 0.40f, 0.04f);
                Log("pullphys: hand %d grabbed PhysX prop %08X (rb=%08X)", h, (unsigned)e.actor, (unsigned)gr.rbComp);
            } else {
                gr = {};
            }
        };

        // Update active grab / rip-catch / strain-rip
        if (gr.isRipCatch) {
            if (!gripHeld || !haveHand || now > gr.ripCatchUntil) { gr = {}; continue; }
            ScanPhysNear(pawn, ws, false);
            int best = -1; float bestD = 1.1f * ws;
            for (int i = 0; i < g_physNearN; ++i) {
                const auto& e = g_physNear[i];
                if (e.kind != kPhysChunk || g_handGrab[1 - h].actor == e.actor) continue;
                bool old = false;
                for (int j = 0; j < gr.ripPreN; ++j) if (gr.ripPreExisting[j] == e.actor) { old = true; break; }
                if (old) continue;
                float d = PointToAABB(hpos, e.bOrig, e.bExt);
                if (d < bestD) { bestD = d; best = i; }
            }
            if (best >= 0) attachObj(g_physNear[best]);
            continue;
        }
        if (gr.actor) {
            if (gr.kind == kPhysEnemy) {
                if (!haveHand || !BossModeIsGrabbingHunterNow()) {
                    BossModeUpdateHeldHunter(hp, nullptr, false);
                    gr = {};
                    continue;
                }
                if (!gripHeld) {
                    Vec3f linV = {}, angV = {};
                    ComputeThrowVel(h, linV, angV);
                    BossModeUpdateHeldHunter(hp, &linV.x, false);
                    VRHaptic(h, 0.65f, 0.09f);
                    gr = {};
                    continue;
                }
                Vec3 offW = Mul(hrot, Vec3{ gr.localPos.x, gr.localPos.y, gr.localPos.z });
                Vec3f tgt = { hp[0] + offW.x, hp[1] + offW.y, hp[2] + offW.z };
                Vec3f pLoc = {};
                if (ReadActorLocation((void*)pawn, pLoc)) {
                    float dx = tgt.x - pLoc.x, dy = tgt.y - pLoc.y;
                    float hd = hypotf(dx, dy);
                    if (hd < 120.0f) {
                        if (hd > 1.0f) { tgt.x = pLoc.x + dx / hd * 120.0f; tgt.y = pLoc.y + dy / hd * 120.0f; }
                        else { tgt.x = pLoc.x + 120.0f; }
                    }
                }
                BossModeUpdateHeldHunter(&tgt.x, nullptr, true);
                continue;
            }
            if (!SameActor(gr.actor, gr.cls, gr.name0) || !haveHand) { gr = {}; continue; }
            if (gr.isStrainRip) {
                if (!gripHeld) { gr = {}; continue; }
                float dx = hp[0] - gr.ripAnchor.x, dy = hp[1] - gr.ripAnchor.y, dz = hp[2] - gr.ripAnchor.z;
                float pullM = sqrtf(dx * dx + dy * dy + dz * dz) / fmaxf(ws, 1.0f);
                if (now - gr.ripBuzzAt >= 70) { gr.ripBuzzAt = now; VRHaptic(h, fminf(0.14f + pullM * 2.2f, 0.75f), 0.025f); }
                if (pullM >= 0.24f) {
                    uintptr_t pre[48] = {}; int preN = 0;
                    for (int i = 0; i < g_physNearN && preN < 48; ++i)
                        if (g_physNear[i].kind == kPhysChunk) pre[preN++] = g_physNear[i].actor;
                    float rp[3] = { gr.ripHitPos.x, gr.ripHitPos.y, gr.ripHitPos.z };
                    Vec3f pVel = { dx * 8.0f, dy * 8.0f, dz * 8.0f };
                    ApplyThrownImpactDamage(pawn, gr.actor, rp, pVel, 650.0f);
                    uintptr_t srcA = gr.actor;
                    gr = {};
                    gr.isRipCatch = true; gr.ripCatchUntil = now + 500; gr.ripPreN = preN;
                    for (int j = 0; j < preN; ++j) gr.ripPreExisting[j] = pre[j];
                    VRHaptic(h, 0.75f, 0.08f);
                    Log("pullphys: snapped destructible %08X -> awaiting spawned debris chunk", (unsigned)srcA);
                }
                continue;
            }
            if (!gripHeld) {
                // Release & throw!
                Vec3f linV = {}, angV = {};
                ComputeThrowVel(h, linV, angV);
                if (gr.rbComp && IsLiveObject(gr.rbComp)) {
                    EngineRBSetGravityFactor(gr.rbComp, 1.0f, gr.grabBoneFN);
                    EngineRBWake(gr.rbComp, gr.grabBoneFN);
                    EngineRBSetLinearVelocity(gr.rbComp, &linV.x, gr.grabBoneFN);
                    EngineRBSetAngularVelocity(gr.rbComp, &angV.x, gr.grabBoneFN);
                }
                float sp = sqrtf(linV.x * linV.x + linV.y * linV.y + linV.z * linV.z);
                Vec3f curP = {};
                ReadActorLocation((void*)gr.actor, curP);
                if (!gr.isRagdoll) {
                    PublishPropState(gr.actor, sp > 220.0f ? kVrPropThrown : kVrPropSettled, gr.netHome, curP, linV, nullptr,
                                     kVrPropPhysX, true);
                }
                if (sp > 220.0f && !gr.isRagdoll) {
                    int ts = 0;
                    for (int i = 0; i < kMaxThrown; ++i)
                        if (!g_thrown[i].actor || g_thrown[i].at < g_thrown[ts].at) { ts = i; if (!g_thrown[i].actor) break; }
                    g_thrown[ts] = { gr.actor, gr.rbComp, gr.isRagdoll, gr.grabBoneFN, gr.netHome, curP, linV, gr.halfExt, sp, now, 0 };
                }
                VRHaptic(h, 0.30f, 0.035f);
                Log("pullphys: hand %d threw %08X (|v|=%.0f uu/s)", h, (unsigned)gr.actor, sp);
                gr = {};
                continue;
            }

            // Hold 1:1 in hand with anti-prop-surfing guard (never shove prop underneath player capsule!)
            Vec3 offW = Mul(hrot, Vec3{ gr.localPos.x, gr.localPos.y, gr.localPos.z });
            Vec3f tgt = { hp[0] + offW.x, hp[1] + offW.y, hp[2] + offW.z };
            Vec3f pLoc = {};
            if (ReadActorLocation((void*)pawn, pLoc)) {
                float dx = tgt.x - pLoc.x, dy = tgt.y - pLoc.y;
                float hd = hypotf(dx, dy);
                if (tgt.z < pLoc.z - 25.0f && hd < 55.0f) {
                    if (hd > 1.0f) { tgt.x = pLoc.x + dx / hd * 55.0f; tgt.y = pLoc.y + dy / hd * 55.0f; }
                    else tgt.z = pLoc.z - 25.0f;
                }
            }
            if (gr.rbComp && IsLiveObject(gr.rbComp)) {
                float zero[3] = { 0, 0, 0 };
                EngineRBWake(gr.rbComp, gr.grabBoneFN);
                EngineRBSetPosition(gr.rbComp, &tgt.x, gr.grabBoneFN);
                if (gr.hasRot) {
                    float q[4] = {};
                    Mat3ToQuat(Mul(hrot, gr.localRot), q);
                    EngineRBSetRotation(gr.rbComp, q, gr.grabBoneFN);
                }
                EngineRBSetLinearVelocity(gr.rbComp, zero, gr.grabBoneFN);
                EngineRBSetAngularVelocity(gr.rbComp, zero, gr.grabBoneFN);
                if (!gr.isRagdoll)
                    PublishPropState(gr.actor, kVrPropHeld, gr.netHome, tgt, {}, nullptr, kVrPropPhysX, false);
            }
            continue;
        }

        // Fresh close-range physical grab attempt on PhysX chunk / ragdoll / destructible (or Hunter for Destroyer Boss)
        if (gripEdge && haveHand && !g_fly.actor) {
            const bool canGrabEnemy = BossModeCanGrabHunters();
            int bestIdx = -1;
            float bestD = 0.34f * ws;
            const float enemyReach = fmaxf(0.55f * ws, 360.0f);
            int bestEnemyIdx = -1;
            float bestEnemyD = enemyReach;
            for (int i = 0; i < g_physNearN; ++i) {
                const auto& e = g_physNear[i];
                bool okKind = (e.kind == kPhysChunk || e.kind == kPhysRagdoll || e.kind == kPhysDestruct) ||
                              (canGrabEnemy && e.kind == kPhysEnemy);
                if (!okKind) continue;
                if (!IsLiveObject(e.actor)) continue;
                float dBox = PointToAABB(hpos, e.bOrig, e.bExt);
                if (e.kind == kPhysEnemy && canGrabEnemy) {
                    float dLoc = sqrtf((hpos.x - e.loc.x) * (hpos.x - e.loc.x) +
                                       (hpos.y - e.loc.y) * (hpos.y - e.loc.y) +
                                       (hpos.z - e.loc.z) * (hpos.z - e.loc.z));
                    float d = std::min(dBox, dLoc);
                    if (d < bestEnemyD) { bestEnemyD = d; bestEnemyIdx = i; }
                } else if (dBox < bestD) {
                    bestD = dBox; bestIdx = i;
                }
            }
            if (bestEnemyIdx >= 0) bestIdx = bestEnemyIdx;
            if (bestIdx >= 0) {
                const auto& e = g_physNear[bestIdx];
                if (e.kind == kPhysDestruct) {
                    gr = {};
                    gr.actor = e.actor; gr.cls = ObjClass(e.actor); gr.name0 = ReadU32(e.actor + 4);
                    gr.kind = kPhysDestruct; gr.isStrainRip = true;
                    gr.ripAnchor = hpos; gr.ripHitPos = e.bOrig; gr.grabAt = now;
                    VRHaptic(h, 0.25f, 0.03f);
                    Log("pullphys: hand %d gripped destructible %08X (pull 0.24 m to rip debris)", h, (unsigned)e.actor);
                } else {
                    attachObj(e);
                }
            }
        }
    }

    // Track thrown PhysX objects for impact damage & multiplayer sync
    for (int i = 0; i < kMaxThrown; ++i) {
        auto& th = g_thrown[i];
        if (!th.actor) continue;
        if (!IsLiveObject(th.actor)) { th = {}; continue; }
        Vec3f cur = {};
        if (!ReadActorLocation((void*)th.actor, cur)) { th = {}; continue; }
        float dx = cur.x - th.prevPos.x, dy = cur.y - th.prevPos.y, dz = cur.z - th.prevPos.z;
        float spd = dt > 0.001f ? sqrtf(dx * dx + dy * dy + dz * dz) / dt : 0.0f;
        Vec3f vNow = dt > 0.001f ? Vec3f{ dx / dt, dy / dt, dz / dt } : Vec3f{};
        if (now - th.at > 4500) {
            PublishPropState(th.actor, kVrPropSettled, th.home, cur, {}, nullptr, kVrPropPhysX, true);
            th = {};
            continue;
        }
        if (spd > 320.0f && now - th.at > 40) {
            th.stillSince = 0;
            float objR = fminf(fmaxf(fmaxf(th.halfExt.x, th.halfExt.y), th.halfExt.z), 0.35f * ws);
            bool hitDirect = false;
            for (int k = 0; k < g_physNearN; ++k) {
                const auto& e = g_physNear[k];
                if (e.actor == th.actor || (e.kind != kPhysEnemy && e.kind != kPhysDestruct)) continue;
                if (!IsLiveObject(e.actor)) continue;
                if (PointToAABB(cur, e.bOrig, e.bExt) < objR + 24.0f) {
                    float hp[3] = { cur.x, cur.y, cur.z };
                    Vec3f v = { dx / fmaxf(dt, 0.001f), dy / fmaxf(dt, 0.001f), dz / fmaxf(dt, 0.001f) };
                    float dmg = e.kind == kPhysDestruct ? 350.0f : fminf(fmaxf(spd * 0.14f, 95.0f), 320.0f);
                    ApplyThrownImpactDamage(pawn, e.actor, hp, v, dmg);
                    PublishPropState(th.actor, kVrPropSettled, th.home, cur, {}, nullptr, kVrPropPhysX, true);
                    th = {};
                    hitDirect = true;
                    break;
                }
            }
            if (!hitDirect && th.actor) {
                float pa[3] = { th.prevPos.x, th.prevPos.y, th.prevPos.z };
                float pb[3] = { cur.x, cur.y, cur.z };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f; uintptr_t ha = 0;
                if (WorldWallSweep(pawn, pa, pb, fmaxf(objR, 8.0f), hp, hn, &ht, &ha) && ha != th.actor && ha != pawn) {
                    int bestIdx = -1;
                    float bestD = 0.45f * ws;
                    Vec3f hitP = { hp[0], hp[1], hp[2] };
                    for (int k = 0; k < g_physNearN; ++k) {
                        const auto& e = g_physNear[k];
                        if (e.actor == th.actor || e.kind != kPhysEnemy || !IsLiveObject(e.actor)) continue;
                        float d = PointToAABB(hitP, e.bOrig, e.bExt);
                        if (d < bestD) { bestD = d; bestIdx = k; }
                    }
                    if (bestIdx >= 0) {
                        const auto& e = g_physNear[bestIdx];
                        Vec3f v = { dx / fmaxf(dt, 0.001f), dy / fmaxf(dt, 0.001f), dz / fmaxf(dt, 0.001f) };
                        float dmg = 0.75f * fminf(fmaxf(spd * 0.14f, 95.0f), 320.0f);
                        Log("pullphys: thrown %08X landed %.2f ws from enemy %08X -> ground splash",
                            (unsigned)th.actor, bestD / ws, (unsigned)e.actor);
                        ApplyThrownImpactDamage(pawn, e.actor, hp, v, dmg);
                    }
                    PublishPropState(th.actor, kVrPropSettled, th.home, cur, {}, nullptr, kVrPropPhysX, true);
                    th = {};
                }
            }
        } else if (spd < 25.0f && now - th.at > 250) {
            if (!th.stillSince) th.stillSince = now;
            if (now - th.stillSince > 450) {
                PublishPropState(th.actor, kVrPropSettled, th.home, cur, {}, nullptr, kVrPropPhysX, true);
                th = {};
            }
        } else {
            th.stillSince = 0;
        }
        if (th.actor) {
            PublishPropState(th.actor, kVrPropThrown, th.home, cur, vNow, nullptr, kVrPropPhysX, false);
            th.prevPos = cur;
        }
    }
}

void Fly(uint8_t* pawn, float dt, DWORD now)
{
    if (!g_fly.actor) return;
    if (!Listed(g_fly.actor) && now - g_scanAt < 100) { g_fly.actor = nullptr; return; }
    Vec3f to;
    if (!ReadActorLocation(pawn, to)) return;
    if (!g_fly.landed) {
        const bool firstStep = (g_fly.t == 0.0f);
        Vec3f prevP = *(Vec3f*)(g_fly.actor + kActorLocation);
        float hp[3], hf[3], hr[3];
        Vec3f aim = to;
        if (g_fly.hand >= 0 && IKHandWorld(g_fly.hand, hp, hf, hr))
            aim = { hp[0] + hf[0] * 10.0f - g_fly.drawn.x, hp[1] + hf[1] * 10.0f - g_fly.drawn.y, hp[2] + hf[2] * 10.0f - g_fly.drawn.z };
        float dist = sqrtf((aim.x - g_fly.from.x) * (aim.x - g_fly.from.x) + (aim.y - g_fly.from.y) * (aim.y - g_fly.from.y) +
                           (aim.z - g_fly.from.z) * (aim.z - g_fly.from.z));
        if (firstStep) g_fly.duration = 0.25f + fminf(dist / 6000.0f, 0.3f);
        if (g_fly.weapon && g_cfg.pullAutoTake && g_fly.t > 0.6f) g_interactUntil = now + 1500;
        g_fly.t = fminf(g_fly.t + dt / g_fly.duration, 1.0f);
        float t = g_fly.t, s = t * t * t * (t * (t * 6 - 15) + 10);
        float arc = t < 0.7f ? sinf(t / 0.7f * 3.14159265f) : 0.0f;
        Vec3f p = { g_fly.from.x + (aim.x - g_fly.from.x) * s, g_fly.from.y + (aim.y - g_fly.from.y) * s,
                    g_fly.from.z + (aim.z - g_fly.from.z) * s + arc * fminf(dist * 0.05f, 35.0f) };
        if (t < 1.0f) {
            MoveActor(g_fly.actor, p, true);
            Vec3f vel = dt > 0.001f ? Vec3f{ (p.x - prevP.x) / dt, (p.y - prevP.y) / dt, (p.z - prevP.z) / dt } : Vec3f{};
            PublishPropState((uintptr_t)g_fly.actor, kVrPropFly, g_fly.home, p, vel, nullptr,
                             g_fly.factory ? kVrPropFactory : 0, firstStep);
        } else {
            MoveActor(g_fly.actor, to, true);
            MoveActor(pawn, to, false);
            g_fly.landing = to;
            g_fly.landed = true;
            g_fly.landedAt = now;
            PublishPropState((uintptr_t)g_fly.actor, kVrPropFly, g_fly.home, to, {}, nullptr,
                             g_fly.factory ? kVrPropFactory : 0, false);
            VRHaptic(g_hand < 0 ? 0 : g_hand, 0.4f, 0.05f);
            if (g_fly.weapon && g_cfg.pullAutoTake) g_interactUntil = now + 1500;
        }
    } else {
        bool taken = !g_fly.factory ? !Listed(g_fly.actor) : !PickupShown(g_fly.actor);
        if (taken) {
            if (now - g_fly.landedAt < 250 && g_fly.factory) return;
            if (g_fly.factory) MoveActor(g_fly.actor, g_fly.home, true);
            PublishPropState((uintptr_t)g_fly.actor, kVrPropReset, g_fly.home, g_fly.home, {}, nullptr,
                             g_fly.factory ? kVrPropFactory : 0, true);
            Log("pull: pickup taken%s", g_fly.factory ? ", factory moved back" : "");
            g_fly.actor = nullptr;
            return;
        }
        // Not consumed after 250 ms (e.g. full HP/ammo): promote non-weapon pickups into physical throwable props!
        if (!g_fly.weapon && now - g_fly.landedAt >= 250) {
            PromoteFlightToPickupProp(g_fly, pawn, now);
            g_fly.actor = nullptr;
            return;
        }
        if (now - g_fly.landedAt < 450) return;
        if (g_fly.factory) MoveActor(g_fly.actor, g_fly.home, true);
        PublishPropState((uintptr_t)g_fly.actor, kVrPropReset, g_fly.home, g_fly.home, {}, nullptr,
                         g_fly.factory ? kVrPropFactory : 0, true);
        Log("pull: landed%s", g_fly.factory ? ", factory moved back" : "");
        g_fly.actor = nullptr;
    }
}

typedef int(__fastcall* LineCheckFn)(void* world, void* edx, void* hit, void* actor, void* unused, const Vec3f* end,
                                     const Vec3f* start, unsigned flags, const Vec3f* extent, void* a, void* b);
const uintptr_t kLineCheck = 0x1167C9B0;

bool LineClear(uint8_t* pawn, const Vec3f& from, const Vec3f& to)
{
    uint8_t* world = *(uint8_t**)kGWorld;
    if (!world) return true;
    uint8_t hit[0x60] = {};
    Vec3f ext = { 0, 0, 0 };
    return ((LineCheckFn)kLineCheck)(world, nullptr, hit, pawn, nullptr, &to, &from, 0x2286u, &ext, nullptr, nullptr) != 0;
}

int PickTarget(uint8_t* pawn, const float pos[3], const float fwd[3])
{
    float maxDist = g_cfg.pullRange * g_cfg.worldScale;
    float minCos = cosf(g_cfg.pullConeDeg * 0.01745329f);
    int best = -1;
    float bestScore = 1e9f;
    for (int i = 0; i < g_count; i++) {
        const Pickup& p = g_list[i];
        float dx = p.aim.x - pos[0], dy = p.aim.y - pos[1], dz = p.aim.z - pos[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d < 50.0f || d > maxDist) continue;
        float c = (dx * fwd[0] + dy * fwd[1] + dz * fwd[2]) / d;
        if (c < minCos) continue;
        float score = acosf(fminf(c, 1.0f)) * 500.0f + d * 0.1f;
        if (score >= bestScore) continue;
        if (g_cfg.pullTrace && !LineClear(pawn, { pos[0], pos[1], pos[2] }, p.aim)) continue;
        bestScore = score;
        best = i;
    }
    return best;
}

}   // namespace

bool MoveActorTo(void* actor, const float pos[3], bool noCheck)
{
    if (!actor || !pos) return false;
    __try { return MoveActor((uint8_t*)actor, { pos[0], pos[1], pos[2] }, noCheck); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool WorldLineClear(void* source, const float from[3], const float to[3], unsigned flags)
{
    if (!from || !to) return true;
    __try {
        uint8_t* world = *(uint8_t**)kGWorld;
        if (!world) return true;
        uint8_t hit[0x60] = {};
        Vec3f ext = { 0, 0, 0 }, a = { from[0], from[1], from[2] }, b = { to[0], to[1], to[2] };
        return ((LineCheckFn)kLineCheck)(world, nullptr, hit, source, nullptr, &b, &a, flags, &ext, nullptr, nullptr) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

bool PullHoldingProp(int hand)
{
    return (hand == 0 || hand == 1) && g_holdingFlag[hand].load(std::memory_order_relaxed);
}

void PullUpdate(void* pawnPtr)
{
    auto reset = [&]() {
        if (g_fly.actor && g_fly.factory) __try { MoveActor(g_fly.actor, g_fly.home, true); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        for (int i = 0; i < kMaxPickupProps; ++i) ReleasePickupProp(g_pickupProps[i], true);
        for (int h = 0; h < 2; ++h) {
            if (g_handGrab[h].rbComp && IsLiveObject(g_handGrab[h].rbComp))
                EngineRBSetGravityFactor(g_handGrab[h].rbComp, 1.0f, g_handGrab[h].grabBoneFN);
            g_handGrab[h] = {};
            g_holdingFlag[h].store(false, std::memory_order_relaxed);
        }
        g_fly = {};
        g_target = nullptr;
        g_points[0] = g_points[1] = false;
        g_prevValid = false;
        g_hand = -1;
        g_grabNow = 0;
    };
    if (!g_cfg.pull || !pawnPtr || IKPawnIsVehicle() || WeaponsOnTurret()) { reset(); return; }
    uint8_t* pawn = (uint8_t*)pawnPtr;
    DWORD now = GetTickCount();
    LARGE_INTEGER t;
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    QueryPerformanceCounter(&t);
    double nowSec = g_qpcFreq.QuadPart ? (double)t.QuadPart / (double)g_qpcFreq.QuadPart : now * 0.001;
    float dt = g_prevT.QuadPart && g_qpcFreq.QuadPart ? fminf((float)(t.QuadPart - g_prevT.QuadPart) / g_qpcFreq.QuadPart, 0.1f) : 0.011f;
    g_prevT = t;
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);

    // Record both hands into the QPC throwing trajectory ring buffer
    for (int h = 0; h < 2; ++h) {
        float hp[3], hf[3], hr[3];
        if (IKHandWorld(h, hp, hf, hr)) RecordHandSample(h, hp, hf, nowSec);
    }

    __try {
        if (now - g_scanAt > 300) { Scan(false); g_scanAt = now; }
        Fly(pawn, dt, now);
        UpdatePickupProps(pawn, dt, now);
        UpdatePhysGrabsAndThrows((uintptr_t)pawn, ws, dt, now);

        // Publish per-hand holding flag for vr.cpp (so holding a prop suppresses wall-climbing on that hand)
        for (int h = 0; h < 2; ++h) {
            bool hold = (g_handGrab[h].actor != 0 || g_handGrab[h].isRipCatch);
            if (!hold) {
                for (int i = 0; i < kMaxPickupProps; ++i)
                    if (g_pickupProps[i].actor && g_pickupProps[i].held && g_pickupProps[i].hand == h) { hold = true; break; }
            }
            g_holdingFlag[h].store(hold, std::memory_order_relaxed);
        }

        if (g_fly.actor) { g_points[0] = g_points[1] = false; g_grabNow = 0; return; }

        int best = -1, bestHand = -1;
        float pos[3], fwd[3], rel[3];
        bool free[2] = {
            !VRTwoHanded() && GrenadeHand() != 0 && WeaponsMeleeHeld() != 0 && !g_holdingFlag[0].load(),
            VRRightEmpty() && GrenadeHand() != 1 && WeaponsMeleeHeld() != 1 && !g_holdingFlag[1].load()
        };
        for (int h = 0; h < 2; h++) {
            int i = free[h] && IKHandWorld(h, pos, fwd, rel) ? PickTarget(pawn, pos, fwd) : -1;
            g_points[h] = i >= 0;
            if (i >= 0 && best < 0) { best = i; bestHand = h; }
        }
        int want = g_grabHand;
        if (g_grabNow && want >= 0 && want < 2 && free[want] && IKHandWorld(want, pos, fwd, rel)) {
            int i = PickTarget(pawn, pos, fwd);
            if (i >= 0) { best = i; bestHand = want; }
        }
        if (best >= 0) {
            if (g_list[best].actor != g_target) {
                VRHaptic(bestHand, 0.25f, 0.03f);
                if (g_debugAim) Log("pull: aiming at %ls (hand %d, %.1f m)", NameOf(*(unsigned*)(g_list[best].actor + 4)),
                                    bestHand, sqrtf(powf(g_list[best].aim.x - pos[0], 2) + powf(g_list[best].aim.y - pos[1], 2) +
                                                    powf(g_list[best].aim.z - pos[2], 2)) / ws);
            }
            g_target = g_list[best].actor;
            g_targetAt = now;
            g_hand = bestHand;
        } else if (now - g_targetAt > 250) {
            g_target = nullptr;
            g_hand = -1;
        }
        if (g_hand >= 0 && IKHandWorld(g_hand, pos, fwd, rel)) {
            if (g_prevValid && dt > 0.001f) {
                for (int k = 0; k < 3; k++) {
                    float v = (rel[k] - g_prevRel[k]) / dt;
                    g_vel[k] = g_vel[k] * 0.5f + v * 0.5f;
                }
            }
            memcpy(g_prevRel, rel, sizeof(rel));
            g_prevValid = true;
            float back = -(g_vel[0] * fwd[0] + g_vel[1] * fwd[1] + g_vel[2] * fwd[2]) / ws;
            bool grab = InterlockedExchange(&g_grabNow, 0) != 0;
            bool flick = g_cfg.pullSpeed > 0.0f && back > g_cfg.pullSpeed;
            if ((grab || flick) && g_target) {
                for (int i = 0; i < g_count; i++)
                    if (g_list[i].actor == g_target) { StartFlight(i); break; }
            }
        } else {
            g_prevValid = false;
            InterlockedExchange(&g_grabNow, 0);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        reset();
    }
}

bool PullGrab(int hand)
{
    if (hand < 0 || hand > 1 || !g_points[hand]) return false;
    g_grabHand = hand;
    InterlockedExchange(&g_grabNow, 1);
    return true;
}

bool PullWantInteract()
{
    return g_interactUntil && (int)(g_interactUntil - GetTickCount()) > 0;
}

bool PullMarkWorld(float centre[3], float& radius)
{
    if (!g_cfg.pullMark || !g_target || g_fly.actor || GetTickCount() - g_targetAt > 150) return false;
    __try {
        Vec3f loc;
        if (!ReadActorLocation(g_target, loc)) return false;
        Vec3f off = DrawnOffset(g_target, &radius);
        centre[0] = loc.x + off.x;
        centre[1] = loc.y + off.y;
        centre[2] = loc.z + off.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void PullDebug(int what, void* actor)
{
    if (what == 1) {
        g_debugAim = g_debugFlick = true;
        __try { Scan(true); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("pull: scan failed"); }
    } else if (what == 2) {
        __try {
            Scan(false);
            int pick = -1;
            if (actor) {
                for (int i = 0; i < g_count; i++) if (g_list[i].actor == actor) pick = i;
            } else if (void* pawn = IKPawn()) {
                Vec3f me;
                if (ReadActorLocation(pawn, me)) {
                    float best = 1e9f;
                    for (int i = 0; i < g_count; i++) {
                        float dx = g_list[i].loc.x - me.x, dy = g_list[i].loc.y - me.y, dz = g_list[i].loc.z - me.z;
                        float d = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (d < best) { best = d; pick = i; }
                    }
                }
            }
            if (pick >= 0) { g_hand = 0; StartFlight(pick); }
            else Log("pull: no pickup to pull");
        } __except (EXCEPTION_EXECUTE_HANDLER) { Log("pull: debug pull failed"); }
    }
}

void PullDebugPhys(const char* arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) ++arg;
    char cmd[32] = {};
    if (arg) sscanf_s(arg, "%31s", cmd, 32u);
    void* pawn = IKPawn();
    const float ws = fmaxf(CameraEffectiveWorldScale(), 50.0f);
    if (!cmd[0] || !_stricmp(cmd, "status")) {
        int activeProps = 0;
        for (int i = 0; i < kMaxPickupProps; ++i) if (g_pickupProps[i].actor) activeProps++;
        Log("pullphys: near=%d pickupProps=%d grabL=%08X(rag=%d) grabR=%08X(rag=%d)",
            g_physNearN, activeProps, (unsigned)g_handGrab[0].actor, g_handGrab[0].isRagdoll ? 1 : 0,
            (unsigned)g_handGrab[1].actor, g_handGrab[1].isRagdoll ? 1 : 0);
    } else if (!_stricmp(cmd, "scan")) {
        __try { ScanPhysNear((uintptr_t)pawn, ws, true); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("pullphys: scan failed"); }
    } else if (!_stricmp(cmd, "throw")) {
        for (int i = 0; i < kMaxPickupProps; ++i) {
            if (g_pickupProps[i].actor) {
                g_pickupProps[i].held = false; g_pickupProps[i].frozen = false; g_pickupProps[i].grounded = false;
                g_pickupProps[i].vel = { 650.0f, 0.0f, 380.0f };
                g_pickupProps[i].stateAt = GetTickCount();
                PublishPropState(g_pickupProps[i].actor, kVrPropThrown, g_pickupProps[i].home, g_pickupProps[i].pos,
                                 g_pickupProps[i].vel, g_pickupProps[i].rot,
                                 (g_pickupProps[i].factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
                Log("pullphys: debug-threw pickupProp %08X", (unsigned)g_pickupProps[i].actor);
                return;
            }
        }
        Log("pullphys: no active pickupProp to throw");
    }
}

namespace {

struct RemotePropBind {
    uint64_t senderId = 0;
    uint32_t propId = 0;
    uintptr_t actor = 0;
    uintptr_t cls = 0;
    uint32_t name0 = 0;
    Vec3f home = {};
    int savedRate[3] = {};
    bool hasSavedRate = false;
    bool loggedSync = false;
    bool loggedSettled = false;
    bool isFactory = false;
    uint8_t lastState = 0;
    DWORD lastSearchAt = 0;
};
constexpr int kMaxRemotePropBinds = 32;
RemotePropBind g_remotePropBinds[kMaxRemotePropBinds];
void* g_remotePropWorld = nullptr;

bool IsLocalPropOwned(uintptr_t a)
{
    if (!a) return false;
    if ((uintptr_t)g_fly.actor == a) return true;
    if (FindPickupProp(a) != nullptr) return true;
    return g_handGrab[0].actor == a || g_handGrab[1].actor == a;
}

bool IsRemotePropCandidate(uintptr_t a, bool physX)
{
    const wchar_t* wn = NameOf(*(unsigned*)(a + 4));
    if (!physX) return wn && (wcsstr(wn, L"Pickup") || wcsstr(wn, L"Dropped"));
    char cn[96] = "";
    if (!ObjName(ObjClass(a), cn, sizeof cn)) return false;
    return strstr(cn, "KActor") || strstr(cn, "SpawnedChunk") || strstr(cn, "FracturedStaticMeshPart") ||
           strstr(cn, "TnThrowable") || strstr(cn, "RigidBody") || strstr(cn, "RB_") || strstr(cn, "KAsset");
}

uintptr_t FindLocalActorForRemoteProp(const VrNetPropPkt& pkt)
{
    uint8_t* world = *(uint8_t**)kGWorld;
    uint8_t** levels = world ? *(uint8_t***)(world + kWorldLevels) : nullptr;
    int levelCount = world ? *(int*)(world + kWorldLevels + 4) : 0;
    const bool physX = (pkt.flags & kVrPropPhysX) != 0;
    uintptr_t bestClassMatch = 0;
    float bestD2 = 400.0f * 400.0f;

    for (int l = 0; levels && l < levelCount && l < 64; ++l) {
        uint8_t* level = levels[l];
        if (!level) continue;
        uint8_t** actors = *(uint8_t***)(level + kLevelActors);
        int count = *(int*)(level + kLevelActors + 4);
        for (int i = 0; actors && i < count && i < 20000; ++i) {
            uintptr_t a = (uintptr_t)actors[i];
            if (!a || !IsLiveObject(a) || IsLocalPropOwned(a)) continue;
            if (!IsRemotePropCandidate(a, physX)) continue;
            uint32_t pid = 0, ch = 0;
            ComputePropIds(a, pid, ch);
            if (pid == pkt.propId) return a;
            if (pkt.classHash && ch == pkt.classHash) {
                Vec3f loc = {};
                if (ReadActorLocation((void*)a, loc)) {
                    float dx = loc.x - pkt.home[0], dy = loc.y - pkt.home[1], dz = loc.z - pkt.home[2];
                    float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < bestD2) { bestD2 = d2; bestClassMatch = a; }
                }
            }
        }
    }
    return bestClassMatch;
}

void RestoreRemotePropBind(RemotePropBind& b, bool moveHome)
{
    if (b.actor && SameActor(b.actor, b.cls, b.name0)) {
        if (b.hasSavedRate)
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(b.actor + kActorRotationRate), b.savedRate, 12, nullptr);
        if (moveHome && b.isFactory) MoveActor((uint8_t*)b.actor, b.home, true);
        if (b.loggedSync) {
            Log("pullnet: reset remote prop %08X (id=%08X) to home %.0f %.0f %.0f",
                (unsigned)b.actor, b.propId, b.home.x, b.home.y, b.home.z);
        }
    }
    b = {};
}

}   // namespace

void PullApplyRemoteProps()
{
    __try {
        void* world = *(void**)kGWorld;
        if (world != g_remotePropWorld) {
            for (auto& b : g_remotePropBinds) b = {};
            g_remotePropWorld = world;
        }
        bool anyBound = false;
        for (const auto& b : g_remotePropBinds) if (b.senderId || b.actor) { anyBound = true; break; }
        if (!NetHasRemoteProps()) {
            if (anyBound) for (auto& b : g_remotePropBinds) RestoreRemotePropBind(b, true);
            return;
        }
        NetRemoteProp list[32];
        int nr = NetGetRemoteProps(list, 32);
        DWORD now = GetTickCount();

        // Restore any formerly bound prop whose network stream expired
        for (auto& b : g_remotePropBinds) {
            if (!b.senderId) continue;
            bool alive = false;
            for (int i = 0; i < nr; ++i) {
                if (list[i].curr.senderId == b.senderId && list[i].curr.propId == b.propId) { alive = true; break; }
            }
            if (!alive) RestoreRemotePropBind(b, true);
        }

        for (int i = 0; i < nr; ++i) {
            const NetRemoteProp& rp = list[i];
            const VrNetPropPkt& pkt = rp.curr;
            int slot = -1, freeSlot = -1;
            for (int k = 0; k < kMaxRemotePropBinds; ++k) {
                if (g_remotePropBinds[k].senderId == pkt.senderId && g_remotePropBinds[k].propId == pkt.propId) { slot = k; break; }
                if (!g_remotePropBinds[k].senderId && freeSlot < 0) freeSlot = k;
            }
            if (slot < 0) {
                if (freeSlot < 0 || pkt.state == kVrPropReset) continue;
                slot = freeSlot;
                g_remotePropBinds[slot] = {};
                g_remotePropBinds[slot].senderId = pkt.senderId;
                g_remotePropBinds[slot].propId = pkt.propId;
                g_remotePropBinds[slot].home = { pkt.home[0], pkt.home[1], pkt.home[2] };
                g_remotePropBinds[slot].isFactory = (pkt.flags & kVrPropFactory) != 0;
            }
            RemotePropBind& b = g_remotePropBinds[slot];
            if (b.actor && !SameActor(b.actor, b.cls, b.name0)) {
                b.actor = 0; b.cls = 0; b.name0 = 0; b.hasSavedRate = false;
            }
            if (!b.actor && pkt.state != kVrPropReset) {
                if (b.lastSearchAt && now - b.lastSearchAt < 500) continue;
                b.lastSearchAt = now;
                uintptr_t a = FindLocalActorForRemoteProp(pkt);
                if (!a) continue;
                b.actor = a;
                b.cls = ObjClass(a);
                b.name0 = ReadU32(a + 4);
                b.home = { pkt.home[0], pkt.home[1], pkt.home[2] };
                b.isFactory = (pkt.flags & kVrPropFactory) != 0;
            }
            if (!b.actor || IsLocalPropOwned(b.actor)) continue;

            if (pkt.state == kVrPropReset || ((pkt.flags & kVrPropFactory) && !PickupShown((uint8_t*)b.actor))) {
                RestoreRemotePropBind(b, true);
                continue;
            }

            Vec3f tgtPos = { pkt.pos[0], pkt.pos[1], pkt.pos[2] };
            if (pkt.state != kVrPropSettled && rp.currTick > rp.prevTick) {
                DWORD span = rp.currTick - rp.prevTick;
                if (span > 5 && span < 400) {
                    float alpha = std::min(std::max((float)(now - rp.currTick) / (float)span, 0.0f), 1.0f);
                    tgtPos.x = rp.prev.pos[0] + (pkt.pos[0] - rp.prev.pos[0]) * alpha;
                    tgtPos.y = rp.prev.pos[1] + (pkt.pos[1] - rp.prev.pos[1]) * alpha;
                    tgtPos.z = rp.prev.pos[2] + (pkt.pos[2] - rp.prev.pos[2]) * alpha;
                }
            }

            if (pkt.flags & kVrPropPhysX) {
                uintptr_t rbComp = FindActorRBComp(b.actor);
                if (rbComp) {
                    EngineRBWake(rbComp, 0);
                    EngineRBSetGravityFactor(rbComp, pkt.state == kVrPropHeld ? 0.0f : 1.0f, 0);
                    EngineRBSetPosition(rbComp, &tgtPos.x, 0);
                    if (pkt.state == kVrPropSettled) {
                        float z[3] = { 0, 0, 0 };
                        EngineRBSetLinearVelocity(rbComp, z, 0);
                    } else {
                        float v[3] = { pkt.vel[0], pkt.vel[1], pkt.vel[2] };
                        EngineRBSetLinearVelocity(rbComp, v, 0);
                    }
                } else {
                    MoveActor((uint8_t*)b.actor, tgtPos, true);
                }
            } else {
                if ((pkt.flags & kVrPropZeroRotRate) || pkt.state >= kVrPropHeld) {
                    if (!b.hasSavedRate && ReadMem(b.actor + kActorRotationRate, b.savedRate, 12)) b.hasSavedRate = true;
                    if (b.hasSavedRate) {
                        int zRot[3] = { 0, 0, 0 };
                        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(b.actor + kActorRotationRate), zRot, 12, nullptr);
                    }
                }
                int rot32[3] = { (int)(uint16_t)pkt.rot[0], (int)(uint16_t)pkt.rot[1], (int)(uint16_t)pkt.rot[2] };
                Vec3f curLoc = {};
                int curRot[3] = {};
                ReadActorLocation((void*)b.actor, curLoc);
                ReadMem(b.actor + kActorRotation, curRot, 12);
                const float d2 = (curLoc.x - tgtPos.x) * (curLoc.x - tgtPos.x) +
                                 (curLoc.y - tgtPos.y) * (curLoc.y - tgtPos.y) +
                                 (curLoc.z - tgtPos.z) * (curLoc.z - tgtPos.z);
                const bool sameRot = ((curRot[0] & 0xFFFF) == rot32[0] && (curRot[1] & 0xFFFF) == rot32[1] && (curRot[2] & 0xFFFF) == rot32[2]);
                if (pkt.state != kVrPropSettled || d2 > 0.25f || !sameRot) {
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(b.actor + kActorRotation), rot32, 12, nullptr);
                    MoveActor((uint8_t*)b.actor, tgtPos, true);
                }
            }

            if (!b.loggedSync) {
                b.loggedSync = true;
                Log("pullnet: synced remote prop %08X (id=%08X state=%u) -> %.0f %.0f %.0f",
                    (unsigned)b.actor, pkt.propId, pkt.state, tgtPos.x, tgtPos.y, tgtPos.z);
            }
            if (pkt.state == kVrPropSettled && !b.loggedSettled) {
                b.loggedSettled = true;
                Log("pullnet: remote prop %08X settled at %.0f %.0f %.0f",
                    (unsigned)b.actor, pkt.pos[0], pkt.pos[1], pkt.pos[2]);
            }
            b.lastState = pkt.state;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
