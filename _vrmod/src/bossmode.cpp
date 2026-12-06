// Host-authoritative 1 vs 4 Destroyer Boss Mode on WFC multiplayer & Escalation maps (VR + -flat PC).
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "vrmath.h"
#include "MinHook.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <mutex>
#include <vector>

namespace {

using ::ReadActorLocation;
using ::ReadActorRotation;
inline bool ReadActorLocation(uintptr_t p, Vec3f& v) { return ::ReadActorLocation((void*)p, v); }
inline bool ReadActorRotation(uintptr_t p, int r[3]) { return ::ReadActorRotation((void*)p, r); }

constexpr uintptr_t kRvaGWorld          = 0x2210A9Cu;
constexpr uintptr_t kRvaTnPawnTakeDmg   = 0x0209350u;   // verified TWFC.exe+0x209350 (TnPawn::TakeDamage)
constexpr uintptr_t kRvaTnPawnMpTakeDmg = 0x02A0F20u;   // verified TWFC.exe+0x2A0F20 (TnPlayerPawnMultiplayer::TakeDamage vtable +0x104)
constexpr uintptr_t kRvaTnPawnInitBp    = 0x0204A30u;   // verified TWFC.exe+0x204A30 (native blueprint init on TnPawn+0x10)
constexpr float     kPi               = 3.14159265f;
constexpr float     kDegToRad         = 0.0174532925f;
constexpr float     kUUToRot          = 65536.0f / (2.0f * 3.14159265f);
constexpr float     kRotToRad         = (2.0f * 3.14159265f) / 65536.0f;

struct TArrRaw {
    uint32_t data;
    uint32_t num;
    uint32_t max;
};

struct FStrRaw {
    wchar_t* data;
    int32_t  num;
    int32_t  max;
};

static int g_rotationCursor = 0;

struct BossState {
    bool      active = false;
    bool      isHost = false;
    bool      bossAutobot = false;
    bool      rotationMode = false;
    uint8_t   phase = kBossOff;
    int       durationSec = 360;
    DWORD     matchStartTick = 0;
    DWORD     lastTick = 0;
    DWORD     lastPubTick = 0;
    DWORD     lastSpawnAttemptTick = 0;
    DWORD     endGameTick = 0;
    int       spawnAttempts = 0;
    uint32_t  seq = 0;

    uintptr_t bossPC = 0;
    uintptr_t lastGame = 0;
    uintptr_t lastBossPawn = 0;
    uintptr_t pendingDestroyerPawn = 0;
    DWORD     pendingAt = 0;
    bool      spawningBossPawn = false;
    bool      bossSpawnedAsDestroyer = false;
    bool      bossPlacedSafe = false;
    bool      endGameSent = false;
    bool      autoTravelSent = false;
    bool      dbgForceKill = false;
    bool      dbgForceTimeout = false;
    bool      dbgDoTransform = false;
    int       dbgHitKind = 0;   // 1=fuelhit, 2=armorhit, 3=corehit
    int       dbgHitPlate = 0;
    float     dbgHitDmg = 0.0f;

    uintptr_t cachedSpawnWi = 0;
    float     cachedSpawnPos[3] = {};
    bool      cachedSpawnOk = false;

    // Survivability & Destructible Armor / Rear Fuel Cell
    bool      healthInitialized = false;
    float     bossHp = 1800.0f;
    float     bossMaxHp = 1800.0f;
    float     bossShield = 270.0f;
    float     bossMaxShield = 270.0f;
    float     fuelCellHp = 450.0f;
    float     fuelCellMaxHp = 450.0f;
    uint8_t   armorIntactMask = 0x1Fu;   // 5 frontal plates (CenterChest, LChest, RChest, LShoulder, RShoulder)
    float     plateHp[5] = {};
    DWORD     lastDamageTick = 0;
    float     tankLockRemSec = 0.0f;

    // Native Tank State (live from TnPawn._IsInVehicleForm)
    bool      inTank = false;

    // Auto-Unstuck tracking
    float     unstuckRefPos[3] = {};
    float     stuckAccumSec = 0.0f;
    float     cdUnstuck = 0.0f;

    // VR Grab & Throw counterplay
    float     cdGrab = 0.0f;
    uintptr_t heldHunterPawn = 0;
    uintptr_t grabVictimRbMesh = 0;
    uint8_t   grabVictimSavedPhys = 0;
    bool      grabVictimWasVeh = false;
    uint32_t  grabVictimHash = 0;
    float     grabHoldSec = 0.0f;
    float     grabStaggerDmg = 0.0f;
    float     grabPos[3] = {};
    float     grabVictimMaxHp = 150.0f;
    SavedActorCollision grabSavedCol = {};
    uintptr_t vanillaNetBp = 0;

    DWORD     stompFxUntil = 0;
    int       huntersAlive = 0;
    int       huntersTotal = 0;
    uint32_t  bossNameHash = 0;
    char      bossName[22] = "Destroyer";
};

static BossState g_boss;
static bool g_revTfActive = false;
static bool g_stompActive = false;
static float g_stompElapsed = 0.0f;
static bool g_stompImpacted = false;
static constexpr float kStompDur = 1.05f;
static bool g_dbgTPose = false;
static bool g_dbgCam3P = false;
static float g_dbgCamDist = 1400.0f, g_dbgCamZ = 400.0f, g_dbgCamYaw = 0.0f, g_dbgLookZ = 300.0f;
static bool g_dbgArmorOverride = false;
static uint8_t g_dbgArmorMask = 0x1Fu;

// Native TnPawn::TakeDamage & TnPlayerPawnMultiplayer::TakeDamage hooks
typedef void(__thiscall* TnTakeDamageFn)(
    void* targetVfs, float damage, void* instigatorVfs,
    const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs);
static TnTakeDamageFn g_origTakeDamage = nullptr;
static TnTakeDamageFn g_origMpTakeDamage = nullptr;

// Native TnPawn Blueprint initializer (reads TnTransformer* at pawn+0x578, builds forms/meshes/collision)
typedef void(__fastcall* PFN_TnPawnInitBp)(void* pawnVfs, void* edx);
static PFN_TnPawnInitBp g_origPawnInitBp = nullptr;

static uint32_t ReadU32Local(uintptr_t a, bool* ok = nullptr)
{
    uint32_t v = 0;
    bool r = a >= 0x10000 && ReadMem(a, &v, 4);
    if (ok) *ok = r;
    return r ? v : 0;
}

static float ReadF32Local(uintptr_t a, float def = 0.0f)
{
    float v = def;
    if (a >= 0x10000) ReadMem(a, &v, 4);
    return isfinite(v) ? v : def;
}

static int ReadPriTeamIdx(uintptr_t pri)
{
    if (!pri || !IsLiveObject(pri)) return -1;
    static int oTeam = -2, oTeamIdx = -2;
    if (oTeam == -2) {
        oTeam = PropOffset("Engine.PlayerReplicationInfo.Team");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
    }
    if (oTeam < 0 || oTeamIdx < 0) return -1;
    uintptr_t team = ReadU32Local(pri + oTeam);
    if (!team || !IsLiveObject(team)) return -1;
    int32_t idx = -1;
    return (ReadMem(team + oTeamIdx, &idx, 4) && (idx == 0 || idx == 1)) ? idx : -1;
}

static int ReadPawnTeamIdx(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return -1;
    static int oPawnPri = -2;
    if (oPawnPri == -2) oPawnPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
    if (oPawnPri < 0) return -1;
    return ReadPriTeamIdx(ReadU32Local(pawn + oPawnPri));
}

static int ReadPcTeamIdx(uintptr_t pc)
{
    if (!pc || !IsLiveObject(pc)) return -1;
    static int oPcPri = -2;
    if (oPcPri == -2) oPcPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
    if (oPcPri < 0) return -1;
    return ReadPriTeamIdx(ReadU32Local(pc + oPcPri));
}

static bool DetectBossFromWorldUrl(uintptr_t wi, bool& outAutobot);
static void EnsureDestroyerVisible(uintptr_t pawn, bool forceReattach = false);
static void EnsureDestroyerHitbox(uintptr_t pawn, bool inTank);
static void AlignDestroyerMeshToFloor(uintptr_t pawn, uintptr_t chassis, float targetColH, float rawColH);

static void __fastcall HookTnPawnInitBlueprint(void* pawnVfs, void* edx)
{
    if (!g_origPawnInitBp) return;
    bool swappedClientBoss = false;
    uintptr_t swappedPawn = 0;
    if (pawnVfs && (uintptr_t)pawnVfs > 0x10000u) {
        const uintptr_t pawn = (uintptr_t)pawnVfs - 0x10u;
        bool isBossPawn = g_boss.spawningBossPawn;
        if (!isBossPawn && pawn && IsLiveObject(pawn)) {
            if (!g_boss.isHost && !BossModeIsMatchActive()) {
                VrNetBossPkt earlyBp = {};
                if (NetGetRemoteBossPacket(earlyBp) && earlyBp.phase >= kBossWaiting && earlyBp.phase <= kBossDestroyerWin) {
                    g_boss.active = true;
                    g_boss.isHost = false;
                    g_boss.phase = earlyBp.phase;
                    g_boss.bossAutobot = (earlyBp.flags & kVrBossAutobot) != 0;
                    g_boss.bossNameHash = earlyBp.bossNameHash;
                } else {
                    static int oWi = -2;
                    if (oWi == -2) oWi = PropOffset("Engine.Actor.WorldInfo");
                    uintptr_t wi = (oWi >= 0) ? ReadU32Local(pawn + oWi) : 0;
                    bool urlAut = false;
                    if (wi && DetectBossFromWorldUrl(wi, urlAut)) {
                        g_boss.active = true;
                        g_boss.isHost = false;
                        g_boss.phase = kBossActive;
                        g_boss.bossAutobot = urlAut;
                    } else if (NetClientJoinedBossMode()) {
                        g_boss.active = true;
                        g_boss.isHost = false;
                        g_boss.phase = kBossActive;
                    }
                }
            }
            if (BossModeIsMatchActive()) {
                static int oCtrl = -2;
                if (oCtrl == -2) oCtrl = PropOffset("Engine.Pawn.Controller");
                uintptr_t ctrl = (oCtrl >= 0) ? ReadU32Local(pawn + oCtrl) : 0;
                if (g_boss.isHost && g_boss.bossPC && ctrl == g_boss.bossPC) {
                    isBossPawn = true;
                } else if (!g_boss.isHost) {
                    const int bossTeam = g_boss.bossAutobot ? 0 : 1;
                    const int pt = ReadPawnTeamIdx(pawn);
                    uint32_t pHash = EnginePawnPlayerNameHash(pawn);
                    uintptr_t oldBp = ReadU32Local(pawn + 0x578u);
                    char oldBpPath[128] = "";
                    if (oldBp && IsLiveObject(oldBp)) ObjPath(oldBp, oldBpPath, sizeof oldBpPath);
                    uintptr_t localPawn = (uintptr_t)CameraFirstPersonPawn();
                    if (strstr(oldBpPath, "SoldierTankDec_ROBODEF") || strstr(oldBpPath, "SoldierTankAut_ROBODEF")) {
                        isBossPawn = true;
                    } else if (oldBp == 0 && pawn != localPawn) {
                        // Standard MP Hunter blueprints are always in PackageMap; only Destroyer arrives NULL
                        isBossPawn = true;
                    } else if (pt >= 0) {
                        isBossPawn = (pt == bossTeam);
                    } else if (g_boss.bossNameHash && pHash == g_boss.bossNameHash) {
                        isBossPawn = true;
                    }
                    Log("boss: client InitBlueprint pawn=%08X oldBp=%08X (%s) pt=%d bossTeam=%d nameHash=%08X bossHash=%08X isBoss=%d",
                        (unsigned)pawn, (unsigned)oldBp, oldBpPath, pt, bossTeam, pHash, g_boss.bossNameHash, isBossPawn ? 1 : 0);
                }
            }
        }
        if (isBossPawn && pawn && IsLiveObject(pawn)) {
            if (!EngineDestroyerLoaded(g_boss.bossAutobot)) {
                EnginePreloadDestroyer(g_boss.bossAutobot, true);
            }
            uintptr_t chassis = EngineDestroyerChassis(g_boss.bossAutobot);
            if (chassis && IsLiveObject(chassis)) {
                AlignDestroyerMeshToFloor(0, chassis, 500.0f, 800.0f);
                uintptr_t oldBp = ReadU32Local(pawn + 0x578u);
                uint32_t newBp = (uint32_t)chassis;
                memcpy((void*)(pawn + 0x578u), &newBp, 4);
                if (!g_boss.isHost) {
                    swappedClientBoss = true;
                    swappedPawn = pawn;
                }
                char oldP[128] = "", newP[128] = "";
                if (oldBp && IsLiveObject(oldBp)) ObjPath(oldBp, oldP, sizeof oldP);
                ObjPath(chassis, newP, sizeof newP);
                Log("boss: HookTnPawnInitBlueprint swapped pawn=%08X bp=%08X (%s) -> %08X (%s) aut=%d",
                    (unsigned)pawn, (unsigned)oldBp, oldP, (unsigned)chassis, newP, g_boss.bossAutobot ? 1 : 0);
            }
        }
    }
    g_origPawnInitBp(pawnVfs, edx);
    if (swappedClientBoss && swappedPawn && IsLiveObject(swappedPawn)) {
        EnsureDestroyerVisible(swappedPawn, true);
        EnsureDestroyerHitbox(swappedPawn, false);
    }
}

static float WrapAngleRad(float a)
{
    while (a >  kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

static uintptr_t OutermostPkg(uintptr_t o)
{
    for (int i = 0; o && i < 16; ++i) {
        uintptr_t p = ObjOuter(o);
        if (!p) return o;
        o = p;
    }
    return o;
}

static uint32_t Fnv1aLowerAscii(const char* s)
{
    uint32_t h = 2166136261u;
    for (int i = 0; s && s[i]; ++i) {
        uint8_t c = (uint8_t)s[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static void ReadPriNameAscii(uintptr_t pri, char* out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    static int oName = -2;
    if (oName == -2) oName = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
    if (!pri || oName < 0) return;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(pri + oName, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 0 || fs.num > 128) return;
    wchar_t wbuf[64] = {};
    int take = std::min((int)fs.num, 63);
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return;
    int o = 0;
    for (int i = 0; i < take && wbuf[i] && o < cap - 1; ++i) {
        wchar_t c = wbuf[i];
        out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[o] = 0;
}

static void ReadUrlFromWorld(uintptr_t wi, std::string& outUrl)
{
    outUrl.clear();
    if (!wi || !IsLiveObject(wi)) return;
    static int oUrl = -2;
    if (oUrl == -2) oUrl = PropOffset("Engine.WorldInfo.URL");
    if (oUrl < 0) return;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(wi + oUrl, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 1 || fs.num > 1024) return;
    wchar_t wb[512] = {};
    int take = std::min((int)fs.num, 511);
    if (!ReadMem(fs.ptr, wb, (size_t)take * 2)) return;
    for (int i = 0; i < take && wb[i]; ++i)
        outUrl.push_back((wb[i] >= 0x20 && wb[i] < 0x7F) ? (char)wb[i] : '?');
}

static bool ParseUrlInt(const std::string& url, const char* key, int& outVal)
{
    if (url.empty() || !key) return false;
    std::string pat = std::string("?") + key + "=";
    for (size_t pos = 0; pos < url.size(); ++pos) {
        if (!_strnicmp(url.c_str() + pos, pat.c_str(), pat.size())) {
            outVal = atoi(url.c_str() + pos + pat.size());
            return true;
        }
    }
    return false;
}

static bool DetectBossFromWorldUrl(uintptr_t wi, bool& outAutobot)
{
    if (!wi || !IsLiveObject(wi)) return false;
    std::string url;
    ReadUrlFromWorld(wi, url);
    int ub = 0, uf = -1;
    if (!ParseUrlInt(url, "BossMode", ub) || ub == 0) return false;
    ParseUrlInt(url, "BossFaction", uf);
    outAutobot = (uf > 0);
    return true;
}

static uintptr_t ResolveDamageTypeClass(bool explosive, bool melee)
{
    if (melee) {
        if (uintptr_t c = FindObject("TransGame.TnDamageTypeMelee")) return c;
    }
    if (explosive) {
        if (uintptr_t c = FindObject("TransGame.TnDamageTypeHeavyTankShell")) return c;
        if (uintptr_t c = FindObject("TransGame.TnDamageTypeExplosion")) return c;
    }
    if (uintptr_t c = FindObject("TransGame.TnDamageType")) return c;
    return FindObject("Engine.DamageType");
}

static void WritePawnHealthSafe(uintptr_t pawn, float newHp, float* optNewMax = nullptr)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oHp = -2, oHpMax = -2;
    static bool hpIsFloat = false;
    if (oHp == -2) {
        oHp = PropOffset("Engine.Pawn.Health");
        oHpMax = PropOffset("Engine.Pawn.HealthMax");
        uintptr_t p = FindObject("Engine.Pawn.Health");
        if (p) {
            char cn[64] = "";
            ObjName(ObjClass(p), cn, sizeof cn);
            hpIsFloat = (strstr(cn, "Float") != nullptr);
        }
    }
    if (oHp >= 0) {
        if (hpIsFloat) memcpy((void*)(pawn + oHp), &newHp, 4);
        else {
            int32_t iv = (int32_t)lroundf(newHp);
            memcpy((void*)(pawn + oHp), &iv, 4);
        }
    }
    if (optNewMax && oHpMax >= 0) {
        float hm = *optNewMax;
        memcpy((void*)(pawn + oHpMax), &hm, 4);
    }
}

static bool ReadPawnInVehicleForm(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oInVeh = -2, oMesh = -2, oSkelMesh = -2;
    static uint32_t mInVeh = 0;
    if (oInVeh == -2) {
        oInVeh    = PropOffset("TransGame.TnPawn._IsInVehicleForm", &mInVeh);
        oMesh     = PropOffset("Engine.Pawn.Mesh");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    }
    if (oInVeh >= 0 && mInVeh && (ReadU32Local(pawn + oInVeh) & mInVeh) != 0)
        return true;
    // Live skeletal mesh prefix check works for both local & remote MP Destroyer pawns (VH_SoldierTank...)
    if (oMesh >= 0 && oSkelMesh >= 0) {
        uintptr_t mesh = ReadU32Local(pawn + oMesh);
        if (mesh && IsLiveObject(mesh)) {
            uintptr_t sm = ReadU32Local(mesh + oSkelMesh);
            if (sm && IsLiveObject(sm)) {
                char nm[64] = "";
                if (ObjName(sm, nm, sizeof nm) && _strnicmp(nm, "VH_", 3) == 0)
                    return true;
            }
        }
    }
    return BossModeLocalIsBoss() && g_boss.lastBossPawn == pawn && IKPawnIsVehicle();
}

static void SetPawnTransformingEnabled(uintptr_t pawn, bool enabled)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oTrEn = -2, oDisTr = -2;
    static uint32_t mTrEn = 0, mDisTr = 0;
    if (oTrEn == -2) {
        oTrEn  = PropOffset("TransGame.TnPawn._TransformingEnabled", &mTrEn);
        oDisTr = PropOffset("TransGame.TnTransformer.DisableTransformationControl", &mDisTr);
    }
    if (oTrEn >= 0 && mTrEn) {
        uint32_t v = ReadU32Local(pawn + oTrEn);
        uint32_t nv = enabled ? (v | mTrEn) : (v & ~mTrEn);
        if (nv != v) memcpy((void*)(pawn + oTrEn), &nv, 4);
    }
    if (enabled && oDisTr >= 0 && mDisTr) {
        uintptr_t bp = ReadU32Local(pawn + 0x578u);
        if (bp && IsLiveObject(bp)) {
            uint32_t v = ReadU32Local(bp + oDisTr);
            if (v & mDisTr) {
                uint32_t nv = v & ~mDisTr;
                memcpy((void*)(bp + oDisTr), &nv, 4);
            }
        }
    }
}

static bool TriggerNativeTransformToggle(uintptr_t pc, uintptr_t pawn)
{
    static uintptr_t fnPcPressTf = 0, fnPcTf = 0, fnPcSrvTf = 0, fnPawnSrvTf = 0;
    static uint16_t szPcPress = 0, szPcTf = 0, szPcSrv = 0, szPawnSrv = 0;
    static bool s_loggedOnce = false;
    if (!ObjCount()) return false;
    uintptr_t fnCls = FindObject("Function", FindObject("Class"));
    if (fnCls) {
        if (!fnPcPressTf || !IsLiveObject(fnPcPressTf)) {
            fnPcPressTf = FindObject("TransGame.TnPlayerController.PressTransform", fnCls);
            if (fnPcPressTf) szPcPress = EngineFuncParmsSize(fnPcPressTf);
        }
        if (!fnPcTf || !IsLiveObject(fnPcTf)) {
            fnPcTf = FindObject("TransGame.TnPlayerController.Transform", fnCls);
            if (fnPcTf) szPcTf = EngineFuncParmsSize(fnPcTf);
        }
        if (!fnPcSrvTf || !IsLiveObject(fnPcSrvTf)) {
            fnPcSrvTf = FindObject("TransGame.TnPlayerController.ServerTransform", fnCls);
            if (fnPcSrvTf) szPcSrv = EngineFuncParmsSize(fnPcSrvTf);
        }
        if (!fnPawnSrvTf || !IsLiveObject(fnPawnSrvTf)) {
            fnPawnSrvTf = FindObject("TransGame.TnPawn.ServerTransform", fnCls);
            if (fnPawnSrvTf) szPawnSrv = EngineFuncParmsSize(fnPawnSrvTf);
        }
        if (!s_loggedOnce) {
            s_loggedOnce = true;
            Log("boss: native transform fns: pcPress=%08X(%u) pcTf=%08X(%u) pcSrv=%08X(%u) pawnSrv=%08X(%u)",
                (unsigned)fnPcPressTf, (unsigned)szPcPress,
                (unsigned)fnPcTf, (unsigned)szPcTf,
                (unsigned)fnPcSrvTf, (unsigned)szPcSrv,
                (unsigned)fnPawnSrvTf, (unsigned)szPawnSrv);
        }
    }
    alignas(16) uint8_t buf[64] = {};
    if (pc && IsLiveObject(pc)) {
        if (fnPcPressTf && szPcPress == 0) {
            EngineProcessEvent(pc, fnPcPressTf, buf);
            return true;
        }
        if (fnPcTf && szPcTf <= sizeof(buf)) {
            EngineProcessEvent(pc, fnPcTf, buf);
            return true;
        }
        if (fnPcSrvTf && szPcSrv <= sizeof(buf)) {
            EngineProcessEvent(pc, fnPcSrvTf, buf);
            return true;
        }
    }
    if (pawn && IsLiveObject(pawn) && fnPawnSrvTf && szPawnSrv <= sizeof(buf)) {
        EngineProcessEvent(pawn, fnPawnSrvTf, buf);
        return true;
    }
    if (pc && IsLiveObject(pc)) {
        return EngineConsoleCommand(pc, "Transform");
    }
    return false;
}

struct ArmorVisualSlot {
    uintptr_t actor = 0;
    uintptr_t comp = 0;
    int group = 0;
    int pieceIdx = 0;
    int countInGroup = 1;
    int boneIdx = -1;
    char boneName[64] = "";
    float loc[3] = {};
    int rot[3] = {};
    float sc[3] = { 1.0f, 1.0f, 1.0f };
    bool hidden = false;
    bool logged = false;
};

static constexpr int kMaxArmorVisuals = 16;
static ArmorVisualSlot g_armorVis[kMaxArmorVisuals] = {};
static int g_armorVisCount = 0;
static uintptr_t g_armorVisPawn = 0;
static uintptr_t g_armorVisMesh = 0;
static uintptr_t g_armorVisSkel = 0;
static bool g_armorVisInTank = false;
static DestroyerArmorMeshInfo g_armorCache[2][16] = {};
static int g_armorCacheCount[2] = { -1, -1 };

static void CleanupDestroyerArmorVisuals()
{
    static uintptr_t fnDestroy = 0;
    static uint16_t szDestroy = 0;
    static int oActHid = -2, oActDrawSc = -2, oPrimHid = -2, oCompScale = -2, oNeedsReatt = -2;
    static uint32_t mActHid = 0, mPrimHid = 0, mNeedsReatt = 0;
    if (oActHid == -2) {
        oActHid     = PropOffset("Engine.Actor.bHidden", &mActHid);
        oActDrawSc  = PropOffset("Engine.Actor.DrawScale");
        oPrimHid    = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHid);
        oCompScale  = PropOffset("Engine.ActorComponent.Scale");
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
    }
    static bool s_destroySearched = false;
    if (!s_destroySearched && EngineReady()) {
        s_destroySearched = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = fnCls ? FindObject("Engine.Actor.Destroy", fnCls) : 0;
        if (!fnDestroy && g_armorVisCount > 0 && g_armorVis[0].actor && IsLiveObject(g_armorVis[0].actor)) {
            if (uintptr_t aCls = ObjClass(g_armorVis[0].actor)) fnDestroy = EngineFindFunctionOnClass(aCls, "Destroy");
        }
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
    }
    int cleaned = 0;
    float hidePos[3] = { 0.0f, 0.0f, -60000.0f };
    for (int i = 0; i < g_armorVisCount; ++i) {
        auto& s = g_armorVis[i];
        if (s.actor && IsLiveObject(s.actor)) {
            if (oActHid >= 0 && mActHid) {
                uint32_t v = ReadU32Local(s.actor + oActHid) | mActHid;
                memcpy((void*)(s.actor + oActHid), &v, 4);
            }
            if (oActDrawSc >= 0) { float tiny = 0.0001f; memcpy((void*)(s.actor + oActDrawSc), &tiny, 4); }
            if (s.comp && IsLiveObject(s.comp)) {
                *(volatile uint32_t*)(s.comp + 0xF0u) |= 4u;
                if (oPrimHid >= 0 && mPrimHid) {
                    uint32_t v = ReadU32Local(s.comp + oPrimHid) | mPrimHid;
                    memcpy((void*)(s.comp + oPrimHid), &v, 4);
                }
                if (oCompScale >= 0) { float tiny = 0.0001f; memcpy((void*)(s.comp + oCompScale), &tiny, 4); }
                if (oNeedsReatt >= 0 && mNeedsReatt) {
                    uint32_t rv = ReadU32Local(s.comp + oNeedsReatt) | mNeedsReatt;
                    memcpy((void*)(s.comp + oNeedsReatt), &rv, 4);
                }
            }
            EngineActorMoveTo(s.actor, hidePos, true);
            if (fnDestroy && szDestroy <= 16) {
                alignas(16) uint8_t dbuf[16] = {};
                EngineProcessEvent(s.actor, fnDestroy, dbuf);
            }
            ++cleaned;
        }
        s = {};
    }
    if (cleaned > 0) Log("boss: cleaned up %d armor visuals (fnDestroy=%08X sz=%u)", cleaned, (unsigned)fnDestroy, szDestroy);
    g_armorVisCount = 0;
    g_armorVisPawn = 0;
    g_armorVisMesh = 0;
    g_armorVisSkel = 0;
}

static bool ArmorSlotShouldShow(const ArmorVisualSlot& s, bool inTank, uint8_t armorMask, float fuelCellHp)
{
    if (inTank) {
        return (s.group == 3) && (fuelCellHp > 0.0f);
    }
    if (s.group == 0) {
        if (s.countInGroup >= 2) {
            if (s.pieceIdx == 0) return (armorMask & 0x09u) != 0;   // Center | LChest
            return (armorMask & 0x11u) != 0;                        // Center | RChest
        }
        return (armorMask & 0x19u) != 0;
    }
    if (s.group == 1) {
        if (s.countInGroup >= 2) {
            if (s.pieceIdx == 0) return (armorMask & 0x03u) != 0;   // Center | LShoulder
            return (armorMask & 0x05u) != 0;                        // Center | RShoulder
        }
        return (armorMask & 0x07u) != 0;
    }
    if (s.group == 2) {
        return true;   // BackArmor always shown in Robot mode
    }
    return false;
}

static void UpdateDestroyerArmorVisuals(uintptr_t bossPawn, bool inTank, uint8_t armorMask, float fuelCellHp, bool autobot)
{
    uint8_t dbgM = 0;
    if (BossModeDebugArmorMask(dbgM)) armorMask = dbgM;

    static int oMesh = -2, oSkel = -2, oComps = -2, oOwner = -2;
    static int oPrimHid = -2, oOwnerNoSee = -2, oOnlyOwner = -2, oIgnOwnerHid = -2, oNeedsReatt = -2;
    static int oCompTrans = -2, oCompRot = -2, oCompScale = -2, oCompScale3D = -2, oBoundsScale = -2;
    static int oAllowCull = -2, oCachedMax = -2, oLdMax = -2, oMcMats = -2;
    static int oActCol = -2, oActBlk = -2, oActProj = -2, oActHid = -2, oActPhys = -2, oActLife = -2;
    static int oActWorldCol = -2, oActPlaceCol = -2, oActDrawSc = -2;
    static int oPrimCol = -2, oPrimBlk = -2, oPrimZ = -2, oPrimNZ = -2, oPrimRB = -2;
    static uint32_t mPrimHid = 0, mOwnerNoSee = 0, mOnlyOwner = 0, mIgnOwnerHid = 0, mNeedsReatt = 0, mAllowCull = 0;
    static uint32_t mActCol = 0, mActBlk = 0, mActProj = 0, mActHid = 0, mActWorldCol = 0, mActPlaceCol = 0;
    static uint32_t mPrimCol = 0, mPrimBlk = 0, mPrimZ = 0, mPrimNZ = 0, mPrimRB = 0;
    static uintptr_t kActorCls = 0, defKActor = 0, defSmc = 0;
    static uintptr_t skActorCls = 0, defSkActor = 0, defSkc = 0;
    static int oDefSm = -2, oDefSkSm = -2, oDefSk = -2;
    static uintptr_t fnSetLoc = 0, fnSetRot = 0, fnSetHid = 0, fnCompSetHid = 0;
    static uint16_t szSetLoc = 0, szSetRot = 0, szSetHid = 0, szCompSetHid = 0;
    static int oSetHidArg = -1, oCompSetHidArg = -1;
    static uint32_t mSetHidArg = 0, mCompSetHidArg = 0;
    if (oMesh == -2) {
        oMesh        = PropOffset("Engine.Pawn.Mesh");
        oSkel        = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oComps       = PropOffset("Engine.Actor.Components");
        oOwner       = PropOffset("Engine.ActorComponent.Owner");
        oPrimHid     = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHid);
        oOwnerNoSee  = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee);
        oOnlyOwner   = PropOffset("Engine.PrimitiveComponent.bOnlyOwnerSee", &mOnlyOwner);
        oIgnOwnerHid = PropOffset("Engine.PrimitiveComponent.bIgnoreOwnerHidden", &mIgnOwnerHid);
        oNeedsReatt  = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oCompTrans   = PropOffset("Engine.ActorComponent.Translation");
        if (oCompTrans < 0) oCompTrans = PropOffset("Engine.PrimitiveComponent.Translation");
        oCompRot     = PropOffset("Engine.ActorComponent.Rotation");
        if (oCompRot < 0) oCompRot = PropOffset("Engine.PrimitiveComponent.Rotation");
        oCompScale   = PropOffset("Engine.ActorComponent.Scale");
        oCompScale3D = PropOffset("Engine.PrimitiveComponent.Scale3D");
        if (oCompScale3D < 0) oCompScale3D = PropOffset("Engine.ActorComponent.Scale3D");
        oBoundsScale = PropOffset("Engine.PrimitiveComponent.BoundsScale");
        oAllowCull   = PropOffset("Engine.PrimitiveComponent.bAllowCullDistanceVolume", &mAllowCull);
        oCachedMax   = PropOffset("Engine.PrimitiveComponent.CachedMaxDrawDistance");
        oLdMax       = PropOffset("Engine.PrimitiveComponent.LDMaxDrawDistance");
        oMcMats      = PropOffset("Engine.MeshComponent.Materials");
        oActCol      = PropOffset("Engine.Actor.bCollideActors", &mActCol);
        oActBlk      = PropOffset("Engine.Actor.bBlockActors", &mActBlk);
        oActWorldCol = PropOffset("Engine.Actor.bCollideWorld", &mActWorldCol);
        oActPlaceCol = PropOffset("Engine.Actor.bCollideWhenPlacing", &mActPlaceCol);
        oActProj     = PropOffset("Engine.Actor.bProjTarget", &mActProj);
        oActHid      = PropOffset("Engine.Actor.bHidden", &mActHid);
        oActPhys     = PropOffset("Engine.Actor.Physics");
        oActLife     = PropOffset("Engine.Actor.LifeSpan");
        oActDrawSc   = PropOffset("Engine.Actor.DrawScale");
        oPrimCol     = PropOffset("Engine.PrimitiveComponent.CollideActors", &mPrimCol);
        oPrimBlk     = PropOffset("Engine.PrimitiveComponent.BlockActors", &mPrimBlk);
        oPrimZ       = PropOffset("Engine.PrimitiveComponent.BlockZeroExtent", &mPrimZ);
        oPrimNZ      = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mPrimNZ);
        oPrimRB      = PropOffset("Engine.PrimitiveComponent.BlockRigidBody", &mPrimRB);
        oDefSm       = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oDefSkSm     = PropOffset("Engine.SkeletalMeshActor.SkeletalMeshComponent");
        oDefSk       = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        kActorCls    = FindObject("Engine.KActorSpawnable");
        defKActor    = FindObject("Engine.Default__KActorSpawnable");
        defSmc       = FindObject("Engine.Default__KActorSpawnable.StaticMeshComponent0");
        skActorCls   = FindObject("Engine.SkeletalMeshActorSpawnable");
        defSkActor   = FindObject("Engine.Default__SkeletalMeshActorSpawnable");
        defSkc       = FindObject("Engine.Default__SkeletalMeshActorSpawnable.SkeletalMeshComponent0");
    }

    if (!bossPawn || !IsLiveObject(bossPawn) || oMesh < 0 || oSkel < 0) {
        if (g_armorVisCount > 0) CleanupDestroyerArmorVisuals();
        return;
    }
    uintptr_t pm = ReadU32Local(bossPawn + oMesh);
    uintptr_t curSkel = (pm && IsLiveObject(pm)) ? ReadU32Local(pm + oSkel) : 0;
    if (!pm || !curSkel || !IsLiveObject(curSkel)) {
        if (g_armorVisCount > 0) CleanupDestroyerArmorVisuals();
        return;
    }

    if (bossPawn != g_armorVisPawn || g_armorVisCount == 0) {
        CleanupDestroyerArmorVisuals();
        const int side = autobot ? 1 : 0;
        if (g_armorCacheCount[side] <= 0) {
            g_armorCacheCount[side] = EngineQueryDestroyerArmorAssets(autobot, g_armorCache[side], 16);
        }
        const int nAssets = g_armorCacheCount[side];
        if (nAssets <= 0) return;

        g_armorVisPawn = bossPawn;
        g_armorVisMesh = pm;
        g_armorVisSkel = curSkel;
        g_armorVisInTank = inTank;

        int grpCount[4] = {};
        for (int i = 0; i < nAssets; ++i) {
            int g = g_armorCache[side][i].group;
            if (g >= 0 && g < 4) ++grpCount[g];
        }

        Vec3f bLoc = {};
        ReadActorLocation(bossPawn, bLoc);
        int zeroRot[3] = {};

        for (int i = 0; i < nAssets && g_armorVisCount < kMaxArmorVisuals; ++i) {
            const auto& info = g_armorCache[side][i];
            if (!info.boneFName && !info.boneName[0]) continue;

            // Compose local transform chain: Socket * Piece * Factory * ComponentTemplate
            Mat3 r = RotatorToMat(info.sockRot[0], info.sockRot[1], info.sockRot[2]);
            Vec3 p = {
                isfinite(info.sockLoc[0]) ? info.sockLoc[0] : 0.0f,
                isfinite(info.sockLoc[1]) ? info.sockLoc[1] : 0.0f,
                isfinite(info.sockLoc[2]) ? info.sockLoc[2] : 0.0f
            };
            float sc[3] = {
                (isfinite(info.sockScale[0]) && fabsf(info.sockScale[0]) > 1e-3f) ? info.sockScale[0] : 1.0f,
                (isfinite(info.sockScale[1]) && fabsf(info.sockScale[1]) > 1e-3f) ? info.sockScale[1] : 1.0f,
                (isfinite(info.sockScale[2]) && fabsf(info.sockScale[2]) > 1e-3f) ? info.sockScale[2] : 1.0f
            };
            auto applyLocal = [&](const float loc[3], const int rot[3], const float stepSc[3]) {
                Vec3 off = {
                    (isfinite(loc[0]) && fabsf(loc[0]) < 2000.0f ? loc[0] : 0.0f) * sc[0],
                    (isfinite(loc[1]) && fabsf(loc[1]) < 2000.0f ? loc[1] : 0.0f) * sc[1],
                    (isfinite(loc[2]) && fabsf(loc[2]) < 2000.0f ? loc[2] : 0.0f) * sc[2]
                };
                Vec3 ro = Mul(r, off);
                p.x += ro.x; p.y += ro.y; p.z += ro.z;
                r = Mul(r, RotatorToMat(rot[0], rot[1], rot[2]));
                sc[0] *= stepSc[0]; sc[1] *= stepSc[1]; sc[2] *= stepSc[2];
            };
            float one3[3] = { 1.0f, 1.0f, 1.0f };
            applyLocal(info.pieceLoc, info.pieceRot, one3);
            applyLocal(info.facLoc, info.facRot, one3);
            float baseC = (isfinite(info.compScale) && fabsf(info.compScale) > 1e-3f && fabsf(info.compScale) < 100.0f) ? info.compScale : 1.0f;
            float compSc[3] = {
                baseC * ((isfinite(info.compScale3D[0]) && fabsf(info.compScale3D[0]) > 1e-3f) ? info.compScale3D[0] : 1.0f),
                baseC * ((isfinite(info.compScale3D[1]) && fabsf(info.compScale3D[1]) > 1e-3f) ? info.compScale3D[1] : 1.0f),
                baseC * ((isfinite(info.compScale3D[2]) && fabsf(info.compScale3D[2]) > 1e-3f) ? info.compScale3D[2] : 1.0f)
            };
            applyLocal(info.compLoc, info.compRot, compSc);
            int finRot[3] = {};
            MatToRotator(r, finRot[0], finRot[1], finRot[2]);

            uintptr_t spawnedAct = 0, comp = 0;
            if (info.staticMesh && IsLiveObject(info.staticMesh) && kActorCls && defKActor && defSmc && oDefSm >= 0) {
                uint32_t origM = ReadU32Local(defSmc + oDefSm);
                uint32_t origAC = (oActCol >= 0) ? ReadU32Local(defKActor + oActCol) : 0;
                uint32_t origAB = (oActBlk >= 0) ? ReadU32Local(defKActor + oActBlk) : 0;
                uint32_t origAW = (oActWorldCol >= 0) ? ReadU32Local(defKActor + oActWorldCol) : 0;
                uint32_t origAP = (oActPlaceCol >= 0) ? ReadU32Local(defKActor + oActPlaceCol) : 0;
                uint32_t origAH = (oActHid >= 0) ? ReadU32Local(defKActor + oActHid) : 0;
                uint8_t  origPh = (oActPhys >= 0) ? *(const uint8_t*)(defKActor + oActPhys) : 0;
                uint32_t origPC = (oPrimCol >= 0) ? ReadU32Local(defSmc + oPrimCol) : 0;
                uint32_t origPB = (oPrimBlk >= 0) ? ReadU32Local(defSmc + oPrimBlk) : 0;
                uint32_t origPZ = (oPrimZ >= 0)   ? ReadU32Local(defSmc + oPrimZ)   : 0;
                uint32_t origPN = (oPrimNZ >= 0)  ? ReadU32Local(defSmc + oPrimNZ)  : 0;
                uint32_t origPR = (oPrimRB >= 0)  ? ReadU32Local(defSmc + oPrimRB)  : 0;

                uint32_t m32 = (uint32_t)info.staticMesh;
                memcpy((void*)(defSmc + oDefSm), &m32, 4);
                auto clrDef = [](uintptr_t o, int off, uint32_t m) {
                    if (off >= 0 && m) { uint32_t nv = ReadU32Local(o + off) & ~m; memcpy((void*)(o + off), &nv, 4); }
                };
                clrDef(defKActor, oActCol, mActCol); clrDef(defKActor, oActBlk, mActBlk);
                clrDef(defKActor, oActWorldCol, mActWorldCol); clrDef(defKActor, oActPlaceCol, mActPlaceCol);
                clrDef(defKActor, oActHid, mActHid);
                if (oActPhys >= 0) *(volatile uint8_t*)(defKActor + oActPhys) = 0;   // PHYS_None before spawn!
                clrDef(defSmc, oPrimCol, mPrimCol); clrDef(defSmc, oPrimBlk, mPrimBlk);
                clrDef(defSmc, oPrimZ, mPrimZ);     clrDef(defSmc, oPrimNZ, mPrimNZ);
                clrDef(defSmc, oPrimRB, mPrimRB);

                spawnedAct = EngineSpawnActor(kActorCls, &bLoc.x, zeroRot, 0, true);

                memcpy((void*)(defSmc + oDefSm), &origM, 4);
                if (oActCol >= 0) memcpy((void*)(defKActor + oActCol), &origAC, 4);
                if (oActBlk >= 0) memcpy((void*)(defKActor + oActBlk), &origAB, 4);
                if (oActWorldCol >= 0) memcpy((void*)(defKActor + oActWorldCol), &origAW, 4);
                if (oActPlaceCol >= 0) memcpy((void*)(defKActor + oActPlaceCol), &origAP, 4);
                if (oActHid >= 0) memcpy((void*)(defKActor + oActHid), &origAH, 4);
                if (oActPhys >= 0) *(volatile uint8_t*)(defKActor + oActPhys) = origPh;
                if (oPrimCol >= 0) memcpy((void*)(defSmc + oPrimCol), &origPC, 4);
                if (oPrimBlk >= 0) memcpy((void*)(defSmc + oPrimBlk), &origPB, 4);
                if (oPrimZ >= 0)   memcpy((void*)(defSmc + oPrimZ),   &origPZ, 4);
                if (oPrimNZ >= 0)  memcpy((void*)(defSmc + oPrimNZ),  &origPN, 4);
                if (oPrimRB >= 0)  memcpy((void*)(defSmc + oPrimRB),  &origPR, 4);

                if (spawnedAct && IsLiveObject(spawnedAct)) {
                    static int oSmc0 = -2;
                    if (oSmc0 == -2) oSmc0 = PropOffset("Engine.DynamicSMActor.StaticMeshComponent");
                    if (oSmc0 < 0) oSmc0 = PropOffset("Engine.KActor.StaticMeshComponent");
                    if (oSmc0 >= 0) comp = ReadU32Local(spawnedAct + oSmc0);
                    if ((!comp || !IsLiveObject(comp)) && oComps >= 0) {
                        TArrRaw arr = {};
                        if (ReadMem(spawnedAct + oComps, &arr, sizeof arr) && arr.data >= 0x10000 && arr.num >= 1)
                            comp = ReadU32Local(arr.data);
                    }
                }
            } else if (info.skelMesh && IsLiveObject(info.skelMesh) && skActorCls && defSkActor && defSkc && oDefSkSm >= 0 && oDefSk >= 0) {
                uint32_t origSk = ReadU32Local(defSkc + oDefSk);
                uint32_t s32 = (uint32_t)info.skelMesh;
                memcpy((void*)(defSkc + oDefSk), &s32, 4);
                spawnedAct = EngineSpawnActor(skActorCls, &bLoc.x, zeroRot, 0, true);
                memcpy((void*)(defSkc + oDefSk), &origSk, 4);
                if (spawnedAct && IsLiveObject(spawnedAct)) comp = ReadU32Local(spawnedAct + oDefSkSm);
            }

            if (!spawnedAct || !comp || !IsLiveObject(comp)) {
                if (spawnedAct && IsLiveObject(spawnedAct)) {
                    uintptr_t fnCls = FindObject("Function", FindObject("Class"));
                    uintptr_t fnD = fnCls ? FindObject("Engine.Actor.DestroyActor", fnCls) : 0;
                    if (fnD && EngineFuncParmsSize(fnD) <= 16) { uint8_t db[16] = {}; EngineProcessEvent(spawnedAct, fnD, db); }
                }
                continue;
            }

            auto clrObjBit = [](uintptr_t o, int off, uint32_t m) {
                if (o && off >= 0 && m) { uint32_t nv = ReadU32Local(o + off) & ~m; memcpy((void*)(o + off), &nv, 4); }
            };
            auto setObjBit = [](uintptr_t o, int off, uint32_t m) {
                if (o && off >= 0 && m) { uint32_t nv = ReadU32Local(o + off) | m; memcpy((void*)(o + off), &nv, 4); }
            };
            *(volatile uint32_t*)(spawnedAct + 0x78u) &= ~1u;   // clear bStatic
            if (oActPhys >= 0) *(volatile uint8_t*)(spawnedAct + oActPhys) = 0;   // PHYS_None
            if (oActLife >= 0) { float z = 0.0f; memcpy((void*)(spawnedAct + oActLife), &z, 4); }
            clrObjBit(spawnedAct, oActCol, mActCol);
            clrObjBit(spawnedAct, oActBlk, mActBlk);
            clrObjBit(spawnedAct, oActWorldCol, mActWorldCol);
            clrObjBit(spawnedAct, oActPlaceCol, mActPlaceCol);
            clrObjBit(spawnedAct, oActProj, mActProj);
            clrObjBit(spawnedAct, oActHid, mActHid);

            clrObjBit(comp, oPrimCol, mPrimCol);
            clrObjBit(comp, oPrimBlk, mPrimBlk);
            clrObjBit(comp, oPrimZ, mPrimZ);
            clrObjBit(comp, oPrimNZ, mPrimNZ);
            clrObjBit(comp, oPrimRB, mPrimRB);
            clrObjBit(comp, oOwnerNoSee, mOwnerNoSee);
            clrObjBit(comp, oOnlyOwner, mOnlyOwner);
            clrObjBit(comp, oAllowCull, mAllowCull);
            clrObjBit(comp, oIgnOwnerHid, mIgnOwnerHid);
            static bool s_armorFnsSearched = false;
            if (!s_armorFnsSearched && IsLiveObject(spawnedAct)) {
                s_armorFnsSearched = true;
                if (uintptr_t aCls = ObjClass(spawnedAct)) {
                    fnSetLoc = EngineFindFunctionOnClass(aCls, "SetLocation");
                    fnSetRot = EngineFindFunctionOnClass(aCls, "SetRotation");
                    fnSetHid = EngineFindFunctionOnClass(aCls, "SetHidden");
                    if (fnSetLoc) szSetLoc = EngineFuncParmsSize(fnSetLoc);
                    if (fnSetRot) szSetRot = EngineFuncParmsSize(fnSetRot);
                    if (fnSetHid) {
                        szSetHid = EngineFuncParmsSize(fnSetHid);
                        oSetHidArg = EngineFuncParamOffset(fnSetHid, "bNewHidden", &mSetHidArg);
                        if (oSetHidArg < 0) oSetHidArg = 0;
                    }
                }
                if (uintptr_t cCls = ObjClass(comp)) {
                    fnCompSetHid = EngineFindFunctionOnClass(cCls, "SetHidden");
                    if (fnCompSetHid) {
                        szCompSetHid = EngineFuncParmsSize(fnCompSetHid);
                        oCompSetHidArg = EngineFuncParamOffset(fnCompSetHid, "NewHidden", &mCompSetHidArg);
                        if (oCompSetHidArg < 0) oCompSetHidArg = 0;
                    }
                }
                Log("boss: armor Actor fns SetLoc=%08X(%u) SetRot=%08X(%u) SetHid=%08X(%u) CompSetHid=%08X(%u)",
                    (unsigned)fnSetLoc, szSetLoc, (unsigned)fnSetRot, szSetRot,
                    (unsigned)fnSetHid, szSetHid, (unsigned)fnCompSetHid, szCompSetHid);
            }
            if (oCachedMax >= 0) { float z = 0.0f; memcpy((void*)(comp + oCachedMax), &z, 4); }
            if (oLdMax >= 0) { float z = 0.0f; memcpy((void*)(comp + oLdMax), &z, 4); }
            if (oBoundsScale >= 0) { float b = 8.0f; memcpy((void*)(comp + oBoundsScale), &b, 4); }
            if (oCompTrans >= 0) { float z3[3] = {}; memcpy((void*)(comp + oCompTrans), z3, 12); }
            if (oCompRot >= 0) { int z3[3] = {}; memcpy((void*)(comp + oCompRot), z3, 12); }
            if (oCompScale >= 0) { float one = 1.0f; memcpy((void*)(comp + oCompScale), &one, 4); }
            if (oCompScale3D >= 0) { memcpy((void*)(comp + oCompScale3D), sc, 12); }
            if (info.mat0 && IsLiveObject(info.mat0) && oMcMats >= 0) {
                TArrRaw ma = {};
                if (ReadMem(comp + oMcMats, &ma, sizeof ma) && ma.data >= 0x10000 && ma.max >= 1 && ma.max <= 64) {
                    uint32_t m32 = (uint32_t)info.mat0;
                    memcpy((void*)ma.data, &m32, 4);
                    uint32_t one = 1;
                    memcpy((void*)(comp + oMcMats + 4), &one, 4);
                }
            }
            *(volatile uint32_t*)(comp + 0xF0u) &= ~4u;   // clear kHiddenGame directly
            if (oPrimHid >= 0 && mPrimHid) clrObjBit(comp, oPrimHid, mPrimHid);
            if (oNeedsReatt >= 0 && mNeedsReatt) setObjBit(comp, oNeedsReatt, mNeedsReatt);

            ArmorVisualSlot slot;
            slot.actor = spawnedAct;
            slot.comp = comp;
            slot.group = info.group;
            slot.pieceIdx = info.pieceIdx;
            slot.countInGroup = (info.group >= 0 && info.group < 4) ? grpCount[info.group] : 1;
            strncpy_s(slot.boneName, info.boneName, _TRUNCATE);
            slot.boneIdx = EngineFindBoneIndexOnSkel(curSkel, slot.boneName);
            slot.loc[0] = p.x; slot.loc[1] = p.y; slot.loc[2] = p.z;
            slot.rot[0] = finRot[0]; slot.rot[1] = finRot[1]; slot.rot[2] = finRot[2];
            slot.sc[0] = sc[0]; slot.sc[1] = sc[1]; slot.sc[2] = sc[2];
            slot.hidden = false;
            slot.logged = false;
            g_armorVis[g_armorVisCount++] = slot;

            Log("boss: spawned armor[%d] grp=%d pc=%d %s -> bone='%s'(idx=%d) loc=(%.1f,%.1f,%.1f) rot=(%d,%d,%d) sc=(%.2f,%.2f,%.2f) act=%08X comp=%08X",
                i, info.group, info.pieceIdx, info.meshName, info.boneName, slot.boneIdx,
                slot.loc[0], slot.loc[1], slot.loc[2], slot.rot[0], slot.rot[1], slot.rot[2],
                slot.sc[0], slot.sc[1], slot.sc[2], (unsigned)spawnedAct, (unsigned)comp);
        }
    } else if (pm != g_armorVisMesh || curSkel != g_armorVisSkel || inTank != g_armorVisInTank) {
        g_armorVisMesh = pm;
        g_armorVisSkel = curSkel;
        g_armorVisInTank = inTank;
        for (int i = 0; i < g_armorVisCount; ++i) {
            g_armorVis[i].boneIdx = EngineFindBoneIndexOnSkel(curSkel, g_armorVis[i].boneName);
        }
    }

    // Sync every armor piece directly to its live skeletal bone world matrix & intact-mask visibility
    float pmL2W[16] = {};
    const bool haveL2W = EngineCompLocalToWorld(pm, pmL2W);
    uintptr_t sbPtr = ReadU32Local(pm + 0x1ECu);
    int sbNum = (int)ReadU32Local(pm + 0x1F0u);
    const bool haveBones = haveL2W && sbPtr >= 0x10000 && sbNum > 0 && sbNum <= 256;

    for (int i = 0; i < g_armorVisCount; ++i) {
        auto& s = g_armorVis[i];
        if (!s.actor || !IsLiveObject(s.actor) || !s.comp || !IsLiveObject(s.comp)) continue;
        const bool wantShow = ArmorSlotShouldShow(s, inTank, armorMask, fuelCellHp);
        const bool wantHid = !wantShow;
        if (s.hidden != wantHid) {
            if (fnSetHid && szSetHid >= 1 && szSetHid <= 16) {
                alignas(16) uint8_t hbuf[16] = {};
                if (wantHid) {
                    if (mSetHidArg) memcpy(hbuf + oSetHidArg, &mSetHidArg, 4);
                    else hbuf[0] = 1;
                }
                EngineProcessEvent(s.actor, fnSetHid, hbuf);
            }
            if (oActHid >= 0 && mActHid) {
                uint32_t cur = ReadU32Local(s.actor + oActHid);
                uint32_t nv = wantHid ? (cur | mActHid) : (cur & ~mActHid);
                memcpy((void*)(s.actor + oActHid), &nv, 4);
            }
            if (fnCompSetHid && szCompSetHid >= 1 && szCompSetHid <= 16) {
                alignas(16) uint8_t cbuf[16] = {};
                if (wantHid) {
                    if (mCompSetHidArg) memcpy(cbuf + oCompSetHidArg, &mCompSetHidArg, 4);
                    else cbuf[0] = 1;
                }
                EngineProcessEvent(s.comp, fnCompSetHid, cbuf);
            }
            if (wantHid) *(volatile uint32_t*)(s.comp + 0xF0u) |= 4u;
            else         *(volatile uint32_t*)(s.comp + 0xF0u) &= ~4u;
            if (oPrimHid >= 0 && mPrimHid) {
                uint32_t cur = ReadU32Local(s.comp + oPrimHid);
                uint32_t nv = wantHid ? (cur | mPrimHid) : (cur & ~mPrimHid);
                memcpy((void*)(s.comp + oPrimHid), &nv, 4);
            }
            if (wantHid) {
                if (oCompScale >= 0) { float tiny = 0.0001f; memcpy((void*)(s.comp + oCompScale), &tiny, 4); }
                if (oActDrawSc >= 0) { float tiny = 0.0001f; memcpy((void*)(s.actor + oActDrawSc), &tiny, 4); }
                float hidePos[3] = { 0.0f, 0.0f, -60000.0f };
                if (fnSetLoc && szSetLoc >= 12 && szSetLoc <= 32) {
                    alignas(16) uint8_t pbuf[32] = {};
                    memcpy(pbuf, hidePos, 12);
                    EngineProcessEvent(s.actor, fnSetLoc, pbuf);
                } else {
                    EngineActorMoveTo(s.actor, hidePos, true);
                }
            } else {
                if (oCompScale >= 0) { float one = 1.0f; memcpy((void*)(s.comp + oCompScale), &one, 4); }
                if (oActDrawSc >= 0) { float one = 1.0f; memcpy((void*)(s.actor + oActDrawSc), &one, 4); }
            }
            if (oNeedsReatt >= 0 && mNeedsReatt) {
                uint32_t rv = ReadU32Local(s.comp + oNeedsReatt) | mNeedsReatt;
                memcpy((void*)(s.comp + oNeedsReatt), &rv, 4);
            }
            s.hidden = wantHid;
        }
        if (wantShow && haveBones && s.boneIdx >= 0 && s.boneIdx < sbNum) {
            float bm[16] = {};
            if (ReadMem(sbPtr + (size_t)s.boneIdx * 64u, bm, sizeof(bm))) {
                auto tfVec = [&](int rOff) -> Vec3 {
                    float x = bm[rOff + 0], y = bm[rOff + 1], z = bm[rOff + 2];
                    return {
                        x * pmL2W[0] + y * pmL2W[4] + z * pmL2W[8],
                        x * pmL2W[1] + y * pmL2W[5] + z * pmL2W[9],
                        x * pmL2W[2] + y * pmL2W[6] + z * pmL2W[10]
                    };
                };
                Vec3 rX = tfVec(0), rY = tfVec(4), rZ = tfVec(8);
                Vec3 posB = {
                    bm[12] * pmL2W[0] + bm[13] * pmL2W[4] + bm[14] * pmL2W[8]  + pmL2W[12],
                    bm[12] * pmL2W[1] + bm[13] * pmL2W[5] + bm[14] * pmL2W[9]  + pmL2W[13],
                    bm[12] * pmL2W[2] + bm[13] * pmL2W[6] + bm[14] * pmL2W[10] + pmL2W[14]
                };
                float bScale = sqrtf(rX.x * rX.x + rX.y * rX.y + rX.z * rX.z);
                if (bScale > 1e-3f && isfinite(bScale) && isfinite(posB.x) && isfinite(posB.z)) {
                    Vec3 nX = { rX.x / bScale, rX.y / bScale, rX.z / bScale };
                    Vec3 nY = { rY.x / bScale, rY.y / bScale, rY.z / bScale };
                    Vec3 nZ = { rZ.x / bScale, rZ.y / bScale, rZ.z / bScale };
                    Mat3 mBone;
                    mBone.m[0][0] = nX.x; mBone.m[1][0] = nX.y; mBone.m[2][0] = nX.z;
                    mBone.m[0][1] = nY.x; mBone.m[1][1] = nY.y; mBone.m[2][1] = nY.z;
                    mBone.m[0][2] = nZ.x; mBone.m[1][2] = nZ.y; mBone.m[2][2] = nZ.z;
                    Vec3 offW = Mul(mBone, Vec3{ s.loc[0] * bScale, s.loc[1] * bScale, s.loc[2] * bScale });
                    float wantPos[3] = { posB.x + offW.x, posB.y + offW.y, posB.z + offW.z };
                    Mat3 mFin = Mul(mBone, RotatorToMat(s.rot[0], s.rot[1], s.rot[2]));
                    int wantRot[3] = {};
                    MatToRotator(mFin, wantRot[0], wantRot[1], wantRot[2]);

                    if (oActDrawSc >= 0) memcpy((void*)(s.actor + oActDrawSc), &bScale, 4);
                    if (fnSetLoc && szSetLoc >= 12 && szSetLoc <= 32) {
                        alignas(16) uint8_t pbuf[32] = {};
                        memcpy(pbuf, wantPos, 12);
                        EngineProcessEvent(s.actor, fnSetLoc, pbuf);
                    } else {
                        EngineActorMoveTo(s.actor, wantPos, true);
                    }
                    if (fnSetRot && szSetRot >= 12 && szSetRot <= 32) {
                        alignas(16) uint8_t rbuf[32] = {};
                        memcpy(rbuf, wantRot, 12);
                        EngineProcessEvent(s.actor, fnSetRot, rbuf);
                    } else {
                        memcpy((void*)(s.actor + 0xE4u), wantRot, 12);
                    }
                    if (!s.logged) {
                        s.logged = true;
                        float l2wChk[16] = {};
                        EngineCompLocalToWorld(s.comp, l2wChk);
                        float bndBox[7] = {};
                        ReadMem(s.comp + 0xA0u, bndBox, sizeof(bndBox));
                        Log("boss: armor[%d] placed world=(%.0f,%.0f,%.0f) bScale=%.2f l2w=(%.0f,%.0f,%.0f) bndR=%.0f",
                            i, wantPos[0], wantPos[1], wantPos[2], bScale,
                            l2wChk[12], l2wChk[13], l2wChk[14], bndBox[6]);
                    }
                }
            }
        }
    }
}

static void SpawnPlateDebrisForPawn(uintptr_t pawn, int plateIdx, bool autobot)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    Vec3f bossLoc = {};
    int bossRot[3] = {};
    if (!ReadActorLocation(pawn, bossLoc)) return;
    ReadActorRotation(pawn, bossRot);
    float yaw = (float)bossRot[1] * kRotToRad;
    float cf = cosf(yaw), sf = sinf(yaw);

