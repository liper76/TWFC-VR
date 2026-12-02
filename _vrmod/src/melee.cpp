// Stage 4.3: Physical melee combat using WFC's verified native EngineTakeDamage (VfTranslatedScriptObject +0x104),
// with automatic fallback to TWFC's original scripted melee strike (MeleeTargetYaw / RS) when running as a
// multiplayer client or if native TakeDamage does not affect a scripted target.
// - Filters friendly squadmates via EnginePawnTeamId so allies are never hurt.
// - Supports both held melee weapons (axe/mace/sword) and fast bare-hand strikes, plus destructible props.
// - Per-target 260 ms hit cooldown prevents multi-frame damage spam from a single swing.
#include "common.h"
#include <math.h>
#include <string.h>

namespace {

const uintptr_t kGWorld = 0x12B10A9C;
const uintptr_t kGNames = 0x12B2F0F4;
const int kWorldLevels = 0x34, kLevelActors = 0x28;
const int kPawnHealth = 0x35C;      // float (player 550, AI ~100..400)
const uintptr_t kFarMoveActor = 0x11689630;
typedef int(__thiscall* FarMoveFn)(void* world, void* actor, const Vec3f* dest, int test, int noCheck, int attached);

uint8_t* g_pawns[128];
int g_pawnCount;
uint8_t* g_destructs[128];
int g_destructCount;
DWORD g_listAt;
float g_prevHead[2][3];
bool g_prevValid[2];
DWORD g_handHitAt[2];
uint8_t* g_target;
DWORD g_targetAt;
volatile long g_debug;          // 1 = log robots, 2 = bring g_debugActor in front of hand
uint8_t* g_debugActor;

struct HitCooldown {
    uintptr_t actor;
    DWORD at;
};
HitCooldown g_hitCd[16];

struct PropOffsets {
    bool init = false;
    int comps = -1;
    int colComp = -1;
    int pawnMesh = -1;
    int bounds = -1;
    int hidden = -1;
    uint32_t hiddenMask = 0;
} g_mo;

void EnsureMeleeOffsets()
{
    if (g_mo.init || !EngineReady()) return;
    g_mo.init = true;
    g_mo.comps = PropOffset("Engine.Actor.Components");
    g_mo.colComp = PropOffset("Engine.Actor.CollisionComponent");
    g_mo.pawnMesh = PropOffset("Engine.Pawn.Mesh");
    g_mo.bounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    g_mo.hidden = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_mo.hiddenMask);
}

const wchar_t* NameOf(unsigned fname)
{
    uint8_t** names = *(uint8_t***)kGNames;
    int count = *(int*)(kGNames + 4);
    int i = (int)(fname >> 14);
    if (!names || i <= 0 || i >= count || !names[i]) return nullptr;
    return (const wchar_t*)(names[i] + 8);
}

bool ContainsAsciiCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t k = 0;
        while (k < nlen && p[k]) {
            char a = p[k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
            if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
            if (a != b) break;
            ++k;
        }
        if (k == nlen) return true;
    }
    return false;
}

bool ContainsWideCI(const wchar_t* hay, const wchar_t* needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nlen = wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        size_t k = 0;
        while (k < nlen && p[k]) {
            wchar_t a = p[k], b = needle[k];
            if (a >= L'A' && a <= L'Z') a += L'a' - L'A';
            if (b >= L'A' && b <= L'Z') b += L'a' - L'A';
            if (a != b) break;
            ++k;
        }
        if (k == nlen) return true;
    }
    return false;
}

float PointToAABB(const float p[3], const float o[3], const float e[3], float closest[3])
{
    float d2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
        float ex = fabsf(e[i]);
        float lo = o[i] - ex, hi = o[i] + ex;
        float v = p[i];
        float c = (v < lo) ? lo : (v > hi) ? hi : v;
        if (closest) closest[i] = c;
        float d = v - c;
        d2 += d * d;
    }
    return sqrtf(d2);
}

