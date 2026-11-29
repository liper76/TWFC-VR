// Grenades in the hand (like Half-Life: Alyx). The free left hand squeezes at the body (the "pouch") - the game's
// grenade button is pressed for it and the grenade the game throws (TnProjectileGrenade..., ~0.5 s later) is caught
// and kept in the hand. The left trigger arms it; letting go throws it with the hand's own motion. An unarmed grenade
// let go goes back into the pouch (the count is given back).
//
// Found (MockXR/FakeHmd): the flak grenade does not explode on a timer from the throw - held still in the air it
// waits (tested 5 s); it explodes a while after it lands. So holding it is safe; Actor.Velocity +0xF0.
#include "common.h"
#include <math.h>
#include <algorithm>

bool IKHandWorld(int hand, float pos[3], float fwd[3], float rel[3]);   // ik.cpp
bool IKHandLocal(int hand, float localPos[3], float& bodyYawOut);    // ik.cpp

namespace {

const uintptr_t kGWorld = 0x12B10A9C;
const uintptr_t kGNames = 0x12B2F0F4;
const int kWorldLevels = 0x34, kLevelActors = 0x28;
const int kActorLocation = 0xD8, kActorVelocity = 0xF0;
const int kPawnInvManager = 0x424, kInvFirst = 0x1C8, kInvNext = 0x1C8;
const int kWeaponClip = 0x2A0, kWeaponReserve = 0x2A4;   // a grenade throw takes one from the reserve

struct Grenades { uint8_t* a[64]; int n; bool Has(uint8_t* x) const { return std::find(a, a + n, x) != a + n; } };

enum State { Idle, Waiting, Holding };
State g_state;
DWORD g_stateAt;
uint8_t* g_grenade;
Grenades g_before;                     // grenades already flying when this one was asked for
DWORD g_aliveAt;
bool g_armed;
float g_debugVel[3];                   // debug: the next let-go uses this hand velocity (m/s, world axes)
volatile long g_debugVelSet;
volatile long g_reqGrab, g_reqArm, g_reqRelease, g_wantPress;
volatile int g_hand;                   // the hand that took it (0 left, 1 right)

// The thrown grenade: the game's own fly almost straight (their physics keeps the velocity; Acceleration makes them
// steer like rockets), so the mod flies it along the arc itself - in game time, checking the way with the world's
// line check - and hands it back to the game's physics at the first thing in the way (it bounces and explodes there).
struct Flight { uint8_t* actor; float pos[3], vel[3]; float time; DWORD since; } g_fly;
// an unarmed grenade let go is parked out of the world, still, and is the next one taken (no new throw then)
uint8_t* g_spare;
float g_sparePos[3];
const int kActorWorldInfo = 0x98, kWorldInfoTimeSeconds = 0x338;
const unsigned kTraceWorld = 0x2286, kTraceWorldAndPawns = 0x2286 | 1;
const int kActorInstigator = 0x94;
uint8_t* g_seen[16];                   // grenades of the player already looked at (thrown with the button: they get weight too)

float g_prevLocalPos[3];
bool g_prevValid;
float g_localVel[3];                   // body-local hand velocity (Unreal units/s, walking excluded), smoothed
struct VelSample { DWORD tick; float vel[3]; };
VelSample g_velRing[8];
int g_velHead, g_velCount;
float g_bodyYaw;
LARGE_INTEGER g_prevT;

void ResetThrowMotion()
{
    g_prevValid = false;
    memset(g_localVel, 0, sizeof(g_localVel));
    g_velHead = g_velCount = 0;
}

const wchar_t* NameOf(unsigned fname)
{
    uint8_t** names = *(uint8_t***)kGNames;
    int count = *(int*)(kGNames + 4);
    int i = (int)(fname >> 14);
    if (!names || i <= 0 || i >= count || !names[i]) return nullptr;
    return (const wchar_t*)(names[i] + 8);
}

// thrown things: TnProjectileGrenade, ...KamikazeMine(Placeable), ...EmpGrenade, ...FlashBang - not the grenade launcher's shells,
// the space mines' spikes, nor the ones dying robots drop (Martyrdom) or the killstreak's
bool GrenadeProjectileClass(const wchar_t* n)
{
    if (wcsncmp(n, L"TnProjectile", 12) || (!wcsstr(n, L"Grenade") && !wcsstr(n, L"Mine") && !wcsstr(n, L"Kamikaze") && !wcsstr(n, L"Flash"))) return false;
    return !wcsstr(n, L"Launcher") && !wcsstr(n, L"Spike") && !wcsstr(n, L"Martyr") && !wcsstr(n, L"Killstreak") && !wcsstr(n, L"Data");
}

// A mine (TnProjectileKamikazeMine) is not flown by the mod. Found (MockXR): the game's own fall (heavy) brings it down,
// and where it first hits something it wakes - flies off it at 150 units/s for half a second (up, off the floor), then
// hangs in the air and flies at an enemy that comes near, going off on contact. Held in the hand it does not wake.
// Along the mod's arc it was pushed into the floor and lay there.
bool IsMine(uint8_t* a)
{
    __try {
        const wchar_t* n = NameOf(*(unsigned*)(a + 4));
        return n && wcsstr(n, L"Mine");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// the flying grenades of the world's levels
void FindGrenades(Grenades& out)
{
    out.n = 0;
    __try {
        uint8_t* world = *(uint8_t**)kGWorld;
        uint8_t** levels = world ? *(uint8_t***)(world + kWorldLevels) : nullptr;
        int levelCount = world ? *(int*)(world + kWorldLevels + 4) : 0;
        for (int l = 0; levels && l < levelCount && l < 64; l++) {
            uint8_t* level = levels[l];
            if (!level) continue;
            uint8_t** actors = *(uint8_t***)(level + kLevelActors);
            int count = *(int*)(level + kLevelActors + 4);
            for (int i = 0; actors && i < count && i < 20000; i++) {
                uint8_t* a = actors[i];
                const wchar_t* name = a ? NameOf(*(unsigned*)(a + 4)) : nullptr;
                if (name && GrenadeProjectileClass(name) && out.n < 64) out.a[out.n++] = a;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool Alive(uint8_t* a)
{
    Grenades all;
    FindGrenades(all);
    return all.Has(a);
}

bool Contains(uint8_t* const* arr, uint8_t* a) { for (int i = 0; i < 16; i++) if (arr[i] == a) return true; return false; }
void Remember(uint8_t* a)
{
    static int next;
    g_seen[next] = a;
    next = (next + 1) % 16;
}

// the hand grenades in the inventory (TnWeapon...Grenades): null when there are none
uint8_t* GrenadeWeapon(uint8_t* pawn, int* count)
{
    __try {
        uint8_t* inv = *(uint8_t**)(pawn + kPawnInvManager);
        uint8_t* it = inv ? *(uint8_t**)(inv + kInvFirst) : nullptr;
        for (int n = 0; it && n < 32; n++, it = *(uint8_t**)(it + kInvNext)) {
            const wchar_t* name = NameOf(*(unsigned*)(it + 4));
            if (!name || !GrenadeWeaponClass(name)) continue;
            *count = *(int*)(it + kWeaponReserve);
            return it;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// In the hand the grenade neither spins (its RotationRate; it turns with the hand) nor sounds (its audio
// components, muted) until it is armed.
const int kActorRotation = 0xE4, kActorRotationRate = 0x168, kActorComponents = 0x50, kAudioVolume = 0x110;
int g_savedRate[3];
float g_savedVolume[4];
uint8_t g_savedPhysics = 2;
bool g_savedCollide = true;

void FreezeHeldPhysics(uint8_t* a, bool freeze)
{
    static int s_oPhysics = -2, s_oAccel = -2, s_oCollide = -2;
    static uint32_t s_mCollide = 0;
    if (s_oPhysics == -2 && EngineReady()) {
        s_oPhysics = PropOffset("Engine.Actor.Physics");
        s_oAccel = PropOffset("Engine.Actor.Acceleration");
        s_oCollide = PropOffset("Engine.Actor.bCollideActors", &s_mCollide);
        Log("grenades: offsets Physics +0x%X, Accel +0x%X, bCollideActors +0x%X (mask %08X)",
            s_oPhysics, s_oAccel, s_oCollide, s_mCollide);
    }
    if (!a) return;
    __try {
        if (freeze) {
            if (s_oPhysics > 0) {
                uint8_t curP = *(uint8_t*)(a + s_oPhysics);
                if (curP != 0) g_savedPhysics = curP;
                *(uint8_t*)(a + s_oPhysics) = 0;   // PHYS_None
            }
            if (s_oAccel > 0) {
                float* ac = (float*)(a + s_oAccel);
                ac[0] = ac[1] = ac[2] = 0.0f;
            }
            if (s_oCollide > 0 && s_mCollide) {
                uint32_t* cf = (uint32_t*)(a + s_oCollide);
                if (*cf & s_mCollide) g_savedCollide = true;
                *cf &= ~s_mCollide;
            }
            float* v = (float*)(a + kActorVelocity);
            v[0] = v[1] = v[2] = 0.0f;
        } else {
            if (s_oCollide > 0 && s_mCollide && g_savedCollide) {
                *(uint32_t*)(a + s_oCollide) |= s_mCollide;
            }
            if (s_oAccel > 0) {
                float* ac = (float*)(a + s_oAccel);
                ac[0] = ac[1] = ac[2] = 0.0f;
            }
            if (s_oPhysics > 0) {
                *(uint8_t*)(a + s_oPhysics) = g_savedPhysics ? g_savedPhysics : 2;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ForEachAudio(uint8_t* a, void (*fn)(uint8_t* comp, int i))
{
    __try {
        uint8_t** comps = *(uint8_t***)(a + kActorComponents);
        int n = *(int*)(a + kActorComponents + 4), k = 0;
        for (int i = 0; comps && i < n && i < 32 && k < 4; i++) {
            const wchar_t* name = comps[i] ? NameOf(*(unsigned*)(comps[i] + 4)) : nullptr;
            if (name && wcsstr(name, L"AudioComponent")) fn(comps[i], k++);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void Hush(uint8_t* a, bool hush)
{
    __try {
        int* rate = (int*)(a + kActorRotationRate);
        if (hush) { memcpy(g_savedRate, rate, sizeof(g_savedRate)); memset(rate, 0, sizeof(g_savedRate)); }
        else memcpy(rate, g_savedRate, sizeof(g_savedRate));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (hush) ForEachAudio(a, [](uint8_t* c, int i) { float* v = (float*)(c + kAudioVolume); g_savedVolume[i] = *v; *v = 0.0f; });
    else ForEachAudio(a, [](uint8_t* c, int i) { *(float*)(c + kAudioVolume) = g_savedVolume[i] > 0.0f ? g_savedVolume[i] : 1.0f; });
}

// the caught grenade drawn at GrenadeScale (its mesh and glow, not its collision), for the rest of its life; the
// moves in the hand update their transforms
const int kCompScale = 0x178;
void Shrink(uint8_t* a)
{
    __try {
        uint8_t** comps = *(uint8_t***)(a + kActorComponents);
        int n = *(int*)(a + kActorComponents + 4);
        int k = 0;
        for (int i = 0; comps && i < n && i < 32; i++) {
            const wchar_t* name = comps[i] ? NameOf(*(unsigned*)(comps[i] + 4)) : nullptr;
            if (name && (wcsstr(name, L"StaticMeshComponent") || wcsstr(name, L"SkeletalMeshComponent") || wcsstr(name, L"ParticleSystemComponent"))) {
                *(float*)(comps[i] + kCompScale) = fmaxf(g_cfg.grenadeScale, 0.05f);
                k++;
            }
        }
        Log("grenades: %d of its %d components drawn at %.2f", k, n, g_cfg.grenadeScale);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void TurnWithHand(uint8_t* a, const float fwd[3])
{
    __try {
        int* rot = (int*)(a + kActorRotation);
        rot[0] = (int)(asinf(fmaxf(-1.0f, fminf(1.0f, fwd[2]))) * 65536.0f / 6.2831853f);
        rot[1] = (int)(atan2f(fwd[1], fwd[0]) * 65536.0f / 6.2831853f);
        rot[2] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SetVelocity(uint8_t* a, const float v[3])
{
    __try {
        float* f = (float*)(a + kActorVelocity);
        f[0] = v[0]; f[1] = v[1]; f[2] = v[2];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

float GameTime(uint8_t* actor)
{
    __try {
        uint8_t* wi = *(uint8_t**)(actor + kActorWorldInfo);
        return wi ? *(float*)(wi + kWorldInfoTimeSeconds) : -1.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1.0f;
    }
}

void FlyStep(uint8_t* pawn, DWORD now)
{
    Flight& f = g_fly;
    float ts = GameTime(f.actor);
    if (ts < 0.0f || now - f.since > 5000) { f.actor = nullptr; return; }
    // (the second eye's frame repeats a moment: game time does not move then, nor does the grenade)
    if (f.time < 0.0f || ts <= f.time) { if (f.time < 0.0f) f.time = ts; return; }
    float dt = fminf(ts - f.time, 0.05f);
    f.time = ts;
    float next[3], vel[3] = { f.vel[0], f.vel[1], f.vel[2] - 9.8f * g_cfg.worldScale * g_cfg.grenadeGravity * dt };
    for (int k = 0; k < 3; k++) next[k] = f.pos[k] + (f.vel[k] + vel[k]) * 0.5f * dt;
    memcpy(f.vel, vel, sizeof(vel));
    // (just out of the hand, the robot's own gun and body are around it: walls only at first)
    if (!WorldLineClear(pawn, f.pos, next, now - f.since < 150 ? kTraceWorld : kTraceWorldAndPawns)) {
        SetVelocity(f.actor, f.vel);   // something in the way: the game's physics takes it from here
        if (g_cfg.logFps) Log("grenades: hit something after %.2f s", (now - f.since) / 1000.0f);
        f.actor = nullptr;
        return;
    }
    MoveActorTo(f.actor, next, true);
    SetVelocity(f.actor, f.vel);
    memcpy(f.pos, next, sizeof(next));
}

void LetGo(uint8_t* pawn, const float hand[3], const float fwd[3])
{
    bool mine = IsMine(g_grenade);
    const float ws = fmaxf(g_cfg.worldScale, 50.0f);
    DWORD now = GetTickCount();
    float lv[3] = { g_localVel[0], g_localVel[1], g_localVel[2] };
    float bestSpdSq = lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2];
    for (int i = 0; i < g_velCount; i++) {
        const auto& s = g_velRing[i];
        if (now - s.tick <= 85u) {
            float sp2 = s.vel[0] * s.vel[0] + s.vel[1] * s.vel[1] + s.vel[2] * s.vel[2];
            if (sp2 > bestSpdSq) {
                bestSpdSq = sp2;
                lv[0] = s.vel[0]; lv[1] = s.vel[1]; lv[2] = s.vel[2];
            }
        }
    }
    const float cy = cosf(g_bodyYaw), sy = sinf(g_bodyYaw);
    float wv[3] = { lv[0] * cy - lv[1] * sy, lv[0] * sy + lv[1] * cy, lv[2] };
    float spd = sqrtf(wv[0] * wv[0] + wv[1] * wv[1] + wv[2] * wv[2]);
    // Brisk natural throws without pulling trigger auto-arm both grenades & mines so they launch cleanly
    if (!g_armed && spd > (mine ? 1.6f : 1.8f) * ws) g_armed = true;
    if (g_armed) {
        FreezeHeldPhysics(g_grenade, false);
        float v[3];
        bool dbg = InterlockedExchange(&g_debugVelSet, 0) != 0;
        for (int k = 0; k < 3; k++) v[k] = (dbg ? g_debugVel[k] * g_cfg.worldScale : wv[k]) * g_cfg.grenadeThrowScale;
        const float maxThrowSpd = fmaxf(13.0f * ws, 2600.0f);
        float curSpd = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (curSpd > maxThrowSpd) {
            float cap = maxThrowSpd / curSpd;
            v[0] *= cap; v[1] *= cap; v[2] *= cap;
        }
        float launchPos[3] = { hand[0], hand[1], hand[2] };
        if (mine) {
            float vLen = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            float dir[3] = { fwd[0], fwd[1], fwd[2] };
            if (vLen > 120.0f) { dir[0] = v[0] / vLen; dir[1] = v[1] / vLen; dir[2] = v[2] / vLen; }
            float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
            if (dl > 1e-4f) { dir[0] /= dl; dir[1] /= dl; dir[2] /= dl; }
            else { dir[0] = 1.0f; dir[1] = 0.0f; dir[2] = 0.2f; }
            // Spawn clear forward of hand/head capsule so mine never touches player on frame 0
            for (int k = 0; k < 3; k++) launchPos[k] = hand[k] + dir[k] * (0.30f * ws);
            float minSpd = fmaxf(3.4f * ws, 700.0f);
            float useSpd = fmaxf(vLen, minSpd);
            v[0] = dir[0] * useSpd;
            v[1] = dir[1] * useSpd;
            v[2] = dir[2] * useSpd + 0.16f * useSpd;
        }
        MoveActorTo(g_grenade, launchPos, true);
        SetVelocity(g_grenade, v);
        if (!mine) g_fly = { g_grenade, { launchPos[0], launchPos[1], launchPos[2] }, { v[0], v[1], v[2] }, -1.0f, GetTickCount() };
        __try { memcpy(g_grenade + kActorRotationRate, g_savedRate, sizeof(g_savedRate)); } __except (EXCEPTION_EXECUTE_HANDLER) {}   // spins in flight
        VRHaptic(g_hand, 0.5f, 0.04f);
        VRSound(kSndThrow);
        Log("grenades: %s at %.0f units/s", mine ? "mine launched clear of head" : "thrown", sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]));
    } else {
        // back into the pouch: the count is given back; the grenade waits out of the world for the next grab
        int count = 0;
        if (uint8_t* w = GrenadeWeapon(pawn, &count)) *(int*)(w + kWeaponReserve) = count + 1;
        g_spare = g_grenade;
        g_sparePos[0] = hand[0]; g_sparePos[1] = hand[1]; g_sparePos[2] = hand[2] - 60000.0f;
        VRHaptic(g_hand, 0.2f, 0.03f);
        VRSound(kSndBack);
        Log("grenades: put back");
    }
    g_grenade = nullptr;
    g_state = Idle;
}

// ---- the grenade on the belt: the grenade weapon's own model (a StaticMeshComponent the game never attaches -
// its throw shows another one) hangs on the robot's hips while there are grenades; ik.cpp places it each frame
const uintptr_t kMeshAttach = 0x1163EF00;   // USkeletalMeshComponent::AttachComponent(comp, bone, &loc, &rot, &scale)
const uintptr_t kMeshDetach = 0x1163B730;   // ... DetachComponent: eax = mesh, edi = component
const int kPawnMesh = 0x3F4, kWeaponModel = 0x208, kMeshAttachments = 0x260, kCompFlags = 0xF0, kCompOwner = 0x34;
const int kCompSkelMesh = 0x1BC, kMeshRefSkeleton = 0x68, kMeshBoneSize = 0x40;
const int kCompTranslation = 0x160;   // PrimitiveComponent.Translation: this model has (0, 0, 150) - zero on the belt
float g_beltTranslation[3];
const uint32_t kHiddenGame = 0x4;
typedef void(__fastcall* AttachFn)(uint8_t* mesh, uint8_t* comp, unsigned bone, const float* loc, const int* rot, const float* scale);
uint8_t* g_belt;            // the model on the belt
uint8_t* g_beltMesh;        // ... attached to this skeletal mesh
uint8_t* g_beltWeapon;      // ... for this grenade weapon
uint8_t* g_beltOldMesh;     // the mesh the belt model had before it was given the single grenade's
int g_beltMeshAt;           // ... at this offset (kCompSkelMesh / kCompStaticMesh; 0 = not changed)
uint8_t* g_beltWorld;       // ... in this world (another one: all of it is gone, nothing to take off)
// Every model ever hung on the belt in this world: one left attached when the belt was taken over by a new one (a
// pickup gives a new grenade weapon) stayed on the hips - grenades piled up there. They are all taken off first.
struct BeltRec { uint8_t* comp; uint8_t* mesh; uint8_t* oldMesh; int at; float trans[3]; };
BeltRec g_beltRecs[8];
int g_beltRecCount;

// The weapon's own model is its pickup: several grenades (three mines). The grenade it throws is one - the projectile
// class's (WEPDATA +0x34 -> class, +0x9C its defaults) mesh template, or (a template with no mesh: heal grenades) the
// first static mesh of the projectile's look, its *_PROJMESH (WEP_Grenade_Heal_STAT at +0x64; the slots after it are
// other projectiles' looks). A skeletal one goes on the weapon's spare skeletal component (its TnWeaponMesh's
// HmAnimatedMesh: a grenade launcher model never drawn for grenades), a static one in place of the pickup model's
// mesh. Null when not found: the pickup model then.
const int kCompStaticMesh = 0x1C4, kWeaponData = 0x240, kDataProjectiles = 0x34, kClassDefaults = 0x9C;
const int kWeaponMeshActor = 0x39C, kWeaponMeshAnimated = 0x3C, kAnimatedMeshComp = 0x30;

bool ValidObjPtr(uint8_t* o)
{
    uintptr_t a = (uintptr_t)o;
    return a >= 0x10000 && a < 0xF0000000 && (a & 3) == 0;
}

bool NameStarts(uint8_t* o, const wchar_t* s)
{
    const wchar_t* n = ValidObjPtr(o) ? NameOf(*(unsigned*)(o + 4)) : nullptr;
    return n && !wcsncmp(n, s, wcslen(s));
}

bool NameEnds(uint8_t* o, const wchar_t* s)
{
    const wchar_t* n = ValidObjPtr(o) ? NameOf(*(unsigned*)(o + 4)) : nullptr;
    size_t ln = n ? wcslen(n) : 0, ls = wcslen(s);
    return n && ln >= ls && !wcscmp(n + ln - ls, s);
}

uint8_t* OneGrenadeComp(uint8_t* w, uint8_t* model, uint8_t** mesh, int* at)
{
    __try {
        uint8_t* data = *(uint8_t**)(w + kWeaponData);
        uint8_t* arr = data && NameEnds(data, L"WEPDATA") ? *(uint8_t**)(data + kDataProjectiles) : nullptr;
        uint8_t* cls = arr && *(int*)(data + kDataProjectiles + 4) > 0 ? *(uint8_t**)arr : nullptr;
        const wchar_t* cn = cls ? NameOf(*(unsigned*)(cls + 4)) : nullptr;
        if (!cn || !GrenadeProjectileClass(cn)) return nullptr;
        uint8_t* def = *(uint8_t**)(cls + kClassDefaults);
        if (!NameStarts(def, L"Default__")) return nullptr;
        uint8_t* look = nullptr;
        for (int off = 0x100; off < 0x400; off += 4) {
            uint8_t* t = *(uint8_t**)(def + off);   // its mesh component templates (other fields: anything)
            if ((uintptr_t)t < 0x10000) continue;
            __try {
                if (!look && NameEnds(t, L"_PROJMESH")) {
                    for (int o = 0x10; o < 0x100 && !look; o += 4) {
                        uint8_t* m = *(uint8_t**)(t + o);
                        if ((uintptr_t)m > 0x10000 && NameEnds(m, L"_STAT")) look = m;
                    }
                    continue;
                }
                if (!NameStarts(t, L"Mesh")) continue;
                uint8_t* m = *(uint8_t**)(t + kCompSkelMesh);
                if (m && (uintptr_t)m > 0x10000 && NameEnds(m, L"_SKEL")) {
                    uint8_t* wm = *(uint8_t**)(w + kWeaponMeshActor);
                    uint8_t* am = NameStarts(wm, L"TnWeaponMesh") ? *(uint8_t**)(wm + kWeaponMeshAnimated) : nullptr;
                    uint8_t* comp = NameStarts(am, L"HmAnimatedMesh") ? *(uint8_t**)(am + kAnimatedMeshComp) : nullptr;
                    if (!NameStarts(comp, L"SkeletalMeshComponent")) return nullptr;
                    *mesh = m; *at = kCompSkelMesh;
                    return comp;
                }
                m = *(uint8_t**)(t + kCompStaticMesh);
                if (m && (uintptr_t)m > 0x10000 && NameEnds(m, L"_STAT")) { *mesh = m; *at = kCompStaticMesh; return model; }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        if (look) { *mesh = look; *at = kCompStaticMesh; return model; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

bool Attached(uint8_t* mesh, uint8_t* comp)
{
    uint8_t* att = *(uint8_t**)(mesh + kMeshAttachments);
    int n = *(int*)(mesh + kMeshAttachments + 4);
    for (int i = 0; att && i < n && i < 64; i++) if (*(uint8_t**)(att + i * 0x30) == comp) return true;
    return false;
}

void Detach(uint8_t* mesh, uint8_t* comp)
{
    void* fn = (void*)kMeshDetach;
    __asm {
        push edi
        mov eax, mesh
        mov edi, comp
        call fn
        pop edi
    }
}

unsigned HipsBone(uint8_t* mesh)
{
    uint8_t* skel = *(uint8_t**)(mesh + kCompSkelMesh);
    uint8_t* bones = skel ? *(uint8_t**)(skel + kMeshRefSkeleton) : nullptr;
    int n = skel ? *(int*)(skel + kMeshRefSkeleton + 4) : 0;
    unsigned fallback = 0;
    for (int i = 0; bones && i < n && i < 256; i++) {
        unsigned name = *(unsigned*)(bones + i * kMeshBoneSize);
        const wchar_t* s = NameOf(name);
        if (!s) continue;
        if (!wcsncmp(s, L"C_Spine00_Hips", 14)) return name;
        if (!fallback && (wcsstr(s, L"Hips") || wcsstr(s, L"Pelvis") || wcsstr(s, L"Spine00"))) fallback = name;
    }
    return fallback;
}

// takes every model hung on a belt off again, as it was
void ClearBelts()
{
    bool sameWorld = *(uint8_t**)kGWorld == g_beltWorld;
    for (int i = 0; i < g_beltRecCount && sameWorld; i++) {
        BeltRec& r = g_beltRecs[i];
        __try {
            // (only while attached is it surely alive: the mesh's attachments keep it)
            if (!Attached(r.mesh, r.comp)) continue;
            Detach(r.mesh, r.comp);
            memcpy(r.comp + kCompTranslation, r.trans, sizeof(r.trans));
            if (r.at) *(uint8_t**)(r.comp + r.at) = r.oldMesh;
            *(uint32_t*)(r.comp + kCompFlags) |= kHiddenGame;
            Log("grenades: belt model %p taken off", r.comp);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    g_beltRecCount = 0;
    g_belt = g_beltMesh = g_beltWeapon = nullptr;
    g_beltMeshAt = 0;
    IKSetBelt(nullptr);
}

void UpdateBelt(uint8_t* pawn, bool show)
{
    __try {
        uint8_t* mesh = pawn ? *(uint8_t**)(pawn + kPawnMesh) : nullptr;
        int count = 0;
        uint8_t* w = pawn && show ? GrenadeWeapon(pawn, &count) : nullptr;
        bool want = w && (count > 0 || g_spare);
        // (just after a level loads the single grenade may not be found yet: the pickup model meanwhile)
        static DWORD retryAt;
        bool retry = false;
        if (g_belt && want && !g_beltMeshAt && GetTickCount() - retryAt > 2000) {
            retryAt = GetTickCount();
            uint8_t* one;
            int at;
            retry = OneGrenadeComp(w, *(uint8_t**)(w + kWeaponModel), &one, &at) != nullptr;
        }
        // none left, another body (transformed), a new grenade weapon (picked up), level change; or one left over
        if ((g_belt && (!want || retry || g_beltWeapon != w || g_beltMesh != mesh)) || (!g_belt && g_beltRecCount)) ClearBelts();
        if (!want || !mesh) return;
        if (!g_belt) {
            unsigned hips = HipsBone(mesh);
            uint8_t* model = *(uint8_t**)(w + kWeaponModel), *one = nullptr;
            int at = 0;
            uint8_t* comp = OneGrenadeComp(w, model, &one, &at);
            if (!comp) comp = model;
            if (!hips || !comp || Attached(mesh, comp)) return;
            if (g_beltRecCount < 8) {
                BeltRec& r = g_beltRecs[g_beltRecCount++];
                r.comp = comp;
                r.mesh = mesh;
                r.at = at;
                r.oldMesh = at ? *(uint8_t**)(comp + at) : nullptr;
                memcpy(r.trans, comp + kCompTranslation, sizeof(r.trans));
            }
            g_beltWorld = *(uint8_t**)kGWorld;
            float loc[3] = {}, scale[3] = { 1, 1, 1 };
            int rot[3] = {};
            if (at) { g_beltOldMesh = *(uint8_t**)(comp + at); *(uint8_t**)(comp + at) = one; }   // (before it is attached: drawn with it)
            g_beltMeshAt = at;
            memcpy(g_beltTranslation, comp + kCompTranslation, sizeof(g_beltTranslation));
            memset(comp + kCompTranslation, 0, sizeof(g_beltTranslation));
            ((AttachFn)kMeshAttach)(mesh, comp, hips, loc, rot, scale);
            g_belt = comp;
            g_beltMesh = mesh;
            g_beltWeapon = w;
            const wchar_t* mn = one ? NameOf(*(unsigned*)(one + 4)) : nullptr;
            Log("grenades: %ls on the belt (component %p, weapon %p)", mn ? mn : L"the pickup model", comp, w);
        }
        *(uint8_t**)(g_belt + kCompOwner) = pawn;   // (the grenade weapon itself is hidden: drawn as part of the robot)
        *(uint32_t*)(g_belt + kCompFlags) &= ~kHiddenGame;
        // the single grenade as big as the one in the hand; the pickup model like the weapons
        IKSetBelt(g_belt, g_beltMeshAt ? fmaxf(g_cfg.grenadeScale, 0.05f) : 0.0f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_belt = g_beltMesh = g_beltWeapon = nullptr;   // (the records stay: taken off on the next update)
        g_beltMeshAt = 0;
        IKSetBelt(nullptr);
    }
}

}   // namespace

void GrenadeDebugVelocity(const float v[3])
{
    memcpy(g_debugVel, v, sizeof(g_debugVel));
    g_debugVelSet = 1;
}

void GrenadeGrab(int hand) { if (g_state == Idle) g_hand = hand; g_reqGrab = 1; }
void GrenadeArm() { g_reqArm = 1; }
void GrenadeRelease() { g_reqRelease = 1; }
bool GrenadeHeld() { return g_state != Idle; }
int GrenadeHand() { return g_state != Idle ? g_hand : -1; }
bool GrenadeWantPress() { return InterlockedExchange(&g_wantPress, 0) != 0; }
bool GrenadeWeaponClass(const wchar_t* cls)
{
    return !wcsncmp(cls, L"TnWeapon", 8) && (wcsstr(cls, L"Grenade") || wcsstr(cls, L"Mines") || wcsstr(cls, L"FlashBang")) && !wcsstr(cls, L"Launcher");
}

static std::mutex g_grenInfoMx;
static int g_grenInfoCount = 0;
static wchar_t g_grenInfoName[40] = {};
static wchar_t g_grenInfoCls[48] = {};
static bool g_grenInfoMine = false;
static bool g_grenInfoValid = false;

bool GrenadesGetInfo(int& count, wchar_t nameOut[40], bool& isMine, wchar_t clsOut[48])
{
    std::lock_guard<std::mutex> lk(g_grenInfoMx);
    count = g_grenInfoCount;
    isMine = g_grenInfoMine;
    if (nameOut) wcscpy_s(nameOut, 40, g_grenInfoName);
    if (clsOut) wcscpy_s(clsOut, 48, g_grenInfoCls);
    return g_grenInfoValid;
}

static void ReadGrenadeClassName(uint8_t* gw, wchar_t gname[40], wchar_t gcls[48], bool& mine)
{
    if (!gw) return;
    __try {
        const wchar_t* cls = NameOf(*(unsigned*)(gw + 4));
        if (cls) {
            wcsncpy_s(gcls, 48, cls, _TRUNCATE);
            mine = wcsstr(cls, L"Mine") != nullptr;
            const wchar_t* s = !wcsncmp(cls, L"TnWeapon", 8) ? cls + 8 : cls;
            size_t k = 0;
            for (size_t i = 0; s[i] && k + 2 < 40; i++) {
                if (i && iswupper(s[i]) && !iswupper(s[i - 1])) gname[k++] = L' ';
                gname[k++] = s[i];
            }
            gname[k] = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SetGrenadeInfo(bool valid, int count, const wchar_t* name, const wchar_t* cls, bool mine)
{
    std::lock_guard<std::mutex> lk(g_grenInfoMx);
    g_grenInfoValid = valid;
    g_grenInfoCount = count;
    g_grenInfoMine = mine;
    if (name) wcscpy_s(g_grenInfoName, name);
    else g_grenInfoName[0] = 0;
    if (cls) wcscpy_s(g_grenInfoCls, cls);
    else g_grenInfoCls[0] = 0;
}

// game thread, once per frame; pawn = first-person player pawn (null = none)
void GrenadesUpdate(void* pawnPtr)
{
    uint8_t* pawn = (uint8_t*)pawnPtr;
    if (pawn) {
        int c = 0;
        uint8_t* gw = GrenadeWeapon(pawn, &c);
        wchar_t gname[40] = {}, gcls[48] = {};
        bool mine = false;
        ReadGrenadeClassName(gw, gname, gcls, mine);
        SetGrenadeInfo(gw != nullptr, gw ? (c + (g_spare ? 1 : 0)) : 0, gname, gcls, mine);
    } else {
        SetGrenadeInfo(false, 0, nullptr, nullptr, false);
    }
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    float dt = g_prevT.QuadPart ? fminf((float)(t.QuadPart - g_prevT.QuadPart) / f.QuadPart, 0.1f) : 0.0f;
    g_prevT = t;
    bool grab = InterlockedExchange(&g_reqGrab, 0) != 0, arm = InterlockedExchange(&g_reqArm, 0) != 0,
         release = InterlockedExchange(&g_reqRelease, 0) != 0;
    if (!pawn) {   // cutscene, menu, an interaction, level change: the belt model is left as it is and remembered - a
        IKSetBelt(nullptr);   // forgotten one stayed on the hips next to the next one (taken off when the pawn is back)
        if (*(uint8_t**)kGWorld != g_beltWorld) { g_beltRecCount = 0; g_belt = g_beltMesh = g_beltWeapon = nullptr; g_beltMeshAt = 0; }
    }
    bool vehicle = pawn && IKPawnIsVehicle();
    if (pawn) UpdateBelt(pawn, false);
    if (!pawn || vehicle || !g_cfg.grenadeGrab) { g_state = Idle; g_grenade = g_spare = g_fly.actor = nullptr; ResetThrowMotion(); return; }

    const float ws = fmaxf(g_cfg.worldScale, 50.0f);
    DWORD now = GetTickCount();
    float pos[3], fwd[3], rel[3];
    bool hand = IKHandWorld(g_hand, pos, fwd, rel);
    float localPos[3] = {}, bodyYaw = g_bodyYaw;
    bool localOk = hand && IKHandLocal(g_hand, localPos, bodyYaw);
    if (localOk) {
        g_bodyYaw = bodyYaw;
        if (g_prevValid && dt > 0.003f) {
            float inst[3] = {
                (localPos[0] - g_prevLocalPos[0]) / dt,
                (localPos[1] - g_prevLocalPos[1]) / dt,
                (localPos[2] - g_prevLocalPos[2]) / dt
            };
            float instSpd = sqrtf(inst[0] * inst[0] + inst[1] * inst[1] + inst[2] * inst[2]);
            if (instSpd <= 7.5f * ws) {
                float a = fminf(dt / 0.035f, 1.0f);
                for (int k = 0; k < 3; k++) g_localVel[k] += (inst[k] - g_localVel[k]) * a;
                g_velRing[g_velHead] = { now, { g_localVel[0], g_localVel[1], g_localVel[2] } };
                g_velHead = (g_velHead + 1) % 8;
                if (g_velCount < 8) g_velCount++;
            }
        } else if (!g_prevValid) {
            memset(g_localVel, 0, sizeof(g_localVel));
            g_velHead = g_velCount = 0;
        }
        memcpy(g_prevLocalPos, localPos, sizeof(localPos));
        g_prevValid = true;
    } else {
        ResetThrowMotion();
    }
    // the grenade sits in the palm, a little in front of the wrist
    float held[3] = { pos[0] + fwd[0] * 10.0f, pos[1] + fwd[1] * 10.0f, pos[2] + fwd[2] * 10.0f };

    if (grab && g_state == Idle) {
        int count = 0;
        uint8_t* gw = GrenadeWeapon(pawn, &count);
        bool wantMine = false;
        if (gw) {
            const wchar_t* gcn = NameOf(*(unsigned*)(gw + 4));
            wantMine = gcn && wcsstr(gcn, L"Mine") != nullptr;
        }
        if (g_spare && (!Alive(g_spare) || IsMine(g_spare) != wantMine)) g_spare = nullptr;
        if (!gw || count <= 0) {
            VRHaptic(g_hand,0.15f, 0.02f);
            Log("grenades: none left");
        } else if (g_spare) {
            // the one put back
            *(int*)(gw + kWeaponReserve) = count - 1;
            g_grenade = g_spare;
            g_spare = nullptr;
            FreezeHeldPhysics(g_grenade, true);
            Remember(g_grenade);
            g_state = Holding;
            g_armed = false;
            memset(g_localVel, 0, sizeof(g_localVel));
            g_velHead = g_velCount = 0;
            VRHaptic(g_hand,0.5f, 0.05f);
        } else {
            g_spare = nullptr;
            FindGrenades(g_before);
            g_wantPress = 1;   // the game's grenade button (vr.cpp)
            g_state = Waiting;
            g_stateAt = now;
            g_armed = false;
            memset(g_localVel, 0, sizeof(g_localVel));
            g_velHead = g_velCount = 0;
        }
    }
    if (arm && g_state != Idle && !g_armed) {
        g_armed = true;
        Log("grenades: armed");
        if (g_grenade) ForEachAudio(g_grenade, [](uint8_t* c, int i) { *(float*)(c + kAudioVolume) = g_savedVolume[i] > 0.0f ? g_savedVolume[i] : 1.0f; });
    }

    if (g_state == Waiting) {
        Grenades now_;
        FindGrenades(now_);
        for (int i = 0; i < now_.n && !g_grenade; i++)
            if (!g_before.Has(now_.a[i])) g_grenade = now_.a[i];
        if (g_grenade) {
            g_state = Holding;
            Remember(g_grenade);   // (not taken again for a button throw once it is let go)
            Hush(g_grenade, true);
            Shrink(g_grenade);
            FreezeHeldPhysics(g_grenade, true);
            if (hand) {
                TurnWithHand(g_grenade, fwd);
                MoveActorTo(g_grenade, held, true);
            }
            VRHaptic(g_hand,0.5f, 0.05f);
            Log("grenades: in the hand (%p%s)", g_grenade, IsMine(g_grenade) ? ", mine" : "");
        } else if (now - g_stateAt > 1500) {
            Log("grenades: the game threw none");
            g_state = Idle;
        }
    }
    static DWORD spareCheck;
    if (g_spare && now - spareCheck > 500) {   // (gone with a level change?)
        spareCheck = now;
        if (!Alive(g_spare)) g_spare = nullptr;
    }
    if (g_spare) {
        FreezeHeldPhysics(g_spare, true);
        MoveActorTo(g_spare, g_sparePos, true);
    }
    // Button-thrown grenades & mines: catch spawned mines immediately so they launch forward from hand/gaze instead of
    // spawning inside the player's head, and apply ballistic weight to button-thrown grenades.
    static DWORD scanAt;
    if (!g_fly.actor && g_state == Idle && now - scanAt > 15) {
        scanAt = now;
        Grenades all;
        FindGrenades(all);
        for (int i = 0; i < all.n; i++) {
            uint8_t* a = all.a[i];
            if (a == g_spare || Contains(g_seen, a)) continue;
            Remember(a);
            __try {
                if (*(uint8_t**)(a + kActorInstigator) != pawn) continue;
                if (IsMine(a)) {
                    const float ws = fmaxf(g_cfg.worldScale, 50.0f);
                    float gazePos[3] = {}, gazeFwd[3] = {};
                    float orig[3] = {}, dir[3] = {};
                    if (hand) {
                        for (int k = 0; k < 3; k++) { orig[k] = pos[k]; dir[k] = fwd[k]; }
                    } else if (CameraHeadGaze(gazePos, gazeFwd)) {
                        for (int k = 0; k < 3; k++) { orig[k] = gazePos[k]; dir[k] = gazeFwd[k]; }
                    } else {
                        const float* l = (const float*)(a + kActorLocation);
                        const float* v = (const float*)(a + kActorVelocity);
                        for (int k = 0; k < 3; k++) { orig[k] = l[k]; dir[k] = v[k]; }
                    }
                    float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
                    if (dl > 1e-4f) { dir[0] /= dl; dir[1] /= dl; dir[2] /= dl; }
                    else { dir[0] = 1.0f; dir[1] = 0.0f; dir[2] = 0.2f; }
                    float launchPos[3] = { orig[0] + dir[0] * (0.48f * ws), orig[1] + dir[1] * (0.48f * ws), orig[2] + dir[2] * (0.48f * ws) };
                    float launchSpd = fmaxf(4.2f * ws, 850.0f);
                    float launchVel[3] = { dir[0] * launchSpd, dir[1] * launchSpd, dir[2] * launchSpd + 120.0f };
                    MoveActorTo(a, launchPos, true);
                    SetVelocity(a, launchVel);
                    Log("grenades: button-thrown mine relocated clear of head (%.0f u/s)", launchSpd);
                    continue;
                }
                if (g_cfg.grenadeGravity <= 0.0f) continue;
                const float* l = (const float*)(a + kActorLocation);
                const float* v = (const float*)(a + kActorVelocity);
                g_fly = { a, { l[0], l[1], l[2] }, { v[0], v[1], v[2] }, -1.0f, now };
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            break;
        }
    }
    if (g_fly.actor) {
        if (now - g_aliveAt > 100) {
            g_aliveAt = now;
            if (!Alive(g_fly.actor)) g_fly.actor = nullptr;
        }
        if (g_fly.actor) FlyStep(pawn, now);
    }
    if (g_state == Holding) {
        if (now - g_aliveAt > 100) {   // (exploded, or the level changed)
            g_aliveAt = now;
            if (!Alive(g_grenade)) { g_state = Idle; g_grenade = nullptr; return; }
        }
        if (release || !hand) { LetGo(pawn, held, fwd); return; }
        FreezeHeldPhysics(g_grenade, true);
        TurnWithHand(g_grenade, fwd);
        MoveActorTo(g_grenade, held, true);
    } else if (release && g_state == Waiting) {
        // let go before the grenade came: it is caught and handled on arrival
        g_reqRelease = 1;
    }
}