    if (plateIdx == 5) {
        float rearPos[3] = { bossLoc.x - cf * 235.0f, bossLoc.y - sf * 235.0f, bossLoc.z + 95.0f };
        float launchVel[3] = { -cf * 260.0f, -sf * 260.0f, 240.0f };
        EngineSpawnArmorDebris(rearPos, launchVel, 5, autobot);
        return;
    }

    static const char* const kPlateBoneSub[5] = {
        "ArmorCenterChest", "ArmorLChest", "ArmorRChest", "ArmorLShoulder", "ArmorRShoulder"
    };
    const int pIdx = std::min(std::max(plateIdx, 0), 4);
    float platePos[3] = {};
    if (!EngineFindBoneWorldPos(pawn, kPlateBoneSub[pIdx], platePos)) {
        float sideOff = (pIdx == 1 || pIdx == 3) ? -90.0f : ((pIdx == 2 || pIdx == 4) ? 90.0f : 0.0f);
        float upOff = (pIdx >= 3) ? 145.0f : 95.0f;
        platePos[0] = bossLoc.x + cf * 225.0f - sf * sideOff;
        platePos[1] = bossLoc.y + sf * 225.0f + cf * sideOff;
        platePos[2] = bossLoc.z + upOff;
    } else {
        float dx = platePos[0] - bossLoc.x;
        float dy = platePos[1] - bossLoc.y;
        float hDist = hypotf(dx, dy);
        if (hDist < 225.0f) {
            float dirX = (hDist >= 1.0f) ? (dx / hDist) : cf;
            float dirY = (hDist >= 1.0f) ? (dy / hDist) : sf;
            platePos[0] = bossLoc.x + dirX * 225.0f;
            platePos[1] = bossLoc.y + dirY * 225.0f;
        }
    }
    float sideVel = (pIdx == 1 || pIdx == 3) ? -125.0f : ((pIdx == 2 || pIdx == 4) ? 125.0f : 25.0f);
    float launchVel[3] = {
        cf * 230.0f - sf * sideVel,
        sf * 230.0f + cf * sideVel,
        210.0f
    };
    EngineSpawnArmorDebris(platePos, launchVel, pIdx, autobot);
}

// =================================================================================================
// Host-Authoritative TnPawn::TakeDamage Intercept (Armor Plates, Rear Fuel Cell, Crit, Shield, Grab)
// =================================================================================================