bool OnCooldown(uintptr_t actor, DWORD now)
{
    for (int i = 0; i < 16; ++i)
        if (g_hitCd[i].actor == actor && now - g_hitCd[i].at < 260) return true;
    return false;
}

void MarkCooldown(uintptr_t actor, DWORD now)
{
    int slot = 0;
    for (int i = 0; i < 16; ++i) {
        if (g_hitCd[i].actor == actor) { slot = i; break; }
        if (g_hitCd[i].at < g_hitCd[slot].at) slot = i;
    }
    g_hitCd[slot] = { actor, now };
}

uintptr_t MeleeDamageTypeClass()
{
    static uintptr_t s_dt = 0;
    static bool s_tried = false;
    if (!s_tried && EngineReady()) {
        s_tried = true;
        s_dt = FindObject("TransGame.TnDamageTypeMelee");
        if (!s_dt) s_dt = FindObject("TnDamageTypeMelee");
        if (!s_dt) s_dt = FindObject("Engine.DamageType");
        Log("melee: DamageType class -> %08X", (unsigned)s_dt);
    }
    return s_dt;
}

uintptr_t TargetHitComponent(uintptr_t target, bool isPawn)
{
    EnsureMeleeOffsets();
    if (isPawn && g_mo.pawnMesh > 0) {
        uintptr_t c = ReadU32(target + g_mo.pawnMesh);
        if (c && ObjClass(c)) return c;
    }
    if (g_mo.comps > 0) {
        uint32_t arr[2] = {};
        if (ReadMem(target + g_mo.comps, arr, 8) && arr[0] && arr[1] > 0 && arr[1] <= 128) {
            uint32_t comps[64] = {};
            int nc = arr[1] < 64 ? (int)arr[1] : 64;
            if (ReadMem(arr[0], comps, nc * 4)) {
                for (int i = 0; i < nc; ++i) {
                    if (!comps[i] || !ObjClass(comps[i])) continue;
                    char cn[96] = {};
                    if (ObjName(ObjClass(comps[i]), cn, sizeof cn) && strstr(cn, "MeshComponent")) {
                        uint32_t hf = 0;
                        if (g_mo.hidden >= 0 && g_mo.hiddenMask && ReadMem(comps[i] + g_mo.hidden, &hf, 4) && (hf & g_mo.hiddenMask))
                            continue;
                        return comps[i];
                    }
                }
            }
        }
    }
    return (g_mo.colComp > 0) ? ReadU32(target + g_mo.colComp) : 0;
}