static void ProcessBossTakeDamage(
    TnTakeDamageFn origFn,
    void* targetVfs,
    float damage, void* instigatorVfs,
    const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    if (!origFn) return;
    static thread_local bool s_inTakeDmg = false;
    if (s_inTakeDmg) {
        origFn(targetVfs, damage, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
        return;
    }
    struct Guard {
        bool& r;
        Guard(bool& b) : r(b) { r = true; }
        ~Guard() { r = false; }
    } guard(s_inTakeDmg);

    uintptr_t targetPawn = (uintptr_t)targetVfs >= 0x10 ? ((uintptr_t)targetVfs - 0x10) : 0;
    if (!g_boss.isHost || g_boss.phase != kBossActive || !g_boss.lastBossPawn ||
        targetPawn != g_boss.lastBossPawn || damage <= 0.0f || !g_boss.healthInitialized) {
        origFn(targetVfs, damage, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
        return;
    }

    uintptr_t instCtrl = ((uintptr_t)instigatorVfs > 0x10) ? ((uintptr_t)instigatorVfs - 0x10) : 0;
    uintptr_t causer = ((uintptr_t)damageCauserVfs > 0x10) ? ((uintptr_t)damageCauserVfs - 0x10) : 0;
    if ((instCtrl && instCtrl == g_boss.bossPC) || (causer && causer == targetPawn)) {
        return;
    }

    Vec3f bossLoc = {};
    int bossRot[3] = {};
    ReadActorLocation(targetPawn, bossLoc);
    ReadActorRotation(targetPawn, bossRot);
    float yaw = (float)bossRot[1] * kRotToRad;
    float cf = cosf(yaw), sf = sinf(yaw);

    float dx = hitLocation ? (hitLocation[0] - bossLoc.x) : 0.0f;
    float dy = hitLocation ? (hitLocation[1] - bossLoc.y) : 0.0f;
    float dz = hitLocation ? (hitLocation[2] - bossLoc.z) : 0.0f;
    float localFwd = dx * cf + dy * sf;
    float localRight = -dx * sf + dy * cf;
    float localZ = dz;

    DWORD now = GetTickCount();
    g_boss.lastDamageTick = now;

    // VR Grab Stagger: 120+ raw dmg while holding a Hunter forces release
    if (g_boss.grabVictimHash != 0) {
        g_boss.grabStaggerDmg += damage;
        if (g_boss.grabStaggerDmg >= 120.0f) {
            Log("boss: VR grab broken by %.0f stagger damage!", g_boss.grabStaggerDmg);
            BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
        }
    }

    float finalDmg = damage;

    if (g_boss.inTank) {
        // Rear Fuel Cell weakpoint: 2.0x fuel-cell damage -> 20 s Tank lockout + native transform back to Robot
        if (g_boss.fuelCellHp > 0.0f && localFwd < -35.0f) {
            float fcDmg = damage * 2.0f;
            g_boss.fuelCellHp = std::max(0.0f, g_boss.fuelCellHp - fcDmg);
            finalDmg = damage * 1.35f;
            Log("boss: tank rear fuel cell hit (%.0f dmg -> fc %.0f/%.0f)", fcDmg, g_boss.fuelCellHp, g_boss.fuelCellMaxHp);
            if (g_boss.fuelCellHp <= 0.0f) {
                g_boss.tankLockRemSec = 20.0f;
                // Keep _TransformingEnabled true while returning to Robot so ServerTransform is not blocked
                SetPawnTransformingEnabled(targetPawn, true);
                TriggerNativeTransformToggle(g_boss.bossPC, targetPawn);
                if (VRIsRunningOrFake()) {
                    VRHaptic(0, 1.0f, 0.30f);
                    VRHaptic(1, 1.0f, 0.30f);
                }
                SpawnPlateDebrisForPawn(targetPawn, 5, g_boss.bossAutobot);
                VRSound(kSndTake);
                Log("boss: TANK FUEL CELL DESTROYED! Forced native Robot transform, Tank locked 20s!");
            }
        }
    } else {
        // Robot Mode: back weakpoint or C_Spine02_Lumbar02_XB -> 2.75x crit; intact frontal armor -> 78% blocked
        float corePos[3] = {};
        bool nearCore = EngineFindBoneWorldPos(targetPawn, "Lumbar", corePos) && hitLocation &&
                        hypotf(hitLocation[0] - corePos[0], hitLocation[1] - corePos[1]) < 65.0f &&
                        fabsf(hitLocation[2] - corePos[2]) < 65.0f;
        if (localFwd <= -20.0f || (localFwd < 10.0f && nearCore)) {
            finalDmg = damage * 2.75f;
            Log("boss: CORE/BACK 2.75x CRIT! raw=%.0f -> final=%.0f", damage, finalDmg);
        } else {
            int plateIdx = 0;
            if (localZ > 65.0f) {
                plateIdx = (localRight < 0.0f) ? 3 : 4;   // Left/Right Shoulder
            } else {
                plateIdx = (localRight < -40.0f) ? 1 : (localRight > 40.0f ? 2 : 0); // LChest, RChest, CenterChest
            }
            const uint8_t bit = (uint8_t)(1u << plateIdx);
            if (g_boss.armorIntactMask & bit) {
                g_boss.plateHp[plateIdx] -= damage;
                finalDmg = damage * 0.22f;   // 78% reduction while frontal plate intact
                if (g_boss.plateHp[plateIdx] <= 0.0f) {
                    g_boss.plateHp[plateIdx] = 0.0f;
                    g_boss.armorIntactMask &= ~bit;
                    if (VRIsRunningOrFake()) {
                        VRHaptic(0, 0.85f, 0.18f);
                        VRHaptic(1, 0.85f, 0.18f);
                    }
                    SpawnPlateDebrisForPawn(targetPawn, plateIdx, g_boss.bossAutobot);
                    VRSound(kSndTake);
                    Log("boss: armor plate %d DESTROYED permanently (mask=0x%02X)", plateIdx, g_boss.armorIntactMask);
                } else {
                    Log("boss: armor plate %d absorbed 78%% (raw=%.0f -> final=%.0f, plateHp=%.0f)",
                        plateIdx, damage, finalDmg, g_boss.plateHp[plateIdx]);
                }
            } else if (plateIdx == 0) {
                // Exposed core after CenterChest plate broke -> 2.75x PvP crit
                finalDmg = damage * 2.75f;
                Log("boss: EXPOSED CORE 2.75x CRIT! raw=%.0f -> final=%.0f", damage, finalDmg);
            }
        }
    }

    // Absorb with shield first before touching Destroyer HP
    float shAbsorb = std::min(g_boss.bossShield, finalDmg);
    g_boss.bossShield = std::max(0.0f, g_boss.bossShield - shAbsorb);
    float hpDmg = finalDmg - shAbsorb;
    if (hpDmg > 0.01f) {
        g_boss.bossHp = std::max(0.0f, g_boss.bossHp - hpDmg);
        float passDmg = (g_boss.bossHp <= 0.0f) ? 99999.0f : hpDmg;
        origFn(targetVfs, passDmg, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
        if (g_boss.bossHp > 0.0f) {
            WritePawnHealthSafe(targetPawn, g_boss.bossHp, &g_boss.bossMaxHp);
        }
    } else {
        WritePawnHealthSafe(targetPawn, g_boss.bossHp, &g_boss.bossMaxHp);
    }
}

static void __fastcall HookTnPawnTakeDamage(
    void* targetVfs, void* /*edx*/,
    float damage, void* instigatorVfs,
    const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    ProcessBossTakeDamage(g_origTakeDamage, targetVfs, damage, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
}

static void __fastcall HookTnMpPawnTakeDamage(
    void* targetVfs, void* /*edx*/,
    float damage, void* instigatorVfs,
    const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    ProcessBossTakeDamage(g_origMpTakeDamage, targetVfs, damage, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
}

// =================================================================================================
// Team assignment, WFC CharacterDataReplicated TArray patch, Open-Space Spawn & Visibility
// =================================================================================================

static int ForceTeam(uintptr_t pc, int wantTeam)
{
    static int oPri = -2, oTeam = -2, oTeamIdx = -2;
    static uintptr_t fnSrvChgTeam = 0;
    static uint16_t parmsSz = 0;
    static int oN = -1;
    if (!ObjCount()) return -1;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oTeam = PropOffset("Engine.PlayerReplicationInfo.Team");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
    }
    if (!fnSrvChgTeam || !IsLiveObject(fnSrvChgTeam)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnSrvChgTeam = FindObject("Engine.PlayerController.ServerChangeTeam", fnCls);
        if (fnSrvChgTeam) {
            parmsSz = EngineFuncParmsSize(fnSrvChgTeam);
            oN = EngineFuncParamOffset(fnSrvChgTeam, "N");
            if (oN < 0) oN = 0;
        }
    }
    if (!pc || oPri < 0 || oTeam < 0 || oTeamIdx < 0 || !fnSrvChgTeam) return -1;
    uintptr_t pri = ReadU32Local(pc + oPri);
    if (!pri || !IsLiveObject(pri)) return -1;
    uintptr_t team = ReadU32Local(pri + oTeam);
    int curIdx = -1;
    if (team && IsLiveObject(team)) {
        int32_t v = -1;
        if (ReadMem(team + oTeamIdx, &v, 4)) curIdx = (int)v;
    }
    if (curIdx == wantTeam) return curIdx;
    alignas(16) uint8_t buf[32] = {};
    uint16_t sz = parmsSz ? parmsSz : 4;
    if (sz <= sizeof(buf) && oN >= 0 && (size_t)(oN + 4) <= sizeof(buf)) {
        int32_t nVal = wantTeam;
        memcpy(buf + oN, &nVal, 4);
        EngineProcessEvent(pc, fnSrvChgTeam, buf);
        Log("boss: ChangeTeam PC=%08X -> team %d (was %d)", (unsigned)pc, wantTeam, curIdx);
    }
    return curIdx;
}

static void EnsureDestroyerVisible(uintptr_t pawn, bool forceReattach)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oActHidden = -2, oPrimHidden = -2, oOwnerNoSee = -2, oOnlyOwner = -2;
    static int oNeedsReatt = -2, oCompScale = -2, oRf = -2, oVf = -2, oMesh = -2, oFormMesh = -2, oFormAtt = -2;
    static int oAllowCull = -2, oCachedMaxDraw = -2, oBoundsScale = -2;
    static uint32_t mActHidden = 0, mPrimHidden = 0, mOwnerNoSee = 0, mOnlyOwner = 0, mNeedsReatt = 0, mAllowCull = 0;
    if (oActHidden == -2) {
        oActHidden = PropOffset("Engine.Actor.bHidden", &mActHidden);
        oPrimHidden = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHidden);
        oOwnerNoSee = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee);
        oOnlyOwner = PropOffset("Engine.PrimitiveComponent.bOnlyOwnerSee", &mOnlyOwner);
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oCompScale = PropOffset("Engine.ActorComponent.Scale");
        if (oCompScale < 0) oCompScale = PropOffset("Engine.PrimitiveComponent.Scale");
        oAllowCull = PropOffset("Engine.PrimitiveComponent.bAllowCullDistanceVolume", &mAllowCull);
        oCachedMaxDraw = PropOffset("Engine.PrimitiveComponent.CachedMaxDrawDistance");
        oBoundsScale = PropOffset("Engine.PrimitiveComponent.BoundsScale");
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oVf = PropOffset("TransGame.TnPawn._VehicleForm");
        oMesh = PropOffset("Engine.Pawn.Mesh");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oFormAtt = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
    }
    auto clearAct = [&](uintptr_t act) {
        if (!act || !IsLiveObject(act) || oActHidden < 0 || !mActHidden) return;
        uint32_t v = ReadU32Local(act + oActHidden);
        if (v & mActHidden) {
            uint32_t nv = v & ~mActHidden;
            memcpy((void*)(act + oActHidden), &nv, 4);
        }
    };
    auto unhidePrim = [&](uintptr_t comp) {
        if (!comp || !IsLiveObject(comp)) return;
        bool changed = false;
        auto clr = [&](int off, uint32_t m) {
            if (off < 0 || !m) return;
            uint32_t v = ReadU32Local(comp + off);
            if (v & m) { uint32_t nv = v & ~m; memcpy((void*)(comp + off), &nv, 4); changed = true; }
        };
        clr(oPrimHidden, mPrimHidden);
        clr(oOwnerNoSee, mOwnerNoSee);
        clr(oOnlyOwner, mOnlyOwner);
        clr(oAllowCull, mAllowCull);
        if (oCachedMaxDraw >= 0) {
            float md = ReadF32Local(comp + oCachedMaxDraw, 0.0f);
            if (md > 0.0f) { float z = 0.0f; memcpy((void*)(comp + oCachedMaxDraw), &z, 4); changed = true; }
        }
        if (oBoundsScale >= 0) {
            float bs = ReadF32Local(comp + oBoundsScale, 1.0f);
            if (!isfinite(bs) || bs < 9.0f) { float b = 10.0f; memcpy((void*)(comp + oBoundsScale), &b, 4); changed = true; }
        }
        if (oCompScale >= 0) {
            float sc = ReadF32Local(comp + oCompScale, 1.0f);
            if (!isfinite(sc) || sc < 0.1f) {
                float one = 1.0f;
                memcpy((void*)(comp + oCompScale), &one, 4);
                changed = true;
            }
        }
        if ((changed || forceReattach) && oNeedsReatt >= 0 && mNeedsReatt) {
            uint32_t nv = ReadU32Local(comp + oNeedsReatt) | mNeedsReatt;
            memcpy((void*)(comp + oNeedsReatt), &nv, 4);
        }
    };
    clearAct(pawn);
    if (oMesh >= 0) unhidePrim(ReadU32Local(pawn + oMesh));
    if (!g_boss.inTank && oRf >= 0) {
        uintptr_t rf = ReadU32Local(pawn + oRf);
        if (rf && IsLiveObject(rf)) {
            clearAct(rf);
            if (oFormMesh >= 0) unhidePrim(ReadU32Local(rf + oFormMesh));
            if (oFormAtt >= 0) {
                TArrRaw att = {};
                if (ReadMem(rf + oFormAtt, &att, sizeof att) && att.data >= 0x10000 && att.num <= 32) {
                    for (uint32_t i = 0; i < att.num; ++i) unhidePrim(ReadU32Local(att.data + i * 4));
                }
            }
        }
    }
    if (g_boss.inTank && oVf >= 0) {
        uintptr_t vf = ReadU32Local(pawn + oVf);
        if (vf && IsLiveObject(vf)) {
            clearAct(vf);
            if (oFormMesh >= 0) unhidePrim(ReadU32Local(vf + oFormMesh));
        }
    }
}

static uintptr_t ResolvePackageMapSafeBlueprint(uintptr_t preferBp)
{
    auto isSafeMpBp = [](uintptr_t o) -> bool {
        if (!o || !IsLiveObject(o)) return false;
        char p[160] = "";
        return ObjPath(o, p, sizeof p) && p[0] && !strstr(p, "SoldierTank");
    };
    if (isSafeMpBp(preferBp)) return preferBp;
    static const char* const kFallbackBps[] = {
        "TR_Barricade_ROBODEF_p.Barricade_ROBODEF",
        "TR_Sideswipe_ROBODEF_p.Sideswipe_ROBODEF",
        "TR_Bumblebee_ROBODEF_p.Bumblebee_ROBODEF",
        "TR_Breakdown_ROBODEF_p.Breakdown_ROBODEF",
        "TR_Ironhide_ROBODEF_p.Ironhide_ROBODEF",
        "TR_Megatron_ROBODEF_p.Megatron_ROBODEF"
    };
    for (const char* path : kFallbackBps) {
        uintptr_t o = FindObject(path);
        if (isSafeMpBp(o)) return o;
    }
    return 0;
}

static void EnsureDestroyerHitbox(uintptr_t pawn, bool inTank)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oColAct = -2, oBlkAct = -2, oProjTgt = -2, oCyl = -2, oMesh = -2;
    static int oPrimColAct = -2, oPrimBlkAct = -2, oPrimBlkZero = -2, oPrimBlkNonZero = -2, oPrimBlkRb = -2;
    static int oCylR = -2, oCylH = -2, oNeedsReatt = -2;
    static int oPhysAsset = -2, oTfPhysAsset = -2, oUpdNotRend = -2, oUpdKin = -2, oFullAnimW = -2, oMinDistKin = -2, oBoundsScale = -2;
    static uint32_t mColAct = 0, mBlkAct = 0, mProjTgt = 0;
    static uint32_t mPrimColAct = 0, mPrimBlkAct = 0, mPrimBlkZero = 0, mPrimBlkNonZero = 0, mPrimBlkRb = 0;
    static uint32_t mNeedsReatt = 0, mUpdNotRend = 0, mUpdKin = 0, mFullAnimW = 0;
    if (oColAct == -2) {
        oColAct         = PropOffset("Engine.Actor.bCollideActors", &mColAct);
        oBlkAct         = PropOffset("Engine.Actor.bBlockActors", &mBlkAct);
        oProjTgt        = PropOffset("Engine.Actor.bProjTarget", &mProjTgt);
        oCyl            = PropOffset("Engine.Pawn.CylinderComponent");
        oMesh           = PropOffset("Engine.Pawn.Mesh");
        oPrimColAct     = PropOffset("Engine.PrimitiveComponent.CollideActors", &mPrimColAct);
        oPrimBlkAct     = PropOffset("Engine.PrimitiveComponent.BlockActors", &mPrimBlkAct);
        oPrimBlkZero    = PropOffset("Engine.PrimitiveComponent.BlockZeroExtent", &mPrimBlkZero);
        oPrimBlkNonZero = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mPrimBlkNonZero);
        oPrimBlkRb      = PropOffset("Engine.PrimitiveComponent.BlockRigidBody", &mPrimBlkRb);
        oCylR           = PropOffset("Engine.CylinderComponent.CollisionRadius");
        oCylH           = PropOffset("Engine.CylinderComponent.CollisionHeight");
        oNeedsReatt     = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oPhysAsset      = PropOffset("Engine.SkeletalMeshComponent.PhysicsAsset");
        oTfPhysAsset    = PropOffset("TransGame.TnTransformer.PhysicsAsset");
        oUpdNotRend     = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &mUpdNotRend);
        oUpdKin         = PropOffset("Engine.SkeletalMeshComponent.bUpdateKinematicBonesFromAnimation", &mUpdKin);
        oFullAnimW      = PropOffset("Engine.SkeletalMeshComponent.bEnableFullAnimWeightBodies", &mFullAnimW);
        oMinDistKin     = PropOffset("Engine.SkeletalMeshComponent.MinDistFactorForKinematicUpdate");
        oBoundsScale    = PropOffset("Engine.PrimitiveComponent.BoundsScale");
    }
    auto setBit = [](uintptr_t obj, int off, uint32_t mask, bool* changed = nullptr) {
        if (!obj || off < 0 || !mask) return;
        uint32_t v = ReadU32Local(obj + off);
        if (!(v & mask)) {
            uint32_t nv = v | mask;
            memcpy((void*)(obj + off), &nv, 4);
            if (changed) *changed = true;
        }
    };
    auto clrBit = [](uintptr_t obj, int off, uint32_t mask, bool* changed = nullptr) {
        if (!obj || off < 0 || !mask) return;
        uint32_t v = ReadU32Local(obj + off);
        if (v & mask) {
            uint32_t nv = v & ~mask;
            memcpy((void*)(obj + off), &nv, 4);
            if (changed) *changed = true;
        }
    };
    setBit(pawn, oColAct, mColAct);
    setBit(pawn, oBlkAct, mBlkAct);
    setBit(pawn, oProjTgt, mProjTgt);

    uintptr_t mesh = (oMesh >= 0) ? ReadU32Local(pawn + oMesh) : 0;
    bool hasMeshPhys = false;
    if (mesh && IsLiveObject(mesh)) {
        bool meshChanged = false;
        if (oPhysAsset >= 0) {
            uintptr_t pa = ReadU32Local(mesh + oPhysAsset);
            if ((!pa || !IsLiveObject(pa)) && oTfPhysAsset >= 0) {
                uintptr_t ch = EngineDestroyerChassis(g_boss.bossAutobot);
                uintptr_t cpa = (ch && IsLiveObject(ch)) ? ReadU32Local(ch + oTfPhysAsset) : 0;
                if (cpa && IsLiveObject(cpa)) {
                    uint32_t p32 = (uint32_t)cpa;
                    memcpy((void*)(mesh + oPhysAsset), &p32, 4);
                    pa = cpa;
                    meshChanged = true;
                }
            }
            hasMeshPhys = (pa && IsLiveObject(pa));
        }
        setBit(mesh, oPrimColAct, mPrimColAct, &meshChanged);
        setBit(mesh, oPrimBlkAct, mPrimBlkAct, &meshChanged);
        setBit(mesh, oPrimBlkZero, mPrimBlkZero, &meshChanged);
        setBit(mesh, oPrimBlkNonZero, mPrimBlkNonZero, &meshChanged);
        setBit(mesh, oPrimBlkRb, mPrimBlkRb, &meshChanged);
        setBit(mesh, oUpdNotRend, mUpdNotRend, &meshChanged);
        setBit(mesh, oUpdKin, mUpdKin, &meshChanged);
        clrBit(mesh, oFullAnimW, mFullAnimW, &meshChanged);   // Robot & Tank keep SpaceBases intact (no BlendPhysicsBones overwrite)
        if (oMinDistKin >= 0) {
            float md = ReadF32Local(mesh + oMinDistKin, 0.0f);
            if (md > 0.0f) { float z = 0.0f; memcpy((void*)(mesh + oMinDistKin), &z, 4); meshChanged = true; }
        }
        if (oBoundsScale >= 0) {
            float bs = ReadF32Local(mesh + oBoundsScale, 1.0f);
            if (bs < 3.0f) { float wantBs = 3.0f; memcpy((void*)(mesh + oBoundsScale), &wantBs, 4); meshChanged = true; }
        }
        if (meshChanged && oNeedsReatt >= 0 && mNeedsReatt) {
            setBit(mesh, oNeedsReatt, mNeedsReatt);
        }
    }

    uintptr_t cyl = (oCyl >= 0) ? ReadU32Local(pawn + oCyl) : 0;
    if (cyl && IsLiveObject(cyl)) {
        setBit(cyl, oPrimColAct, mPrimColAct);
        setBit(cyl, oPrimBlkAct, mPrimBlkAct);
        setBit(cyl, oPrimBlkNonZero, mPrimBlkNonZero);
        if (!inTank && hasMeshPhys) clrBit(cyl, oPrimBlkZero, mPrimBlkZero);
        else setBit(cyl, oPrimBlkZero, mPrimBlkZero);
        const float wantR = inTank ? 220.0f : 260.0f;
        const float wantH = inTank ? 160.0f : 500.0f;
        static int oColCompD = -2, oColCtrlD = -2, oCtrlCylD = -2;
        if (oColCompD == -2) {
            oColCompD = PropOffset("Engine.Actor.CollisionComponent");
            oColCtrlD = PropOffset("TransGame.TnPawn._CollisionController");
            oCtrlCylD = PropOffset("TransGame.TnPawnCollisionController._PawnCylinderComponent");
        }
        uintptr_t colC = (oColCompD >= 0) ? ReadU32Local(pawn + oColCompD) : 0;
        uintptr_t cc = (oColCtrlD >= 0) ? ReadU32Local(pawn + oColCtrlD) : 0;
        uintptr_t ctrlCyl = (cc && IsLiveObject(cc) && oCtrlCylD >= 0) ? ReadU32Local(cc + oCtrlCylD) : 0;
        float curR = (oCylR >= 0) ? ReadF32Local(cyl + oCylR, 0.0f) : 0.0f;
        float curH = (oCylH >= 0) ? ReadF32Local(cyl + oCylH, 0.0f) : 0.0f;
        float colH = (colC && IsLiveObject(colC) && oCylH >= 0) ? ReadF32Local(colC + oCylH, 0.0f) : -1.0f;
        float ctrlH = (ctrlCyl && IsLiveObject(ctrlCyl) && oCylH >= 0) ? ReadF32Local(ctrlCyl + oCylH, 0.0f) : -1.0f;
        static uintptr_t s_logCylP = 0;
        static bool s_logCylTank = false;
        if (s_logCylP != pawn || s_logCylTank != inTank) {
            s_logCylP = pawn; s_logCylTank = inTank;
            Vec3f pLoc = {}; ReadActorLocation(pawn, pLoc);
            Log("boss: hitbox cyl=%08X(%.0fx%.0f) col=%08X(h=%.0f) ctrlCyl=%08X(h=%.0f) want=(%.0fx%.0f) z=%.1f tank=%d",
                (unsigned)cyl, curR, curH, (unsigned)colC, colH, (unsigned)ctrlCyl, ctrlH, wantR, wantH, pLoc.z, inTank ? 1 : 0);
        }
        if (fabsf(curR - wantR) > 12.0f || fabsf(curH - wantH) > 12.0f ||
            (colH > 0.0f && fabsf(colH - wantH) > 12.0f) ||
            (ctrlH > 0.0f && fabsf(ctrlH - wantH) > 12.0f)) {
            CameraApplyPawnCylSizeAll(pawn, wantR, wantH);
        }
    }
}

static void EnsureDestroyerNetRelevant(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oAlwaysRel = -2, oOnlyOwner = -2, oSkipRep = -2, oNetFreq = -2, oActorBp = -2, oNetDirty = -2;
    static uint32_t mAlwaysRel = 0, mOnlyOwner = 0, mSkipRep = 0, mNetDirty = 0;
    static uintptr_t s_loggedBpPawn = 0;
    if (oAlwaysRel == -2) {
        oAlwaysRel = PropOffset("Engine.Actor.bAlwaysRelevant", &mAlwaysRel);
        oOnlyOwner = PropOffset("Engine.Actor.bOnlyRelevantToOwner", &mOnlyOwner);
        oSkipRep   = PropOffset("Engine.Actor.bSkipActorPropertyReplication", &mSkipRep);
        oNetFreq   = PropOffset("Engine.Actor.NetUpdateFrequency");
        oActorBp   = PropOffset("Engine.Actor._ActorBlueprint");
        oNetDirty  = PropOffset("Engine.ReplicatedObject.bNetDirty", &mNetDirty);
    }
    if (oAlwaysRel >= 0 && mAlwaysRel) {
        uint32_t v = ReadU32Local(pawn + oAlwaysRel);
        if (!(v & mAlwaysRel)) { uint32_t nv = v | mAlwaysRel; memcpy((void*)(pawn + oAlwaysRel), &nv, 4); }
    }
    if (oOnlyOwner >= 0 && mOnlyOwner) {
        uint32_t v = ReadU32Local(pawn + oOnlyOwner);
        if (v & mOnlyOwner) { uint32_t nv = v & ~mOnlyOwner; memcpy((void*)(pawn + oOnlyOwner), &nv, 4); }
    }
    if (oSkipRep >= 0 && mSkipRep) {
        uint32_t v = ReadU32Local(pawn + oSkipRep);
        if (v & mSkipRep) { uint32_t nv = v & ~mSkipRep; memcpy((void*)(pawn + oSkipRep), &nv, 4); }
    }
    if (oNetFreq >= 0) {
        float nf = ReadF32Local(pawn + oNetFreq, 0.0f);
        if (!isfinite(nf) || nf < 100.0f) {
            float want = 100.0f;
            memcpy((void*)(pawn + oNetFreq), &want, 4);
        }
    }
    if (g_boss.isHost && oActorBp >= 0) {
        g_boss.vanillaNetBp = ResolvePackageMapSafeBlueprint(g_boss.vanillaNetBp);
        if (g_boss.vanillaNetBp && IsLiveObject(g_boss.vanillaNetBp)) {
            uintptr_t curActBp = ReadU32Local(pawn + oActorBp);
            if (curActBp != g_boss.vanillaNetBp) {
                uint32_t vbp = (uint32_t)g_boss.vanillaNetBp;
                memcpy((void*)(pawn + oActorBp), &vbp, 4);
                if (oNetDirty >= 0 && mNetDirty) {
                    uint32_t dv = ReadU32Local(pawn + oNetDirty) | mNetDirty;
                    memcpy((void*)(pawn + oNetDirty), &dv, 4);
                }
                if (s_loggedBpPawn != pawn) {
                    s_loggedBpPawn = pawn;
                    Log("boss: set Host pawn=%08X Actor._ActorBlueprint -> %08X (PackageMap-safe, was %08X)",
                        (unsigned)pawn, (unsigned)g_boss.vanillaNetBp, (unsigned)curActBp);
                }
            }
        }
    }
}

static bool BoxSweepClear(uintptr_t sourcePawn, const float pos[3], float r, float h)
{
    float ext[3] = { r * 0.92f, r * 0.92f, h * 0.90f };
    float a[3] = { pos[0], pos[1], pos[2] + 8.0f };
    float b[3] = { pos[0], pos[1], pos[2] - 8.0f };
    alignas(16) uint8_t hit[512] = {};
    return WeaponsWorldLineCheck(hit, (void*)sourcePawn, b, a, 0x2086u, ext) != 0;
}

static bool FindOpenBossSpawnSpot(uintptr_t newPawn, uintptr_t worldInfo, float origR, float origH, float outPos[3])
{
    if (!newPawn || !IsLiveObject(newPawn)) return false;
    if (worldInfo && worldInfo == g_boss.cachedSpawnWi && g_boss.cachedSpawnOk) {
        outPos[0] = g_boss.cachedSpawnPos[0];
        outPos[1] = g_boss.cachedSpawnPos[1];
        outPos[2] = g_boss.cachedSpawnPos[2];
        return true;
    }
    static int oLoc = -2, oKillZ = -2, oDel = -2;
    static uint32_t mDel = 0;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oKillZ = PropOffset("Engine.WorldInfo.KillZ");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }
    if (oLoc < 0) return false;

    float killZ = -1000.0f;
    if (worldInfo && IsLiveObject(worldInfo) && oKillZ >= 0)
        killZ = ReadF32Local(worldInfo + oKillZ, -1000.0f);

    struct Cand { float x, y, z; bool isObj; char tag[48]; };
    std::vector<Cand> cands, fallback;

    float spawnLoc[3] = {};
    bool spawnLocValid = ReadMem(newPawn + oLoc, spawnLoc, 12) && isfinite(spawnLoc[0]) && isfinite(spawnLoc[1]) && isfinite(spawnLoc[2]);
    if (spawnLocValid) cands.push_back({ spawnLoc[0], spawnLoc[1], spawnLoc[2], false, "SpawnSpot" });
    const float effKillZ = (spawnLocValid && spawnLoc[2] <= killZ + 200.0f) ? (spawnLoc[2] - 2500.0f) : killZ;

    // Iterate persistent level actors safely via GWorld -> PersistentLevel -> Actors
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t gw = base ? ReadU32Local(base + kRvaGWorld) : 0;
    uintptr_t lvl = gw ? ReadU32Local(gw + 0x40u) : 0;
    uintptr_t actorsData = lvl ? ReadU32Local(lvl + 0x28u) : 0;
    uint32_t actorsNum = lvl ? ReadU32Local(lvl + 0x2Cu) : 0;
    if (actorsData >= 0x10000 && actorsNum > 0 && actorsNum < 50000) {
        for (uint32_t i = 0; i < actorsNum && cands.size() < 36; ++i) {
            uintptr_t a = ReadU32Local(actorsData + i * 4);
            if (!a || !IsLiveObject(a)) continue;
            if (oDel >= 0 && mDel && (ReadU32Local(a + oDel) & mDel)) continue;
            char cn[64] = "";
            if (!ObjName(ObjClass(a), cn, sizeof cn)) continue;
            bool isObj = (strstr(cn, "Conquest") || strstr(cn, "CapturePoint") || strstr(cn, "Flag") ||
                          strstr(cn, "ControlPoint") || strstr(cn, "Navigation"));
            bool isFb = !isObj && (strstr(cn, "PlayerStart") || strstr(cn, "PickupFactory"));
            if (!isObj && !isFb) continue;
            float pt[3] = {};
            if (!ReadMem(a + oLoc, pt, 12) || !isfinite(pt[0]) || !isfinite(pt[1]) || !isfinite(pt[2])) continue;
            Cand c = { pt[0], pt[1], pt[2], isObj, "" };
            strncpy_s(c.tag, cn, _TRUNCATE);
            if (isObj) cands.push_back(c);
            else if (fallback.size() < 40) fallback.push_back(c);
        }
    }
    for (const Cand& f : fallback) {
        if (cands.size() >= 48) break;
        cands.push_back(f);
    }

    static const float kCos8[8] = { 1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f, 0.0f, 0.70710678f };
    static const float kSin8[8] = { 0.0f, 0.70710678f, 1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f };
    bool haveBest = false;
    float bestScore = -1e9f, bestCeil = 0.0f, bestMinH = 0.0f;
    Cand bestCand = {};

    for (const Cand& c : cands) {
        // 1) Floor trace
        float flA[3] = { c.x, c.y, c.z + 200.0f };
        float flB[3] = { c.x, c.y, c.z - 800.0f };
        alignas(16) uint8_t hitBuf[512] = {};
        float zeroExt[3] = { 0.0f, 0.0f, 0.0f };
        if (WeaponsWorldLineCheck(hitBuf, (void*)newPawn, flB, flA, 0x2286u, zeroExt) != 0) continue;
        float flHit[3] = {};
        memcpy(flHit, hitBuf + 8, 12);
        float floorZ = flHit[2];
        if (!isfinite(floorZ) || floorZ <= effKillZ + 60.0f) continue;

        // 2) Ceiling clearance >= 2*H + 250
        float skyA[3] = { c.x, c.y, floorZ + 80.0f };
        float skyB[3] = { c.x, c.y, floorZ + 3000.0f };
        float tUp = 1.0f;
        bool skyHit = WorldWallHit(newPawn, skyA, skyB, &tUp, nullptr);
        float ceilClear = skyHit ? (tUp * 2920.0f) : 3000.0f;
        if (ceilClear < 2.0f * origH + 250.0f) continue;

        // 3) 4 footprint corners supported
        bool cornersOk = true;
        const float co = origR * 0.70f;
        const float dx[4] = { co, -co, co, -co };
        const float dy[4] = { co, co, -co, -co };
        for (int k = 0; k < 4; ++k) {
            float ca[3] = { c.x + dx[k], c.y + dy[k], floorZ + 220.0f };
            float cb[3] = { c.x + dx[k], c.y + dy[k], floorZ - 350.0f };
            alignas(16) uint8_t chBuf[512] = {};
            if (WeaponsWorldLineCheck(chBuf, (void*)newPawn, cb, ca, 0x2286u, zeroExt) != 0) { cornersOk = false; break; }
            float ch[3] = {}; memcpy(ch, chBuf + 8, 12);
            if (!isfinite(ch[2]) || ch[2] < floorZ - 250.0f) { cornersOk = false; break; }
        }
        if (!cornersOk) continue;

        // 4) 8 horizontal rays at 2 heights >= R + 140
        float minHoriz = 1200.0f, sumHoriz = 0.0f;
        int nHoriz = 0;
        const float heights[2] = { floorZ + 120.0f, floorZ + origH + 100.0f };
        for (int hi = 0; hi < 2; ++hi) {
            for (int d = 0; d < 8; ++d) {
                float ha[3] = { c.x, c.y, heights[hi] };
                float hb[3] = { c.x + kCos8[d] * 1200.0f, c.y + kSin8[d] * 1200.0f, heights[hi] };
                float th = 1.0f;
                bool wHit = WorldWallHit(newPawn, ha, hb, &th, nullptr);
                float dist = wHit ? (th * 1200.0f) : 1200.0f;
                if (dist < minHoriz) minHoriz = dist;
                sumHoriz += dist;
                ++nHoriz;
            }
        }
        if (minHoriz < origR + 140.0f) continue;

        // 5) 3D swept box clearance check with true Destroyer extent
        float testLoc[3] = { c.x, c.y, floorZ + origH + 24.0f };
        if (!BoxSweepClear(newPawn, testLoc, origR, origH)) continue;

        float avgHoriz = nHoriz ? (sumHoriz / (float)nHoriz) : 0.0f;
        float score = fminf(ceilClear, 3000.0f) * 1.5f + fminf(minHoriz, 1000.0f) * 3.0f +
                      avgHoriz + (c.isObj ? 450.0f : 0.0f);
        if (!haveBest || score > bestScore) {
            haveBest = true;
            bestScore = score;
            bestCand = c;
            bestCeil = ceilClear;
            bestMinH = minHoriz;
            outPos[0] = testLoc[0]; outPos[1] = testLoc[1]; outPos[2] = testLoc[2];
            if (bestScore >= 8200.0f) break;
        }
    }

    if (haveBest) {
        g_boss.cachedSpawnWi = worldInfo;
        memcpy(g_boss.cachedSpawnPos, outPos, 12);
        g_boss.cachedSpawnOk = true;
        Log("boss: open 3D spawn %s -> (%.1f, %.1f, %.1f) ceil=%.0f minH=%.0f score=%.0f (%zu cands)",
            bestCand.tag, outPos[0], outPos[1], outPos[2], bestCeil, bestMinH, bestScore, cands.size());
    } else if (spawnLocValid) {
        outPos[0] = spawnLoc[0]; outPos[1] = spawnLoc[1]; outPos[2] = spawnLoc[2] + 90.0f;
        Log("boss: no high-clearance spawn in %zu cands -> fallback lifted SpawnSpot", cands.size());
        return true;
    }
    return haveBest;
}

static void FixDestroyerAbilities(uintptr_t pawn);

static void PatchCharacterDataInPlace(uintptr_t cdPtr, uintptr_t chassis, bool autobot, uint8_t forceTeamByte)
{
    if (!cdPtr) return;
    static int oStartForm = -2, oWepTypes = -2, oAbilities = -2, oVehWeps = -2;
    static int oChTypes = -2, oFactions = -2, oEnOpac = -2, oOpac = -2, oBodyParts = -2;
    static uint32_t mEnOpac = 0;
    if (oStartForm == -2) {
        oStartForm = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.StartingForm");
        oWepTypes  = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.WeaponTypes");
        oAbilities = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Abilities");
        oVehWeps   = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.VehicleWeapons");
        oChTypes   = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.ChassisTypes");
        oFactions  = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Factions");
        oEnOpac    = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.bEnableOpacity", &mEnOpac);
        oOpac      = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Opacity");
        oBodyParts = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.BodyParts");
        if (oBodyParts < 0) oBodyParts = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Parts");
    }

    if (oEnOpac >= 0 && mEnOpac) {
        uint32_t ov = ReadU32Local(cdPtr + oEnOpac) & ~mEnOpac;
        memcpy((void*)(cdPtr + oEnOpac), &ov, 4);
    }
    if (oOpac >= 0) {
        float one = 1.0f;
        memcpy((void*)(cdPtr + oOpac), &one, 4);
    }
    if (oStartForm >= 0) *(uint8_t*)(cdPtr + oStartForm) = 0;   // Robot form
    if (oBodyParts >= 0) {
        TArrRaw parts = {};
        if (ReadMem(cdPtr + oBodyParts, &parts, sizeof parts)) {
            parts.num = 0;
            memcpy((void*)(cdPtr + oBodyParts), &parts, sizeof parts);
        }
    }

    auto patchClassArr = [&](int off, uintptr_t c0, uintptr_t c1, const char* tag) {
        if (off < 0) return;
        TArrRaw arr = {};
        if (!ReadMem(cdPtr + off, &arr, sizeof arr) || arr.data < 0x10000 || arr.max < 1 || arr.max > 64) {
            Log("boss: WARNING PatchCharacterData %s unbacked (data=%08X num=%u max=%u)",
                tag, arr.data, arr.num, arr.max);
            return;
        }
        uint32_t want[2] = { (uint32_t)c0, (uint32_t)c1 };
        uint32_t cnt = (want[0] ? 1u : 0u) + (want[1] ? 1u : 0u);
        if (cnt == 0) return;
        if (arr.max < cnt) {
            void* newBuf = EngineRealloc((void*)(uintptr_t)arr.data, cnt * 4u);
            if (newBuf) {
                arr.data = (uint32_t)(uintptr_t)newBuf;
                arr.max = cnt;
            }
        }
        uint32_t writeCnt = std::min(cnt, arr.max);
        uint32_t vals[2] = {};
        uint32_t idx = 0;
        if (want[0] && idx < writeCnt) vals[idx++] = want[0];
        if (want[1] && idx < writeCnt) vals[idx++] = want[1];
        memcpy((void*)arr.data, vals, idx * 4u);
        arr.num = idx;
        memcpy((void*)(cdPtr + off), &arr, sizeof arr);
        Log("boss: patched %s num=%u/%u ([0]=%08X [1]=%08X)", tag, arr.num, arr.max, vals[0], vals[1]);
    };

    auto findFirstObj = [](const char* const* names, size_t n) -> uintptr_t {
        for (size_t i = 0; i < n; ++i) {
            if (uintptr_t o = FindObject(names[i])) return o;
        }
        return 0;
    };
    const char* const robCanNames[] = {
        autobot ? "TransContent.TnWeaponTankRobotCannonHeavyAutobot"
                : "TransContent.TnWeaponTankRobotCannonHeavyDecepticon",
        "TransContent.TnWeaponTankRobotCannonHeavyDecepticon"
    };
    const char* const gatNames[] = {
        autobot ? "TransContent.TnWeaponTankRobotGatlingGunAutobot"
                : "TransContent.TnWeaponTankRobotGatlingGunDecepticon",
        "TransContent.TnWeaponTankRobotGatlingGunDecepticon",
        "TransContent.TnWeaponTankRobotMachineGunDecepticon",
        "TransContent.TnWeaponTankRobotMachineGun",
        "TransContent.TnWeaponGatlingGun",
        "TransContent.TnWeaponHeavyMG",
        "TransContent.TnWeaponRocketLauncher",
        "TransContent.TnWeaponPlasmaCannon"
    };
    const char* const tkCanNames[] = {
        "TransContent.TnWeaponTankCannonHeavy",
        "TransContent.TnWeaponTankVehicleCannonHeavy",
        "TransContent.TnWeaponTankCannonAi",
        "TransContent.TnWeaponTankCannon"
    };
    uintptr_t robCan = findFirstObj(robCanNames, _countof(robCanNames));
    if (!robCan) {
        EngineInvalidateObjIndex();
        robCan = findFirstObj(robCanNames, _countof(robCanNames));
    }
    uintptr_t gat    = findFirstObj(gatNames, _countof(gatNames));
    uintptr_t tkCan  = findFirstObj(tkCanNames, _countof(tkCanNames));
    uintptr_t tkMg   = FindObject("TransContent.TnWeaponTankMachineGun");
    uintptr_t abSw   = FindObject("TransGame.TnAbilityShockwave");
    uintptr_t abDis  = FindObject("TransGame.TnAbilityTransformDisruptor");
    if (!abDis) abDis = FindObject("TransGame.TnAbilityBarrier");
    if (!abDis) abDis = FindObject("TransGame.TnAbilityWarcry");

    // ChassisTypes is TArray<FString> (12 bytes per FString element) indexed by matching Faction slot
    if (oChTypes >= 0) {
        char chPath[256] = {};
        if (ObjPath(chassis, chPath, sizeof chPath) && chPath[0]) {
            wchar_t chPathW[256] = {};
            for (size_t i = 0; i < 255 && chPath[i]; ++i) chPathW[i] = (wchar_t)(unsigned char)chPath[i];
            TArrRaw chArr = {};
            if (ReadMem(cdPtr + oChTypes, &chArr, sizeof chArr) &&
                chArr.data >= 0x10000 && chArr.num >= 1 && chArr.num <= 16 &&
                chArr.max >= chArr.num && chArr.max <= 64) {
                for (uint32_t i = 0; i < chArr.num; ++i)
                    EngineFStringSet((void*)(chArr.data + i * 12u), chPathW);
                Log("boss: patched ChassisTypes FString[%u] = '%s'", chArr.num, chPath);
            } else {
                Log("boss: WARNING PatchCharacterData ChassisTypes unbacked (data=%08X num=%u max=%u)",
                    chArr.data, chArr.num, chArr.max);
            }
        }
    }
    patchClassArr(oWepTypes,  robCan,  gat,     "WeaponTypes");
    patchClassArr(oVehWeps,   tkCan,   tkMg,    "VehicleWeapons");
    patchClassArr(oAbilities, abSw,    abDis,   "Abilities");

    FixDestroyerAbilities(0);

    if (oFactions >= 0) {
        TArrRaw fa = {};
        if (ReadMem(cdPtr + oFactions, &fa, sizeof fa) && fa.data >= 0x10000 && fa.max >= 1 && fa.max <= 64) {
            bool hasTeam = false;
            const uint32_t fCnt = std::min(fa.num, fa.max);
            for (uint32_t i = 0; i < fCnt; ++i) {
                if (*(const uint8_t*)(fa.data + i) == forceTeamByte) { hasTeam = true; break; }
            }
            if (!hasTeam) {
                *(uint8_t*)fa.data = forceTeamByte;
                if (fa.num == 0) {
                    fa.num = 1;
                    memcpy((void*)(cdPtr + oFactions), &fa, sizeof fa);
                }
            }
        }
    }
}

static void FixDestroyerAbilities(uintptr_t pawn)
{
    static int oPawnAbMgr = -2, oMgrAb = -2, oMgrCd = -2, oMgrCdMult = -2, oMgrRes = -2;
    static int oAbEff = -2, oAbSnd = -2, oAbEffSock = -2, oAbCd = -2, oAbCdMod = -2, oAbResReq = -2, oAbAnim = -2;
    static int oAbReqSrv = -2, oAbSrvCan = -2, oAbReqRob = -2;
    static int oSwDelay = -2, oSwSock = -2, oSwBps = -2, oProjType = -2, oProjSock = -2;
    static uint32_t mReqSrv = 0, mSrvCan = 0, mReqRob = 0;
    if (oPawnAbMgr == -2) {
        oPawnAbMgr = PropOffset("TransGame.TnPawn.AbilityManager");
        oMgrAb     = PropOffset("TransGame.TnAbilityManager.Abilities");
        oMgrCd     = PropOffset("TransGame.TnAbilityManager.Cooldowns");
        oMgrCdMult = PropOffset("TransGame.TnAbilityManager.CooldownMultiplier");
        oMgrRes    = PropOffset("TransGame.TnAbilityManager.Resource");
        oAbEff     = PropOffset("TransGame.TnAbility.OnTriggerEffect");
        oAbSnd     = PropOffset("TransGame.TnAbility.OnTriggerSound");
        oAbEffSock = PropOffset("TransGame.TnAbility.OnTriggerEffectSocket");
        oAbCd      = PropOffset("TransGame.TnAbility.Cooldown");
        oAbCdMod   = PropOffset("TransGame.TnAbility.CooldownReductionModifier");
        oAbResReq  = PropOffset("TransGame.TnAbility.ResourceRequired");
        oAbAnim    = PropOffset("TransGame.TnAbility.OnTriggerAnimParams");
        oAbReqSrv  = PropOffset("TransGame.TnAbility.RequiresServerStartCooldown", &mReqSrv);
        oAbSrvCan  = PropOffset("TransGame.TnAbility.bServerCanStartCooldown", &mSrvCan);
        oAbReqRob  = PropOffset("TransGame.TnAbility.RequiresRobotForm", &mReqRob);
        oSwDelay   = PropOffset("TransGame.TnAbilityShockwave.Delay");
        oSwSock    = PropOffset("TransGame.TnAbilityShockwave.SocketName");
        oSwBps     = PropOffset("TransGame.TnAbilityShockwave.Blueprints");
        oProjType  = PropOffset("TransGame.TnAbilitySpawnProjectile.ProjectileType");
        oProjSock  = PropOffset("TransGame.TnAbilitySpawnProjectile.SpawnSocket");
    }

    uintptr_t swCdo    = FindObject("TransGame.Default__TnAbilityShockwave");
    uintptr_t swAiCdo  = FindObject("TransGame.Default__TnAbilityShockwaveAi");
    uintptr_t swCls    = FindObject("TransGame.TnAbilityShockwave");
    uintptr_t disCls   = FindObject("TransGame.TnAbilityTransformDisruptor");
    uintptr_t disCdo   = FindObject("TransGame.Default__TnAbilityTransformDisruptor");
    uintptr_t warCdo   = FindObject("TransGame.Default__TnAbilityWarcry");
    uintptr_t barCdo   = FindObject("TransGame.Default__TnAbilityBarrier");
    uintptr_t jamCdo   = FindObject("TransGame.Default__TnAbilityAbilityJammer");

    auto patchAbilityObj = [&](uintptr_t ab, float cdSec, bool logDetails, const char* tag) {
        if (!ab || !IsLiveObject(ab)) return;
        float firstCd = -1.0f;
        if (oAbCd >= 0) {
            TArrRaw cdArr = {};
            if (ReadMem(ab + oAbCd, &cdArr, sizeof cdArr) && cdArr.data >= 0x10000 && cdArr.num >= 1 && cdArr.max >= cdArr.num && cdArr.max <= 32) {
                firstCd = ReadF32Local(cdArr.data, -1.0f);
                for (uint32_t i = 0; i < cdArr.num; ++i) {
                    *(volatile float*)(cdArr.data + i * 4u) = cdSec;
                }
            }
        }
        if (oAbCdMod >= 0) *(volatile float*)(ab + oAbCdMod) = 1.0f;
        if (oAbResReq >= 0) *(volatile float*)(ab + oAbResReq) = 0.0f;
        if (oAbReqSrv >= 0 && mReqSrv) *(volatile uint32_t*)(ab + oAbReqSrv) &= ~mReqSrv;
        if (oAbSrvCan >= 0 && mSrvCan) *(volatile uint32_t*)(ab + oAbSrvCan) |= mSrvCan;
        if (swCls && IsA(ab, swCls) && oAbReqRob >= 0 && mReqRob) {
            *(volatile uint32_t*)(ab + oAbReqRob) &= ~mReqRob;
        }
        uint32_t animW0 = (oAbAnim >= 0) ? ReadU32Local(ab + oAbAnim) : 0;
        if (swCls && swAiCdo && IsA(ab, swCls)) {
            TArrRaw dstBps = {}, aiBps = {};
            if (oSwBps >= 0 && ReadMem(ab + oSwBps, &dstBps, sizeof dstBps) && dstBps.num == 0 &&
                ReadMem(swAiCdo + oSwBps, &aiBps, sizeof aiBps) && aiBps.data >= 0x10000 && aiBps.num > 0) {
                memcpy((void*)(ab + oSwBps), &aiBps, sizeof aiBps);
                Log("boss: copied ShockwaveAi Blueprints (%u) -> %s", aiBps.num, tag);
            }
            if (oSwDelay >= 0) {
                float zero = 0.0f;
                memcpy((void*)(ab + oSwDelay), &zero, 4);
            }
        }
        if (logDetails) {
            uint32_t eff = (oAbEff >= 0) ? ReadU32Local(ab + oAbEff) : 0;
            uint32_t snd = (oAbSnd >= 0) ? ReadU32Local(ab + oAbSnd) : 0;
            uint32_t bpN = 0, proj = 0;
            char bp0[96] = "", sockName[64] = "", effSock[64] = "";
            if (oSwBps >= 0 && swCls && IsA(ab, swCls)) {
                TArrRaw b = {}; ReadMem(ab + oSwBps, &b, sizeof b); bpN = b.num;
                if (b.data >= 0x10000 && b.num > 0) {
                    uintptr_t bpObj = ReadU32Local(b.data);
                    if (bpObj) ObjPath(bpObj, bp0, sizeof bp0);
                }
            }
            if (oProjType >= 0 && disCls && IsA(ab, disCls)) proj = ReadU32Local(ab + oProjType);
            if (oSwSock >= 0 && swCls && IsA(ab, swCls)) FNameStr(ReadU32Local(ab + oSwSock), sockName, sizeof sockName);
            else if (oProjSock >= 0 && disCls && IsA(ab, disCls)) FNameStr(ReadU32Local(ab + oProjSock), sockName, sizeof sockName);
            if (oAbEffSock >= 0) FNameStr(ReadU32Local(ab + oAbEffSock), effSock, sizeof effSock);
            uint32_t fl = (oAbReqSrv >= 0) ? ReadU32Local(ab + oAbReqSrv) : 0;
            Log("boss: ab[%s] ptr=%08X eff=%08X snd=%08X cd0=%.1f->%.1f reqSrv=%d srvCan=%d bp=%u(%s) proj=%08X sock=%s effSock=%s anim0=%08X",
                tag, (unsigned)ab, eff, snd, firstCd, cdSec,
                (mReqSrv && (fl & mReqSrv)) ? 1 : 0, (mSrvCan && (fl & mSrvCan)) ? 1 : 0,
                bpN, bp0, proj, sockName, effSock, animW0);
        }
    };

    static bool s_loggedCdos = false;
    bool doLogCdo = !s_loggedCdos;
    s_loggedCdos = true;
    patchAbilityObj(swCdo,    12.0f, doLogCdo, "ShockwaveCDO");
    patchAbilityObj(swAiCdo,  12.0f, doLogCdo, "ShockwaveAiCDO");
    patchAbilityObj(disCdo,   14.0f, doLogCdo, "TransformDisruptorCDO");
    patchAbilityObj(warCdo,   12.0f, doLogCdo, "WarcryCDO");
    patchAbilityObj(barCdo,   14.0f, doLogCdo, "BarrierCDO");
    patchAbilityObj(jamCdo,   14.0f, doLogCdo, "JammerCDO");

    if (!pawn || !IsLiveObject(pawn) || oPawnAbMgr < 0) return;
    uintptr_t mgr = ReadU32Local(pawn + oPawnAbMgr);
    if (!mgr || !IsLiveObject(mgr)) return;
    if (oMgrCdMult >= 0) *(volatile float*)(mgr + oMgrCdMult) = 1.0f;
    if (oMgrRes >= 0 && ReadF32Local(mgr + oMgrRes, 100.0f) < 100.0f) {
        *(volatile float*)(mgr + oMgrRes) = 100.0f;
    }
    static uintptr_t s_loggedMgr = 0;
    bool doLogMgr = (s_loggedMgr != mgr);
    if (doLogMgr) s_loggedMgr = mgr;
    if (oMgrAb >= 0) {
        TArrRaw abArr = {};
        if (ReadMem(mgr + oMgrAb, &abArr, sizeof abArr) && abArr.data >= 0x10000 && abArr.num >= 1 && abArr.num <= 16) {
            for (uint32_t i = 0; i < abArr.num; ++i) {
                uintptr_t ab = ReadU32Local(abArr.data + i * 4u);
                if (!ab || !IsLiveObject(ab)) continue;
                char an[64] = ""; ObjName(ObjClass(ab), an, sizeof an);
                float wantCd = (strstr(an, "Disruptor") || strstr(an, "Barrier") || strstr(an, "Jammer")) ? 14.0f : 12.0f;
                patchAbilityObj(ab, wantCd, doLogMgr, an[0] ? an : "LiveAb");
            }
        }
    }
    if (oMgrCd >= 0 && doLogMgr) {
        TArrRaw cdArr = {};
        if (ReadMem(mgr + oMgrCd, &cdArr, sizeof cdArr)) {
            uint32_t w[8] = {};
            if (cdArr.data >= 0x10000) ReadMem(cdArr.data, w, sizeof w);
            Log("boss: AbilityManager=%08X Cooldowns(data=%08X num=%u max=%u) w=%08X %08X %08X %08X %08X %08X",
                (unsigned)mgr, cdArr.data, cdArr.num, cdArr.max, w[0], w[1], w[2], w[3], w[4], w[5]);
        }
    }
}

static void FixDestroyerLedgeAndMovementFlags(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oAvoid = -2, oStop = -2, oWalkOff = -2, oWalking = -2, oJumpZ = -2, oJumpEn = -2, oMaxStep = -2;
    static uint32_t mAvoid = 0, mStop = 0, mWalkOff = 0, mWalking = 0, mJumpEn = 0;
    if (oAvoid == -2) {
        oAvoid   = PropOffset("Engine.Pawn.bAvoidLedges", &mAvoid);
        oStop    = PropOffset("Engine.Pawn.bStopAtLedges", &mStop);
        oWalkOff = PropOffset("Engine.Pawn.bCanWalkOffLedges", &mWalkOff);
        oWalking = PropOffset("Engine.Pawn.bIsWalking", &mWalking);
        oJumpZ   = PropOffset("Engine.Pawn.JumpZ");
        oJumpEn  = PropOffset("TransGame.TnPawn._JumpingEnabled", &mJumpEn);
        oMaxStep = PropOffset("Engine.Pawn.MaxStepHeight");
    }
    static uintptr_t s_loggedPawn = 0;
    if (s_loggedPawn != pawn) {
        s_loggedPawn = pawn;
        uint32_t b0 = (oWalkOff >= 0) ? ReadU32Local(pawn + oWalkOff) : 0;
        float jz = (oJumpZ >= 0) ? ReadF32Local(pawn + oJumpZ, -1.0f) : -1.0f;
        float ms = (oMaxStep >= 0) ? ReadF32Local(pawn + oMaxStep, -1.0f) : -1.0f;
        Log("boss: ledge/move init pawn=%08X avoid=%d stop=%d walkOff=%d isWalk=%d jumpZ=%.0f maxStep=%.0f",
            (unsigned)pawn, (mAvoid && (b0 & mAvoid)) ? 1 : 0, (mStop && (b0 & mStop)) ? 1 : 0,
            (mWalkOff && (b0 & mWalkOff)) ? 1 : 0, (mWalking && (b0 & mWalking)) ? 1 : 0, jz, ms);
    }
    auto setBit = [&](int off, uint32_t m, bool on) {
        if (off < 0 || !m) return;
        uint32_t v = ReadU32Local(pawn + off);
        uint32_t nv = on ? (v | m) : (v & ~m);
        if (nv != v) memcpy((void*)(pawn + off), &nv, 4);
    };
    setBit(oAvoid, mAvoid, false);
    setBit(oStop, mStop, false);
    setBit(oWalking, mWalking, false);
    setBit(oWalkOff, mWalkOff, true);
    setBit(oJumpEn, mJumpEn, true);
    if (oJumpZ >= 0) {
        float jz = ReadF32Local(pawn + oJumpZ, 0.0f);
        if (jz < 520.0f) {
            float wantJz = 620.0f;
            memcpy((void*)(pawn + oJumpZ), &wantJz, 4);
        }
    }
    if (oMaxStep >= 0) {
        float ms = ReadF32Local(pawn + oMaxStep, 0.0f);
        if (ms < 140.0f) {
            float wantMs = 140.0f;
            memcpy((void*)(pawn + oMaxStep), &wantMs, 4);
        }
    }
    static int oWalkZ = -2;
    if (oWalkZ == -2) oWalkZ = PropOffset("Engine.Pawn.WalkableFloorZ");
    if (oWalkZ >= 0) {
        float wz = ReadF32Local(pawn + oWalkZ, 0.7f);
        if (wz > 0.56f) {
            float wantWz = 0.55f;
            memcpy((void*)(pawn + oWalkZ), &wantWz, 4);
        }
    }
}

static void PlayDestroyerCueObject(uintptr_t pc, uintptr_t pawn, uintptr_t cueObj)
{
    if (!cueObj || !IsLiveObject(cueObj)) return;
    static uintptr_t s_fnClientPlay = 0, s_fnActorPlay = 0;
    static uint16_t s_szClientPlay = 0, s_szActorPlay = 0;
    static bool s_resolvedFn = false;
    if (!s_resolvedFn) {
        s_resolvedFn = true;
        if (pc && IsLiveObject(pc)) {
            s_fnClientPlay = EngineFindFunctionOnClass(ObjClass(pc), "ClientPlaySound");
            if (s_fnClientPlay) s_szClientPlay = EngineFuncParmsSize(s_fnClientPlay);
        }
        if (pawn && IsLiveObject(pawn)) {
            s_fnActorPlay = EngineFindFunctionOnClass(ObjClass(pawn), "PlaySound");
            if (s_fnActorPlay) s_szActorPlay = EngineFuncParmsSize(s_fnActorPlay);
        }
    }
    if (pc && IsLiveObject(pc) && s_fnClientPlay && s_szClientPlay >= 4 && s_szClientPlay <= 64) {
        alignas(16) uint8_t pbuf[64] = {};
        uint32_t cue32 = (uint32_t)cueObj;
        memcpy(pbuf, &cue32, 4);
        EngineProcessEvent(pc, s_fnClientPlay, pbuf);
    } else if (pawn && IsLiveObject(pawn) && s_fnActorPlay && s_szActorPlay >= 4 && s_szActorPlay <= 64) {
        alignas(16) uint8_t pbuf[64] = {};
        uint32_t cue32 = (uint32_t)cueObj;
        memcpy(pbuf, &cue32, 4);
        EngineProcessEvent(pawn, s_fnActorPlay, pbuf);
    }
}

static uintptr_t FindDestroyerSoundCueBySubstr(const char* sub, const char* avoidSub = nullptr)
{
    uintptr_t clsCue = FindObject("SoundCue", FindObject("Class"));
    if (!clsCue) return 0;
    auto hasCI = [](const char* h, const char* n) -> bool {
        if (!h || !n) return false;
        for (const char* p = h; *p; ++p) {
            const char* a = p; const char* b = n;
            while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
            if (!*b) return true;
        }
        return false;
    };
    const uint32_t total = ObjCount();
    uintptr_t objs[256]; uint16_t clsIds[256];
    for (uint32_t i = 0; i < total; i += 256) {
        uint32_t n = ObjRun(i, std::min(256u, total - i), objs, clsIds);
        for (uint32_t j = 0; j < n; ++j) {
            uintptr_t o = objs[j];
            if (!o || !IsLiveObject(o) || !IsA(o, clsCue)) continue;
            char path[200] = "";
            ObjPath(o, path, sizeof path);
            if (!hasCI(path, sub)) continue;
            if (avoidSub && hasCI(path, avoidSub)) continue;
            return o;
        }
    }
    return 0;
}

static uintptr_t FindDestroyerTransformSoundCue()
{
    static uintptr_t s_tfCue = 0;
    static bool s_searched = false;
    if (!s_searched) {
        s_searched = true;
        uintptr_t clsCue = FindObject("SoundCue", FindObject("Class"));
        if (clsCue) {
            auto hasCI = [](const char* h, const char* n) -> bool {
                if (!h || !n) return false;
                for (const char* p = h; *p; ++p) {
                    const char* a = p; const char* b = n;
                    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
                    if (!*b) return true;
                }
                return false;
            };
            int bestScore = 0;
            char bestPath[200] = "";
            const uint32_t total = ObjCount();
            uintptr_t objs[256]; uint16_t clsIds[256];
            for (uint32_t i = 0; i < total; i += 256) {
                uint32_t n = ObjRun(i, std::min(256u, total - i), objs, clsIds);
                for (uint32_t j = 0; j < n; ++j) {
                    uintptr_t o = objs[j];
                    if (!o || !IsLiveObject(o) || ObjClass(o) != clsCue) continue;
                    char path[200] = "";
                    ObjPath(o, path, sizeof path);
                    if (!hasCI(path, "transform")) continue;
                    int score = 1;
                    if (hasCI(path, "soldiertank") || hasCI(path, "tanksoldier")) score += 20;
                    if (hasCI(path, "bot2veh")) score += 12;
                    if (hasCI(path, "tank") || hasCI(path, "heavy")) score += 10;
                    if (hasCI(path, "tovehicle") || hasCI(path, "torobot") || hasCI(path, "veh")) score += 6;
                    if (hasCI(path, "disruptor")) score = 0;
                    if (score > bestScore) {
                        bestScore = score;
                        s_tfCue = o;
                        strcpy_s(bestPath, path);
                    }
                }
            }
            Log("boss: native transform SoundCue=%08X (score=%d, path=%s)",
                (unsigned)s_tfCue, bestScore, bestPath[0] ? bestPath : "none");
        }
    }
    return s_tfCue;
}

static void PrewarmDestroyerTransformAssets()
{
    EngineFindAnimSeqFName("Transform_ToRobot_VEH");
    FindDestroyerTransformSoundCue();
}

// Play the game's own native transformation SoundCue when Destroyer transforms Robot -> Tank
static void PlayDestroyerTransformSound(uintptr_t pc, uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    PlayDestroyerCueObject(pc, pawn, FindDestroyerTransformSoundCue());
}

constexpr float kDestroyerRobotMeshScale = 1.15f;

static void AlignDestroyerMeshToFloor(uintptr_t pawn, uintptr_t chassis, float origH, float rawOrigH)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oMesh = -2, oCompTrans = -2, oCompScale = -2, oNeedsReatt = -2, oTfMeshTrans = -2;
    static uint32_t mNeedsReatt = 0;
    static float s_baseTransZ = 0.0f;
    static bool s_haveBaseTrans = false;
    if (oMesh == -2) {
        oMesh        = PropOffset("Engine.Pawn.Mesh");
        oCompTrans   = PropOffset("Engine.PrimitiveComponent.Translation");
        if (oCompTrans < 0) oCompTrans = PropOffset("Engine.ActorComponent.Translation");
        oCompScale   = PropOffset("Engine.PrimitiveComponent.Scale");
        if (oCompScale < 0) oCompScale = PropOffset("Engine.ActorComponent.Scale");
        oNeedsReatt  = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oTfMeshTrans = PropOffset("TransGame.TnTransformer.MeshTranslation");
    }
    if (!chassis && oTfMeshTrans >= 0) {
        chassis = ReadU32Local(pawn + 0x578u);
    }
    if (!s_haveBaseTrans && chassis && IsLiveObject(chassis) && oTfMeshTrans >= 0) {
        float mt[3] = {};
        if (ReadMem(chassis + oTfMeshTrans, mt, 12) && isfinite(mt[2])) {
            s_baseTransZ = mt[2];
            s_haveBaseTrans = true;
            const float liftZ = fmaxf(0.0f, rawOrigH - origH);
            const float wantMTZ = s_baseTransZ + liftZ;
            memcpy((void*)(chassis + oTfMeshTrans + 8), &wantMTZ, 4);
            Log("boss: TnTransformer.MeshTranslation.Z %.1f -> %.1f (rawH=%.0f origH=%.0f lift=+%.1f)",
                s_baseTransZ, wantMTZ, rawOrigH, origH, liftZ);
        }
    }
    if (oMesh >= 0 && oCompTrans >= 0 && !g_boss.inTank) {
        uintptr_t mesh = ReadU32Local(pawn + oMesh);
        if (mesh && IsLiveObject(mesh)) {
            bool reattach = false;
            float curTrans[3] = {};
            if (ReadMem(mesh + oCompTrans, curTrans, 12) && isfinite(curTrans[2])) {
                const float liftZ = fmaxf(0.0f, rawOrigH - origH);
                const float baseZ = s_haveBaseTrans ? s_baseTransZ : -rawOrigH;
                const float wantZ = baseZ + liftZ;
                if (fabsf(curTrans[2] - wantZ) > 5.0f) {
                    static uintptr_t s_logMesh = 0;
                    if (s_logMesh != mesh) {
                        s_logMesh = mesh;
                        Log("boss: align Pawn.Mesh.Translation.Z %.1f -> %.1f (lift=+%.1f)", curTrans[2], wantZ, liftZ);
                    }
                    memcpy((void*)(mesh + oCompTrans + 8), &wantZ, 4);
                    reattach = true;
                }
            }
            if (oCompScale >= 0) {
                float curSc = ReadF32Local(mesh + oCompScale, 1.0f);
                if (fabsf(curSc - kDestroyerRobotMeshScale) > 0.01f) {
                    static uintptr_t s_logScaleMesh = 0;
                    if (s_logScaleMesh != mesh) {
                        s_logScaleMesh = mesh;
                        Log("boss: align Pawn.Mesh.Scale %.2f -> %.2f", curSc, kDestroyerRobotMeshScale);
                    }
                    memcpy((void*)(mesh + oCompScale), &kDestroyerRobotMeshScale, 4);
                    reattach = true;
                }
            }
            if (reattach && oNeedsReatt >= 0 && mNeedsReatt) {
                uint32_t rv = ReadU32Local(mesh + oNeedsReatt) | mNeedsReatt;
                memcpy((void*)(mesh + oNeedsReatt), &rv, 4);
            }
        }
    }
}

static void EnsureDestroyerMeshScale1(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oMesh = -2, oCompScale = -2, oNeedsReatt = -2;
    static uint32_t mNeedsReatt = 0;
    if (oMesh == -2) {
        oMesh       = PropOffset("Engine.Pawn.Mesh");
        oCompScale  = PropOffset("Engine.PrimitiveComponent.Scale");
        if (oCompScale < 0) oCompScale = PropOffset("Engine.ActorComponent.Scale");
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
    }
    if (oMesh < 0 || oCompScale < 0) return;
    uintptr_t mesh = ReadU32Local(pawn + oMesh);
    if (!mesh || !IsLiveObject(mesh)) return;
    float sc = ReadF32Local(mesh + oCompScale, 1.0f);
    if (fabsf(sc - 1.0f) > 0.01f) {
        float one = 1.0f;
        memcpy((void*)(mesh + oCompScale), &one, 4);
        if (oNeedsReatt >= 0 && mNeedsReatt) {
            uint32_t rv = ReadU32Local(mesh + oNeedsReatt) | mNeedsReatt;
            memcpy((void*)(mesh + oNeedsReatt), &rv, 4);
        }
        Log("boss: Tank Pawn.Mesh.Scale %.2f -> 1.00", sc);
    }
}

static void NerfDestroyerVehicleForm(uintptr_t vf)
{
    if (!vf || !IsLiveObject(vf)) return;
    static uintptr_t s_dumpedVf = 0;
    uintptr_t cls = ObjClass(vf);
    if (!cls || !IsLiveObject(cls)) return;
    const bool logDetails = (s_dumpedVf != vf);
    s_dumpedVf = vf;
    for (int depth = 0; cls && depth < 16; ++depth) {
        uintptr_t f = ReadU32Local(cls + 0x30u);   // UStruct::Children
        for (int guard = 0; f && IsLiveObject(f) && guard < 1024; ++guard) {
            char fc[64] = "", fn[128] = "";
            ObjName(ObjClass(f), fc, sizeof fc);
            if (strstr(fc, "Property") && ObjName(f, fn, sizeof fn)) {
                uint32_t pk = ReadU32Local(f + 0x30u);
                uint32_t off = pk >> 20;
                const bool isJump = (_strnicmp(fn, "Jump", 4) == 0 || strstr(fn, "Jump") != nullptr || strstr(fn, "bCanJump") != nullptr);
                const bool isInterest = isJump || strstr(fn, "Hover") || strstr(fn, "Slope") || strstr(fn, "Wall");
                if (isInterest && off < 0x2000u) {
                    if (!strcmp(fc, "FloatProperty")) {
                        float val = ReadF32Local(vf + off, 0.0f);
                        if (logDetails) Log("boss: vf prop +0x%03X float %s = %.2f%s", off, fn, val, isJump ? " -> 0" : "");
                        if (isJump && val != 0.0f) {
                            float zero = 0.0f;
                            memcpy((void*)(vf + off), &zero, 4);
                        }
                    } else if (!strcmp(fc, "BoolProperty")) {
                        uint32_t mask = ReadU32Local(f + 0x40u);
                        uint32_t bv = ReadU32Local(vf + off);
                        bool curB = (bv & mask) != 0;
                        if (logDetails) Log("boss: vf prop +0x%03X bool %s = %d%s", off, fn, curB ? 1 : 0, isJump ? " -> 0" : "");
                        if (isJump && curB) {
                            uint32_t nv = bv & ~mask;
                            memcpy((void*)(vf + off), &nv, 4);
                        }
                    } else if (logDetails) {
                        Log("boss: vf prop +0x%03X %s %s", off, fc, fn);
                    }
                }
            }
            f = ReadU32Local(f + 0x2Cu);   // UField::Next
        }
        cls = ReadU32Local(cls + 0x28u);   // UStruct::SuperField
    }
}

static void EnsureDestroyerFormWeapon(uintptr_t pawn, bool inTank, bool abilityWepActive)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    if (abilityWepActive) return;
    static int oPawnWep = -2, oInvMgr = -2, oInvChain = -2, oPutDown = -2;
    static uint32_t mPutDown = 0;
    if (oPawnWep == -2) {
        oPawnWep  = PropOffset("Engine.Pawn.Weapon");
        oInvMgr   = PropOffset("Engine.Pawn.InvManager");
        oInvChain = PropOffset("Engine.Inventory.Inventory");
        oPutDown  = PropOffset("Engine.Weapon.bWeaponPutDown", &mPutDown);
    }
    if (oPawnWep < 0 || oInvMgr < 0 || oInvChain < 0) return;
    uintptr_t inv = ReadU32Local(pawn + oInvMgr);
    if (!inv || !IsLiveObject(inv)) return;
    uintptr_t curWep = ReadU32Local(pawn + oPawnWep);
    char curCls[128] = "none";
    if (curWep && IsLiveObject(curWep)) ObjName(ObjClass(curWep), curCls, sizeof curCls);

    auto isVehWep = [](const char* cn) {
        if (!cn || !cn[0] || strstr(cn, "TankRobot")) return false;
        return strstr(cn, "TankCannon") || strstr(cn, "TankMachineGun") || strstr(cn, "TankMG") || strstr(cn, "Vehicle");
    };
    auto isRoboPrimary = [](const char* cn) {
        if (!cn || !cn[0]) return false;
        if (strstr(cn, "TankRobotCannon")) return true;
        if (strstr(cn, "TankRobot") && !strstr(cn, "Gatling") && !strstr(cn, "MachineGun")) return true;
        return false;
    };

    const bool curOk = inTank ? (curWep && isVehWep(curCls)) : (curWep && isRoboPrimary(curCls));
    if (curOk) {
        if (oPutDown >= 0 && mPutDown && (ReadU32Local(curWep + oPutDown) & mPutDown)) {
            *(volatile uint32_t*)(curWep + oPutDown) &= ~mPutDown;
        }
        return;
    }

    uintptr_t bestTarget = 0, fallbackTarget = 0;
    char bestCls[128] = "";
    uintptr_t w = ReadU32Local(inv + oInvChain);
    for (int guard = 0; w && IsLiveObject(w) && guard < 32; ++guard) {
        char cn[128] = "";
        ObjName(ObjClass(w), cn, sizeof cn);
        if (inTank) {
            if (isVehWep(cn)) {
                if (strstr(cn, "TankCannon")) { bestTarget = w; strncpy_s(bestCls, cn, _TRUNCATE); break; }
                if (!fallbackTarget) { fallbackTarget = w; strncpy_s(bestCls, cn, _TRUNCATE); }
            }
        } else {
            if (isRoboPrimary(cn)) { bestTarget = w; strncpy_s(bestCls, cn, _TRUNCATE); break; }
            if (!fallbackTarget && !isVehWep(cn) && !strstr(cn, "Grenade") && !strstr(cn, "SpikedBat") &&
                !strstr(cn, "Gatling") && !strstr(cn, "MachineGun") && strstr(cn, "TnWeapon")) {
                fallbackTarget = w;
                strncpy_s(bestCls, cn, _TRUNCATE);
            }
        }
        w = ReadU32Local(w + oInvChain);
    }
    uintptr_t target = bestTarget ? bestTarget : fallbackTarget;
    if (!target || target == curWep) return;

    if (oPutDown >= 0 && mPutDown) {
        *(volatile uint32_t*)(target + oPutDown) &= ~mPutDown;
    }
    EngineSetCurrentWeapon(inv, target);
    static uintptr_t s_lastTarget = 0;
    static DWORD s_lastSwitchLog = 0;
    DWORD nowS = GetTickCount();
    if (s_lastTarget != target || (nowS - s_lastSwitchLog) > 1000u) {
        s_lastTarget = target;
        s_lastSwitchLog = nowS;
        Log("boss: enforced %s weapon -> %s (%08X) (was %s)",
            inTank ? "TANK" : "ROBOT", bestCls, (unsigned)target, curCls);
    }
}

static bool SelectDestroyerInventoryWeapon(uintptr_t pawn, const char* clsSubstr)
{
    if (!pawn || !IsLiveObject(pawn) || !clsSubstr) return false;
    static int oInvMgr = -2, oInvChain = -2, oPutDown = -2;
    static uint32_t mPutDown = 0;
    if (oInvMgr == -2) {
        oInvMgr   = PropOffset("Engine.Pawn.InvManager");
        oInvChain = PropOffset("Engine.Inventory.Inventory");
        oPutDown  = PropOffset("Engine.Weapon.bWeaponPutDown", &mPutDown);
    }
    uintptr_t inv = (oInvMgr >= 0) ? ReadU32Local(pawn + oInvMgr) : 0;
    if (!inv || !IsLiveObject(inv) || oInvChain < 0) return false;
    uintptr_t w = ReadU32Local(inv + oInvChain);
    for (int guard = 0; w && IsLiveObject(w) && guard < 32; ++guard) {
        char cn[128] = "";
        ObjName(ObjClass(w), cn, sizeof cn);
        if (strstr(cn, clsSubstr)) {
            if (oPutDown >= 0 && mPutDown) *(volatile uint32_t*)(w + oPutDown) &= ~mPutDown;
            EngineSetCurrentWeapon(inv, w);
            return true;
        }
        w = ReadU32Local(w + oInvChain);
    }
    return false;
}