int CollectDestructibleMeshComps(uintptr_t actor, const float hitPos[3], float radius,
                                 uintptr_t outComps[8], float outPos[8][3])
{
    EnsureMeleeOffsets();
    if (g_mo.comps <= 0) return 0;
    uint32_t arr[2] = {};
    if (!ReadMem(actor + g_mo.comps, arr, 8) || !arr[0] || arr[1] == 0 || arr[1] > 128) return 0;
    uint32_t comps[64] = {};
    int nc = arr[1] < 64 ? (int)arr[1] : 64;
    if (!ReadMem(arr[0], comps, nc * 4)) return 0;

    int found = 0;
    uintptr_t bestComp = 0;
    float bestD = 1e30f;
    float bestP[3] = { hitPos[0], hitPos[1], hitPos[2] };

    for (int i = 0; i < nc; ++i) {
        uintptr_t c = comps[i];
        if (!c || !ObjClass(c)) continue;
        char cn[96] = {};
        if (!ObjName(ObjClass(c), cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
        uint32_t hf = 0;
        if (g_mo.hidden >= 0 && g_mo.hiddenMask && ReadMem(c + g_mo.hidden, &hf, 4) && (hf & g_mo.hiddenMask)) continue;
        float b[7] = {};
        float cp[3] = { hitPos[0], hitPos[1], hitPos[2] };
        float d = 0.0f;
        if (g_mo.bounds > 0 && ReadMem(c + g_mo.bounds, b, sizeof b) && isfinite(b[0]) && isfinite(b[3]) &&
            b[6] > 0.5f && b[6] < 25000.0f) {
            d = PointToAABB(hitPos, b, b + 3, cp);
        }
        if (d < bestD) { bestD = d; bestComp = c; memcpy(bestP, cp, 12); }
        if (d <= radius && found < 8) {
            outComps[found] = c;
            memcpy(outPos[found], cp, 12);
            ++found;
        }
    }
    if (found == 0 && bestComp) {
        outComps[0] = bestComp;
        memcpy(outPos[0], bestP, 12);
        found = 1;
    }
    return found;
}

float ClosestDestructiblePoint(uintptr_t actor, const float probe[3], float outPt[3])
{
    EnsureMeleeOffsets();
    float bestD = 1e30f;
    float bestPt[3] = { probe[0], probe[1], probe[2] };
    bool haveBounds = false;
    if (g_mo.comps > 0 && g_mo.bounds > 0) {
        uint32_t arr[2] = {};
        if (ReadMem(actor + g_mo.comps, arr, 8) && arr[0] && arr[1] > 0 && arr[1] <= 128) {
            uint32_t comps[64] = {};
            int nc = arr[1] < 64 ? (int)arr[1] : 64;
            if (ReadMem(arr[0], comps, nc * 4)) {
                for (int i = 0; i < nc; ++i) {
                    uintptr_t c = comps[i];
                    if (!c || !ObjClass(c)) continue;
                    char cn[96] = {};
                    if (!ObjName(ObjClass(c), cn, sizeof cn)) continue;
                    if (!strstr(cn, "MeshComponent") && !strstr(cn, "CylinderComponent")) continue;
                    uint32_t hf = 0;
                    if (g_mo.hidden >= 0 && g_mo.hiddenMask && ReadMem(c + g_mo.hidden, &hf, 4) && (hf & g_mo.hiddenMask)) continue;
                    float b[7] = {};
                    if (ReadMem(c + g_mo.bounds, b, sizeof b) && isfinite(b[0]) && isfinite(b[3]) &&
                        b[6] > 1.0f && b[6] < 10000.0f) {
                        float cp[3] = {};
                        float d = PointToAABB(probe, b, b + 3, cp);
                        if (d < bestD) { bestD = d; memcpy(bestPt, cp, 12); haveBounds = true; }
                    }
                }
            }
        }
    }
    if (!haveBounds) {
        Vec3f at = {};
        if (!ReadActorLocation((void*)actor, at)) return 1e30f;
        bestPt[0] = at.x; bestPt[1] = at.y; bestPt[2] = at.z;
        float dx = at.x - probe[0], dy = at.y - probe[1], dz = at.z - probe[2];
        bestD = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    if (outPt) memcpy(outPt, bestPt, 12);
    return bestD;
}

bool IsFriendly(void* player, void* other)
{
    int myTeam = EnginePawnTeamId((uintptr_t)player);
    int otTeam = EnginePawnTeamId((uintptr_t)other);
    if (myTeam >= 0 && otTeam >= 0) return myTeam == otTeam;
    const wchar_t* nm = nullptr;
    __try { nm = NameOf(*(unsigned*)((uint8_t*)other + 4)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (nm && wcsstr(nm, L"Player")) {
        // In PvP Free-For-All / Deathmatch, all other players have no team (-1) and are hostile.
        if (EngineIsMultiplayer((uintptr_t)player) && EngineIsPvpFreeForAll((uintptr_t)player))
            return false;
        // In Co-op / Escalation / Campaign or before TeamInfo replicates, players default to allies.
        return true;
    }
    if (nm && (wcsstr(nm, L"Friendly") || wcsstr(nm, L"Ally"))) return true;
    return false;
}

bool IsBreakableActor(uintptr_t a, const wchar_t* actorName)
{
    char cn[96] = {};
    if (EngineReady() && IsLiveObject(a) && ObjName(ObjClass(a), cn, sizeof cn)) {
        if (ContainsAsciiCI(cn, "Pickup") || ContainsAsciiCI(cn, "Weapon") || ContainsAsciiCI(cn, "Volume") ||
            ContainsAsciiCI(cn, "Trigger") || ContainsAsciiCI(cn, "Camera") || ContainsAsciiCI(cn, "Controller") ||
            ContainsAsciiCI(cn, "Emitter") || ContainsAsciiCI(cn, "Light") || ContainsAsciiCI(cn, "Pawn") ||
            ContainsAsciiCI(cn, "Projectile") || ContainsAsciiCI(cn, "Chunk") || ContainsAsciiCI(cn, "Part"))
            return false;
        if (ContainsAsciiCI(cn, "Destruct") || ContainsAsciiCI(cn, "Fractured") ||
            ContainsAsciiCI(cn, "Breakable") || ContainsAsciiCI(cn, "Crate") ||
            ContainsAsciiCI(cn, "Barrel") || ContainsAsciiCI(cn, "Explosive") ||
            ContainsAsciiCI(cn, "Energon"))
            return true;
    }
    if (actorName) {
        if (ContainsWideCI(actorName, L"Pickup") || ContainsWideCI(actorName, L"Weapon") ||
            ContainsWideCI(actorName, L"Trigger") || ContainsWideCI(actorName, L"Volume"))
            return false;
        if (ContainsWideCI(actorName, L"Destruct") || ContainsWideCI(actorName, L"Fractured") ||
            ContainsWideCI(actorName, L"Breakable") || ContainsWideCI(actorName, L"Crate") ||
            ContainsWideCI(actorName, L"Box") || ContainsWideCI(actorName, L"Barrel") ||
            ContainsWideCI(actorName, L"Explosive"))
            return true;
    }
    return false;
}

void ListPawns(void* player)
{
    g_pawnCount = 0;
    g_destructCount = 0;
    static uintptr_t s_pawnCls = 0;
    if (!s_pawnCls && EngineReady()) s_pawnCls = FindObject("Engine.Pawn");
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
                if (!a || a == player) continue;
                const wchar_t* name = NameOf(*(unsigned*)(a + 4));
                if (!name) continue;
                if ((!wcsncmp(name, L"Tn", 2) && wcsstr(name, L"Pawn")) ||
                    (s_pawnCls && IsLiveObject((uintptr_t)a) && IsA((uintptr_t)a, s_pawnCls))) {
                    if (g_pawnCount < 128) g_pawns[g_pawnCount++] = a;
                } else if (g_destructCount < 128 && IsBreakableActor((uintptr_t)a, name)) {
                    g_destructs[g_destructCount++] = a;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_pawnCount = 0;
        g_destructCount = 0;
    }
}

bool Touches(const float* p, const Vec3f& at, float radius, float halfHeight)
{
    float dx = p[0] - at.x, dy = p[1] - at.y, dz = p[2] - at.z;
    return dx * dx + dy * dy < radius * radius && fabsf(dz) < halfHeight;
}

// Apply physical melee damage directly via WFC's verified native EngineTakeDamage.
// Returns true if the target took real HP/shield reduction (so we don't need to trigger the scripted lunge fallback).
bool ApplyPhysicalMeleeHit(void* player, uint8_t* target, const float hitPos[3], const float swingDir[3], float damage, int hand)
{
    if (!EngineReady() || EngineIsNetworkClient((uintptr_t)player)) return false;
    void* pc = GamePlayerController();
    if (!pc) return false;
    float hpBefore = 0.0f, shBefore = 0.0f;
    if (!EngineReadPawnHealth((uintptr_t)target, hpBefore, &shBefore) || hpBefore <= 0.0f) return false;

    // Horizontal-away + upward momentum (matches TFOC/WFC vanilla melee feel, never driving enemy into floor)
    float dir[3] = { swingDir[0], swingDir[1], 0.0f };
    float hl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1]);
    if (hl > 1e-3f) { dir[0] /= hl; dir[1] /= hl; }
    else {
        Vec3f pLoc = {}, tLoc = {};
        if (ReadActorLocation(player, pLoc) && ReadActorLocation(target, tLoc)) {
            float dx = tLoc.x - pLoc.x, dy = tLoc.y - pLoc.y;
            float dl = sqrtf(dx * dx + dy * dy);
            if (dl > 1.0f) { dir[0] = dx / dl; dir[1] = dy / dl; } else { dir[0] = 1.0f; dir[1] = 0.0f; }
        } else { dir[0] = 1.0f; dir[1] = 0.0f; }
    }
    const float kMom = 75000.0f;
    float mom[3] = { dir[0] * kMom, dir[1] * kMom, kMom };
    uintptr_t hcomp = TargetHitComponent((uintptr_t)target, true);
    uintptr_t dtCls = MeleeDamageTypeClass();

    // Ensure target can play its native hit reaction (stagger/knockback)
    static int oCanReact = -2;
    static uint32_t mCanReact = 0;
    if (oCanReact == -2) oCanReact = PropOffset("TransGame.TnPawn._CanPlayHitReaction", &mCanReact);
    if (oCanReact > 0 && mCanReact) {
        bool okR = false;
        uint32_t rv = ReadU32((uintptr_t)target + oCanReact, &okR);
        if (okR && !(rv & mCanReact)) {
            uint32_t nv = rv | mCanReact;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)((uintptr_t)target + oCanReact), &nv, 4, nullptr);
        }
    }

    bool ok = EngineTakeDamage((uintptr_t)target, (uintptr_t)pc, (uintptr_t)player, hcomp, hitPos, mom, damage, dtCls);
    float hpAfter = hpBefore, shAfter = shBefore;
    if (IsLiveObject((uintptr_t)target)) EngineReadPawnHealth((uintptr_t)target, hpAfter, &shAfter);
    const bool dealt = ok && (hpAfter < hpBefore - 0.5f || shAfter < shBefore - 0.5f || !IsLiveObject((uintptr_t)target));
    if (dealt) {
        VRHaptic(hand >= 0 ? hand : 1, 0.72f, 0.055f);
        VRHapticHit();
        Log("melee: physical EngineTakeDamage on %08X: HP %.0f -> %.0f (sh %.0f -> %.0f, dmg=%.0f, hand=%d)",
            (unsigned)(uintptr_t)target, hpBefore, hpAfter, shBefore, shAfter, damage, hand);
    } else {
        Log("melee: native TakeDamage no HP/shield drop on %08X (ok=%d hp=%.0f -> %.0f sh=%.0f -> %.0f), using scripted strike fallback",
            (unsigned)(uintptr_t)target, ok ? 1 : 0, hpBefore, hpAfter, shBefore, shAfter);
    }
    return dealt;
}

}   // namespace