static int TrySpawnBossAsDestroyer(uintptr_t gameInfo, uintptr_t worldInfo, uintptr_t bossPC, int bossTeam)
{
    static int oPri = -2, oSelChar = -2, oRepData = -2, oRepCd = -2, oRepFlag = -2, oPcPawn = -2;
    static int oChTypes = -2, oActorLoc = -2, oActorVel = -2, oActorBase = -2, oActorPhys = -2;
    static int oColActors = -2, oColWorld = -2, oColPlacing = -2, oTfCol = -2, oTfColR = -2, oTfColH = -2;
    static uint32_t mColActors = 0, mColWorld = 0, mColPlacing = 0;
    static uintptr_t fnDestroy = 0, defMpPawn = 0;
    static uint16_t szDestroy = 0;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oSelChar = PropOffset("TransGame.TnPlayerReplicationInfo._SelectedCharacter");
        oRepData = PropOffset("TransGame.TnPlayerReplicationInfo.ReplicatedCharacterData");
        oRepCd = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.CD");
        if (oRepCd < 0) oRepCd = 0;
        oRepFlag = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.ForceReplicationFlag");
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oChTypes = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.ChassisTypes");
        oActorLoc = PropOffset("Engine.Actor.Location");
        oActorVel = PropOffset("Engine.Actor.Velocity");
        oActorBase = PropOffset("Engine.Actor.Base");
        oActorPhys = PropOffset("Engine.Actor.physics");
        oColActors = PropOffset("Engine.Actor.bCollideActors", &mColActors);
        oColWorld = PropOffset("Engine.Actor.bCollideWorld", &mColWorld);
        oColPlacing = PropOffset("Engine.Actor.bCollideWhenPlacing", &mColPlacing);
        oTfCol = PropOffset("TransGame.TnTransformer.collision");
        oTfColR = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionRadius");
        oTfColH = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionHeight");
        defMpPawn = FindObject("TransContent.Default__TnPlayerPawnMultiplayer");
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = FindObject("Engine.Actor.DestroyActor", fnCls);
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
    }
    if (!defMpPawn || !IsLiveObject(defMpPawn)) defMpPawn = FindObject("TransContent.Default__TnPlayerPawnMultiplayer");

    if (!gameInfo || !bossPC || oPri < 0 || oSelChar < 0 || oChTypes < 0) return 0;
    uintptr_t pri = ReadU32Local(bossPC + oPri);
    if (!pri || !IsLiveObject(pri)) return 0;

    uintptr_t curPawn = (oPcPawn >= 0) ? ReadU32Local(bossPC + oPcPawn) : 0;
    if (curPawn && !IsLiveObject(curPawn)) curPawn = 0;
    if (!g_boss.vanillaNetBp) {
        uintptr_t curBp = curPawn ? ReadU32Local(curPawn + 0x40u) : 0;
        g_boss.vanillaNetBp = ResolvePackageMapSafeBlueprint(curBp);
    }
    TArrRaw curArr = {};
    bool hasCharInit = ReadMem(pri + oSelChar + oChTypes, &curArr, sizeof curArr) &&
                       curArr.data >= 0x10000 && curArr.num >= 1 && curArr.num <= 8;
    if (!hasCharInit && !curPawn) return 0;

    uintptr_t chassis = EngineDestroyerChassis(g_boss.bossAutobot);
    if (!chassis) chassis = EngineDestroyerChassis(!g_boss.bossAutobot);
    if (!chassis) return 0;

    bool hasTfCol = (oTfCol >= 0 && oTfColR >= 0 && oTfColH >= 0);
    float rawColR = hasTfCol ? ReadF32Local(chassis + oTfCol + oTfColR, 150.0f) : 150.0f;
    float rawColH = hasTfCol ? ReadF32Local(chassis + oTfCol + oTfColH, 260.0f) : 260.0f;
    float origR = std::min(std::max(rawColR, 80.0f), 260.0f);
    float origH = std::min(std::max(rawColH, 140.0f), 500.0f);

    auto restorePawnColAndPhys = [&](uintptr_t pw) {
        if (!pw || !IsLiveObject(pw)) return;
        if (oColWorld >= 0 && mColWorld) {
            uint32_t nw = ReadU32Local(pw + oColWorld) | mColWorld;
            memcpy((void*)(pw + oColWorld), &nw, 4);
        }
        if (oColPlacing >= 0 && mColPlacing) {
            uint32_t np = ReadU32Local(pw + oColPlacing) | mColPlacing;
            memcpy((void*)(pw + oColPlacing), &np, 4);
        }
        if (oActorVel >= 0) { float zv[3] = {}; memcpy((void*)(pw + oActorVel), zv, 12); }
        if (oActorBase >= 0) { uint32_t zb = 0; memcpy((void*)(pw + oActorBase), &zb, 4); }
        if (oActorPhys >= 0) *(volatile uint8_t*)(pw + oActorPhys) = 2;   // PHYS_Falling
    };

    auto finalizePlacement = [&](uintptr_t pw) -> int {
        restorePawnColAndPhys(pw);
        EnsureDestroyerVisible(pw);
        SetPawnTransformingEnabled(pw, true);
        CameraApplyPawnCylSizeAll(pw, origR, origH);
        AlignDestroyerMeshToFloor(pw, chassis, origH, rawColH);
        FixDestroyerLedgeAndMovementFlags(pw);
        float targetPos[3] = {};
        if (!FindOpenBossSpawnSpot(pw, worldInfo, origR, origH, targetPos)) {
            if (oActorLoc >= 0) ReadMem(pw + oActorLoc, targetPos, 12);
            targetPos[2] += 120.0f;
        }
        bool moved = EngineActorMoveTo(pw, targetPos, false);
        if (!moved) moved = EngineActorMoveTo(pw, targetPos, true);
        EnsureDestroyerVisible(pw);
        EnsureDestroyerHitbox(pw, false);
        EnsureDestroyerNetRelevant(pw);
        PrewarmDestroyerTransformAssets();
        g_boss.bossPlacedSafe = true;
        g_boss.pendingDestroyerPawn = 0;
        char pCls[96] = "", chName[96] = "";
        ObjName(ObjClass(pw), pCls, sizeof pCls);
        ObjPath(chassis, chName, sizeof chName);
        Log("boss: spawned Destroyer PC=%08X pawn=%08X (%s) chassis=%s col=(%.0fx%.0f) pos=(%.0f,%.0f,%.0f) moved=%d",
            (unsigned)bossPC, (unsigned)pw, pCls, chName, origR, origH,
            targetPos[0], targetPos[1], targetPos[2], moved ? 1 : 0);
        return 1;
    };

    if (curPawn && BossModeIsDestroyerPawn(curPawn)) {
        if (!g_boss.bossPlacedSafe) return finalizePlacement(curPawn);
        return 1;
    }
    if (curPawn && curPawn == g_boss.pendingDestroyerPawn && (GetTickCount() - g_boss.pendingAt) < 2000u) {
        restorePawnColAndPhys(curPawn);
        return 0;
    }

    // Patch TnTransformer.MeshTranslation BEFORE RestartPlayer so initial Robot form spawns on the floor!
    AlignDestroyerMeshToFloor(0, chassis, origH, rawColH);

    // Patch both PRI._SelectedCharacter and ReplicatedCharacterData.CD in-place BEFORE RestartPlayer
    // so the Boss spawns cleanly as native Destroyer (weapons, vehicle weapons, abilities, chassis) —
    // never layered on top of the selected MP class.
    const uint8_t forceFac = (uint8_t)(bossTeam == 0 ? 0 : 1);
    PatchCharacterDataInPlace(pri + oSelChar, chassis, g_boss.bossAutobot, forceFac);
    if (oRepData >= 0 && oRepCd >= 0) {
        PatchCharacterDataInPlace(pri + oRepData + oRepCd, chassis, g_boss.bossAutobot, forceFac);
        if (oRepFlag >= 0) {
            int32_t fl = (int32_t)ReadU32Local(pri + oRepData + oRepFlag) + 1;
            memcpy((void*)(pri + oRepData + oRepFlag), &fl, 4);
        }
    }
    Log("boss: TrySpawn RestartPlayer PC=%08X curPawn=%08X chassis=%08X (aut=%d team=%d)",
        (unsigned)bossPC, (unsigned)curPawn, (unsigned)chassis, g_boss.bossAutobot ? 1 : 0, bossTeam);

    if (curPawn && IsLiveObject(curPawn)) {
        if (oColActors >= 0 && mColActors) {
            uint32_t cv = ReadU32Local(curPawn + oColActors) & ~mColActors;
            memcpy((void*)(curPawn + oColActors), &cv, 4);
        }
        if (oActorLoc >= 0) {
            float pz = ReadF32Local(curPawn + oActorLoc + 8, 0.0f) - 50000.0f;
            memcpy((void*)(curPawn + oActorLoc + 8), &pz, 4);
        }
        if (fnDestroy && szDestroy <= 16) {
            alignas(16) uint8_t dbuf[16] = {};
            EngineProcessEvent(curPawn, fnDestroy, dbuf);
        }
        uint32_t zero = 0;
        if (oPcPawn >= 0) memcpy((void*)(bossPC + oPcPawn), &zero, 4);
    }

    // Temporarily shrink chassis spawn collision and clear Engine.Actor +0x7C shared collision flags
    float rawOrigR = hasTfCol ? ReadF32Local(chassis + oTfCol + oTfColR, 115.0f) : 115.0f;
    float rawOrigH = hasTfCol ? ReadF32Local(chassis + oTfCol + oTfColH, 185.0f) : 185.0f;
    if (hasTfCol) {
        float tmpR = 60.0f, tmpH = 110.0f;
        memcpy((void*)(chassis + oTfCol + oTfColR), &tmpR, 4);
        memcpy((void*)(chassis + oTfCol + oTfColH), &tmpH, 4);
    }
    bool savedPlacing = false, savedWorld = false;
    uint32_t origCol7C = 0;
    if (defMpPawn && IsLiveObject(defMpPawn) && oColPlacing >= 0 && mColPlacing && oColWorld >= 0 && mColWorld) {
        origCol7C = ReadU32Local(defMpPawn + oColPlacing);   // Save full shared +0x7C dword before clearing either bit
        savedPlacing = savedWorld = true;
        uint32_t v = origCol7C & ~(mColPlacing | mColWorld);
        memcpy((void*)(defMpPawn + oColPlacing), &v, 4);
    }

    g_boss.spawningBossPawn = true;
    bool restarted = EngineGameRestartPlayer(gameInfo, bossPC);
    g_boss.spawningBossPawn = false;

    // Immediately restore chassis collision and Default__TnPlayerPawnMultiplayer +0x7C dword
    if (hasTfCol) {
        memcpy((void*)(chassis + oTfCol + oTfColR), &rawOrigR, 4);
        memcpy((void*)(chassis + oTfCol + oTfColH), &rawOrigH, 4);
    }
    if (defMpPawn && IsLiveObject(defMpPawn) && savedPlacing && savedWorld) {
        memcpy((void*)(defMpPawn + oColPlacing), &origCol7C, 4);
    }

    uintptr_t newPawn = (oPcPawn >= 0) ? ReadU32Local(bossPC + oPcPawn) : 0;
    if (newPawn && IsLiveObject(newPawn)) {
        restorePawnColAndPhys(newPawn);
        if (BossModeIsDestroyerPawn(newPawn)) return finalizePlacement(newPawn);
        g_boss.pendingDestroyerPawn = newPawn;
        g_boss.pendingAt = GetTickCount();
        char npCls[96] = "";
        ObjName(ObjClass(newPawn), npCls, sizeof npCls);
        Log("boss: RestartPlayer spawned pending pawn %08X (%s, restarted=%d)", (unsigned)newPawn, npCls, restarted ? 1 : 0);
        return 0;
    }
    Log("boss: RestartPlayer returned no pawn (restarted=%d)", restarted ? 1 : 0);
    return -1;
}

// =================================================================================================
// Gentle Auto-Unstuck & JumpPad Ballistic Arc
// =================================================================================================

static DWORD s_lastJumpPadLaunchTick = 0;

static void BossJumpPadLaunch(uintptr_t pawn, uintptr_t wi)
{
    static int oPadTime = -2, oPadTarget = -2, oLoc = -2, oVel = -2, oPhys = -2, oBase = -2, oGrav = -2;
    if (oPadTime == -2) {
        oPadTime = PropOffset("TransGame.TnPawn._JumpPadTime");
        oPadTarget = PropOffset("TransGame.TnPawn._JumpPadTargetLocation");
        oLoc = PropOffset("Engine.Actor.Location");
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.physics");
        oBase = PropOffset("Engine.Actor.Base");
        oGrav = PropOffset("Engine.WorldInfo.WorldGravityZ");
    }
    if (oPadTime < 0 || oPadTarget < 0 || oLoc < 0 || oVel < 0 || oPhys < 0) return;
    float t = ReadF32Local(pawn + oPadTime, 0.0f);
    if (!(t > 0.0f)) return;
    float zero = 0.0f;
    memcpy((void*)(pawn + oPadTime), &zero, 4);
    if (*(volatile uint8_t*)(pawn + oPhys) != 1) return;
    t = std::min(std::max(t, 0.25f), 4.5f);
    float s[3] = {}, tg[3] = {};
    if (!ReadMem(pawn + oLoc, s, 12) || !ReadMem(pawn + oPadTarget, tg, 12)) return;
    if (!isfinite(s[0]) || !isfinite(tg[0]) || (tg[0] == 0.0f && tg[1] == 0.0f && tg[2] == 0.0f)) return;
    float aimZ = tg[2] + 95.0f;
    float g = (oGrav >= 0 && wi) ? ReadF32Local(wi + oGrav, -2940.0f) : -2940.0f;
    if (!isfinite(g) || g > -100.0f) g = -2940.0f;
    float v[3] = { (tg[0] - s[0]) / t, (tg[1] - s[1]) / t, (aimZ - s[2]) / t - 0.5f * g * t };
    if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return;
    if (oBase >= 0) { uint32_t zb = 0; memcpy((void*)(pawn + oBase), &zb, 4); }
    memcpy((void*)(pawn + oVel), v, 12);
    *(volatile uint8_t*)(pawn + oPhys) = 2;
    s_lastJumpPadLaunchTick = GetTickCount();
    Log("boss: JumpPad launch (t=%.2fs)", t);
}

static void UpdateAutoUnstuck(uintptr_t bossPawn, float dt, bool wantMove)
{
    if (!bossPawn || !IsLiveObject(bossPawn)) return;
    g_boss.cdUnstuck = std::max(0.0f, g_boss.cdUnstuck - dt);
    if (!wantMove || g_boss.cdUnstuck > 0.0f) {
        g_boss.stuckAccumSec = 0.0f;
        ReadActorLocation(bossPawn, *(Vec3f*)g_boss.unstuckRefPos);
        return;
    }
    Vec3f cur = {};
    if (!ReadActorLocation(bossPawn, cur)) return;
    float dxy = hypotf(cur.x - g_boss.unstuckRefPos[0], cur.y - g_boss.unstuckRefPos[1]);
    if (dxy >= 20.0f) {
        g_boss.unstuckRefPos[0] = cur.x;
        g_boss.unstuckRefPos[1] = cur.y;
        g_boss.unstuckRefPos[2] = cur.z;
        g_boss.stuckAccumSec = 0.0f;
        return;
    }
    g_boss.stuckAccumSec += dt;
    if (g_boss.stuckAccumSec < 2.5f) return;

    g_boss.stuckAccumSec = 0.0f;
    g_boss.cdUnstuck = 8.0f;
    float colR = g_boss.inTank ? 185.0f : 145.0f;
    float colH = g_boss.inTank ? 130.0f : 220.0f;
    static const float kRadii[2] = { 160.0f, 260.0f };
    for (float rad : kRadii) {
        for (int a = 0; a < 8; ++a) {
            float ang = a * (kPi * 0.25f);
            float cand[3] = { cur.x + cosf(ang) * rad, cur.y + sinf(ang) * rad, cur.z + 32.0f };
            if (BoxSweepClear(bossPawn, cand, colR, colH)) {
                if (g_boss.inTank) {
                    float fA[3] = { cand[0], cand[1], cand[2] + 80.0f }, fB[3] = { cand[0], cand[1], cand[2] - 500.0f };
                    float fhp[3] = {}, fhn[3] = {}, fht = 1.0f;
                    if (WorldWallSweep(bossPawn, fA, fB, 14.0f, fhp, fhn, &fht) && fht > 0.02f && fhn[2] >= 0.65f) {
                        cand[2] = fhp[2] + 120.0f;
                    }
                }
                EngineActorMoveTo(bossPawn, cand, false);
                Log("boss: auto-unstuck nudged Boss r=%.0f ang=%d -> (%.0f,%.0f,%.0f)", rad, a * 45, cand[0], cand[1], cand[2]);
                return;
            }
        }
    }
}

// =================================================================================================
// Enemy Query, Impulse, VR Grab/Throw Helpers & Client Sync
// =================================================================================================

static void CollectEnemyPawns(uintptr_t worldInfo, uintptr_t bossPawn, int bossTeam, std::vector<uintptr_t>& outEnemies)
{
    outEnemies.clear();
    static int oPawnList = -2, oNextPawn = -2, oDel = -2;
    static uint32_t mDel = 0;
    if (oPawnList == -2) {
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }
    if (!worldInfo || oPawnList < 0 || oNextPawn < 0) return;
    int guard = 0;
    for (uintptr_t p = ReadU32Local(worldInfo + oPawnList); p && guard < 256; p = ReadU32Local(p + oNextPawn), ++guard) {
        if (!IsLiveObject(p) || p == bossPawn) continue;
        if (oDel >= 0 && mDel && (ReadU32Local(p + oDel) & mDel)) continue;
        float hp = 0.0f;
        if (EngineReadPawnHealth(p, hp) && hp <= 0.0f) continue;
        int pt = EnginePawnTeamId(p);
        if (bossTeam >= 0 && pt == bossTeam) continue;
        outEnemies.push_back(p);
    }
}

static void ApplyImpulseToPawn(uintptr_t targetPawn, const float dir[3], float horizSpeed, float upSpeed)
{
    if (!targetPawn || !IsLiveObject(targetPawn)) return;
    static int oVel = -2, oPhys = -2, oBase = -2;
    if (oVel == -2) {
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.physics");
        oBase = PropOffset("Engine.Actor.Base");
    }
    if (oVel < 0 || oPhys < 0) return;
    float v[3] = { dir[0] * horizSpeed, dir[1] * horizSpeed, upSpeed };
    if (oBase >= 0) { uint32_t zb = 0; memcpy((void*)(targetPawn + oBase), &zb, 4); }
    memcpy((void*)(targetPawn + oVel), v, 12);
    *(volatile uint8_t*)(targetPawn + oPhys) = 2;   // PHYS_Falling
}

static bool SampleLocalBossMoveHeld()
{
    XINPUT_GAMEPAD pad = {};
    VRPadState vrp = {};
    VRGetPad(vrp);
    XINPUT_GAMEPAD dbg = {};
    if (DebugGetPad(dbg)) pad = dbg;
    else if (vrp.active) pad = vrp.pad;
    if (abs(pad.sThumbLX) + abs(pad.sThumbLY) > 20000) return true;
    if (!VRIsRunningOrFake() && FocusIsRealForeground()) {
        if ((GetAsyncKeyState('W') & 0x8000) || (GetAsyncKeyState('A') & 0x8000) ||
            (GetAsyncKeyState('S') & 0x8000) || (GetAsyncKeyState('D') & 0x8000))
            return true;
    }
    return false;
}

// =================================================================================================
// Client-Side Visual Boss Shot / Barrage Tracer Pool & Host Shot Broadcaster ('TVRS')
// =================================================================================================

struct ClientBossBolt {
    uintptr_t actor = 0;
    float     origin[3] = {};
    float     target[3] = {};
    float     speed = 3200.0f;
    float     dist = 1000.0f;
    float     elapsed = 0.0f;
    float     maxDur = 1.5f;
    uint8_t   kind = 0;
    bool      active = false;
};
static ClientBossBolt g_clientBolts[32] = {};
static DWORD g_clientLastShotSnd = 0;
static uint32_t g_clientShotVfxCount = 0;
static float g_clientQteProg = 0.0f;
static int   g_clientQteWantDir = -1;
static bool  g_clientQteActive = false;

static void ResetClientBossBolts()
{
    for (auto& b : g_clientBolts) b = ClientBossBolt{};
}

static void SpawnClientBossShotVfx(uintptr_t wi, const VrNetBossShotPkt& sp, DWORD now)
{
    if (!wi || !IsLiveObject(wi)) return;
    float dx = sp.target[0] - sp.origin[0];
    float dy = sp.target[1] - sp.origin[1];
    float dz = sp.target[2] - sp.origin[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!isfinite(dist) || dist < 10.0f) return;

    float horiz = hypotf(dx, dy);
    int rot[3] = {
        (int)lroundf(atan2f(dz, std::max(horiz, 1.0f)) * (32768.0f / kPi)),
        (int)lroundf(atan2f(dy, dx) * (32768.0f / kPi)),
        0
    };

    uintptr_t psMuzzle = EngineFindMuzzleFlashParticleSystem();
    uintptr_t psTrail  = EngineFindProjectileTrailParticleSystem();
    if (psMuzzle) {
        float mScale = (sp.kind == 1) ? 1.4f : ((sp.kind == 2) ? 2.5f : 2.1f);
        EngineSpawnEmitterAtLocation(wi, psMuzzle, sp.origin, rot, mScale, nullptr, 0.45f);
    }

    int spawnedBolts = 0;
    if (psTrail) {
        const int wantBolts = (sp.kind == 1) ? 2 : 1;
        const float spd = (sp.speed > 400.0f) ? sp.speed : ((sp.kind == 1) ? 7200.0f : ((sp.kind == 2) ? 4200.0f : 3200.0f));
        const float maxDur = std::min(std::max(dist / spd, 0.08f), 2.2f);
        const float bScale = (sp.kind == 1) ? 1.25f : ((sp.kind == 2) ? 2.5f : 2.0f);
        float rx = (horiz > 1.0f) ? (-dy / horiz) : 0.0f;
        float ry = (horiz > 1.0f) ? (dx / horiz) : 1.0f;

        for (int bi = 0; bi < wantBolts; ++bi) {
            int slot = -1;
            for (int i = 0; i < 32; ++i) {
                if (!g_clientBolts[i].active) { slot = i; break; }
            }
            if (slot < 0) slot = (int)((g_clientShotVfxCount + bi) & 31u);
            float spread = (wantBolts > 1) ? ((bi == 0 ? -22.0f : 22.0f)) : 0.0f;
            float tgt[3] = { sp.target[0] + rx * spread, sp.target[1] + ry * spread, sp.target[2] + (bi ? 10.0f : 0.0f) };
            uintptr_t emAct = 0;
            if (EngineSpawnEmitterAtLocation(wi, psTrail, sp.origin, rot, bScale, &emAct, maxDur + 0.35f) && emAct) {
                ClientBossBolt& b = g_clientBolts[slot];
                b.actor = emAct;
                memcpy(b.origin, sp.origin, 12);
                memcpy(b.target, tgt, 12);
                b.speed = spd;
                b.dist = dist;
                b.elapsed = 0.0f;
                b.maxDur = maxDur;
                b.kind = sp.kind;
                b.active = true;
                ++spawnedBolts;
            }
        }
    }

    if (now - g_clientLastShotSnd >= 90u) {
        g_clientLastShotSnd = now;
        VRSound(sp.kind == 1 ? kSndPop : kSndTake);
    }
    ++g_clientShotVfxCount;
    if (g_clientShotVfxCount == 1 || (g_clientShotVfxCount % 10u) == 0u) {
        Log("boss: client spawned shot VFX (kind=%u bolts=%d dist=%.0f psTrail=%08X psMuzzle=%08X)",
            (unsigned)sp.kind, spawnedBolts, dist, (unsigned)psTrail, (unsigned)psMuzzle);
    }
}

static void StepClientBossBolts(uintptr_t wi, float dt)
{
    static int oLifeSpan = -2;
    if (oLifeSpan == -2) oLifeSpan = PropOffset("Engine.Actor.LifeSpan");
    for (ClientBossBolt& b : g_clientBolts) {
        if (!b.active) continue;
        if (!b.actor || !IsLiveObject(b.actor)) { b.active = false; continue; }
        b.elapsed += dt;
        float t = std::min(1.0f, (b.elapsed * b.speed) / std::max(b.dist, 1.0f));
        float cur[3] = {
            b.origin[0] + (b.target[0] - b.origin[0]) * t,
            b.origin[1] + (b.target[1] - b.origin[1]) * t,
            b.origin[2] + (b.target[2] - b.origin[2]) * t
        };
        EngineActorMoveTo(b.actor, cur, true);
        if (t >= 1.0f || b.elapsed >= b.maxDur) {
            *(volatile uint32_t*)(b.actor + 0x78u) |= 4u; // hide finished trail actor
            if (oLifeSpan >= 0) { float ls = 0.05f; memcpy((void*)(b.actor + oLifeSpan), &ls, 4); }
            if (b.kind != 1 && wi && IsLiveObject(wi)) {
                uintptr_t expPs = EngineFindExplosionParticleSystem();
                int zRot[3] = { 0, 0, 0 };
                if (expPs) EngineSpawnEmitterAtLocation(wi, expPs, b.target, zRot, b.kind == 2 ? 2.2f : 1.7f, nullptr, 1.2f);
            }
            b.active = false;
        }
    }
}

static void HostCheckAndPublishBossShots(uintptr_t wi, uintptr_t bossPawn, DWORD now, bool barrageActive, bool rtHeld)
{
    if (!wi || !bossPawn || !IsLiveObject(bossPawn)) return;
    static int oWep = -2, oInst = -2, oOwn = -2, oLoc = -2, oVel = -2, oDel = -2;
    static uint32_t mDel = 0;
    if (oWep == -2) {
        oWep  = PropOffset("Engine.Pawn.Weapon");
        oInst = PropOffset("Engine.Actor.Instigator");
        oOwn  = PropOffset("Engine.Actor.Owner");
        oLoc  = PropOffset("Engine.Actor.Location");
        oVel  = PropOffset("Engine.Actor.Velocity");
        oDel  = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }

    static uintptr_t s_prevPawn = 0, s_prevWep = 0;
    static uint8_t s_prevFlash = 0;
    static int s_prevClip = -1;
    static float s_prevFloc[3] = {};
    static DWORD s_lastShotPubAt = 0;
    static uintptr_t s_seenProj[16] = {};
    static uint32_t s_seenProjIdx = 0;

    uintptr_t curWep = (oWep >= 0) ? ReadU32Local(bossPawn + oWep) : 0;
    if (curWep && !IsLiveObject(curWep)) curWep = 0;
    char wepCls[128] = "";
    if (curWep) ObjName(ObjClass(curWep), wepCls, sizeof wepCls);

    const uint8_t kind = (barrageActive || strstr(wepCls, "Gatling") || strstr(wepCls, "MachineGun"))
        ? 1u
        : (g_boss.inTank ? 2u : 0u);

    // 1) Check newly spawned TnProjectile actors owned/instigated by Destroyer
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t gw = base ? ReadU32Local(base + kRvaGWorld) : 0;
    uintptr_t lvl = gw ? ReadU32Local(gw + 0x40u) : 0;
    uintptr_t actorsData = lvl ? ReadU32Local(lvl + 0x28u) : 0;
    uint32_t actorsNum = lvl ? ReadU32Local(lvl + 0x2Cu) : 0;
    bool pubFromProj = false;
    if (actorsData >= 0x10000 && actorsNum > 0 && actorsNum < 50000 && oLoc >= 0 && oVel >= 0) {
        uint32_t start = (actorsNum > 96) ? (actorsNum - 96) : 0;
        for (uint32_t i = start; i < actorsNum; ++i) {
            uintptr_t a = ReadU32Local(actorsData + i * 4);
            if (!a || !IsLiveObject(a)) continue;
            if (oDel >= 0 && mDel && (ReadU32Local(a + oDel) & mDel)) continue;
            uintptr_t inst = (oInst >= 0) ? ReadU32Local(a + oInst) : 0;
            uintptr_t own  = (oOwn >= 0)  ? ReadU32Local(a + oOwn)  : 0;
            if (inst != bossPawn && own != bossPawn) continue;
            char cn[64] = "";
            if (!ObjName(ObjClass(a), cn, sizeof cn) || !strstr(cn, "Projectile")) continue;
            bool seen = false;
            for (uintptr_t sp : s_seenProj) if (sp == a) { seen = true; break; }
            if (seen) continue;
            s_seenProj[s_seenProjIdx++ & 15u] = a;

            float ploc[3] = {}, pvel[3] = {};
            if (!ReadMem(a + oLoc, ploc, 12) || !ReadMem(a + oVel, pvel, 12)) continue;
            float spd = sqrtf(pvel[0] * pvel[0] + pvel[1] * pvel[1] + pvel[2] * pvel[2]);
            float dir[3] = { 1.0f, 0.0f, 0.0f };
            if (spd > 50.0f) {
                dir[0] = pvel[0] / spd; dir[1] = pvel[1] / spd; dir[2] = pvel[2] / spd;
            } else {
                float ep[3] = {};
                CameraHeadGaze(ep, dir);
            }
            float endP[3] = { ploc[0] + dir[0] * 7000.0f, ploc[1] + dir[1] * 7000.0f, ploc[2] + dir[2] * 7000.0f };
            alignas(16) uint8_t hb[512] = {};
            float zExt[3] = { 0, 0, 0 };
            if (WeaponsWorldLineCheck(hb, (void*)bossPawn, endP, ploc, 0x2286u, zExt) == 0) {
                memcpy(endP, hb + 8, 12);
            }
            VrNetBossShotPkt pkt = {};
            pkt.magic = kVrBossShotMagic;
            pkt.version = 1;
            pkt.kind = kind;
            memcpy(pkt.origin, ploc, 12);
            memcpy(pkt.target, endP, 12);
            pkt.speed = (spd > 500.0f) ? spd : ((kind == 2) ? 4200.0f : 3200.0f);
            NetPublishBossShot(pkt);
            s_lastShotPubAt = now;
            pubFromProj = true;
        }
    }

    // 2) Also detect instant-hit / flash-replicated shots (Barrage Gatling, Cannon FlashCount/FlashLocation/Clip)
    uint8_t flash = *(const uint8_t*)(bossPawn + 0x275u);
    int clip = curWep ? *(const int*)(curWep + 0x2A0u) : -1;
    float floc[3] = {};
    ReadMem(bossPawn + 0x43Cu, floc, 12);
    const bool flocNonZero = (floc[0] * floc[0] + floc[1] * floc[1] + floc[2] * floc[2]) > 1.0f;
    const bool streamActive = (kind == 1 && rtHeld && flocNonZero);
    if (bossPawn != s_prevPawn || curWep != s_prevWep) {
        s_prevPawn = bossPawn; s_prevWep = curWep;
        s_prevFlash = flash; s_prevClip = clip;
        memcpy(s_prevFloc, floc, 12);
        if (!streamActive) return;
    }
    const bool byFlash = (flash != 0 && flash != s_prevFlash);
    const bool byClip  = (clip >= 0 && s_prevClip > 0 && clip < s_prevClip && (s_prevClip - clip) <= 10);
    float dfx = floc[0] - s_prevFloc[0], dfy = floc[1] - s_prevFloc[1], dfz = floc[2] - s_prevFloc[2];
    const bool byLoc = flocNonZero && (streamActive || (dfx * dfx + dfy * dfy + dfz * dfz) > 1.0f);
    s_prevFlash = flash; s_prevClip = clip;
    memcpy(s_prevFloc, floc, 12);

    const DWORD minGap = (kind == 1) ? 85u : 180u;
    if (!pubFromProj && (byFlash || byClip || byLoc) && (now - s_lastShotPubAt) >= minGap) {
        s_lastShotPubAt = now;
        float orig[3] = {};
        bool gotOrig = EngineFindBoneWorldPos(bossPawn, g_boss.inTank ? "C_Cannon_XB" : "R_Weapon", orig) ||
                       EngineFindBoneWorldPos(bossPawn, "R_Hand", orig);
        Vec3f bLoc = {};
        if (!gotOrig && ReadActorLocation(bossPawn, bLoc)) {
            int rot[3] = {}; ReadActorRotation(bossPawn, rot);
            float yaw = (float)rot[1] * kRotToRad;
            orig[0] = bLoc.x + cosf(yaw) * 180.0f;
            orig[1] = bLoc.y + sinf(yaw) * 180.0f;
            orig[2] = bLoc.z + 120.0f;
            gotOrig = true;
        }
        if (gotOrig) {
            float tgt[3] = {};
            if (byLoc && isfinite(floc[0]) && isfinite(floc[1]) && isfinite(floc[2])) {
                memcpy(tgt, floc, 12);
            } else {
                float ep[3] = {}, dir[3] = { 1.0f, 0.0f, 0.0f };
                if (!CameraHeadGaze(ep, dir)) {
                    int rot[3] = {}; ReadActorRotation(bossPawn, rot);
                    float yaw = (float)rot[1] * kRotToRad;
                    dir[0] = cosf(yaw); dir[1] = sinf(yaw); dir[2] = 0.0f;
                }
                tgt[0] = orig[0] + dir[0] * 7000.0f;
                tgt[1] = orig[1] + dir[1] * 7000.0f;
                tgt[2] = orig[2] + dir[2] * 7000.0f;
                alignas(16) uint8_t hb[512] = {};
                float zExt[3] = { 0, 0, 0 };
                if (WeaponsWorldLineCheck(hb, (void*)bossPawn, tgt, orig, 0x2286u, zExt) == 0) {
                    memcpy(tgt, hb + 8, 12);
                }
            }
            VrNetBossShotPkt pkt = {};
            pkt.magic = kVrBossShotMagic;
            pkt.version = 1;
            pkt.kind = kind;
            memcpy(pkt.origin, orig, 12);
            memcpy(pkt.target, tgt, 12);
            pkt.speed = (kind == 1) ? 7200.0f : ((kind == 2) ? 4200.0f : 3200.0f);
            NetPublishBossShot(pkt);
        }
    }
}

static void BossModeClientTick(uintptr_t pc, DWORD now)
{
    NetMarkClientInMatch();
    static int oPcPawn = -2, oPawnList = -2, oNextPawn = -2, oWorldInfo = -2, oDel = -2, oMeshC = -2;
    static int oSkelC = -2, oActHidC = -2, oColActC = -2;
    static uint32_t mDel = 0, mActHidC = 0, mColActC = 0;
    if (oPcPawn == -2) {
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
        oMeshC = PropOffset("Engine.Pawn.Mesh");
        oSkelC = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oActHidC = PropOffset("Engine.Actor.bHidden", &mActHidC);
        oColActC = PropOffset("Engine.Actor.bCollideActors", &mColActC);
    }
    if (oPcPawn < 0 || oPawnList < 0 || oNextPawn < 0 || oWorldInfo < 0) return;
    uintptr_t wi = ReadU32Local(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;

    static uintptr_t s_lastClientWi = 0;
    static uintptr_t s_clientRecoveredPawn = 0;
    static DWORD s_clientRecoverRetryAt = 0;
    static uintptr_t s_loggedTrackedBoss = 0;
    static DWORD s_lastClientStepTick = 0;
    if (wi != s_lastClientWi) {
        s_lastClientWi = wi;
        s_clientRecoveredPawn = 0;
        s_clientRecoverRetryAt = 0;
        s_loggedTrackedBoss = 0;
        ResetClientBossBolts();
        CleanupDestroyerArmorVisuals();
    }
    float cDt = s_lastClientStepTick ? std::min(0.1f, (now - s_lastClientStepTick) * 0.001f) : 0.016f;
    s_lastClientStepTick = now;

    VrNetBossPkt bp = {};
    const bool hasPkt = NetGetRemoteBossPacket(bp) && bp.phase >= kBossWaiting && bp.phase <= kBossDestroyerWin;
    bool urlAut = false;
    const bool hasUrlBoss = DetectBossFromWorldUrl(wi, urlAut);
    const bool joinedBoss = NetClientJoinedBossMode();
    if (!hasPkt && !hasUrlBoss && !joinedBoss) {
        g_boss.active = false;
        g_boss.phase = kBossOff;
        return;
    }
    g_boss.active = true;
    g_boss.isHost = false;
    if (hasPkt) {
        g_boss.phase = bp.phase;
        g_boss.bossAutobot = (bp.flags & kVrBossAutobot) != 0;
        g_boss.inTank = (bp.flags & kVrBossInTank) != 0;
        g_boss.armorIntactMask = bp.armorIntactMask;
        g_boss.bossHp = bp.bossHp;
        g_boss.bossMaxHp = bp.bossMaxHp;
        g_boss.bossShield = bp.bossShield;
        g_boss.bossMaxShield = bp.bossMaxShield;
        g_boss.fuelCellHp = bp.fuelCellHp;
        g_boss.fuelCellMaxHp = bp.fuelCellMaxHp;
        g_boss.tankLockRemSec = bp.tankLockRemSec;
        g_boss.cdGrab = bp.cdGrab;
        g_boss.grabVictimHash = bp.grabVictimHash;
        memcpy(g_boss.grabPos, bp.grabPos, 12);
        g_boss.bossNameHash = bp.bossNameHash;
        g_boss.huntersAlive = bp.huntersAlive;
        g_boss.huntersTotal = bp.huntersTotal;
        strncpy_s(g_boss.bossName, bp.bossName, _TRUNCATE);
    } else {
        g_boss.phase = kBossActive;
        if (hasUrlBoss) g_boss.bossAutobot = urlAut;
    }

    if (!EngineDestroyerLoaded(g_boss.bossAutobot)) {
        EnginePreloadDestroyer(g_boss.bossAutobot, true);
    }

    uintptr_t local = (oPcPawn >= 0) ? ReadU32Local(pc + oPcPawn) : (uintptr_t)CameraFirstPersonPawn();

    const int bossTeam = g_boss.bossAutobot ? 0 : 1;
    uintptr_t boss = 0;
    int guard = 0;
    for (uintptr_t p = ReadU32Local(wi + oPawnList); p && guard < 256; p = ReadU32Local(p + oNextPawn), ++guard) {
        if (!IsLiveObject(p)) break;
        if (oDel >= 0 && mDel && (ReadU32Local(p + oDel) & mDel)) continue;
        int pt = ReadPawnTeamIdx(p);
        bool match = BossModeIsDestroyerPawn(p) ||
                     (pt >= 0 ? (pt == bossTeam) : (hasPkt && bp.bossNameHash && EnginePawnPlayerNameHash(p) == bp.bossNameHash)) ||
                     (p != local && ReadU32Local(p + 0x578u) == 0);
        if (match) {
            boss = p;
            break;
        }
    }
    if (!boss) {
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t gw = base ? ReadU32Local(base + kRvaGWorld) : 0;
        uintptr_t lvl = gw ? ReadU32Local(gw + 0x40u) : 0;
        uintptr_t actorsData = lvl ? ReadU32Local(lvl + 0x28u) : 0;
        uint32_t actorsNum = lvl ? ReadU32Local(lvl + 0x2Cu) : 0;
        if (actorsData >= 0x10000 && actorsNum > 0 && actorsNum < 50000) {
            for (uint32_t i = 0; i < actorsNum; ++i) {
                uintptr_t a = ReadU32Local(actorsData + i * 4);
                if (!a || a == local || !IsLiveObject(a)) continue;
                if (oDel >= 0 && mDel && (ReadU32Local(a + oDel) & mDel)) continue;
                char cn[64] = "";
                if (!ObjName(ObjClass(a), cn, sizeof cn) || !strstr(cn, "TnPlayerPawn")) continue;
                int pt = ReadPawnTeamIdx(a);
                if (BossModeIsDestroyerPawn(a) || (pt >= 0 && pt == bossTeam) || ReadU32Local(a + 0x578u) == 0) {
                    boss = a;
                    break;
                }
            }
        }
    }
    g_boss.lastBossPawn = boss;

    // Client-side native SkeletalMeshComponent kit swap: replaces Barricade/donor mesh with
    // RB_SoldierTank*_SKEL (Robot) or VH_SoldierTank*_SKEL (Tank) without re-invoking InitBlueprint!
    if (boss && boss != local && IsLiveObject(boss)) {
        static int oTfSkel = -2, oTfPhys = -2, oTfAt = -2, oTfAsets = -2, oTfVeh = -2;
        static int oVfSkel = -2, oVfPhys = -2, oVfAt = -2, oVfAsets = -2;
        if (oTfSkel == -2) {
            oTfSkel  = PropOffset("TransGame.TnTransformer.SkelMesh");
            oTfPhys  = PropOffset("TransGame.TnTransformer.PhysicsAsset");
            oTfAt    = PropOffset("TransGame.TnTransformer.AnimTree");
            oTfAsets = PropOffset("TransGame.TnTransformer.AnimSets");
            oTfVeh   = PropOffset("TransGame.TnTransformer.TransformerVehicle");
            oVfSkel  = PropOffset("TransGame.TnVehicleFormBlueprint.SkeletalMesh");
            oVfPhys  = PropOffset("TransGame.TnVehicleFormBlueprint.PhysicsAsset");
            oVfAt    = PropOffset("TransGame.TnVehicleFormBlueprint.AnimTree");
            oVfAsets = PropOffset("TransGame.TnVehicleFormBlueprint.AnimSets");
        }
        uintptr_t chassis = EngineDestroyerChassis(g_boss.bossAutobot);
        uintptr_t pm = (oMeshC >= 0) ? ReadU32Local(boss + oMeshC) : 0;
        if (chassis && IsLiveObject(chassis) && pm && IsLiveObject(pm) && oSkelC >= 0) {
            uintptr_t vehBp = (oTfVeh >= 0) ? ReadU32Local(chassis + oTfVeh) : 0;
            const bool wantTank = g_boss.inTank && vehBp && IsLiveObject(vehBp);
            uintptr_t wantSkel = wantTank ? ((oVfSkel >= 0) ? ReadU32Local(vehBp + oVfSkel) : 0)
                                          : ((oTfSkel >= 0) ? ReadU32Local(chassis + oTfSkel) : 0);
            uintptr_t wantPhys = wantTank ? ((oVfPhys >= 0) ? ReadU32Local(vehBp + oVfPhys) : 0)
                                          : ((oTfPhys >= 0) ? ReadU32Local(chassis + oTfPhys) : 0);
            uintptr_t wantAt   = wantTank ? ((oVfAt >= 0)   ? ReadU32Local(vehBp + oVfAt)   : 0)
                                          : ((oTfAt >= 0)   ? ReadU32Local(chassis + oTfAt)   : 0);
            uintptr_t wantAset0 = 0;
            int aOff = wantTank ? oVfAsets : oTfAsets;
            uintptr_t aBase = wantTank ? vehBp : chassis;
            if (aOff >= 0) {
                TArrRaw as = {};
                if (ReadMem(aBase + aOff, &as, sizeof as) && as.data >= 0x10000 && as.num >= 1 && as.num <= 64)
                    wantAset0 = ReadU32Local(as.data);
            }
            uintptr_t curSkel = ReadU32Local(pm + oSkelC);
            if (wantSkel && IsLiveObject(wantSkel) && curSkel != wantSkel) {
                AlignDestroyerMeshToFloor(0, chassis, 500.0f, 800.0f);
                uint32_t ch32 = (uint32_t)chassis;
                memcpy((void*)(boss + 0x578u), &ch32, 4);
                memcpy((void*)(boss + 0x40u),  &ch32, 4);
                CleanupDestroyerArmorVisuals();
                bool ok = EngineApplySkeletalMeshKit(pm, wantSkel, wantPhys, wantAt, wantAset0);
                EnsureDestroyerVisible(boss, true);
                EnsureDestroyerHitbox(boss, g_boss.inTank);
                s_clientRecoveredPawn = boss;
                Log("boss: client applied Destroyer %s kit to pawn=%08X (skel=%08X ok=%d)",
                    wantTank ? "TANK" : "ROBOT", (unsigned)boss, (unsigned)wantSkel, ok ? 1 : 0);
            }
        }
    }

    if (boss && IsLiveObject(boss)) {
        if (ReadPawnInVehicleForm(boss)) g_boss.inTank = true;
        UpdateDestroyerArmorVisuals(boss, g_boss.inTank, g_boss.armorIntactMask, g_boss.fuelCellHp, g_boss.bossAutobot);
        if (boss != local) {
            EnsureDestroyerVisible(boss, false);
            EnsureDestroyerHitbox(boss, g_boss.inTank);
            if (!g_boss.inTank) {
                AlignDestroyerMeshToFloor(boss, EngineDestroyerChassis(g_boss.bossAutobot), 500.0f, 800.0f);
            } else {
                EnsureDestroyerMeshScale1(boss);
            }
            if (boss != s_loggedTrackedBoss && BossModeIsDestroyerPawn(boss)) {
                s_loggedTrackedBoss = boss;
                uintptr_t bpPtr = ReadU32Local(boss + 0x578u);
                uintptr_t pm = (oMeshC >= 0) ? ReadU32Local(boss + oMeshC) : 0;
                uintptr_t sm = (pm && IsLiveObject(pm) && oSkelC >= 0) ? ReadU32Local(pm + oSkelC) : 0;
                int hid = (oActHidC >= 0 && mActHidC && (ReadU32Local(boss + oActHidC) & mActHidC)) ? 1 : 0;
                int mHid = (pm && IsLiveObject(pm) && (ReadU32Local(pm + 0xF0u) & 4u)) ? 1 : 0;
                int colAct = (oColActC >= 0 && mColActC && (ReadU32Local(boss + oColActC) & mColActC)) ? 1 : 0;
                Vec3f bLoc = {}; ReadActorLocation(boss, bLoc);
                char smName[96] = "none";
                if (sm && IsLiveObject(sm)) ObjName(sm, smName, sizeof smName);
                Log("boss: client tracking Destroyer pawn=%08X bp=%08X mesh=%08X skel=%08X (%s) hid=%d meshHid=%d colAct=%d loc=(%.0f,%.0f,%.0f)",
                    (unsigned)boss, (unsigned)bpPtr, (unsigned)pm, (unsigned)sm, smName, hid, mHid, colAct, bLoc.x, bLoc.y, bLoc.z);
            }
        }
    }

    // Drain Host Destroyer shot packets ('TVRS') and step active flying projectile / barrage tracer bolts
    static DWORD s_lastTvrsRxAt = 0;
    VrNetBossShotPkt shots[16] = {};
    int nShots = NetPopRemoteBossShots(shots, 16);
    for (int i = 0; i < nShots; ++i) {
        s_lastTvrsRxAt = now;
        SpawnClientBossShotVfx(wi, shots[i], now);
    }
    if (boss && boss != local && IsLiveObject(boss) && (now - s_lastTvrsRxAt) > 500u) {
        static uintptr_t s_fbPawn = 0;
        static uint8_t s_fbFlash = 0;
        uint8_t curF = *(const uint8_t*)(boss + 0x275u);
        if (boss != s_fbPawn) { s_fbPawn = boss; s_fbFlash = curF; }
        else if (curF != 0 && curF != s_fbFlash) {
            s_fbFlash = curF;
            float fl[3] = {};
            if (ReadMem(boss + 0x43Cu, fl, 12) && (fl[0] * fl[0] + fl[1] * fl[1] + fl[2] * fl[2]) > 1.0f) {
                float orig[3] = {};
                if (!EngineFindBoneWorldPos(boss, g_boss.inTank ? "C_Cannon_XB" : "R_Weapon", orig) &&
                    !EngineFindBoneWorldPos(boss, "R_Hand", orig)) {
                    Vec3f bl = {};
                    if (ReadActorLocation(boss, bl)) { orig[0] = bl.x; orig[1] = bl.y; orig[2] = bl.z + 120.0f; }
                }
                VrNetBossShotPkt fb = {};
                fb.magic = kVrBossShotMagic;
                fb.version = 1;
                fb.kind = g_boss.inTank ? 2u : ((hasPkt && (bp.flags & kVrBossLaserFire)) ? 1u : 0u);
                memcpy(fb.origin, orig, 12);
                memcpy(fb.target, fl, 12);
                fb.speed = (fb.kind == 1) ? 7200.0f : 3400.0f;
                SpawnClientBossShotVfx(wi, fb, now);
            }
        }
    }
    StepClientBossBolts(wi, cDt);

    // Grabbed Hunter Escape QTE (alternating Left/Right A/D, Arrow keys, or Left Stick wiggle -> 'TVRI' escape)
    static float s_qteProg = 0.0f;
    static int   s_qteLastDir = 0;
    static int   s_qteWantDir = -1;
    static DWORD s_qteLastTapAt = 0;
    if (BossModeLocalIsGrabbedHunter(nullptr)) {
        g_clientQteActive = true;
        int dir = 0;
        if (!VRIsRunningOrFake() && FocusIsRealForeground()) {
            bool lKey = (GetAsyncKeyState('A') & 0x8000) || (GetAsyncKeyState(VK_LEFT) & 0x8000);
            bool rKey = (GetAsyncKeyState('D') & 0x8000) || (GetAsyncKeyState(VK_RIGHT) & 0x8000);
            if (lKey && !rKey) dir = -1;
            else if (rKey && !lKey) dir = 1;
        }
        VRPadState vrpQ = {};
        VRGetPad(vrpQ);
        if (dir == 0 && vrpQ.active) {
            if (vrpQ.pad.sThumbLX < -16000 || (vrpQ.pad.wButtons & XINPUT_GAMEPAD_DPAD_LEFT)) dir = -1;
            else if (vrpQ.pad.sThumbLX > 16000 || (vrpQ.pad.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT)) dir = 1;
        }
        if (dir != 0 && dir != s_qteLastDir && (now - s_qteLastTapAt) >= 55u) {
            s_qteProg = std::min(1.0f, s_qteProg + 0.125f);
            s_qteLastDir = dir;
            s_qteWantDir = -dir;
            s_qteLastTapAt = now;
            VRSound(kSndBeep);
            if (VRIsRunningOrFake()) { VRHaptic(0, 0.35f, 0.05f); VRHaptic(1, 0.35f, 0.05f); }
        } else if (s_qteLastTapAt && (now - s_qteLastTapAt) > 650u && s_qteProg > 0.0f) {
            s_qteProg = std::max(0.0f, s_qteProg - 0.12f * cDt);
        }
        if (s_qteProg >= 1.0f) {
            uintptr_t lp = (uintptr_t)CameraFirstPersonPawn();
            uint32_t myHash = lp ? EnginePawnPlayerNameHash(lp) : g_boss.grabVictimHash;
            NetSendBossQteEscape(myHash);
            VRSound(kSndThrow);
            Log("boss: client completed grab escape QTE (hash=%08X)!", myHash);
            s_qteProg = 0.0f;
            s_qteLastDir = 0;
            s_qteWantDir = -1;
        }
        g_clientQteProg = s_qteProg;
        g_clientQteWantDir = s_qteWantDir;
    } else {
        g_clientQteActive = false;
        g_clientQteProg = 0.0f;
        g_clientQteWantDir = -1;
        s_qteProg = 0.0f;
        s_qteLastDir = 0;
        s_qteWantDir = -1;
    }

    // Replicate Shockwave Stomp VFX & animation on Client when Host triggers stomp impact
    static bool s_prevClientShockwave = false;
    const bool stompNow = hasPkt && ((bp.flags & kVrBossShockwave) != 0);
    if (stompNow && !s_prevClientShockwave && boss && IsLiveObject(boss)) {
        uintptr_t pm = (oMeshC >= 0) ? ReadU32Local(boss + oMeshC) : 0;
        uint32_t meleeFn = EngineFindAnimSeqFName("Melee_AOE");
        uintptr_t sl = (pm && IsLiveObject(pm)) ? EngineFindAnimSlotOnComp(pm) : 0;
        if (meleeFn && sl) EnginePlaySlotAnim(sl, meleeFn, 2.2f, 0.08f, 0.22f, false);
        Vec3f bLoc = {};
        if (ReadActorLocation(boss, bLoc)) {
            uintptr_t ps = EngineFindShockwaveParticleSystem();
            uintptr_t expPs = EngineFindExplosionParticleSystem();
            int zeroRot[3] = { 0, 0, 0 };
            int spawnedFx = 0;
            if (ps || expPs) {
                float gndZ = bLoc.z - 500.0f;
                float ghp[3] = {}, ghn[3] = {}, ght = 1.0f;
                float gA[3] = { bLoc.x, bLoc.y, bLoc.z };
                float gB[3] = { bLoc.x, bLoc.y, bLoc.z - 900.0f };
                if (WorldWallSweep(boss, gA, gB, 14.0f, ghp, ghn, &ght) && ght > 0.03f && ghn[2] >= 0.55f && isfinite(ghp[2]))
                    gndZ = ghp[2];
                float cPos[3] = { bLoc.x, bLoc.y, gndZ + 22.0f };
                if (ps && EngineSpawnEmitterAtLocation(wi, ps, cPos, zeroRot, 3.8f)) ++spawnedFx;
                if (expPs && expPs != ps && EngineSpawnEmitterAtLocation(wi, expPs, cPos, zeroRot, 4.2f)) ++spawnedFx;
                for (int ri = 0; ri < 6; ++ri) {
                    float ang = (float)ri * (kPi / 3.0f);
                    float rPos[3] = { bLoc.x + cosf(ang) * 280.0f, bLoc.y + sinf(ang) * 280.0f, gndZ + 22.0f };
                    if (ps && EngineSpawnEmitterAtLocation(wi, ps, rPos, zeroRot, 2.6f)) ++spawnedFx;
                    if (expPs && expPs != ps && (ri % 2 == 0) && EngineSpawnEmitterAtLocation(wi, expPs, rPos, zeroRot, 2.8f)) ++spawnedFx;
                }
            }
            VRSound(kSndTake);
            Log("boss: client spawned Shockwave STOMP VFX (fx=%d)", spawnedFx);
        }
    }
    s_prevClientShockwave = stompNow;

    // Spawn local physical KActorSpawnable armor debris whenever a plate or Fuel Cell breaks on Host
    static uintptr_t s_prevClientBoss = 0;
    static uint8_t s_prevClientMask = 0x1Fu;
    static bool s_prevClientFcAlive = true;
    if (boss != s_prevClientBoss) {
        s_prevClientBoss = boss;
        s_prevClientMask = bp.armorIntactMask;
        s_prevClientFcAlive = (bp.fuelCellHp > 0.0f);
    } else if (boss && IsLiveObject(boss) && bp.phase == kBossActive) {
        for (int p = 0; p < 5; ++p) {
            const uint8_t bit = (uint8_t)(1u << p);
            if ((s_prevClientMask & bit) && !(bp.armorIntactMask & bit)) {
                SpawnPlateDebrisForPawn(boss, p, g_boss.bossAutobot);
                VRSound(kSndTake);
            }
        }
        if (s_prevClientFcAlive && bp.fuelCellHp <= 0.0f) {
            SpawnPlateDebrisForPawn(boss, 5, g_boss.bossAutobot);
            VRSound(kSndTake);
        }
        s_prevClientMask = bp.armorIntactMask;
        s_prevClientFcAlive = (bp.fuelCellHp > 0.0f);
    }
    (void)now;
}

}  // namespace

// =================================================================================================
// Public Boss Mode API
// =================================================================================================

void BossModeInstall()
{
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1274231782u) return;
    MH_Initialize();
    void* target = (void*)(base + kRvaTnPawnTakeDmg);
    MH_STATUS st = MH_CreateHook(target, (void*)HookTnPawnTakeDamage, (void**)&g_origTakeDamage);
    if (st == MH_OK || st == MH_ERROR_ALREADY_CREATED) {
        MH_EnableHook(target);
        Log("boss: hooked TnPawn::TakeDamage at %p", target);
    } else {
        Log("boss: WARNING failed to hook TnPawn::TakeDamage (%d)", (int)st);
    }
    void* bpTarget = (void*)(base + kRvaTnPawnInitBp);
    MH_STATUS stBp = MH_CreateHook(bpTarget, (void*)HookTnPawnInitBlueprint, (void**)&g_origPawnInitBp);
    if (stBp == MH_OK || stBp == MH_ERROR_ALREADY_CREATED) {
        MH_EnableHook(bpTarget);
        Log("boss: hooked TnPawn::InitBlueprint at %p", bpTarget);
    } else {
        Log("boss: WARNING failed to hook TnPawn::InitBlueprint (%d)", (int)stBp);
    }
    void* mpTarget = (void*)(base + kRvaTnPawnMpTakeDmg);
    MH_STATUS stMp = MH_CreateHook(mpTarget, (void*)HookTnMpPawnTakeDamage, (void**)&g_origMpTakeDamage);
    if (stMp == MH_OK || stMp == MH_ERROR_ALREADY_CREATED) {
        MH_EnableHook(mpTarget);
        Log("boss: hooked TnPlayerPawnMultiplayer::TakeDamage at %p", mpTarget);
    } else {
        Log("boss: WARNING failed to hook TnPlayerPawnMultiplayer::TakeDamage (%d)", (int)stMp);
    }
}

bool BossModeIsMatchActive()
{
    return g_boss.active && g_boss.phase >= kBossWaiting && g_boss.phase <= kBossDestroyerWin;
}

bool BossModeIsDestroyerPawn(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oBp = -2, oMesh = -2, oSkel = -2, oRf = -2, oFormMesh = -2;
    if (oBp == -2) {
        oBp = PropOffset("TransGame.TnPawn._Blueprint");
        oMesh = PropOffset("Engine.Pawn.Mesh");
        oSkel = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
    }
    auto checkName = [](uintptr_t o) -> bool {
        if (!o || !IsLiveObject(o)) return false;
        char p[160] = "";
        return ObjPath(o, p, sizeof p) && (_strnicmp(p, "TR_SoldierTank", 14) == 0 || strstr(p, "SoldierTank") != nullptr);
    };
    if (oBp >= 0 && checkName(ReadU32Local(pawn + oBp))) return true;
    if (oMesh >= 0 && oSkel >= 0) {
        uintptr_t m = ReadU32Local(pawn + oMesh);
        if (m && checkName(ReadU32Local(m + oSkel))) return true;
    }
    if (oRf >= 0 && oSkel >= 0) {
        uintptr_t rf = ReadU32Local(pawn + oRf);
        if (rf && IsLiveObject(rf)) {
            int fmo = (oFormMesh >= 0) ? oFormMesh : oMesh;
            uintptr_t m = (fmo >= 0) ? ReadU32Local(rf + fmo) : 0;
            if (m && checkName(ReadU32Local(m + oSkel))) return true;
        }
    }
    return false;
}

bool BossModeLocalIsBoss()
{
    if (!BossModeIsMatchActive()) return false;
    uintptr_t fp = (uintptr_t)CameraFirstPersonPawn();
    if (fp && fp == g_boss.lastBossPawn) return true;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    if (g_boss.isHost && pc && pc == g_boss.bossPC) return true;
    if (!g_boss.isHost && pc) {
        int lt = ReadPcTeamIdx(pc);
        const int bossTeam = g_boss.bossAutobot ? 0 : 1;
        if (lt >= 0) return (lt == bossTeam);
        static int oPcPawn = -2;
        if (oPcPawn == -2) oPcPawn = PropOffset("Engine.Controller.Pawn");
        uintptr_t p = (oPcPawn >= 0) ? ReadU32Local(pc + oPcPawn) : 0;
        if (p && g_boss.bossNameHash && EnginePawnPlayerNameHash(p) == g_boss.bossNameHash) return true;
        if (p && p == g_boss.lastBossPawn) return true;
    }
    return false;
}

bool BossModeIsInTank() { return BossModeIsMatchActive() && g_boss.inTank; }
bool BossModeReverseTfActive() { return g_revTfActive; }
bool BossModeBossIsAutobot() { return g_boss.bossAutobot; }
uint8_t BossModeArmorIntactMask() { return g_boss.armorIntactMask; }

bool BossModeTankLockoutActive(float* outRemSec)
{
    if (outRemSec) *outRemSec = g_boss.tankLockRemSec;
    return g_boss.tankLockRemSec > 0.0f;
}

static float g_ab0Cd = 0.0f, g_ab1Cd = 0.0f;
static constexpr float kAb0MaxCd = 12.0f;
static constexpr float kAb1MaxCd = 16.0f;
static constexpr float kBarrageMaxDur = 3.5f;
static bool  g_barrageActive = false;
static float g_barrageRemSec = 0.0f;

static float g_tankAb0Cd = 0.0f, g_tankAb1Cd = 0.0f;
static constexpr float kTankAb0MaxCd = 12.0f;
static constexpr float kTankAb1MaxCd = 14.0f;
static constexpr float kTankMgMaxDur = 5.0f;
static constexpr float kTankSeismicDur = 1.8f;
static bool  g_tankSeismicActive = false;
static float g_tankSeismicElapsed = 0.0f;
static bool  g_tankSeismicImpacted = false;
static bool  g_tankMgActive = false;
static float g_tankMgRemSec = 0.0f;

bool BossModeGetAbilityHud(float& outAb0Cd, float& outAb0Max, float& outAb1Cd, float& outAb1Max,
                           bool& outBarrageActive, float& outBarrageRemSec, float& outBarrageMaxSec)
{
    if (!BossModeIsMatchActive() || !BossModeLocalIsBoss()) return false;
    if (g_boss.inTank) {
        outAb0Cd = g_tankAb0Cd;
        outAb0Max = kTankAb0MaxCd;
        outAb1Cd = g_tankAb1Cd;
        outAb1Max = kTankAb1MaxCd;
        outBarrageActive = g_tankMgActive;
        outBarrageRemSec = g_tankMgRemSec;
        outBarrageMaxSec = kTankMgMaxDur;
    } else {
        outAb0Cd = g_ab0Cd;
        outAb0Max = kAb0MaxCd;
        outAb1Cd = g_ab1Cd;
        outAb1Max = kAb1MaxCd;
        outBarrageActive = g_barrageActive;
        outBarrageRemSec = g_barrageRemSec;
        outBarrageMaxSec = kBarrageMaxDur;
    }
    return true;
}

static void TriggerDestroyerShockwaveImpact(uintptr_t wi, DWORD now, float radius, float maxDmg, float minFrac,
                                            float impHoriz, float impUp, float fwdOff, const char* tag)
{
    g_boss.stompFxUntil = now + 700u;
    {
        VrNetBossPkt stompPkt = {};
        bool dummyB = false;
        if (BossModeGetHudState(stompPkt, dummyB)) {
            stompPkt.seq = ++g_boss.seq;
            NetPublishBossPacket(stompPkt);
        }
    }
    int hitCount = 0;
    Vec3f bLoc = {};
    if (ReadActorLocation(g_boss.lastBossPawn, bLoc)) {
        std::vector<uintptr_t> enemies;
        CollectEnemyPawns(wi, g_boss.lastBossPawn, g_boss.bossAutobot ? 0 : 1, enemies);
        uintptr_t dmgCls = ResolveDamageTypeClass(false, true);
        for (uintptr_t ep : enemies) {
            Vec3f el = {};
            if (!ReadActorLocation(ep, el)) continue;
            float dx = el.x - bLoc.x, dy = el.y - bLoc.y, dz = el.z - bLoc.z;
            float d = hypotf(dx, dy);
            if (d <= radius && fabsf(dz) <= 450.0f) {
                float falloff = 1.0f - (1.0f - minFrac) * (d / radius);
                float dmg = maxDmg * falloff;
                float nx = (d > 1.0f) ? (dx / d) : 1.0f;
                float ny = (d > 1.0f) ? (dy / d) : 0.0f;
                float hPos[3] = { el.x, el.y, el.z };
                float mom[3] = { nx * 900.0f, ny * 900.0f, 380.0f };
                EngineTakeDamage(ep, g_boss.bossPC, g_boss.lastBossPawn, 0, hPos, mom, dmg, dmgCls);
                float dir[3] = { nx, ny, 0.45f };
                ApplyImpulseToPawn(ep, dir, impHoriz, impUp);
                ++hitCount;
            }
        }
        uintptr_t ps = EngineFindShockwaveParticleSystem();
        uintptr_t expPs = EngineFindExplosionParticleSystem();
        int zeroRot[3] = { 0, 0, 0 };
        int spawnedFx = 0;
        if (ps || expPs) {
            int stRot[3] = {};
            ReadActorRotation(g_boss.lastBossPawn, stRot);
            float yawR = (float)stRot[1] * kRotToRad;
            float footX = bLoc.x + cosf(yawR) * fwdOff;
            float footY = bLoc.y + sinf(yawR) * fwdOff;
            float gndZ = bLoc.z - 500.0f;
            float ghp[3] = {}, ghn[3] = {}, ght = 1.0f;
            float gA[3] = { footX, footY, bLoc.z };
            float gB[3] = { footX, footY, bLoc.z - 900.0f };
            if (WorldWallSweep((uintptr_t)g_boss.lastBossPawn, gA, gB, 14.0f, ghp, ghn, &ght) && ght > 0.03f && ghn[2] >= 0.45f) {
                if (isfinite(ghp[2])) gndZ = ghp[2];
            }
            float cPos[3] = { footX, footY, gndZ + 22.0f };
            if (ps && EngineSpawnEmitterAtLocation(wi, ps, cPos, zeroRot, 3.8f)) ++spawnedFx;
            if (expPs && expPs != ps && EngineSpawnEmitterAtLocation(wi, expPs, cPos, zeroRot, 4.2f)) ++spawnedFx;
            for (int ri = 0; ri < 6; ++ri) {
                float ang = (float)ri * (kPi / 3.0f);
                float rPos[3] = { bLoc.x + cosf(ang) * 280.0f, bLoc.y + sinf(ang) * 280.0f, gndZ + 22.0f };
                if (ps && EngineSpawnEmitterAtLocation(wi, ps, rPos, zeroRot, 2.6f)) ++spawnedFx;
                if (expPs && expPs != ps && (ri % 2 == 0) && EngineSpawnEmitterAtLocation(wi, expPs, rPos, zeroRot, 2.8f)) ++spawnedFx;
            }
        }
        Log("boss: %s impact (hits=%d, fx=%d, bLocZ=%.0f, ps=%08X, exp=%08X)",
            tag, hitCount, spawnedFx, bLoc.z, (unsigned)ps, (unsigned)expPs);
    }
    if (VRIsRunningOrFake()) {
        VRHaptic(0, 1.0f, 0.34f);
        VRHaptic(1, 1.0f, 0.34f);
    }
    VRSound(kSndTake);
}

bool BossModeGetHudState(VrNetBossPkt& out, bool& outIsBoss)
{
    if (!BossModeIsMatchActive()) { outIsBoss = false; return false; }
    outIsBoss = BossModeLocalIsBoss();
    out.magic = kVrBossMagic;
    out.version = 1;
    out.phase = g_boss.phase;
    out.flags = (g_boss.bossAutobot ? kVrBossAutobot : 0) |
                (g_boss.inTank ? kVrBossInTank : 0) |
                (g_barrageActive ? kVrBossLaserFire : 0) |
                (g_boss.stompFxUntil && (int)(g_boss.stompFxUntil - GetTickCount()) > 0 ? kVrBossShockwave : 0) |
                (g_boss.grabVictimHash != 0 ? kVrBossGrabbing : 0) |
                (g_boss.rotationMode ? kVrBossRotation : 0);
    out.armorIntactMask = g_boss.armorIntactMask;
    out.bossNameHash = g_boss.bossNameHash;
    out.grabVictimHash = g_boss.grabVictimHash;
    out.bossHp = g_boss.bossHp;
    out.bossMaxHp = g_boss.bossMaxHp;
    out.bossShield = g_boss.bossShield;
    out.bossMaxShield = g_boss.bossMaxShield;
    out.fuelCellHp = g_boss.fuelCellHp;
    out.fuelCellMaxHp = g_boss.fuelCellMaxHp;
    out.tankLockRemSec = g_boss.tankLockRemSec;
    out.cdGrab = g_boss.cdGrab;
    memcpy(out.grabPos, g_boss.grabPos, 12);
    out.huntersAlive = (uint8_t)std::min(g_boss.huntersAlive, 16);
    out.huntersTotal = (uint8_t)std::min(g_boss.huntersTotal, 16);
    uint8_t intactCnt = 0;
    for (int i = 0; i < 5; ++i) if (g_boss.armorIntactMask & (1u << i)) ++intactCnt;
    out.armorPlateCount = intactCnt;
    out.roundCount = (uint8_t)(g_rotationCursor & 0xFF);
    strncpy_s(out.bossName, g_boss.bossName, _TRUNCATE);
    if (g_boss.isHost) {
        if (g_boss.phase == kBossActive && g_boss.matchStartTick) {
            int elapsed = (int)((GetTickCount() - g_boss.matchStartTick) / 1000u);
            out.timeRemSec = (float)std::max(0, g_boss.durationSec - elapsed);
        } else {
            out.timeRemSec = (g_boss.phase == kBossWaiting) ? (float)g_boss.durationSec : 0.0f;
        }
    } else {
        VrNetBossPkt rem = {};
        if (NetGetRemoteBossPacket(rem)) out.timeRemSec = rem.timeRemSec;
    }
    return true;
}

bool BossModeShouldForceThirdPerson(uintptr_t pawn)
{
    if (VRIsRunningOrFake()) return false;
    return BossModeLocalIsBoss() && pawn && (pawn == g_boss.lastBossPawn || BossModeIsDestroyerPawn(pawn));
}

bool BossModeDebugTPose() { return g_dbgTPose; }

bool BossModeDebugCam3P(float& outDist, float& outCamZ, float& outYawDeg, float& outLookZ)
{
    if (!g_dbgCam3P) return false;
    outDist = g_dbgCamDist;
    outCamZ = g_dbgCamZ;
    outYawDeg = g_dbgCamYaw;
    outLookZ = g_dbgLookZ;
    return true;
}

bool BossModeDebugArmorMask(uint8_t& outMask)
{
    if (!g_dbgArmorOverride) return false;
    outMask = g_dbgArmorMask;
    return true;
}

bool BossModeCanGrabHunters()
{
    return VRIsRunningOrFake() && BossModeLocalIsBoss() && !g_boss.inTank &&
           g_boss.phase == kBossActive && g_boss.cdGrab <= 0.0f && g_boss.heldHunterPawn == 0;
}

bool BossModeTryGrabHunter(uintptr_t hunterPawn, const float grabPos[3])
{
    if (!BossModeCanGrabHunters() || !hunterPawn || !IsLiveObject(hunterPawn)) return false;
    static int oMeshG = -2, oPhysG = -2;
    if (oMeshG == -2) {
        oMeshG = PropOffset("Engine.Pawn.Mesh");
        oPhysG = PropOffset("Engine.Actor.physics");
    }
    uint8_t curPhys = (oPhysG >= 0) ? *(const uint8_t*)(hunterPawn + oPhysG) : 0;
    bool inVeh = ReadPawnInVehicleForm(hunterPawn) || (curPhys == 10);
    uintptr_t rbMesh = (oMeshG >= 0) ? ReadU32Local(hunterPawn + oMeshG) : 0;
    if (rbMesh && !IsLiveObject(rbMesh)) rbMesh = 0;

    g_boss.heldHunterPawn = hunterPawn;
    g_boss.grabVictimRbMesh = rbMesh;
    g_boss.grabVictimSavedPhys = curPhys;
    g_boss.grabVictimWasVeh = inVeh;
    g_boss.grabVictimHash = EnginePawnPlayerNameHash(hunterPawn);
    if (!g_boss.grabVictimHash) g_boss.grabVictimHash = (uint32_t)(hunterPawn & 0xFFFFFFFFu);
    g_boss.grabHoldSec = 0.0f;
    g_boss.grabStaggerDmg = 0.0f;
    if (grabPos) memcpy(g_boss.grabPos, grabPos, 12);
    float hp = 0.0f;
    g_boss.grabVictimMaxHp = (EngineReadPawnHealth(hunterPawn, hp) && hp > 10.0f) ? hp : 150.0f;
    if (g_boss.lastBossPawn) EngineSuppressActorPawnCollision(hunterPawn, g_boss.lastBossPawn, g_boss.grabSavedCol);
    if (inVeh && rbMesh) {
        EngineRBWake(rbMesh, 0);
        EngineRBSetGravityFactor(rbMesh, 0.0f, 0);
    }
    VRSound(kSndTake);
    VRHaptic(0, 0.7f, 0.08f);
    Log("boss: VR grabbed Hunter %08X (hash=%08X maxHp=%.0f veh=%d phys=%u rb=%08X)",
        (unsigned)hunterPawn, g_boss.grabVictimHash, g_boss.grabVictimMaxHp, inVeh ? 1 : 0, (unsigned)curPhys, (unsigned)rbMesh);
    return true;
}