// Game thread, every frame for each free bare hand (and physical punches).
// Strikes automatically on physical fist contact against enemy pawns & destructible props via EngineTakeDamage,
// returning true ONLY in network-client mode where the host handles melee hits.
bool MeleeContact(int hand, bool swinging, DWORD now)
{
    if (hand < 0 || hand > 1) return false;
    void* player = IKPawn();
    float pos[3], fwd[3], rel[3];
    if (!player || !IKHandWorld(hand, pos, fwd, rel)) { g_prevValid[hand] = false; return false; }
    const float ws = fmaxf(g_cfg.worldScale, 50.0f);
    const float reach = 0.65f * ws;
    float head[3] = { pos[0] + fwd[0] * reach, pos[1] + fwd[1] * reach, pos[2] + fwd[2] * reach };
    float prev[3] = { head[0], head[1], head[2] };
    if (g_prevValid[hand]) memcpy(prev, g_prevHead[hand], sizeof(prev));
    memcpy(g_prevHead[hand], head, sizeof(prev));
    g_prevValid[hand] = true;

    long dbg = InterlockedExchange(&g_debug, 0);
    if (dbg == 1) {
        ListPawns(player);
        g_listAt = now;
        for (int i = 0; i < g_pawnCount; i++) {
            Vec3f at;
            const wchar_t* nm = NameOf(*(unsigned*)(g_pawns[i] + 4));
            if (!ReadActorLocation(g_pawns[i], at)) continue;
            float dx = at.x - pos[0], dy = at.y - pos[1], dz = at.z - pos[2];
            int team = EnginePawnTeamId((uintptr_t)g_pawns[i]);
            float hp = 0.0f, sh = 0.0f;
            EngineReadPawnHealth((uintptr_t)g_pawns[i], hp, &sh);
            Log("melee debug: %p %ls health %.0f shield %.0f team %d friendly %d dist %.0f",
                g_pawns[i], nm ? nm : L"?", hp, sh, team, IsFriendly(player, g_pawns[i]) ? 1 : 0,
                sqrtf(dx * dx + dy * dy + dz * dz));
        }
    } else if (dbg == 2 && g_debugActor) {
        __try {
            float h = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1]);
            Vec3f dest = { pos[0], pos[1], pos[2] };
            if (h > 0.01f) { dest.x += fwd[0] / h * 200.0f; dest.y += fwd[1] / h * 200.0f; }
            int ok = ((FarMoveFn)kFarMoveActor)(*(void**)kGWorld, g_debugActor, &dest, 0, 1, 0);
            Log("melee debug: moved %p -> %.0f %.0f %.0f ok %d", g_debugActor, dest.x, dest.y, dest.z, ok);
        } __except (EXCEPTION_EXECUTE_HANDLER) { Log("melee debug: move failed"); }
    }

    if (!swinging || (now - g_handHitAt[hand] < 320)) return false;
    if (now - g_listAt > 500) { ListPawns(player); g_listAt = now; }

    float swingDir[3] = { head[0] - prev[0], head[1] - prev[1], head[2] - prev[2] };
    float swingLen = sqrtf(swingDir[0] * swingDir[0] + swingDir[1] * swingDir[1] + swingDir[2] * swingDir[2]);
    if (swingLen > 1e-3f) { swingDir[0] /= swingLen; swingDir[1] /= swingLen; swingDir[2] /= swingLen; }
    else { swingDir[0] = fwd[0]; swingDir[1] = fwd[1]; swingDir[2] = fwd[2]; }

    // Extended forward melee strike direction combining swing velocity, hand forward, and head gaze
    float gazePos[3] = {}, gazeFwd[3] = {};
    float atkDir[2] = { swingDir[0] + fwd[0] * 0.55f, swingDir[1] + fwd[1] * 0.55f };
    if (CameraHeadGaze(gazePos, gazeFwd)) {
        atkDir[0] += gazeFwd[0] * 0.75f;
        atkDir[1] += gazeFwd[1] * 0.75f;
    }
    float atkL = hypotf(atkDir[0], atkDir[1]);
    if (atkL > 1e-3f) { atkDir[0] /= atkL; atkDir[1] /= atkL; }
    else { atkDir[0] = 1.0f; atkDir[1] = 0.0f; }

    const int kSteps = 8;
    const float radius = fmaxf(g_cfg.meleeHitRadius * 1.85f, 0.70f * ws);
    const float halfHeight = fmaxf(radius * 2.0f, 1.15f * ws);
    const float strikeRange = fmaxf(2.15f * ws, 420.0f);
    uint8_t* bestEnemy = nullptr;
    float bestDist2 = 1e30f;
    float bestHitPt[3] = {};
    for (int i = 0; i < g_pawnCount; i++) {
        uint8_t* a = g_pawns[i];
        if (IsFriendly(player, a) || OnCooldown((uintptr_t)a, now)) continue;
        Vec3f at;
        float health = 0;
        if (!EngineReadPawnHealth((uintptr_t)a, health) || health <= 0 || !ReadActorLocation(a, at)) continue;

        bool nearHand = Touches(pos, at, radius + reach, halfHeight);
        float hitPt[3] = { at.x, at.y, at.z };
        bool hit = nearHand;
        if (!hit) {
            for (int s = 0; s <= kSteps; s++) {
                float t = (float)s / kSteps, p[3], q[3];
                for (int k = 0; k < 3; k++) { p[k] = prev[k] + (head[k] - prev[k]) * t; q[k] = pos[k] + (head[k] - pos[k]) * t; }
                if (Touches(p, at, radius, halfHeight)) { memcpy(hitPt, p, sizeof hitPt); hit = true; break; }
                if (Touches(q, at, radius, halfHeight)) { memcpy(hitPt, q, sizeof hitPt); hit = true; break; }
            }
        }
        float dx = at.x - pos[0], dy = at.y - pos[1], dz = at.z - pos[2];
        float hDist = hypotf(dx, dy);
        if (!hit && hDist < strikeRange && fabsf(dz) < halfHeight) {
            float dot = hDist > 1.0f ? (dx * atkDir[0] + dy * atkDir[1]) / hDist : 1.0f;
            if (dot > 0.25f) {
                hit = true;
                hitPt[0] = at.x; hitPt[1] = at.y; hitPt[2] = at.z;
            }
        }
        if (hit) {
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < bestDist2) {
                bestDist2 = d2;
                bestEnemy = a;
                memcpy(bestHitPt, hitPt, sizeof bestHitPt);
            }
        }
    }
    if (bestEnemy) {
        MarkCooldown((uintptr_t)bestEnemy, now);
        g_handHitAt[hand] = now;
        g_target = bestEnemy;
        g_targetAt = now;
        float dmg = fminf(fmaxf(80.0f + swingLen * 0.55f, 80.0f), 140.0f);
        if (ApplyPhysicalMeleeHit(player, bestEnemy, bestHitPt, swingDir, dmg, hand)) {
            VRSound(kSndTake);
            return false;   // Physical hit landed cleanly
        }
        return true;        // Fallback to native scripted lunge strike (RS) so swing still connects
    }
    // Check physical contact against nearby destructible props / crates / boxes (AABB closest-point + cone)
    float punchTip[3] = { pos[0] + fwd[0] * (0.85f * ws), pos[1] + fwd[1] * (0.85f * ws), pos[2] + fwd[2] * (0.85f * ws) };
    float propRad = fmaxf(radius, 0.95f * ws);
    float coneReach = fmaxf(1.65f * ws, 320.0f);
    uint8_t* bestDest = nullptr;
    float bestDestD = 1e30f;
    float bestDestPt[3] = {};
    for (int i = 0; i < g_destructCount; i++) {
        uint8_t* a = g_destructs[i];
        if (!IsLiveObject((uintptr_t)a) || OnCooldown((uintptr_t)a, now)) continue;
        float cp1[3] = {}, cp2[3] = {};
        float d1 = ClosestDestructiblePoint((uintptr_t)a, head, cp1);
        float d2 = ClosestDestructiblePoint((uintptr_t)a, punchTip, cp2);
        float d = d1;
        float* chosen = cp1;
        if (d2 < d) { d = d2; chosen = cp2; }
        bool hit = (d <= propRad);
        if (!hit && d <= coneReach) {
            float dx = chosen[0] - pos[0], dy = chosen[1] - pos[1], dz = chosen[2] - pos[2];
            float hd = hypotf(dx, dy);
            if (fabsf(dz) < halfHeight && (hd < propRad || (hd > 1.0f && (dx * atkDir[0] + dy * atkDir[1]) / hd > 0.25f)))
                hit = true;
        }
        if (hit && d < bestDestD) {
            bestDestD = d;
            bestDest = a;
            memcpy(bestDestPt, chosen, 12);
        }
    }
    if (bestDest) {
        MarkCooldown((uintptr_t)bestDest, now);
        g_handHitAt[hand] = now;
        void* pc = GamePlayerController();
        if (!pc || EngineIsNetworkClient((uintptr_t)player)) return true;
        float mom[3] = { swingDir[0] * 75000.0f, swingDir[1] * 75000.0f, 35000.0f };
        uintptr_t comps[8] = {};
        float cpos[8][3] = {};
        int nm = CollectDestructibleMeshComps((uintptr_t)bestDest, bestDestPt, propRad, comps, cpos);
        int lim = nm < 6 ? nm : 6;
        int okCnt = 0;
        if (lim > 0) {
            for (int m = 0; m < lim; ++m)
                if (EngineTakeDamage((uintptr_t)bestDest, (uintptr_t)pc, (uintptr_t)player, comps[m],
                                     cpos[m], mom, 300.0f, MeleeDamageTypeClass()))
                    ++okCnt;
        } else {
            if (EngineTakeDamage((uintptr_t)bestDest, (uintptr_t)pc, (uintptr_t)player,
                                 TargetHitComponent((uintptr_t)bestDest, false),
                                 bestDestPt, mom, 300.0f, MeleeDamageTypeClass()))
                ++okCnt;
        }
        VRHaptic(hand, 0.78f, 0.06f);
        VRHapticHit();
        VRSound(kSndTake);
        char cn[64] = "?";
        ObjName(ObjClass((uintptr_t)bestDest), cn, sizeof cn);
        Log("melee: hit destructible %s %08X (comps=%d ok=%d dist=%.0f hand=%d)",
            cn, (unsigned)(uintptr_t)bestDest, lim, okCnt, bestDestD, hand);
        return okCnt == 0;   // If native TakeDamage didn't accept hit, trigger native RS melee strike
    }
    return false;
}

void MeleeDebugTest(float damage)
{
    void* player = IKPawn();
    if (!player) { Log("meleetest: no active player pawn"); return; }
    ListPawns(player);
    Vec3f me = {};
    if (!ReadActorLocation(player, me)) { Log("meleetest: cannot read player location"); return; }
    uint8_t* best = nullptr;
    float bestD = 1e9f;
    Vec3f bestAt = {};
    for (int i = 0; i < g_pawnCount; ++i) {
        uint8_t* a = g_pawns[i];
        if (IsFriendly(player, a)) continue;
        float hp = 0.0f;
        Vec3f at = {};
        if (!EngineReadPawnHealth((uintptr_t)a, hp) || hp <= 0.0f || !ReadActorLocation(a, at)) continue;
        float dx = at.x - me.x, dy = at.y - me.y, dz = at.z - me.z;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d < bestD) { bestD = d; best = a; bestAt = at; }
    }
    if (!best) {
        Log("meleetest: no live hostile pawn found (%d total pawns scanned)", g_pawnCount);
        return;
    }
    float hpPos[3] = { bestAt.x, bestAt.y, bestAt.z };
    float dir[3] = { bestAt.x - me.x, bestAt.y - me.y, 0.0f };
    float dmg = damage > 1.0f ? damage : 65.0f;
    Log("meleetest: striking nearest hostile %08X (dist=%.0f uu, dmg=%.0f)", (unsigned)(uintptr_t)best, bestD, dmg);
    ApplyPhysicalMeleeHit(player, best, hpPos, dir, dmg, 1);
}

bool MeleeTargetYaw(int& yaw)
{
    if (!g_target || GetTickCount() - g_targetAt > 400) return false;
    Vec3f me, it;
    if (!ReadActorLocation(IKPawn(), me) || !ReadActorLocation(g_target, it)) return false;
    float dx = it.x - me.x, dy = it.y - me.y;
    if (dx * dx + dy * dy < 1.0f) return false;
    yaw = (int)(atan2f(dy, dx) * 32768.0f / 3.14159265f) & 0xFFFF;
    return true;
}

void MeleeDebug(int what, void* actor)
{
    g_debugActor = (uint8_t*)actor;
    g_debug = what;
}

void MeleeDebugTarget(void** target, float* health)
{
    *target = g_target;
    *health = 0;
    if (g_target) EngineReadPawnHealth((uintptr_t)g_target, *health);
}