void BossModeUpdateHeldHunter(const float holdPos[3], const float vel[3], bool stillHeld)
{
    if (!g_boss.heldHunterPawn) return;
    static int oVelG = -2, oBaseG = -2;
    if (oVelG == -2) {
        oVelG  = PropOffset("Engine.Actor.Velocity");
        oBaseG = PropOffset("Engine.Actor.Base");
    }
    uintptr_t hp = g_boss.heldHunterPawn;
    bool valid = IsLiveObject(hp);
    float curHp = 0.0f;
    if (valid && EngineReadPawnHealth(hp, curHp) && curHp <= 0.0f) stillHeld = false;
    uintptr_t rb = g_boss.grabVictimRbMesh;
    bool rbLive = (rb && IsLiveObject(rb));
    if (!valid || !stillHeld) {
        EngineRestoreActorPawnCollision(g_boss.grabSavedCol);
        if (rbLive) EngineRBSetGravityFactor(rb, 1.0f, 0);
        if (valid && vel) {
            float spd = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
            float inv = spd > 1e-2f ? (1.0f / spd) : 0.0f;
            float dir[3] = { vel[0] * inv, vel[1] * inv, 0.0f };
            float horiz = std::min(spd, 1450.0f);
            float upV = std::max(vel[2], g_boss.grabVictimWasVeh ? 320.0f : 260.0f);
            if (g_boss.grabVictimWasVeh && rbLive) {
                float tv[3] = { dir[0] * horiz, dir[1] * horiz, upV };
                EngineRBWake(rb, 0);
                EngineRBSetLinearVelocity(rb, tv, 0);
                if (oVelG >= 0) memcpy((void*)(hp + oVelG), tv, 12);
            } else {
                ApplyImpulseToPawn(hp, dir, horiz, upV);
            }
            // Throw impact damage capped at 65% of victim max HP (never oneshot from full health)
            float dmg = std::min(std::max(spd * 0.08f, 35.0f), g_boss.grabVictimMaxHp * 0.65f);
            float hPos[3] = { g_boss.grabPos[0], g_boss.grabPos[1], g_boss.grabPos[2] };
            float mom[3] = { vel[0] * 35.0f, vel[1] * 35.0f, vel[2] * 35.0f };
            EngineTakeDamage(hp, g_boss.bossPC, g_boss.lastBossPawn, 0, hPos, mom, dmg, ResolveDamageTypeClass(false, true));
            Log("boss: VR threw Hunter %08X (spd=%.0f dmg=%.0f cap=%.0f veh=%d)",
                (unsigned)hp, spd, dmg, g_boss.grabVictimMaxHp * 0.65f, g_boss.grabVictimWasVeh ? 1 : 0);
        }
        g_boss.heldHunterPawn = 0;
        g_boss.grabVictimRbMesh = 0;
        g_boss.grabVictimWasVeh = false;
        g_boss.grabVictimHash = 0;
        g_boss.grabHoldSec = 0.0f;
        g_boss.grabStaggerDmg = 0.0f;
        g_boss.cdGrab = 5.0f;
        VRSound(kSndThrow);
        return;
    }
    if (holdPos) {
        memcpy(g_boss.grabPos, holdPos, 12);
        float z3[3] = { 0.0f, 0.0f, 0.0f };
        if (oVelG >= 0) memcpy((void*)(hp + oVelG), z3, 12);
        if (oBaseG >= 0) { uint32_t zb = 0; memcpy((void*)(hp + oBaseG), &zb, 4); }
        EngineActorMoveTo(hp, holdPos, true);
        if (g_boss.grabVictimWasVeh && rbLive) {
            EngineRBWake(rb, 0);
            EngineRBSetPosition(rb, holdPos, 0);
            EngineRBSetLinearVelocity(rb, z3, 0);
            EngineRBSetAngularVelocity(rb, z3, 0);
        }
    }
}

bool BossModeLocalIsGrabbedHunter(float outPos[3])
{
    if (!BossModeIsMatchActive() || BossModeLocalIsBoss() || !g_boss.grabVictimHash) return false;
    uintptr_t local = (uintptr_t)CameraFirstPersonPawn();
    if (!local) return false;
    if (EnginePawnPlayerNameHash(local) == g_boss.grabVictimHash) {
        if (outPos) memcpy(outPos, g_boss.grabPos, 12);
        return true;
    }
    return false;
}

bool BossModeIsGrabbingHunterNow()
{
    return BossModeLocalIsBoss() && g_boss.grabVictimHash != 0;
}

bool BossModeGetGrabQteHud(float& outProgress, int& outWantDir)
{
    if (!g_clientQteActive) return false;
    outProgress = g_clientQteProg;
    outWantDir = g_clientQteWantDir;
    return true;
}

bool BossModeWantMeleeBoost(float& outDamage, float& outKnockback)
{
    if (!BossModeLocalIsBoss()) return false;
    if (VRIsRunningOrFake()) {
        outDamage = 95.0f;
        outKnockback = 620.0f;
    } else {
        outDamage = 110.0f;
        outKnockback = 850.0f;
    }
    return true;
}

void BossModeTick(void* /*viewTarget*/, void* pcPtr, float dt)
{
    uintptr_t pc = (uintptr_t)pcPtr;
    if (!pc) pc = (uintptr_t)GamePlayerController();
    if (!pc || !IsLiveObject(pc)) return;

    DWORD now = GetTickCount();
    if (EngineIsNetworkClient(pc)) {
        BossModeClientTick(pc, now);
        return;
    }

    // Check if host is running DEST mode
    NetHostInfo hi = NetGetHostInfo();
    static int oWorldInfo = -2, oGame = -2, oGri = -2, oRemTime = -2, oRemMin = -2, oStopCd = -2;
    static int oCurCd = -2, oTeams = -2, oPriArr = -2, oTeamScore = -2, oTeamIdx = -2, oAllowResp = -2;
    static int oPcPawn = -2, oPri = -2, oBot = -2, oDel = -2, oActorOwner = -2;
    static uint32_t mStopCd = 0, mAllowResp = 0, mBot = 0, mDel = 0;
    if (oWorldInfo == -2) {
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
        oGri = PropOffset("Engine.WorldInfo.GRI");
        oRemTime = PropOffset("Engine.GameReplicationInfo.RemainingTime");
        oRemMin = PropOffset("Engine.GameReplicationInfo.RemainingMinute");
        oStopCd = PropOffset("Engine.GameReplicationInfo.bStopCountDown", &mStopCd);
        oCurCd = PropOffset("TransGame.TnGameReplicationInfo.CurrentCountdown");
        oTeams = PropOffset("Engine.GameReplicationInfo.Teams");
        oPriArr = PropOffset("Engine.GameReplicationInfo.PRIArray");
        oTeamScore = PropOffset("Engine.TeamInfo.Score");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
        oAllowResp = PropOffset("TransGame.TnTeamInfo._AllowRespawn", &mAllowResp);
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oBot = PropOffset("Engine.PlayerReplicationInfo.bBot", &mBot);
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
        oActorOwner = PropOffset("Engine.Actor.Owner");
    }
    if (oWorldInfo < 0 || oGame < 0 || oGri < 0) return;
    uintptr_t wi = ReadU32Local(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;

    uintptr_t worldOuter = OutermostPkg(wi);
    char lvlName[96] = "";
    if (worldOuter) ObjName(worldOuter, lvlName, sizeof lvlName);
    if (_strnicmp(lvlName, "UI_", 3) == 0 || EngineWorldNetMode(pc) != 2) {
        if (g_boss.active) {
            g_boss.active = false;
            g_boss.phase = kBossOff;
            NetClearRemoteBossPacket();
        }
        CleanupDestroyerArmorVisuals();
        return;
    }

    std::string url;
    ReadUrlFromWorld(wi, url);
    int urlBoss = 0, urlFac = -1, urlRot = -1;
    bool hasUrlBoss = ParseUrlInt(url, "BossMode", urlBoss) && urlBoss != 0;
    ParseUrlInt(url, "BossFaction", urlFac);
    ParseUrlInt(url, "BossRot", urlRot);

    const bool modeIsDest = !_stricmp(hi.modeTag.c_str(), "DEST") || hasUrlBoss;
    uintptr_t game = ReadU32Local(wi + oGame);
    uintptr_t gri = ReadU32Local(wi + oGri);
    char gameCls[96] = "";
    if (game && IsLiveObject(game)) ObjName(ObjClass(game), gameCls, sizeof gameCls);
    const bool isVersusGame = (strstr(gameCls, "Versus") != nullptr);
    if (!modeIsDest || !isVersusGame) {
        if (g_boss.active) {
            g_boss.active = false;
            g_boss.phase = kBossOff;
            NetClearRemoteBossPacket();
        }
        return;
    }

    if (!game || !IsLiveObject(game) || !gri || !IsLiveObject(gri)) return;

    if (game != g_boss.lastGame) {
        CleanupDestroyerArmorVisuals();
        NetHostOptions ho = NetGetHostOptions();
        g_boss = BossState{};
        g_boss.active = true;
        g_boss.isHost = true;
        g_boss.lastGame = game;
        g_boss.phase = kBossWaiting;
        int urlTl = 0;
        ParseUrlInt(url, "TimeLimit", urlTl);
        g_boss.durationSec = (urlTl >= 60) ? urlTl : ((ho.timeLimit > 0) ? (ho.timeLimit * 60) : 360);
        g_boss.bossAutobot = (urlFac >= 0) ? (urlFac != 0) : (ho.bossFaction != 0);
        g_boss.rotationMode = (urlRot >= 0) ? (urlRot != 0) : (ho.bossSelection != 0);
        g_boss.armorIntactMask = 0x1Fu;
        Log("boss: new Destroyer 1v4 match %08X on %s (autobot=%d rot=%d)",
            (unsigned)game, lvlName, g_boss.bossAutobot ? 1 : 0, g_boss.rotationMode ? 1 : 0);
    }

    if (!EngineDestroyerLoaded(g_boss.bossAutobot)) {
        if (!EnginePreloadDestroyer(g_boss.bossAutobot, true)) return;
    }

    // Real-time Boss state sync, grab timers, Fuel Cell lockout, and debug commands
    static DWORD s_lastStepTick = 0;
    float stepDt = (dt > 0.0f && dt < 0.25f) ? dt : (s_lastStepTick ? std::min(0.1f, (now - s_lastStepTick) * 0.001f) : 0.016f);
    s_lastStepTick = now;
    if (g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn)) {
        static float s_revTfElapsed = 0.0f;
        static uint32_t s_revTfAnimFN = 0;
        static uintptr_t s_revTfSlot = 0, s_revTfMesh = 0;
        static DWORD s_lastFormSwitchAt = 0;
        static DWORD s_lastFormWepCheckAt = 0;
        static WORD s_prevAbBtns = 0;
        g_ab0Cd = std::max(0.0f, g_ab0Cd - stepDt);
        g_ab1Cd = std::max(0.0f, g_ab1Cd - stepDt);
        g_tankAb0Cd = std::max(0.0f, g_tankAb0Cd - stepDt);
        g_tankAb1Cd = std::max(0.0f, g_tankAb1Cd - stepDt);

        bool nowTank = ReadPawnInVehicleForm(g_boss.lastBossPawn);
        if (nowTank != g_boss.inTank) {
            g_boss.inTank = nowTank;
            s_lastFormSwitchAt = now;
            s_lastFormWepCheckAt = 0;
            if (nowTank && g_boss.heldHunterPawn) {
                BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
            }
            if (nowTank) {
                static int oMeshP = -2, oCompTrans = -2, oCurForm0 = -2, oVf0 = -2;
                if (oMeshP == -2) {
                    oMeshP     = PropOffset("Engine.Pawn.Mesh");
                    oCompTrans = PropOffset("Engine.PrimitiveComponent.Translation");
                    if (oCompTrans < 0) oCompTrans = PropOffset("Engine.ActorComponent.Translation");
                    oCurForm0  = PropOffset("TransGame.TnPawn._CurrentVehicleForm");
                    oVf0       = PropOffset("TransGame.TnPawn._VehicleForm");
                }
                EnsureDestroyerMeshScale1(g_boss.lastBossPawn);
                if (oCurForm0 >= 0) NerfDestroyerVehicleForm(ReadU32Local(g_boss.lastBossPawn + oCurForm0));
                if (oVf0 >= 0) NerfDestroyerVehicleForm(ReadU32Local(g_boss.lastBossPawn + oVf0));
                EnsureDestroyerFormWeapon(g_boss.lastBossPawn, true, false);
                // Un-hide Pawn & Mesh (including bOwnerNoSee) and log Tank mesh translation/flags for ground check
                *(volatile uint32_t*)(g_boss.lastBossPawn + 0x78u) &= ~4u;   // Actor.bHidden
                static int oOwnerNoSee = -2;
                static uint32_t mOwnerNoSee = 0;
                if (oOwnerNoSee == -2) oOwnerNoSee = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee);
                uintptr_t pm = (oMeshP >= 0) ? ReadU32Local(g_boss.lastBossPawn + oMeshP) : 0;
                if (pm && IsLiveObject(pm)) {
                    *(volatile uint32_t*)(pm + 0xF0u) &= ~4u;   // PrimitiveComponent.HiddenGame
                    if (oOwnerNoSee >= 0 && mOwnerNoSee) *(volatile uint32_t*)(pm + oOwnerNoSee) &= ~mOwnerNoSee;
                    float mt[3] = {};
                    if (oCompTrans >= 0 && ReadMem(pm + oCompTrans, mt, 12)) {
                        uint32_t f0 = ReadU32Local(pm + 0xF0u);
                        uint32_t fOns = (oOwnerNoSee >= 0 && mOwnerNoSee) ? (ReadU32Local(pm + oOwnerNoSee) & mOwnerNoSee) : 0;
                        Log("boss: Tank Pawn.Mesh.Translation=(%.1f, %.1f, %.1f) hid=%d ownerNoSee=%d",
                            mt[0], mt[1], mt[2], (f0 & 4u) ? 1 : 0, fOns ? 1 : 0);
                    }
                }
                // Step 3: Reverse native Tank->Robot sequence cleanly (O(1) cached node, avoids ToggleHidden at end)
                s_revTfAnimFN = EngineFindAnimSeqFName("Transform_ToRobot_VEH");
                s_revTfSlot = (pm && IsLiveObject(pm)) ? EngineFindAnimSlotOnComp(pm) : 0;
                if (s_revTfAnimFN && s_revTfSlot && pm) {
                    EnginePlaySlotAnim(s_revTfSlot, s_revTfAnimFN, 0.01f, 0.06f, 0.22f, false);
                    PlayDestroyerTransformSound(g_boss.bossPC, g_boss.lastBossPawn);
                    s_revTfMesh = pm;
                    s_revTfElapsed = 0.0f;
                    g_revTfActive = true;
                    EngineTickReverseSlotAnim(pm, s_revTfAnimFN, 0.0f);
                    Log("boss: playing reversed Robot->Tank Transform_ToRobot_VEH slot=%08X fn=0x%X",
                        (unsigned)s_revTfSlot, s_revTfAnimFN);
                } else {
                    Log("boss: reverse tf skipped mesh=%08X fn=0x%X slot=%08X", (unsigned)pm, s_revTfAnimFN, (unsigned)s_revTfSlot);
                }
            } else {
                if (g_revTfActive) {
                    if (s_revTfSlot && IsLiveObject(s_revTfSlot)) EngineStopSlotAnim(s_revTfSlot, 0.12f);
                    g_revTfActive = false;
                }
                EnsureDestroyerFormWeapon(g_boss.lastBossPawn, false, g_barrageActive);
            }
            Log("boss: native Destroyer form -> %s", nowTank ? "TANK" : "ROBOT");
        }
        if (g_revTfActive) {
            if (!g_boss.inTank) {
                if (s_revTfSlot && IsLiveObject(s_revTfSlot)) EngineStopSlotAnim(s_revTfSlot, 0.12f);
                g_revTfActive = false;
            } else {
                s_revTfElapsed += stepDt;
                float p01 = s_revTfElapsed / 1.45f;
                if (p01 >= 1.0f) {
                    if (s_revTfSlot && IsLiveObject(s_revTfSlot)) EngineStopSlotAnim(s_revTfSlot, 0.20f);
                    g_revTfActive = false;
                    Log("boss: reversed Robot->Tank anim finished (%.2fs)", s_revTfElapsed);
                } else {
                    EngineTickReverseSlotAnim(s_revTfMesh, s_revTfAnimFN, p01);
                }
            }
        }
        if (g_boss.inTank) {
            // Keep Pawn & Tank Mesh unhidden & unscaled (1.0), enforce tank weapon & nerf vehicle jump props
            static int oMeshP2 = -2, oOwnerNoSee2 = -2, oCurForm2 = -2, oVf2 = -2;
            static uint32_t mOwnerNoSee2 = 0;
            if (oMeshP2 == -2) {
                oMeshP2 = PropOffset("Engine.Pawn.Mesh");
                oOwnerNoSee2 = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee2);
                oCurForm2 = PropOffset("TransGame.TnPawn._CurrentVehicleForm");
                oVf2 = PropOffset("TransGame.TnPawn._VehicleForm");
            }
            *(volatile uint32_t*)(g_boss.lastBossPawn + 0x78u) &= ~4u;
            uintptr_t pmT = (oMeshP2 >= 0) ? ReadU32Local(g_boss.lastBossPawn + oMeshP2) : 0;
            if (pmT && IsLiveObject(pmT)) {
                *(volatile uint32_t*)(pmT + 0xF0u) &= ~4u;
                if (oOwnerNoSee2 >= 0 && mOwnerNoSee2) *(volatile uint32_t*)(pmT + oOwnerNoSee2) &= ~mOwnerNoSee2;
            }
            EnsureDestroyerMeshScale1(g_boss.lastBossPawn);
            if (oCurForm2 >= 0) NerfDestroyerVehicleForm(ReadU32Local(g_boss.lastBossPawn + oCurForm2));
            if (oVf2 >= 0) NerfDestroyerVehicleForm(ReadU32Local(g_boss.lastBossPawn + oVf2));
            if (g_boss.bossPC == pc) {
                const DWORD wepInterval = (now - s_lastFormSwitchAt < 3000u) ? 100u : 600u;
                if (now - s_lastFormWepCheckAt >= wepInterval) {
                    s_lastFormWepCheckAt = now;
                    EnsureDestroyerFormWeapon(g_boss.lastBossPawn, true, g_tankMgActive);
                }
            }
        }
        if (g_boss.inTank) {
            static int oVel = -2, oMesh = -2;
            if (oVel == -2) {
                oVel  = PropOffset("Engine.Actor.Velocity");
                oMesh = PropOffset("Engine.Pawn.Mesh");
            }
            if (oVel >= 0) {
                float vel[3] = {};
                ReadMem(g_boss.lastBossPawn + oVel, vel, 12);
                if ((now - s_lastJumpPadLaunchTick) > 1500u) {
                    Vec3f tLoc = {};
                    int tRot[3] = {};
                    if (ReadActorLocation(g_boss.lastBossPawn, tLoc) && ReadActorRotation(g_boss.lastBossPawn, tRot)) {
                        uint8_t hb[64] = {};
                        float zExt[3] = { 0, 0, 0 };
                        const float hSpd = hypotf(vel[0], vel[1]);
                        const float yawR = (float)tRot[1] * kRotToRad;
                        const float fDirX = (hSpd > 25.0f) ? (vel[0] / hSpd) : cosf(yawR);
                        const float fDirY = (hSpd > 25.0f) ? (vel[1] / hSpd) : sinf(yawR);

                        // 1) 5 hull ground probes + forward +260 uu lookahead ramp probe (accepts slopes down to hn.z >= 0.45 -> ~63 deg!)
                        bool hasWalkableFloor = false;
                        float bestGroundZ = -1e9f;
                        float bestN[3] = { 0.0f, 0.0f, 1.0f };
                        const float fdx[6] = { 0.0f, 160.0f, -160.0f, 0.0f, 0.0f, fDirX * 260.0f };
                        const float fdy[6] = { 0.0f, 0.0f, 0.0f, 160.0f, -160.0f, fDirY * 260.0f };
                        for (int fi = 0; fi < 6; ++fi) {
                            float fA[3] = { tLoc.x + fdx[fi], tLoc.y + fdy[fi], tLoc.z + 40.0f };
                            float fB[3] = { tLoc.x + fdx[fi], tLoc.y + fdy[fi], tLoc.z - 1000.0f };
                            if (WeaponsWorldLineCheck(hb, (void*)g_boss.lastBossPawn, fB, fA, 0x2286u, zExt) == 0) {
                                const float* hn = (const float*)(hb + 20);
                                const float* hl = (const float*)(hb + 8);
                                if (hn[2] >= 0.45f && (tLoc.z - hl[2]) <= 680.0f) {
                                    hasWalkableFloor = true;
                                    if (hl[2] > bestGroundZ) {
                                        bestGroundZ = hl[2];
                                        bestN[0] = hn[0]; bestN[1] = hn[1]; bestN[2] = hn[2];
                                    }
                                }
                            }
                        }
                        const float heightAboveGround = hasWalkableFloor ? (tLoc.z - bestGroundZ) : 999.0f;

                        // 2) Steep-wall anti-fly probe ONLY along horizontal movement vector (ignores ramp side curbs!)
                        bool wallHit = false;
                        if (hSpd > 25.0f) {
                            const float zOffs[2] = { -220.0f, -60.0f };
                            for (float zo : zOffs) {
                                float pA[3] = { tLoc.x, tLoc.y, tLoc.z + zo };
                                float pB[3] = { tLoc.x + fDirX * 360.0f, tLoc.y + fDirY * 360.0f, tLoc.z + zo };
                                if (WeaponsWorldLineCheck(hb, (void*)g_boss.lastBossPawn, pB, pA, 0x2286u, zExt) == 0) {
                                    const float* hn = (const float*)(hb + 20);
                                    if (fabsf(hn[2]) < 0.30f) {
                                        wallHit = true;
                                        float vDotN = vel[0] * hn[0] + vel[1] * hn[1];
                                        if (vDotN < 0.0f) {
                                            vel[0] -= hn[0] * vDotN;
                                            vel[1] -= hn[1] * vDotN;
                                        }
                                        break;
                                    }
                                }
                            }
                        }

                        uintptr_t pm = (oMesh >= 0) ? ReadU32Local(g_boss.lastBossPawn + oMesh) : 0;
                        bool clampVel = false;
                        if (wallHit && heightAboveGround > 520.0f && vel[2] > 40.0f) {
                            vel[2] = 0.0f;
                            clampVel = true;
                        } else if (!hasWalkableFloor) {
                            if (vel[2] > 180.0f) { vel[2] = 180.0f; clampVel = true; }
                        } else {
                            float expectedClimbZ = -(vel[0] * bestN[0] + vel[1] * bestN[1]) / fmaxf(bestN[2], 0.45f);
                            float maxSlopeZ = fmaxf(fmaxf(0.0f, expectedClimbZ) + 180.0f, 420.0f);
                            if (vel[2] > maxSlopeZ) { vel[2] = maxSlopeZ; clampVel = true; }
                        }
                        if (clampVel) {
                            memcpy((void*)(g_boss.lastBossPawn + oVel), vel, 12);
                            if (pm && IsLiveObject(pm)) EngineRBSetLinearVelocity(pm, vel, 0);
                        }
                        // Zero slope shaking: only damp angular velocity if tank tilts past extreme 48 deg capsize off ground/on wall.
                        if ((wallHit || !hasWalkableFloor) && pm && IsLiveObject(pm)) {
                            float l2w[16] = {};
                            if (EngineCompLocalToWorld(pm, l2w)) {
                                float zLen = sqrtf(l2w[8] * l2w[8] + l2w[9] * l2w[9] + l2w[10] * l2w[10]);
                                if (zLen > 1e-4f && (l2w[10] / zLen) < 0.67f) {
                                    float zeroW[3] = { 0.0f, 0.0f, 0.0f };
                                    EngineRBSetAngularVelocity(pm, zeroW, 0);
                                }
                            }
                        }
                        // Widen Actor.Rotation pitch/roll safety clamp to +/-42 deg (7645 UU) for steep cybertronian ramps
                        int pPitch = (short)(uint16_t)tRot[0];
                        int pRoll  = (short)(uint16_t)tRot[2];
                        bool fixRot = false;
                        if (pPitch > 7645) { tRot[0] = 7645; fixRot = true; }
                        else if (pPitch < -7645) { tRot[0] = -7645; fixRot = true; }
                        if (pRoll > 7645) { tRot[2] = 7645; fixRot = true; }
                        else if (pRoll < -7645) { tRot[2] = -7645; fixRot = true; }
                        if (fixRot) memcpy((void*)(g_boss.lastBossPawn + 0xE4u), tRot, 12);

                        // Armored Ram Crush: high-speed Tank collisions launch & damage Hunters in path
                        if (g_boss.phase == kBossActive && hSpd > 520.0f) {
                            struct RamCd { uintptr_t pawn; DWORD tick; };
                            static RamCd s_ramCd[16] = {};
                            std::vector<uintptr_t> enemies;
                            CollectEnemyPawns(wi, g_boss.lastBossPawn, g_boss.bossAutobot ? 0 : 1, enemies);
                            uintptr_t dmgCls = ResolveDamageTypeClass(false, true);
                            uintptr_t expPs = 0;
                            for (uintptr_t ep : enemies) {
                                Vec3f el = {};
                                if (!ReadActorLocation(ep, el)) continue;
                                float dx = el.x - tLoc.x, dy = el.y - tLoc.y, dz = el.z - tLoc.z;
                                float d = hypotf(dx, dy);
                                if (d > 245.0f || fabsf(dz) > 320.0f) continue;
                                int slot = -1;
                                bool onCd = false;
                                for (int ri = 0; ri < 16; ++ri) {
                                    if (s_ramCd[ri].pawn == ep) {
                                        slot = ri;
                                        if ((now - s_ramCd[ri].tick) < 1200u) onCd = true;
                                        break;
                                    }
                                    if (slot < 0 && s_ramCd[ri].pawn == 0) slot = ri;
                                }
                                if (onCd) continue;
                                if (slot < 0) slot = 0;
                                s_ramCd[slot] = { ep, now };
                                float nx = (d > 1.0f) ? (dx / d) : fDirX;
                                float ny = (d > 1.0f) ? (dy / d) : fDirY;
                                float hPos[3] = { (tLoc.x + el.x) * 0.5f, (tLoc.y + el.y) * 0.5f, el.z };
                                float mom[3] = { nx * 1100.0f, ny * 1100.0f, 420.0f };
                                EngineTakeDamage(ep, g_boss.bossPC, g_boss.lastBossPawn, 0, hPos, mom, 75.0f, dmgCls);
                                float dir[3] = { nx, ny, 0.35f };
                                ApplyImpulseToPawn(ep, dir, 1100.0f, 420.0f);
                                if (!expPs) expPs = EngineFindExplosionParticleSystem();
                                int zeroRot[3] = { 0, 0, 0 };
                                if (expPs) EngineSpawnEmitterAtLocation(wi, expPs, hPos, zeroRot, 1.8f);
                                if (VRIsRunningOrFake()) { VRHaptic(0, 0.7f, 0.2f); VRHaptic(1, 0.7f, 0.2f); }
                                VRSound(kSndTake);
                                Log("boss: tank ARMORED RAM CRUSH -> hunter %08X (spd=%.0f d=%.0f dmg=75)", (unsigned)ep, hSpd, d);
                            }
                        }
                    }
                }
            }
        } else {
            FixDestroyerLedgeAndMovementFlags(g_boss.lastBossPawn);
            AlignDestroyerMeshToFloor(g_boss.lastBossPawn, 0, 500.0f, 800.0f);
            // Active Ledge Step-Off Assist: fixes "Minecraft Shift" sticking on ledges/steps (>25 uu drop-off)
            if (g_boss.bossPC == pc) {
                VRPadState vrpM = {}; VRGetPad(vrpM);
                float sx = vrpM.active ? (vrpM.pad.sThumbLX / 32767.0f) : 0.0f;
                float sy = vrpM.active ? (vrpM.pad.sThumbLY / 32767.0f) : 0.0f;
                float smag = hypotf(sx, sy);
                static Vec3f s_prevLedgeLoc = {};
                static DWORD s_prevLedgeAt = 0;
                Vec3f bLoc = {};
                if (smag > 0.35f && ReadActorLocation(g_boss.lastBossPawn, bLoc)) {
                    static int oPhysL = -2, oVelL = -2;
                    if (oPhysL == -2) {
                        oPhysL = PropOffset("Engine.Actor.Physics");
                        oVelL  = PropOffset("Engine.Actor.Velocity");
                    }
                    uint8_t phys = (oPhysL >= 0) ? *(const uint8_t*)(g_boss.lastBossPawn + oPhysL) : 0;
                    float movedDist = (s_prevLedgeAt && (now - s_prevLedgeAt) <= 150u)
                        ? hypotf(bLoc.x - s_prevLedgeLoc.x, bLoc.y - s_prevLedgeLoc.y) : 999.0f;
                    if ((now - s_prevLedgeAt) >= 80u) { s_prevLedgeLoc = bLoc; s_prevLedgeAt = now; }
                    float vel[3] = {};
                    if (oVelL >= 0) ReadMem(g_boss.lastBossPawn + oVelL, vel, 12);
                    float hSpd = hypotf(vel[0], vel[1]);
                    if (phys == 1 && (hSpd < 95.0f || movedDist < 14.0f)) {
                        float eyeP[3] = {}, gazeFwd[3] = {};
                        if (CameraHeadGaze(eyeP, gazeFwd)) {
                            float fLen = hypotf(gazeFwd[0], gazeFwd[1]);
                            if (fLen > 0.01f) {
                                float fx = gazeFwd[0] / fLen, fy = gazeFwd[1] / fLen;
                                float rx = -fy, ry = fx;
                                float mx = (fx * sy + rx * sx) / smag;
                                float my = (fy * sy + ry * sx) / smag;
                                uint8_t hitBuf[64] = {};
                                float zeroExt[3] = { 0, 0, 0 };
                                // 1) Chest & knee height must be CLEAR (not a real solid wall!)
                                float cA[3] = { bLoc.x, bLoc.y, bLoc.z + 100.0f };
                                float cB[3] = { bLoc.x + mx * 280.0f, bLoc.y + my * 280.0f, bLoc.z + 100.0f };
                                float kA[3] = { bLoc.x, bLoc.y, bLoc.z - 250.0f };
                                float kB[3] = { bLoc.x + mx * 280.0f, bLoc.y + my * 280.0f, bLoc.z - 250.0f };
                                bool pathClear = (WeaponsWorldLineCheck(hitBuf, (void*)g_boss.lastBossPawn, cB, cA, 0x2286u, zeroExt) != 0) &&
                                                 (WeaponsWorldLineCheck(hitBuf, (void*)g_boss.lastBossPawn, kB, kA, 0x2286u, zeroExt) != 0);
                                if (pathClear) {
                                    // 2) Any drop > 25 uu ahead of feet (catches both small steps and tall cliffs!)
                                    float dA[3] = { bLoc.x + mx * 180.0f, bLoc.y + my * 180.0f, bLoc.z - 420.0f };
                                    float dB[3] = { bLoc.x + mx * 180.0f, bLoc.y + my * 180.0f, bLoc.z - 525.0f };
                                    bool isDropOff = (WeaponsWorldLineCheck(hitBuf, (void*)g_boss.lastBossPawn, dB, dA, 0x2286u, zeroExt) != 0);
                                    if (isDropOff) {
                                        float stepPos[3] = { bLoc.x + mx * 520.0f * stepDt, bLoc.y + my * 520.0f * stepDt, bLoc.z + 2.0f };
                                        EngineActorMoveTo(g_boss.lastBossPawn, stepPos, false);
                                        // Once center crosses the edge, release into PHYS_Falling cleanly
                                        float mA[3] = { stepPos[0], stepPos[1], stepPos[2] - 420.0f };
                                        float mB[3] = { stepPos[0], stepPos[1], stepPos[2] - 525.0f };
                                        if (WeaponsWorldLineCheck(hitBuf, (void*)g_boss.lastBossPawn, mB, mA, 0x2286u, zeroExt) != 0) {
                                            if (oPhysL >= 0) *(volatile uint8_t*)(g_boss.lastBossPawn + oPhysL) = 2;
                                            if (oVelL >= 0) {
                                                float nv[3] = { mx * 420.0f, my * 420.0f, -80.0f };
                                                memcpy((void*)(g_boss.lastBossPawn + oVelL), nv, 12);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        FixDestroyerAbilities(g_boss.lastBossPawn);

        if (g_boss.bossPC == pc) {
            VRPadState vrp = {}; VRGetPad(vrp);
            XINPUT_GAMEPAD dbgP = {};
            WORD btns = (vrp.active ? vrp.pad.wButtons : 0) | (DebugGetPad(dbgP) ? dbgP.wButtons : 0);
            WORD rise = (WORD)(btns & ~s_prevAbBtns);
            s_prevAbBtns = btns;
            if (rise & (XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_LEFT_SHOULDER)) {
                static uintptr_t fnTrig = 0, fnSrvAb = 0, fnShock = 0;
                static uint16_t szTrig = 0, szSrvAb = 0, szShock = 0;
                static int oPawnAbMgr = -2, oMgrAb = -2, oMeshP = -2, oVelA = -2, oOwnerA = -2, oInstA = -2;
                if (oPawnAbMgr == -2) {
                    oPawnAbMgr = PropOffset("TransGame.TnPawn.AbilityManager");
                    oMgrAb     = PropOffset("TransGame.TnAbilityManager.Abilities");
                    oMeshP     = PropOffset("Engine.Pawn.Mesh");
                    oVelA      = PropOffset("Engine.Actor.Velocity");
                    oOwnerA    = PropOffset("Engine.Actor.Owner");
                    oInstA     = PropOffset("Engine.Actor.Instigator");
                    uintptr_t fnCls = FindObject("Function", FindObject("Class"));
                    if (fnCls) {
                        fnTrig  = FindObject("TransGame.TnPlayerController.TriggerAbility", fnCls);
                        fnSrvAb = FindObject("TransGame.TnAbilityManager.ServerTriggerAbility", fnCls);
                        fnShock = FindObject("TransGame.TnAbilityShockwave.Shockwave", fnCls);
                        if (fnTrig)  szTrig  = EngineFuncParmsSize(fnTrig);
                        if (fnSrvAb) szSrvAb = EngineFuncParmsSize(fnSrvAb);
                        if (fnShock) szShock = EngineFuncParmsSize(fnShock);
                    }
                }
                uintptr_t mgr = (oPawnAbMgr >= 0) ? ReadU32Local(g_boss.lastBossPawn + oPawnAbMgr) : 0;
                TArrRaw abArr = {};
                if (mgr && IsLiveObject(mgr) && oMgrAb >= 0) ReadMem(mgr + oMgrAb, &abArr, sizeof abArr);

                // VR Robot Double-Fist Ground Slam gesture
                bool gestureSlam = false;
                {
                    static float s_prevRelZ[2] = {};
                    static bool s_prevValid = false;
                    float p0[3], f0[3], r0[3], p1[3], f1[3], r1[3];
                    if (IKHandWorld(0, p0, f0, r0) && IKHandWorld(1, p1, f1, r1) &&
                        !g_boss.inTank && VRIsRunningOrFake() && !BossModeDebugTPose()) {
                        if (s_prevValid && stepDt >= 0.004f && stepDt <= 0.10f) {
                            float vz0 = (r0[2] - s_prevRelZ[0]) / stepDt;
                            float vz1 = (r1[2] - s_prevRelZ[1]) / stepDt;
                            float spanXY = hypotf(r0[0] - r1[0], r0[1] - r1[1]);
                            if (vz0 < -190.0f && vz1 < -190.0f && r0[2] < -95.0f && r1[2] < -95.0f && spanXY < 260.0f) {
                                gestureSlam = true;
                            }
                        }
                        s_prevRelZ[0] = r0[2];
                        s_prevRelZ[1] = r1[2];
                        s_prevValid = true;
                    } else {
                        s_prevValid = false;
                    }
                }

                //   LEFT_SHOULDER (VR R3) / Double-Fist Slam = Robot Shockwave STOMP | Tank SEISMIC BLAST
                //   RIGHT_SHOULDER (VR B tap)                = Robot BARRAGE (Gatling) | Tank COAXIAL MG OVERDRIVE
                const bool pressAb0 = ((rise & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0) || gestureSlam;
                if (pressAb0 && !g_boss.inTank && g_ab0Cd <= 0.0f && !g_stompActive) {
                    g_ab0Cd = kAb0MaxCd;
                    g_stompActive = true;
                    g_stompElapsed = 0.0f;
                    g_stompImpacted = false;
                    uintptr_t pm = (oMeshP >= 0) ? ReadU32Local(g_boss.lastBossPawn + oMeshP) : 0;
                    uint32_t meleeFn = EngineFindAnimSeqFName("Melee_AOE");
                    uintptr_t sl = (pm && IsLiveObject(pm)) ? EngineFindAnimSlotOnComp(pm) : 0;
                    if (meleeFn && sl) EnginePlaySlotAnim(sl, meleeFn, 2.2f, 0.08f, 0.22f, false);
                    if (VRIsRunningOrFake()) { VRHaptic(0, 0.35f, 0.08f); VRHaptic(1, 0.35f, 0.08f); }
                    Log("boss: ability[0] Robot %s STOMP started (dur=%.2fs, cd=12s)",
                        gestureSlam ? "DOUBLE-FIST SLAM" : "Shockwave", kStompDur);
                }

                if (pressAb0 && g_boss.inTank && g_tankAb0Cd <= 0.0f && !g_tankSeismicActive) {
                    g_tankAb0Cd = kTankAb0MaxCd;
                    g_tankSeismicActive = true;
                    g_tankSeismicElapsed = 0.0f;
                    g_tankSeismicImpacted = false;
                    uintptr_t pm = (oMeshP >= 0) ? ReadU32Local(g_boss.lastBossPawn + oMeshP) : 0;
                    uint32_t vehAoeFn = EngineFindAnimSeqFName("Melee_AOE_VEH");
                    uintptr_t sl = (pm && IsLiveObject(pm)) ? EngineFindAnimSlotOnComp(pm) : 0;
                    if (vehAoeFn && sl) EnginePlaySlotAnim(sl, vehAoeFn, 1.15f, 0.08f, 0.20f, false);
                    static uintptr_t s_aoeCue = 0;
                    static bool s_aoeCueDone = false;
                    if (!s_aoeCueDone) {
                        s_aoeCueDone = true;
                        s_aoeCue = FindDestroyerSoundCueBySubstr("AI_TANK_AOE_ATTACK");
                    }
                    PlayDestroyerCueObject(g_boss.bossPC, g_boss.lastBossPawn, s_aoeCue);
                    if (VRIsRunningOrFake()) { VRHaptic(0, 0.40f, 0.10f); VRHaptic(1, 0.40f, 0.10f); }
                    Log("boss: tank ability[0] SEISMIC BLAST started (anim=%u, cue=%08X, cd=%.1fs)",
                        vehAoeFn, (unsigned)s_aoeCue, kTankAb0MaxCd);
                }

                if ((rise & XINPUT_GAMEPAD_RIGHT_SHOULDER) && !g_boss.inTank && g_ab1Cd <= 0.0f && !g_barrageActive) {
                    g_barrageActive = true;
                    g_barrageRemSec = kBarrageMaxDur;
                    WeaponsSelectBossBarrage(true);
                    if (VRIsRunningOrFake()) { VRHaptic(0, 0.55f, 0.14f); VRHaptic(1, 0.75f, 0.14f); }
                    VRSound(kSndArm);
                    Log("boss: ability[1] BARRAGE activated (dur=%.1fs, cd=%.1fs)", kBarrageMaxDur, kAb1MaxCd);
                }

                if ((rise & XINPUT_GAMEPAD_RIGHT_SHOULDER) && g_boss.inTank && g_tankAb1Cd <= 0.0f && !g_tankMgActive) {
                    g_tankMgActive = true;
                    g_tankMgRemSec = kTankMgMaxDur;
                    bool selOk = SelectDestroyerInventoryWeapon(g_boss.lastBossPawn, "TankMachineGun");
                    if (!selOk) {
                        int oIm = PropOffset("Engine.Pawn.InvManager");
                        uintptr_t im = (oIm >= 0) ? ReadU32Local(g_boss.lastBossPawn + oIm) : 0;
                        uintptr_t tkMgCls = FindObject("TransContent.TnWeaponTankMachineGun");
                        uintptr_t spawnedW = (im && tkMgCls) ? EngineCreateInventory(im, tkMgCls) : 0;
                        if (spawnedW) {
                            EngineSetCurrentWeapon(im, spawnedW);
                            selOk = true;
                        }
                    }
                    WeaponsSelectBossTankMG(true);
                    if (VRIsRunningOrFake()) { VRHaptic(0, 0.50f, 0.12f); VRHaptic(1, 0.70f, 0.12f); }
                    VRSound(kSndArm);
                    Log("boss: tank ability[1] COAXIAL MG OVERDRIVE activated (sel=%d, dur=%.1fs, cd=%.1fs)",
                        selOk ? 1 : 0, kTankMgMaxDur, kTankAb1MaxCd);
                }
            }
            // Manage Robot Shockwave Stomp timed impact
            if (g_stompActive) {
                if (g_boss.inTank) {
                    g_stompActive = false;
                } else {
                    g_stompElapsed += stepDt;
                    float t01 = g_stompElapsed / kStompDur;
                    if (t01 >= 0.42f && !g_stompImpacted) {
                        g_stompImpacted = true;
                        TriggerDestroyerShockwaveImpact(wi, now, 680.0f, 220.0f, 0.45f, 750.0f, 480.0f, 110.0f,
                                                        "ability[0] Robot STOMP");
                    }
                    if (g_stompElapsed >= kStompDur) g_stompActive = false;
                }
            }
            // Manage Tank Seismic Blast timed impact (Melee_AOE_VEH -> ~0.55s blast peak)
            if (g_tankSeismicActive) {
                if (!g_boss.inTank) {
                    g_tankSeismicActive = false;
                } else {
                    g_tankSeismicElapsed += stepDt;
                    if (g_tankSeismicElapsed >= 0.38f && !g_tankSeismicImpacted) {
                        g_tankSeismicImpacted = true;
                        TriggerDestroyerShockwaveImpact(wi, now, 680.0f, 140.0f, 0.50f, 820.0f, 460.0f, 0.0f,
                                                        "tank ability[0] SEISMIC BLAST");
                    }
                    if (g_tankSeismicElapsed >= kTankSeismicDur) g_tankSeismicActive = false;
                }
            }
            // Manage Robot Barrage & Tank Coaxial MG windows
            if (g_boss.inTank && g_barrageActive) {
                g_barrageActive = false;
                g_barrageRemSec = 0.0f;
                g_ab1Cd = kAb1MaxCd;
            }
            if (!g_boss.inTank && g_tankMgActive) {
                g_tankMgActive = false;
                g_tankMgRemSec = 0.0f;
                g_tankAb1Cd = kTankAb1MaxCd;
            }
            if (g_barrageActive) {
                g_barrageRemSec -= stepDt;
                if (g_barrageRemSec <= 0.0f) {
                    g_barrageActive = false;
                    g_barrageRemSec = 0.0f;
                    g_ab1Cd = kAb1MaxCd;
                    WeaponsSelectBossBarrage(false);
                    VRSound(kSndDisarm);
                    Log("boss: ability[1] BARRAGE ended -> cooldown %.1fs", kAb1MaxCd);
                }
            }
            if (g_tankMgActive) {
                g_tankMgRemSec -= stepDt;
                if (g_tankMgRemSec <= 0.0f) {
                    g_tankMgActive = false;
                    g_tankMgRemSec = 0.0f;
                    g_tankAb1Cd = kTankAb1MaxCd;
                    WeaponsSelectBossTankMG(false);
                    EnsureDestroyerFormWeapon(g_boss.lastBossPawn, true, false);
                    VRSound(kSndDisarm);
                    Log("boss: tank ability[1] COAXIAL MG ended -> cooldown %.1fs", kTankAb1MaxCd);
                }
            }
            if (!g_boss.inTank && !g_barrageActive) {
                // Keep primary Heavy Cannon [0] active whenever Barrage ability is not active
                const DWORD wepInterval = (now - s_lastFormSwitchAt < 3000u) ? 200u : 250u;
                if (now - s_lastFormWepCheckAt >= wepInterval) {
                    s_lastFormWepCheckAt = now;
                    EnsureDestroyerFormWeapon(g_boss.lastBossPawn, false, false);
                }
            }
        }
        g_boss.tankLockRemSec = std::max(0.0f, g_boss.tankLockRemSec - stepDt);
        g_boss.cdGrab = std::max(0.0f, g_boss.cdGrab - stepDt);

        static DWORD s_lastForceRobotTick = 0;
        if (g_boss.tankLockRemSec > 0.0f && g_boss.inTank) {
            SetPawnTransformingEnabled(g_boss.lastBossPawn, true);
            if ((now - s_lastForceRobotTick) >= 450u) {
                s_lastForceRobotTick = now;
                TriggerNativeTransformToggle(g_boss.bossPC, g_boss.lastBossPawn);
            }
        } else {
            SetPawnTransformingEnabled(g_boss.lastBossPawn, g_boss.tankLockRemSec <= 0.0f);
        }

        if (g_boss.dbgDoTransform) {
            g_boss.dbgDoTransform = false;
            bool ok = TriggerNativeTransformToggle(g_boss.bossPC, g_boss.lastBossPawn);
            Log("boss: debug native transform -> %d (was inTank=%d)", ok ? 1 : 0, g_boss.inTank ? 1 : 0);
        }
        if (g_boss.dbgHitKind) {
            int hk = g_boss.dbgHitKind;
            int plate = g_boss.dbgHitPlate;
            float hdmg = g_boss.dbgHitDmg;
            g_boss.dbgHitKind = 0;
            Vec3f bl = {}; ReadActorLocation(g_boss.lastBossPawn, bl);
            int rot[3] = {}; ReadActorRotation(g_boss.lastBossPawn, rot);
            float yaw = (float)rot[1] * kRotToRad;
            float hit[3] = { bl.x, bl.y, bl.z };
            if (hk == 1) {
                hit[0] = bl.x - cosf(yaw) * 60.0f; hit[1] = bl.y - sinf(yaw) * 60.0f;
            } else if (hk == 2) {
                float fwd = 60.0f;
                float right = (plate == 1 || plate == 3) ? -55.0f : ((plate == 2 || plate == 4) ? 55.0f : 0.0f);
                float up = (plate >= 3) ? 80.0f : 10.0f;
                hit[0] = bl.x + cosf(yaw) * fwd - sinf(yaw) * right;
                hit[1] = bl.y + sinf(yaw) * fwd + cosf(yaw) * right;
                hit[2] = bl.z + up;
            } else if (hk == 3) {
                hit[0] = bl.x - cosf(yaw) * 45.0f; hit[1] = bl.y - sinf(yaw) * 45.0f; hit[2] = bl.z + 10.0f;
            }
            float zero[3] = {};
            EngineTakeDamage(g_boss.lastBossPawn, 0, 0, 0, hit, zero,
                             hdmg, ResolveDamageTypeClass(hk == 1, false));
        }
    }
    if (g_boss.phase == kBossActive && g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn)) {
        VRPadState vrpS = {}; VRGetPad(vrpS);
        XINPUT_GAMEPAD dbgS = {};
        const bool rtHeld = (vrpS.active && vrpS.pad.bRightTrigger > 40) || (DebugGetPad(dbgS) && dbgS.bRightTrigger > 40);
        HostCheckAndPublishBossShots(wi, g_boss.lastBossPawn, now, g_barrageActive || g_tankMgActive, rtHeld);
        if (g_boss.bossPC == pc) UpdateAutoUnstuck(g_boss.lastBossPawn, stepDt, SampleLocalBossMoveHeld());
        if (g_boss.heldHunterPawn) {
            g_boss.grabHoldSec += stepDt;
            uint32_t escHash = 0;
            if (NetConsumeBossQteEscape(escHash)) {
                uintptr_t hp = g_boss.heldHunterPawn;
                uintptr_t rb = g_boss.grabVictimRbMesh;
                EngineRestoreActorPawnCollision(g_boss.grabSavedCol);
                if (rb && IsLiveObject(rb)) EngineRBSetGravityFactor(rb, 1.0f, 0);
                if (IsLiveObject(hp)) {
                    Vec3f bLoc = {}, hLoc = {};
                    float dir[3] = { 1.0f, 0.0f, 0.0f };
                    if (ReadActorLocation(g_boss.lastBossPawn, bLoc) && ReadActorLocation(hp, hLoc)) {
                        float dx = hLoc.x - bLoc.x, dy = hLoc.y - bLoc.y;
                        float d = hypotf(dx, dy);
                        if (d > 1.0f) { dir[0] = dx / d; dir[1] = dy / d; }
                    }
                    ApplyImpulseToPawn(hp, dir, 480.0f, 260.0f);
                }
                g_boss.heldHunterPawn = 0;
                g_boss.grabVictimRbMesh = 0;
                g_boss.grabVictimWasVeh = false;
                g_boss.grabVictimHash = 0;
                g_boss.grabHoldSec = 0.0f;
                g_boss.grabStaggerDmg = 0.0f;
                g_boss.cdGrab = 6.0f;
                VRSound(kSndDisarm);
                if (VRIsRunningOrFake()) { VRHaptic(0, 0.8f, 0.16f); VRHaptic(1, 0.8f, 0.16f); }
                Log("boss: Hunter escaped VR grab via QTE (hash=%08X)!", escHash);
            }
        }
        // Out-of-combat shield regen (6 s delay, 5% maxHP/s, zero HP/armor regen)
        if (g_boss.healthInitialized && (now - g_boss.lastDamageTick) >= 6000u && g_boss.bossShield < g_boss.bossMaxShield) {
            g_boss.bossShield = std::min(g_boss.bossMaxShield, g_boss.bossShield + g_boss.bossMaxHp * 0.05f * stepDt);
        }
    }

    // Host match management ticks every 100 ms
    if (now - g_boss.lastTick < 100u) return;
    g_boss.lastTick = now;

    // Collect live human PlayerControllers via GRI.PRIArray
    std::vector<uintptr_t> humanPCs;
    if (oPriArr >= 0 && oActorOwner >= 0) {
        TArrRaw pArr = {};
        if (ReadMem(gri + oPriArr, &pArr, sizeof(pArr)) && pArr.data >= 0x10000 && pArr.num <= 32) {
            for (uint32_t i = 0; i < pArr.num; ++i) {
                uintptr_t pri = ReadU32Local(pArr.data + i * 4);
                if (!pri || !IsLiveObject(pri)) continue;
                if (oBot >= 0 && mBot && (ReadU32Local(pri + oBot) & mBot)) continue;
                uintptr_t hpc = ReadU32Local(pri + oActorOwner);
                if (!hpc || !IsLiveObject(hpc)) continue;
                humanPCs.push_back(hpc);
            }
        }
    }
    if (humanPCs.empty()) humanPCs.push_back(pc);

    bool bossPresent = false;
    for (uintptr_t hpc : humanPCs) if (hpc == g_boss.bossPC) { bossPresent = true; break; }
    if (!bossPresent) {
        if (g_boss.rotationMode && humanPCs.size() > 1) {
            g_boss.bossPC = humanPCs[g_rotationCursor % humanPCs.size()];
        } else {
            g_boss.bossPC = pc;
        }
    }

    const int bossTeam = g_boss.bossAutobot ? 0 : 1;
    const int hunterTeam = 1 - bossTeam;
    bool bossTeamSettled = true;
    for (uintptr_t hpc : humanPCs) {
        int wantTeam = (hpc == g_boss.bossPC) ? bossTeam : hunterTeam;
        int curT = ForceTeam(hpc, wantTeam);
        if (hpc == g_boss.bossPC && curT != bossTeam) bossTeamSettled = false;
    }

    uintptr_t teamObjs[2] = {};
    if (oTeams >= 0 && oTeamIdx >= 0) {
        TArrRaw tArr = {};
        if (ReadMem(gri + oTeams, &tArr, sizeof(tArr)) && tArr.data >= 0x10000 && tArr.num <= 8) {
            for (uint32_t i = 0; i < tArr.num; ++i) {
                uintptr_t ti = ReadU32Local(tArr.data + i * 4);
                if (!ti || !IsLiveObject(ti)) continue;
                int32_t idx = -1;
                if (ReadMem(ti + oTeamIdx, &idx, 4) && (idx == 0 || idx == 1)) teamObjs[idx] = ti;
            }
        }
    }
    if (oAllowResp >= 0 && mAllowResp) {
        if (teamObjs[bossTeam]) {
            uint32_t v = ReadU32Local(teamObjs[bossTeam] + oAllowResp);
            bool wantBossResp = (g_boss.phase == kBossWaiting && !g_boss.bossSpawnedAsDestroyer);
            uint32_t nv = wantBossResp ? (v | mAllowResp) : (v & ~mAllowResp);
            if (nv != v) memcpy((void*)(teamObjs[bossTeam] + oAllowResp), &nv, 4);
        }
        if (teamObjs[hunterTeam]) {
            uint32_t v = ReadU32Local(teamObjs[hunterTeam] + oAllowResp);
            if (!(v & mAllowResp)) { uint32_t nv = v | mAllowResp; memcpy((void*)(teamObjs[hunterTeam] + oAllowResp), &nv, 4); }
        }
    }

    if (g_boss.phase == kBossWaiting && !g_boss.bossSpawnedAsDestroyer) {
        if (oCurCd >= 0) {
            int32_t cd = 0;
            if (ReadMem(gri + oCurCd, &cd, 4) && cd > 2 && cd < 60) {
                int32_t fastCd = 1;
                memcpy((void*)(gri + oCurCd), &fastCd, 4);
            }
        }
        if (bossTeamSettled && g_boss.spawnAttempts < 12 &&
            (g_boss.lastSpawnAttemptTick == 0 || now - g_boss.lastSpawnAttemptTick >= 1000)) {
            int sp = TrySpawnBossAsDestroyer(game, wi, g_boss.bossPC, bossTeam);
            if (sp == 1) {
                g_boss.bossSpawnedAsDestroyer = true;
                g_boss.phase = kBossActive;
                g_boss.matchStartTick = now;
                if (oRemTime >= 0) {
                    int32_t rt = g_boss.durationSec;
                    memcpy((void*)(gri + oRemTime), &rt, 4);
                    if (oRemMin >= 0) memcpy((void*)(gri + oRemMin), &rt, 4);
                }
                if (oStopCd >= 0 && mStopCd) {
                    uint32_t sv = ReadU32Local(gri + oStopCd) & ~mStopCd;
                    memcpy((void*)(gri + oStopCd), &sv, 4);
                }
                Log("boss: match ACTIVE (duration=%d s, humans=%zu)", g_boss.durationSec, humanPCs.size());
            } else if (sp < 0) {
                g_boss.lastSpawnAttemptTick = now;
                ++g_boss.spawnAttempts;
            }
        }
    }

    uintptr_t bossPawn = (g_boss.bossPC && oPcPawn >= 0) ? ReadU32Local(g_boss.bossPC + oPcPawn) : 0;
    if (bossPawn && !IsLiveObject(bossPawn)) bossPawn = 0;
    g_boss.lastBossPawn = bossPawn;

    if (g_boss.bossSpawnedAsDestroyer && bossPawn) {
        EnsureDestroyerHitbox(bossPawn, g_boss.inTank);
        EnsureDestroyerNetRelevant(bossPawn);
        UpdateDestroyerArmorVisuals(bossPawn, g_boss.inTank, g_boss.armorIntactMask, g_boss.fuelCellHp, g_boss.bossAutobot);
        if (now - g_boss.matchStartTick < 3000u) EnsureDestroyerVisible(bossPawn);
        if (g_boss.bossPlacedSafe) BossJumpPadLaunch(bossPawn, wi);
        if (!g_boss.healthInitialized) {
            g_boss.healthInitialized = true;
            int hCount = std::max(1, (int)humanPCs.size() - 1);
            float maxHp = (hCount == 1) ? 1800.0f : (hCount == 2) ? 2800.0f : (hCount == 3) ? 3800.0f : 4800.0f;
            g_boss.bossMaxHp = maxHp;
            g_boss.bossHp = maxHp;
            g_boss.bossMaxShield = maxHp * 0.15f;
            g_boss.bossShield = g_boss.bossMaxShield;
            g_boss.fuelCellMaxHp = maxHp * 0.25f;
            g_boss.fuelCellHp = g_boss.fuelCellMaxHp;
            g_boss.armorIntactMask = 0x1Fu;
            for (int i = 0; i < 5; ++i) g_boss.plateHp[i] = maxHp * 0.085f;
            WritePawnHealthSafe(bossPawn, maxHp, &maxHp);
            Log("boss: initialized HP=%.0f Shield=%.0f FuelCell=%.0f Plates=5x%.0f (hunters=%d)",
                maxHp, g_boss.bossMaxShield, g_boss.fuelCellMaxHp, g_boss.plateHp[0], hCount);
        } else {
            // Keep native Pawn.Health synchronized to authoritative bossHp (prevents WFC MP 5s spawn-end clamp to 200)
            float curHp = 0.0f;
            if (EngineReadPawnHealth(bossPawn, curHp)) {
                if (fabsf(curHp - g_boss.bossHp) > 1.0f && g_boss.bossHp > 0.0f) {
                    WritePawnHealthSafe(bossPawn, g_boss.bossHp, &g_boss.bossMaxHp);
                } else if (curHp <= 0.0f) {
                    g_boss.bossHp = 0.0f;
                }
            }
        }
    }

    int timeLeft = g_boss.durationSec;
    if (g_boss.phase == kBossActive) {
        int elapsed = (int)((now - g_boss.matchStartTick) / 1000u);
        timeLeft = std::max(0, g_boss.durationSec - elapsed);
        if (oRemTime >= 0) {
            int32_t griRt = -1;
            if (ReadMem(gri + oRemTime, &griRt, 4) && griRt > 0 && griRt <= g_boss.durationSec) timeLeft = griRt;
        }
    } else if (g_boss.phase >= kBossHuntersWin) {
        timeLeft = 0;
    }

    int huntersAlive = 0, huntersTotal = 0;
    for (uintptr_t hpc : humanPCs) {
        if (hpc == g_boss.bossPC) continue;
        ++huntersTotal;
        uintptr_t hpawn = (oPcPawn >= 0) ? ReadU32Local(hpc + oPcPawn) : 0;
        float hHp = 0.0f;
        if (hpawn && EngineReadPawnHealth(hpawn, hHp) && hHp > 0.0f) ++huntersAlive;
    }
    g_boss.huntersAlive = huntersAlive;
    g_boss.huntersTotal = huntersTotal;

    if (g_boss.phase == kBossActive) {
        bool bossDead = g_boss.dbgForceKill;
        if (!bossDead && g_boss.bossSpawnedAsDestroyer) {
            bool del = (bossPawn && oDel >= 0 && mDel && (ReadU32Local(bossPawn + oDel) & mDel) != 0);
            if (!bossPawn || del || (g_boss.healthInitialized && g_boss.bossHp <= 0.0f)) bossDead = true;
        }
        if (bossDead) {
            g_boss.phase = kBossHuntersWin;
            if (teamObjs[hunterTeam] && oTeamScore >= 0) { float sc = 999.0f; memcpy((void*)(teamObjs[hunterTeam] + oTeamScore), &sc, 4); }
            if (teamObjs[bossTeam] && oTeamScore >= 0) { float sc = 0.0f; memcpy((void*)(teamObjs[bossTeam] + oTeamScore), &sc, 4); }
            if (!g_boss.endGameSent) {
                g_boss.endGameSent = true;
                g_boss.endGameTick = now;
                uintptr_t winPri = 0;
                if (oPri >= 0) {
                    for (uintptr_t hpc : humanPCs) if (hpc != g_boss.bossPC) { winPri = ReadU32Local(hpc + oPri); break; }
                }
                EngineGameEndGame(game, winPri, "BossKilled");
            }
            Log("boss: HUNTERS WIN — Destroyer defeated!");
        } else if (g_boss.dbgForceTimeout || timeLeft == 0) {
            g_boss.phase = kBossDestroyerWin;
            if (teamObjs[bossTeam] && oTeamScore >= 0) { float sc = 999.0f; memcpy((void*)(teamObjs[bossTeam] + oTeamScore), &sc, 4); }
            if (teamObjs[hunterTeam] && oTeamScore >= 0) { float sc = 0.0f; memcpy((void*)(teamObjs[hunterTeam] + oTeamScore), &sc, 4); }
            if (!g_boss.endGameSent) {
                g_boss.endGameSent = true;
                g_boss.endGameTick = now;
                uintptr_t bossPri = (g_boss.bossPC && oPri >= 0) ? ReadU32Local(g_boss.bossPC + oPri) : 0;
                EngineGameEndGame(game, bossPri, "TimeLimit");
            }
            Log("boss: DESTROYER WINS — survived the timer!");
        }
    }

    if (g_boss.endGameSent && !g_boss.autoTravelSent && g_boss.endGameTick && (now - g_boss.endGameTick >= 12000u)) {
        g_boss.autoTravelSent = true;
        if (g_boss.rotationMode) ++g_rotationCursor;
        int mBoss = NetUiModeByTag("DEST");
        if (mBoss >= 0) {
            NetUiState st = NetGetUiState();
            int nMaps = NetUiMapCount(mBoss);
            if (nMaps > 1) NetUiSelect(mBoss, (st.selMap + 1) % nMaps);
        }
        std::string nextUrl = NetGetCurrentHostUrl();
        if (!nextUrl.empty()) {
            Log("boss: auto-ServerTravel -> %s", nextUrl.c_str());
            NetProtectLobbyEntry(15000);
            GfxQueueServerTravel(nextUrl.c_str());
        }
    }

    uintptr_t bossPri = (g_boss.bossPC && oPri >= 0) ? ReadU32Local(g_boss.bossPC + oPri) : 0;
    ReadPriNameAscii(bossPri, g_boss.bossName, sizeof(g_boss.bossName));
    if (!g_boss.bossName[0]) strcpy_s(g_boss.bossName, "Destroyer");
    g_boss.bossNameHash = bossPawn ? EnginePawnPlayerNameHash(bossPawn) : Fnv1aLowerAscii(g_boss.bossName);

    if (now - g_boss.lastPubTick >= 50 || g_boss.phase >= kBossHuntersWin) {
        g_boss.lastPubTick = now;
        VrNetBossPkt pkt = {};
        bool dummy = false;
        if (BossModeGetHudState(pkt, dummy)) {
            pkt.seq = ++g_boss.seq;
            NetPublishBossPacket(pkt);
        }
    }
}

bool BossModeStompProgress(float& t01Out)
{
    if (!g_stompActive) { t01Out = 0.0f; return false; }
    t01Out = std::min(std::max(g_stompElapsed / kStompDur, 0.0f), 1.0f);
    return true;
}

void BossModeDebugCommand(const char* sub)
{
    while (sub && *sub == ' ') ++sub;
    if (!sub || !*sub || !_stricmp(sub, "status")) {
        VrNetBossPkt pkt = {};
        bool isB = false;
        BossModeGetHudState(pkt, isB);
        Vec3f bl = {};
        int brot[3] = {};
        if (g_boss.lastBossPawn) {
            ReadActorLocation(g_boss.lastBossPawn, bl);
            ReadActorRotation(g_boss.lastBossPawn, brot);
        }
        Log("boss: active=%d host=%d isBoss=%d phase=%u autobot=%d tank=%d lock=%.1f hp=%.0f/%.0f sh=%.0f/%.0f fc=%.0f/%.0f mask=0x%02X time=%.0f hunters=%u/%u pos=(%.0f,%.0f,%.0f) pit=%.1f",
            g_boss.active ? 1 : 0, g_boss.isHost ? 1 : 0, isB ? 1 : 0, (unsigned)g_boss.phase,
            g_boss.bossAutobot ? 1 : 0, g_boss.inTank ? 1 : 0, g_boss.tankLockRemSec,
            g_boss.bossHp, g_boss.bossMaxHp, g_boss.bossShield, g_boss.bossMaxShield,
            g_boss.fuelCellHp, g_boss.fuelCellMaxHp, (unsigned)g_boss.armorIntactMask,
            pkt.timeRemSec, pkt.huntersAlive, pkt.huntersTotal,
            bl.x, bl.y, bl.z, (float)(short)(uint16_t)brot[0] * (360.0f / 65536.0f));
        return;
    }
    if (!_strnicmp(sub, "preload", 7)) {
        bool aut = (strstr(sub, "aut") != nullptr);
        bool ok = EnginePreloadDestroyer(aut, true);
        Log("boss: debug preload aut=%d -> %d (chassis=%08X)", aut ? 1 : 0, ok ? 1 : 0, (unsigned)EngineDestroyerChassis(aut));
        return;
    }
    if (!_stricmp(sub, "transform")) {
        g_boss.dbgDoTransform = true;
        return;
    }
    if (!_strnicmp(sub, "fuelhit ", 8)) {
        g_boss.dbgHitDmg = (float)atof(sub + 8);
        g_boss.dbgHitKind = 1;
        return;
    }
    if (!_stricmp(sub, "dmgcell")) {
        g_boss.dbgHitDmg = 300.0f;
        g_boss.dbgHitKind = 1;
        return;
    }
    if (!_strnicmp(sub, "armorhit ", 9)) {
        int plate = 0; float dmg = 100.0f;
        sscanf_s(sub + 9, "%d %f", &plate, &dmg);
        g_boss.dbgHitPlate = plate;
        g_boss.dbgHitDmg = dmg;
        g_boss.dbgHitKind = 2;
        return;
    }
    if (!_strnicmp(sub, "dmgplate ", 9)) {
        g_boss.dbgHitPlate = atoi(sub + 9);
        g_boss.dbgHitDmg = 600.0f;
        g_boss.dbgHitKind = 2;
        return;
    }
    if (!_strnicmp(sub, "corehit ", 8)) {
        g_boss.dbgHitDmg = (float)atof(sub + 8);
        g_boss.dbgHitKind = 3;
        return;
    }
    if (!_stricmp(sub, "end hunters")) { g_boss.dbgForceKill = true; return; }
    if (!_stricmp(sub, "end boss")) { g_boss.dbgForceTimeout = true; return; }
    if (!_stricmp(sub, "hitboxtest")) {
        uintptr_t bp = g_boss.lastBossPawn;
        if (!bp || !IsLiveObject(bp)) { Log("boss: hitboxtest no bossPawn"); return; }
        static int oMeshH = -2, oPhysH = -2, oBsH = -2, oBodySetupH = -2, oBoneNameH = -2;
        if (oMeshH == -2) {
            oMeshH      = PropOffset("Engine.Pawn.Mesh");
            oPhysH      = PropOffset("Engine.SkeletalMeshComponent.PhysicsAsset");
            oBsH        = PropOffset("Engine.PrimitiveComponent.BoundsScale");
            oBodySetupH = PropOffset("Engine.PhysicsAsset.BodySetup");
            oBoneNameH  = PropOffset("Engine.RB_BodySetup.BoneName");
        }
        uintptr_t pm = (oMeshH >= 0) ? ReadU32Local(bp + oMeshH) : 0;
        uintptr_t pa = (pm && IsLiveObject(pm) && oPhysH >= 0) ? ReadU32Local(pm + oPhysH) : 0;
        float bs = (pm && IsLiveObject(pm) && oBsH >= 0) ? ReadF32Local(pm + oBsH, -1.0f) : -1.0f;
        char paName[96] = "none";
        if (pa && IsLiveObject(pa)) ObjName(pa, paName, sizeof paName);
        std::string bodyList;
        int bodyCnt = 0;
        if (pa && IsLiveObject(pa) && oBodySetupH >= 0 && oBoneNameH >= 0) {
            TArrRaw arr = {};
            if (ReadMem(pa + oBodySetupH, &arr, sizeof arr) && arr.data >= 0x10000 && arr.num <= 128) {
                bodyCnt = (int)arr.num;
                for (uint32_t i = 0; i < arr.num; ++i) {
                    uintptr_t b = ReadU32Local(arr.data + i * 4);
                    if (!b || !IsLiveObject(b)) continue;
                    uint32_t fn = ReadU32Local(b + oBoneNameH);
                    char bn[64] = "?";
                    if (fn) FNameStr(fn, bn, sizeof bn);
                    if (!bodyList.empty()) bodyList += ",";
                    bodyList += bn;
                }
            }
        }
        Log("boss: hitboxtest phys=%s boundsScale=%.2f bodies(%d)=[%s]", paName, bs, bodyCnt, bodyList.c_str());

        static const struct { const char* label; const char* bone; } kLimbs[] = {
            { "Head",   "Head" },
            { "Chest",  "Spine03" },
            { "LUpper", "L_Arm02_UpperArm" },
            { "LFore",  "L_Arm03_Forearm" },
            { "LHand",  "L_Arm04_Hand" },
            { "RUpper", "R_Arm02_UpperArm" },
            { "RFore",  "R_Arm03_Forearm" },
            { "RHand",  "R_Arm04_Hand" },
            { "LLeg",   "L_Leg02_Knee" },
            { "RLeg",   "R_Leg02_Knee" },
        };
        Vec3f bLoc = {}; ReadActorLocation(bp, bLoc);
        int hits = 0;
        for (const auto& lm : kLimbs) {
            float pos[3] = {};
            if (!EngineFindBoneWorldPos(bp, lm.bone, pos)) {
                Log("boss: hitboxtest %-6s bone '%s' NOT FOUND", lm.label, lm.bone);
                continue;
            }
            float dx = pos[0] - bLoc.x, dy = pos[1] - bLoc.y;
            float d = hypotf(dx, dy);
            float ox = (d > 5.0f) ? (dx / d) : 1.0f;
            float oy = (d > 5.0f) ? (dy / d) : 0.0f;
            float pStart[3] = { pos[0] + ox * 450.0f, pos[1] + oy * 450.0f, pos[2] };
            float pEnd[3]   = { pos[0] - ox * 150.0f, pos[1] - oy * 150.0f, pos[2] };
            alignas(16) uint8_t hb[512] = {};
            float zExt[3] = { 0, 0, 0 };
            int res = WeaponsWorldLineCheck(hb, nullptr, pEnd, pStart, 0x2287u, zExt);
            uintptr_t hitAct = *(const uintptr_t*)(hb + 4);
            bool hitBoss = (res == 0 && hitAct == bp);
            if (!hitBoss) {
                memset(hb, 0, sizeof hb);
                int res2 = WeaponsWorldLineCheck(hb, nullptr, pEnd, pStart, 0x42027u, zExt);
                uintptr_t hitAct2 = *(const uintptr_t*)(hb + 4);
                if (res2 == 0 && hitAct2 == bp) { res = res2; hitAct = hitAct2; hitBoss = true; }
            }
            if (hitBoss) ++hits;
            Log("boss: hitboxtest %-6s bone=(%.0f,%.0f,%.0f) -> %s (res=%d hitAct=%08X boss=%08X)",
                lm.label, pos[0], pos[1], pos[2], hitBoss ? "HIT" : "MISS", res, (unsigned)hitAct, (unsigned)bp);
        }
        Log("boss: hitboxtest summary %d/10 limbs hit", hits);
        return;
    }
    if (!_strnicmp(sub, "tpose", 5)) {
        int v = (strlen(sub) > 5) ? atoi(sub + 5) : (g_dbgTPose ? 0 : 1);
        g_dbgTPose = (v != 0);
        Log("boss: dbg tpose -> %d", g_dbgTPose ? 1 : 0);
        return;
    }
    if (!_strnicmp(sub, "cam3p", 5)) {
        const char* p = sub + 5;
        while (*p == ' ') ++p;
        if (!*p || !_stricmp(p, "off") || !strcmp(p, "0")) {
            g_dbgCam3P = false;
            Log("boss: dbg cam3p -> off");
        } else {
            float d = 1400.0f, z = 400.0f, yaw = 0.0f, lz = 300.0f;
            sscanf_s(p, "%f %f %f %f", &d, &z, &yaw, &lz);
            g_dbgCamDist = d; g_dbgCamZ = z; g_dbgCamYaw = yaw; g_dbgLookZ = lz;
            g_dbgCam3P = true;
            Log("boss: dbg cam3p -> dist=%.0f camZ=%.0f yaw=%.1f lookZ=%.0f", d, z, yaw, lz);
        }
        return;
    }
    if (!_strnicmp(sub, "armor", 5) && (sub[5] == ' ' || sub[5] == '\0')) {
        const char* p = sub + 5;
        while (*p == ' ') ++p;
        if (!_stricmp(p, "off")) {
            g_dbgArmorOverride = false;
            Log("boss: dbg armor override -> off");
        } else {
            unsigned m = 0x1Fu;
            if (*p) sscanf_s(p, "%x", &m);
            g_dbgArmorMask = (uint8_t)(m & 0x1Fu);
            g_dbgArmorOverride = true;
            g_boss.armorIntactMask = g_dbgArmorMask;
            Log("boss: dbg armor mask -> 0x%02X", (unsigned)g_dbgArmorMask);
        }
        return;
    }
}
