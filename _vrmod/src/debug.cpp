// Debug automation: commands written to twfcvr_cmd.txt (next to the DLL) drive a virtual gamepad.
// Lines: "press <A|B|X|Y|START|BACK|LB|RB|LS|RS|UP|DOWN|LEFT|RIGHT|LT|RT> <ms>", "stick <LX|LY|RX|RY> <-1..1> <ms>", "wait <ms>",
// "pad <LX> <LY> <RX> <RY> <LT 0..1> <RT 0..1> <ms>"
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "sdk.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <vector>
#include <intrin.h>
#include "MinHook.h"
#include <tlhelp32.h>
#include <string>
#include <algorithm>
#include <deque>

static std::mutex g_dbgMutex;
static XINPUT_GAMEPAD g_dbgPad;
static bool g_dbgActive;

// ---- Lightweight QPC per-phase frame-time profiler (zero cost when off; debug `perflog <sec> [csv]`) ----
volatile long g_perfActive = 0;
struct PerfFrameRow {
    double timeS;
    double totalMs;
    double phaseMs[kPerfCount];
};
static std::mutex g_perfMutex;
static std::vector<PerfFrameRow> g_perfRows;
static double g_perfAccumUs[kPerfCount];
static LARGE_INTEGER g_perfFreq, g_perfStart, g_perfLastFrame;
static double g_perfDurS = 0.0;
static std::string g_perfCsvPath;

static void PerfFlushLocked()
{
    g_perfActive = 0;
    if (g_perfRows.empty()) {
        Log("perf: finished (0 frames recorded)");
        return;
    }
    static const char* const kNames[kPerfCount] = {
        "view", "weapons", "pull_gren", "ui", "gfx", "body", "eye0", "eye1", "xr_wait", "xr_end"
    };
    FILE* f = fopen(g_perfCsvPath.c_str(), "w");
    if (f) {
        fprintf(f, "frame,time_s,total_ms,view_ms,weapons_ms,pull_gren_ms,ui_ms,gfx_ms,body_ms,eye0_ms,eye1_ms,xr_wait_ms,xr_end_ms,hitch\n");
        for (size_t i = 0; i < g_perfRows.size(); ++i) {
            const auto& r = g_perfRows[i];
            fprintf(f, "%zu,%.4f,%.3f", i, r.timeS, r.totalMs);
            for (int p = 0; p < kPerfCount; ++p) fprintf(f, ",%.3f", r.phaseMs[p]);
            fprintf(f, ",%d\n", r.totalMs > 11.11 ? 1 : 0);
        }
        fclose(f);
    }
    std::vector<double> totals;
    totals.reserve(g_perfRows.size());
    double sumTot = 0.0, maxTot = 0.0;
    int hitches11 = 0, hitches16 = 0;
    double pSum[kPerfCount] = {}, pMax[kPerfCount] = {};
    for (const auto& r : g_perfRows) {
        if (r.totalMs > 0.0) {
            totals.push_back(r.totalMs);
            sumTot += r.totalMs;
            if (r.totalMs > maxTot) maxTot = r.totalMs;
            if (r.totalMs > 11.11) hitches11++;
            if (r.totalMs > 16.67) hitches16++;
        }
        for (int p = 0; p < kPerfCount; ++p) {
            pSum[p] += r.phaseMs[p];
            if (r.phaseMs[p] > pMax[p]) pMax[p] = r.phaseMs[p];
        }
    }
    std::sort(totals.begin(), totals.end());
    auto pct = [&](double q) -> double {
        if (totals.empty()) return 0.0;
        return totals[(size_t)(q * (double)(totals.size() - 1))];
    };
    double avgTot = totals.empty() ? 0.0 : sumTot / (double)totals.size();
    Log("perf: %zu frames -> %s | avg %.2f ms, p50 %.2f, p95 %.2f, p99 %.2f, max %.2f ms | >11.1ms: %d, >16.7ms: %d",
        g_perfRows.size(), g_perfCsvPath.c_str(), avgTot, pct(0.50), pct(0.95), pct(0.99), maxTot, hitches11, hitches16);
    char buf[512] = "";
    int len = 0;
    const double nf = (double)g_perfRows.size();
    for (int p = 0; p < kPerfCount; ++p)
        len += sprintf_s(buf + len, sizeof buf - len, "%s%s=%.2f(max %.2f)", p ? ", " : "", kNames[p], pSum[p] / nf, pMax[p]);
    Log("perf: phases avg(max) ms: %s", buf);
    g_perfRows.clear();
}

void PerfBegin(float seconds, const char* csvPath)
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (seconds <= 0.0f) {
        if (g_perfActive) PerfFlushLocked();
        return;
    }
    QueryPerformanceFrequency(&g_perfFreq);
    QueryPerformanceCounter(&g_perfStart);
    g_perfLastFrame.QuadPart = 0;
    memset(g_perfAccumUs, 0, sizeof g_perfAccumUs);
    g_perfRows.clear();
    g_perfRows.reserve((size_t)(seconds * 150.0f) + 64);
    g_perfDurS = (double)seconds;
    if (csvPath && *csvPath) {
        g_perfCsvPath = csvPath;
    } else {
        std::wstring wp = ModDir() + L"twfcvr_perf.csv";
        char mb[MAX_PATH * 2] = {};
        WideCharToMultiByte(CP_ACP, 0, wp.c_str(), -1, mb, (int)sizeof(mb), nullptr, nullptr);
        g_perfCsvPath = mb;
    }
    g_perfActive = 1;
    Log("perf: recording %.1f s -> %s", seconds, g_perfCsvPath.c_str());
}

void PerfAddUs(PerfPhase phase, double us)
{
    if (!g_perfActive || phase < 0 || phase >= kPerfCount) return;
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (!g_perfActive) return;
    g_perfAccumUs[phase] += us;
}

void PerfEndFrame()
{
    if (!g_perfActive) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (!g_perfActive || !g_perfFreq.QuadPart) return;
    double elapsedS = (now.QuadPart - g_perfStart.QuadPart) / (double)g_perfFreq.QuadPart;
    double totMs = g_perfLastFrame.QuadPart ? (now.QuadPart - g_perfLastFrame.QuadPart) * 1000.0 / (double)g_perfFreq.QuadPart : 0.0;
    g_perfLastFrame = now;
    PerfFrameRow row = {};
    row.timeS = elapsedS;
    row.totalMs = totMs;
    for (int p = 0; p < kPerfCount; ++p) {
        row.phaseMs[p] = g_perfAccumUs[p] * 0.001;
        g_perfAccumUs[p] = 0.0;
    }
    g_perfRows.push_back(row);
    if (elapsedS >= g_perfDurS) PerfFlushLocked();
}

// ---- Engine inspection, stereoaudit, probe hooks, and game-thread test queue ----
static uintptr_t ParseAddr(const char* s)
{
    if (!s) return 0;
    if (!_strnicmp(s, "exe+", 4)) return (uintptr_t)GetModuleHandleW(nullptr) + (uintptr_t)strtoul(s + 4, nullptr, 16);
    if (!_strnicmp(s, "0x", 2)) s += 2;
    return (uintptr_t)strtoul(s, nullptr, 16);
}

static bool DbgSubCI(const char* hay, const char* needle)
{
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p) if (!_strnicmp(p, needle, nl)) return true;
    return false;
}

static void StereoAuditDump()
{
    uintptr_t lpCls = FindObject("Engine.LocalPlayer");
    int ppChainOff = PropOffset("Engine.LocalPlayer.PlayerPostProcess");
    int curPPOff = PropOffset("Engine.LocalPlayer.CurrentPPInfo");
    int ovPPOff = PropOffset("Engine.LocalPlayer.bOverridePostProcessSettings");
    int mbOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableMotionBlur");
    int mbAmtOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.MotionBlur_Amount");
    int dofOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableDOF");
    int bloomOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableBloom");
    int effArrOff = PropOffset("Engine.PostProcessChain.Effects");
    uint32_t showMask = 0;
    int showOff = PropOffset("Engine.PostProcessEffect.bShowInGame", &showMask);
    Log("stereoaudit: LP.PlayerPostProcess +%X, CurrentPPInfo +%X, bOverride +%X | PPSettings mbOn +%X mbAmt +%X dof +%X bloom +%X | Chain.Effects +%X bShow +%X/%X",
        ppChainOff, curPPOff, ovPPOff, mbOnOff, mbAmtOff, dofOnOff, bloomOnOff, effArrOff, showOff, showMask);
    if (!lpCls || ppChainOff < 0) return;
    for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsA(o, lpCls)) continue;
        char on[128] = "";
        ObjName(o, on, sizeof on);
        if (!strncmp(on, "Default__", 9)) continue;
        uintptr_t chain = ReadU32(o + ppChainOff);
        char cn[160] = "-";
        if (chain) ObjPath(chain, cn, sizeof cn);
        Log("stereoaudit: LocalPlayer %08X (%s) chain=%08X (%s)", (unsigned)o, on, (unsigned)chain, cn);
        if (chain && effArrOff >= 0) {
            uint32_t data = ReadU32(chain + effArrOff), cnt = ReadU32(chain + effArrOff + 4);
            for (uint32_t k = 0; k < cnt && k < 24 && data; ++k) {
                uintptr_t e = ReadU32(data + k * 4);
                if (!e) continue;
                char en[160] = "", ec[64] = "";
                ObjPath(e, en, sizeof en);
                ObjName(ObjClass(e), ec, sizeof ec);
                int sh = (showOff >= 0 && showMask) ? ((ReadU32(e + showOff) & showMask) ? 1 : 0) : -1;
                Log("stereoaudit:   effect[%u] %s (%s) bShowInGame=%d", k, en, ec, sh);
            }
        }
    }
}

static void NearActors(float radiusM, const char* filter, int maxOut)
{
    uintptr_t pawn = (uintptr_t)IKPawn();
    if (!pawn) {
        void* pc = GamePlayerController();
        if (pc) pawn = ReadU32((uintptr_t)pc + 0x1C8);
    }
    Vec3f origin = {};
    if (!pawn || !ReadActorLocation((void*)pawn, origin)) {
        Log("near: no player pawn");
        return;
    }
    bool includeStatic = filter && filter[0] == '*';
    const char* fstr = includeStatic ? filter + 1 : (filter ? filter : "");
    float maxUU = (radiusM > 0 ? radiusM : 30.0f) * g_cfg.worldScale;
    float maxSq = maxUU * maxUU;

    uintptr_t world = ReadU32(0x12B10A9C);
    if (!world) { Log("near: no GWorld"); return; }
    uintptr_t levelsData = ReadU32(world + 0x34);
    uint32_t levelNum = ReadU32(world + 0x38);
    struct Entry { float d; uintptr_t a; Vec3f loc; char cls[64]; char name[96]; };
    std::vector<Entry> found;
    for (uint32_t li = 0; li < levelNum && li < 64 && levelsData; ++li) {
        uintptr_t lv = ReadU32(levelsData + li * 4);
        if (!lv) continue;
        uintptr_t actData = ReadU32(lv + 0x28);
        uint32_t actNum = ReadU32(lv + 0x2C);
        for (uint32_t ai = 0; ai < actNum && ai < 25000 && actData; ++ai) {
            uintptr_t a = ReadU32(actData + ai * 4);
            if (!a || a == pawn || !IsLiveObject(a)) continue;
            if (!includeStatic && (ReadU32(a + 0x78) & 1u)) continue;   // skip bStatic unless *
            Vec3f loc = {};
            if (!ReadMem(a + 0xD8, &loc, sizeof loc)) continue;
            float dx = loc.x - origin.x, dy = loc.y - origin.y, dz = loc.z - origin.z;
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > maxSq) continue;
            Entry e = {};
            e.d = sqrtf(d2);
            e.a = a;
            e.loc = loc;
            ObjName(ObjClass(a), e.cls, sizeof e.cls);
            ObjName(a, e.name, sizeof e.name);
            if (fstr[0] && !DbgSubCI(e.cls, fstr) && !DbgSubCI(e.name, fstr)) continue;
            found.push_back(e);
        }
    }
    std::sort(found.begin(), found.end(), [](const Entry& x, const Entry& y) { return x.d < y.d; });
    Log("near: %zu actor(s) within %.1f m of pawn %08X (%.0f %.0f %.0f):",
        found.size(), radiusM > 0 ? radiusM : 30.0f, (unsigned)pawn, origin.x, origin.y, origin.z);
    for (size_t i = 0; i < found.size() && (int)i < maxOut; ++i) {
        const auto& e = found[i];
        Log("  %5.1f m  %08X  %-28s  %s  (%.0f %.0f %.0f)", e.d / g_cfg.worldScale, (unsigned)e.a, e.cls, e.name, e.loc.x, e.loc.y, e.loc.z);
    }
}

static void ListObjs(const char* clsName, int maxOut)
{
    uintptr_t cls = FindObject(clsName);
    if (!cls) { Log("objs: class '%s' not found", clsName); return; }
    int shown = 0, total = 0;
    for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsA(o, cls)) continue;
        total++;
        if (shown < maxOut) {
            char p[256] = "?";
            ObjPath(o, p, sizeof p);
            Log("  %08X  %s", (unsigned)o, p);
            shown++;
        }
    }
    Log("objs: %d total of %s (shown %d)", total, clsName, shown);
}

static void GrepObjs(const char* sub, int maxOut)
{
    int shown = 0, total = 0;
    for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o) continue;
        char p[256] = "";
        if (!ObjPath(o, p, sizeof p) || !DbgSubCI(p, sub)) continue;
        total++;
        if (shown < maxOut) {
            char cn[64] = "?";
            ObjName(ObjClass(o), cn, sizeof cn);
            Log("  %08X  %-24s  %s", (unsigned)o, cn, p);
            shown++;
        }
    }
    Log("grep '%s': %d matches (shown %d)", sub, total, shown);
}

static void WhatAt(uintptr_t addr, int count)
{
    if (count <= 0) count = 1;
    for (int i = 0; i < count && i < 32; ++i) {
        uintptr_t a = count == 1 ? addr : ReadU32(addr + i * 4);
        if (IsLiveObject(a)) {
            char cn[64] = "?", p[256] = "?";
            ObjName(ObjClass(a), cn, sizeof cn);
            ObjPath(a, p, sizeof p);
            Log("what +%02X -> %08X [%s] %s", i * 4, (unsigned)a, cn, p);
        } else {
            Log("what +%02X -> %08X (not live UObject)", i * 4, (unsigned)a);
        }
    }
}

static void StateDump()
{
    uintptr_t pc = (uintptr_t)GamePlayerController();
    uintptr_t pawn = (uintptr_t)IKPawn();
    if (!pawn && pc) pawn = ReadU32(pc + 0x1C8);
    char pcP[160] = "-", pawnP[160] = "-", pawnC[64] = "-";
    if (pc) ObjPath(pc, pcP, sizeof pcP);
    if (pawn) { ObjPath(pawn, pawnP, sizeof pawnP); ObjName(ObjClass(pawn), pawnC, sizeof pawnC); }
    Vec3f loc = {};
    int rot[3] = {};
    float hp = 0;
    if (pawn) {
        ReadActorLocation((void*)pawn, loc);
        ReadActorRotation((void*)pawn, rot);
        int oHp = PropOffset("Engine.Pawn.Health");
        if (oHp < 0) oHp = 0x35C;
        ReadMem(pawn + oHp, &hp, 4);
    }
    Log("state: ready=%d objs=%u PC=%08X (%s) Pawn=%08X [%s] (%s) pos=(%.1f %.1f %.1f) yaw=%.1f hp=%.1f netMode=%d",
        EngineReady() ? 1 : 0, ObjCount(), (unsigned)pc, pcP, (unsigned)pawn, pawnC, pawnP,
        loc.x, loc.y, loc.z, rot[1] * 360.0f / 65536.0f, hp,
        pawn ? EngineWorldNetMode(pawn) : (pc ? EngineWorldNetMode(pc) : 0));
}

// ---- Runtime __thiscall function probe hooks (`probe <hex> <nargs 0..4> [calls]`, `probes`, `unprobe`) ----
struct ProbeSlot { void* at; void* orig; int nargs; volatile long left; volatile long hits; };
static ProbeSlot g_probe[4];

static void ProbeLog(int s, uintptr_t ecx, const uintptr_t* a, int n, uintptr_t ret)
{
    InterlockedIncrement(&g_probe[s].hits);
    if (InterlockedDecrement(&g_probe[s].left) < 0) return;
    char cb[128] = "";
    if (IsLiveObject(ecx)) ObjName(ecx, cb, sizeof cb);
    char ab[256] = "";
    int len = 0;
    for (int i = 0; i < n; ++i) {
        char on[64] = "";
        if (IsLiveObject(a[i])) ObjName(a[i], on, sizeof on);
        len += sprintf_s(ab + len, sizeof ab - len, " a%d=%08X%s%s", i, (unsigned)a[i], on[0] ? ":" : "", on);
    }
    Log("probe[%d] %p this=%08X(%s)%s -> %08X", s, g_probe[s].at, (unsigned)ecx, cb, ab, (unsigned)ret);
}

typedef uintptr_t(__thiscall* PFn0)(uintptr_t);
typedef uintptr_t(__thiscall* PFn1)(uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* PFn2)(uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* PFn3)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* PFn4)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
template <int S> uintptr_t __fastcall PH0(uintptr_t c, uintptr_t) { uintptr_t r = ((PFn0)g_probe[S].orig)(c); ProbeLog(S, c, nullptr, 0, r); return r; }
template <int S> uintptr_t __fastcall PH1(uintptr_t c, uintptr_t, uintptr_t a1) { uintptr_t r = ((PFn1)g_probe[S].orig)(c, a1); uintptr_t a[] = { a1 }; ProbeLog(S, c, a, 1, r); return r; }
template <int S> uintptr_t __fastcall PH2(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2) { uintptr_t r = ((PFn2)g_probe[S].orig)(c, a1, a2); uintptr_t a[] = { a1, a2 }; ProbeLog(S, c, a, 2, r); return r; }
template <int S> uintptr_t __fastcall PH3(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2, uintptr_t a3) { uintptr_t r = ((PFn3)g_probe[S].orig)(c, a1, a2, a3); uintptr_t a[] = { a1, a2, a3 }; ProbeLog(S, c, a, 3, r); return r; }
template <int S> uintptr_t __fastcall PH4(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) { uintptr_t r = ((PFn4)g_probe[S].orig)(c, a1, a2, a3, a4); uintptr_t a[] = { a1, a2, a3, a4 }; ProbeLog(S, c, a, 4, r); return r; }
template <int S> static void* ProbeHookFn(int n) { void* h[] = { (void*)PH0<S>, (void*)PH1<S>, (void*)PH2<S>, (void*)PH3<S>, (void*)PH4<S> }; return h[n]; }

static void ProbeSet(uintptr_t at, int n, int calls)
{
    if (n < 0 || n > 4 || at < 0x10901000 || at >= 0x11948000) {
        Log("probe: %08X / %d args invalid (must be TWFC.exe .text, 0..4 args)", (unsigned)at, n);
        return;
    }
    for (int s = 0; s < 4; ++s) {
        if (g_probe[s].at == (void*)at) { g_probe[s].left = calls; Log("probe[%d]: %08X re-armed (%d calls)", s, (unsigned)at, calls); return; }
    }
    for (int s = 0; s < 4; ++s) {
        if (g_probe[s].at) continue;
        void* hk = s == 0 ? ProbeHookFn<0>(n) : s == 1 ? ProbeHookFn<1>(n) : s == 2 ? ProbeHookFn<2>(n) : ProbeHookFn<3>(n);
        g_probe[s] = { nullptr, nullptr, n, calls, 0 };
        if (MH_CreateHook((void*)at, hk, &g_probe[s].orig) != MH_OK || MH_EnableHook((void*)at) != MH_OK) {
            Log("probe: hooking %08X FAILED", (unsigned)at);
            return;
        }
        g_probe[s].at = (void*)at;
        Log("probe[%d]: %08X hooked (%d args, %d calls)", s, (unsigned)at, n, calls);
        return;
    }
    Log("probe: all 4 slots in use (run unprobe)");
}

static void ProbeList()
{
    int active = 0;
    for (int s = 0; s < 4; ++s) {
        if (!g_probe[s].at) continue;
        active++;
        Log("probes: [%d] %p nargs=%d hits=%ld left=%ld", s, g_probe[s].at, g_probe[s].nargs, g_probe[s].hits, g_probe[s].left);
    }
    if (!active) Log("probes: none active");
}

static void ProbeOffAll()
{
    for (auto& p : g_probe) if (p.at) { p.left = 0; MH_DisableHook(p.at); MH_RemoveHook(p.at); p = {}; }
    Log("probe: all removed");
}

// ---- Game-thread command queue (for safe UObject::ProcessEvent / PhysX / travel / collision tests) ----
static std::mutex g_gtMu;
static std::deque<std::string> g_gtQueue;

static void QueueGameThread(const char* line)
{
    std::lock_guard<std::mutex> lk(g_gtMu);
    g_gtQueue.push_back(line);
}

static void RunGameThreadCmd(const std::string& line)
{
    const char* s = line.c_str();
    char a[160] = "", b[160] = "";
    float f1 = 0, f2 = 0;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    uintptr_t pawn = (uintptr_t)IKPawn();
    if (!pawn && pc) pawn = ReadU32(pc + 0x1C8);

    if (!strncmp(s, "console ", 8) && s[8]) {
        bool ok = EngineConsoleCommand(pc, s + 8);
        Log("gt: console '%s' -> ok=%d", s + 8, ok ? 1 : 0);
    } else if (sscanf_s(s, "switchlevel %159s", a, 160u) == 1) {
        bool ok = EngineSwitchLevel(pc, a);
        Log("gt: switchlevel '%s' -> ok=%d", a, ok ? 1 : 0);
    } else if (sscanf_s(s, "servertravel %159s", a, 160u) == 1) {
        bool ok = EngineServerTravel(pc, a);
        Log("gt: servertravel '%s' -> ok=%d", a, ok ? 1 : 0);
    } else if (sscanf_s(s, "clienttravel %159s", a, 160u) == 1) {
        bool ok = EngineClientTravel(pc, a);
        Log("gt: clienttravel '%s' -> ok=%d", a, ok ? 1 : 0);
    } else if (sscanf_s(s, "call %159s %159s", a, 160u, b, 160u) == 2) {
        uintptr_t obj = !_stricmp(a, "pawn") ? pawn : !_stricmp(a, "pc") ? pc : ParseAddr(a);
        if (!IsLiveObject(obj)) obj = FindObject(a);
        uintptr_t fn = FindObject(b);
        if (!obj || !fn) { Log("gt: call failed (obj=%08X fn=%08X)", (unsigned)obj, (unsigned)fn); return; }
        uint16_t psz = EngineFuncParmsSize(fn);
        alignas(16) uint8_t parms[256] = {};
        bool ok = psz <= sizeof(parms) && EngineProcessEvent(obj, fn, parms);
        Log("gt: call %08X -> %s (%08X, parms=%u) ok=%d ret0=%08X",
            (unsigned)obj, b, (unsigned)fn, (unsigned)psz, ok ? 1 : 0, *(uint32_t*)parms);
    } else if (!strncmp(s, "inspecttd", 9)) {
        uintptr_t target = pawn;
        if (sscanf_s(s + 9, "%159s", a, 160u) == 1) target = ParseAddr(a);
        uintptr_t fnAct = FindObject("Engine.Actor.TakeDamage");
        uintptr_t fnPawn = FindObject("Engine.Pawn.TakeDamage");
        uintptr_t fnTn = FindObject("TransGame.TnPawn.TakeDamage");
        auto logFn = [](const char* tag, uintptr_t fn) {
            if (!fn) { Log("inspecttd: %s = NOT FOUND", tag); return; }
            Log("inspecttd: %s = %08X flags=%08X iNat=%u parms=0x%X funcPtr=%08X",
                tag, (unsigned)fn, ReadU32(fn + 0x54), (unsigned)(ReadU32(fn + 0x58) & 0xFFFF),
                (unsigned)EngineFuncParmsSize(fn), ReadU32(fn + 0x68));
        };
        logFn("Actor.TakeDamage", fnAct);
        logFn("Pawn.TakeDamage", fnPawn);
        logFn("TnPawn.TakeDamage", fnTn);
        if (IsLiveObject(target)) {
            char cn[64] = "?"; ObjName(ObjClass(target), cn, sizeof cn);
            uintptr_t vfsVt = ReadU32(target + 0x10);
            uintptr_t tdFn = vfsVt >= 0x10000 ? ReadU32(vfsVt + 0x104) : 0;
            Log("inspecttd: target %08X (%s) vt=%08X vfs(+0x10)=%08X TakeDamage(+0x104)=%08X",
                (unsigned)target, cn, ReadU32(target), (unsigned)vfsVt, (unsigned)tdFn);
        }
    } else if (sscanf_s(s, "takedamage %159s %f", a, 160u, &f1) == 2) {
        uintptr_t target = ParseAddr(a);
        if (!IsLiveObject(target)) { Log("gt: takedamage invalid target %s", a); return; }
        int oHp = PropOffset("Engine.Pawn.Health"); if (oHp < 0) oHp = 0x35C;
        float hp0 = 0, hp1 = 0;
        ReadMem(target + oHp, &hp0, 4);
        Vec3f loc = {};
        ReadActorLocation((void*)target, loc);
        float pos[3] = { loc.x, loc.y, loc.z }, mom[3] = { 0, 0, 100.0f };
        uintptr_t dt = FindObject("Engine.DamageType");
        bool ok = EngineTakeDamage(target, pc, pawn, 0, pos, mom, f1, dt);
        ReadMem(target + oHp, &hp1, 4);
        Log("gt: takedamage %08X dmg=%.1f ok=%d hp: %.1f -> %.1f", (unsigned)target, f1, ok ? 1 : 0, hp0, hp1);
    } else if (sscanf_s(s, "coltest %f %f", &f1, &f2) == 2) {
        if (!pawn) { Log("gt: coltest no pawn"); return; }
        int oCyl = PropOffset("Engine.Pawn.CylinderComponent");
        int oR = PropOffset("Engine.CylinderComponent.CollisionRadius");
        int oH = PropOffset("Engine.CylinderComponent.CollisionHeight");
        uintptr_t cyl = oCyl >= 0 ? ReadU32(pawn + oCyl) : 0;
        float r0 = 0, h0 = 0, r1 = 0, h1 = 0;
        if (cyl && oR >= 0 && oH >= 0) { ReadMem(cyl + oR, &r0, 4); ReadMem(cyl + oH, &h0, 4); }
        bool ok = EngineSetPawnCollisionSize(pawn, f1, f2);
        if (cyl && oR >= 0 && oH >= 0) { ReadMem(cyl + oR, &r1, 4); ReadMem(cyl + oH, &h1, 4); }
        Log("gt: coltest pawn=%08X cyl=%08X ok=%d (%.1f,%.1f) -> (%.1f,%.1f)", (unsigned)pawn, (unsigned)cyl, ok ? 1 : 0, r0, h0, r1, h1);
    } else if (!strncmp(s, "rbtest", 6)) {
        uintptr_t primCls = FindObject("Engine.PrimitiveComponent");
        int totalBodies = 0, dynBodies = 0;
        uintptr_t sampleDyn = 0;
        for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsA(o, primCls)) continue;
            uintptr_t nx = EngineRBGetBody(o);
            if (!nx) continue;
            totalBodies++;
            if (EngineRBIsDynamic(o)) {
                dynBodies++;
                if (!sampleDyn) sampleDyn = o;
            }
        }
        Log("gt: rbtest found %d PhysX NxActors (%d dynamic), sampleDyn=%08X", totalBodies, dynBodies, (unsigned)sampleDyn);
        if (sampleDyn) {
            char sp[160] = "?"; ObjPath(sampleDyn, sp, sizeof sp);
            bool w = EngineRBWake(sampleDyn);
            float dv[3] = { 0, 0, 50.0f };
            bool iv = EngineRBAddVelDelta(sampleDyn, dv);
            Log("gt: rbtest sample %s wake=%d addVelDelta=%d", sp, w ? 1 : 0, iv ? 1 : 0);
        }
    } else if (!strncmp(s, "meleetest", 9)) {
        float dmg = 65.0f;
        sscanf_s(s + 9, "%f", &dmg);
        MeleeDebugTest(dmg);
    } else if (!strncmp(s, "pullphys", 8)) {
        PullDebugPhys(s + 8);
    } else if (!strncmp(s, "texlist", 7)) {
        const char* sub = s[7] ? s + 7 : "";
        while (*sub == ' ') sub++;
        uintptr_t texCls = FindObject("Engine.Texture2D");
        int shown = 0, total = 0;
        for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || (texCls && !IsA(o, texCls))) continue;
            char nm[128] = "", path[256] = "";
            ObjName(o, nm, sizeof nm);
            if (sub[0]) {
                bool match = false;
                size_t sl = strlen(sub);
                for (const char* p = nm; *p && !match; ++p)
                    if (!_strnicmp(p, sub, sl)) match = true;
                if (!match) continue;
            }
            ++total;
            if (shown < 40) {
                ObjPath(o, path, sizeof path);
                Log("texlist: %08X %s (%s)", (unsigned)o, nm, path);
                ++shown;
            }
        }
        Log("texlist: '%s' -> %d match(es) (%d logged)", sub, total, shown);
    } else if (sscanf_s(s, "texprobe %159s %159s", a, 160u, b, 160u) >= 1) {
        uintptr_t t = FindObject(a, FindObject("Engine.Texture2D"));
        if (!t) t = FindObject(a);
        if (!t) { Log("texprobe: no Texture2D '%s'", a); return; }
        std::vector<uint32_t> rgba;
        int w = 0, h = 0;
        if (!GameTexturePixels(t, rgba, w, h) || w <= 0 || h <= 0) {
            Log("texprobe: %08X '%s' failed to read pixels", (unsigned)t, a);
            return;
        }
        int x0 = w, y0 = h, x1 = -1, y1 = -1, opaque = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint32_t A = rgba[(size_t)y * w + x] >> 24;
                if (A > 20) {
                    ++opaque;
                    if (x < x0) x0 = x; if (x > x1) x1 = x;
                    if (y < y0) y0 = y; if (y > y1) y1 = y;
                }
            }
        }
        Log("texprobe: %08X '%s' %dx%d opaque=%d bbox=(%d,%d)-(%d,%d)",
            (unsigned)t, a, w, h, opaque, x0, y0, x1, y1);
        if (b[0]) {
            const int rowBytes = ((w * 3 + 3) & ~3);
            std::vector<uint8_t> bmp((size_t)rowBytes * h, 0);
            for (int y = 0; y < h; ++y) {
                uint8_t* dp = bmp.data() + (size_t)y * rowBytes;
                for (int x = 0; x < w; ++x) {
                    uint32_t c = rgba[(size_t)y * w + x];
                    uint32_t A = c >> 24;
                    dp[x * 3 + 0] = (uint8_t)(((c >> 16 & 255) * A) / 255);
                    dp[x * 3 + 1] = (uint8_t)(((c >> 8  & 255) * A) / 255);
                    dp[x * 3 + 2] = (uint8_t)(((c       & 255) * A) / 255);
                }
            }
            FILE* f = fopen(b, "wb");
            if (f) {
                uint32_t imgSz = (uint32_t)bmp.size();
                BITMAPFILEHEADER bfh = { 0x4D42, 54u + imgSz, 0, 0, 54u };
                BITMAPINFOHEADER bih = { sizeof(BITMAPINFOHEADER), w, -h, 1, 24, BI_RGB, imgSz, 0, 0, 0, 0 };
                fwrite(&bfh, sizeof(bfh), 1, f);
                fwrite(&bih, sizeof(bih), 1, f);
                fwrite(bmp.data(), imgSz, 1, f);
                fclose(f);
                Log("texprobe: wrote %s", b);
            }
        }
    }
}

void DebugTick()
{
    std::string cmd;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(g_gtMu);
            if (g_gtQueue.empty()) return;
            cmd = std::move(g_gtQueue.front());
            g_gtQueue.pop_front();
        }
        RunGameThreadCmd(cmd);
    }
}

bool DebugGetPad(XINPUT_GAMEPAD& out)
{
    std::lock_guard<std::mutex> lock(g_dbgMutex);
    out = g_dbgPad;
    return g_dbgActive;
}

static WORD ButtonBit(const char* n)
{
    struct { const char* n; WORD b; } map[] = {
        { "A", XINPUT_GAMEPAD_A }, { "B", XINPUT_GAMEPAD_B }, { "X", XINPUT_GAMEPAD_X }, { "Y", XINPUT_GAMEPAD_Y },
        { "START", XINPUT_GAMEPAD_START }, { "BACK", XINPUT_GAMEPAD_BACK }, { "LB", XINPUT_GAMEPAD_LEFT_SHOULDER },
        { "RB", XINPUT_GAMEPAD_RIGHT_SHOULDER }, { "LS", XINPUT_GAMEPAD_LEFT_THUMB }, { "RS", XINPUT_GAMEPAD_RIGHT_THUMB },
        { "UP", XINPUT_GAMEPAD_DPAD_UP }, { "DOWN", XINPUT_GAMEPAD_DPAD_DOWN }, { "LEFT", XINPUT_GAMEPAD_DPAD_LEFT },
        { "RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT },
    };
    for (auto& m : map) if (!_stricmp(m.n, n)) return m.b;
    return 0;
}

static void SetPad(const XINPUT_GAMEPAD& p, bool active)
{
    std::lock_guard<std::mutex> lock(g_dbgMutex);
    g_dbgPad = p;
    g_dbgActive = active;
}

// ---------------------------------------------------------------------------------------------
// Hardware data breakpoints ("watch <hexaddr>", "unwatch"): logs the code that writes an address.
#include <tlhelp32.h>
static uintptr_t g_watchAddr;
static volatile long g_watchHits;
static uintptr_t g_watchSeen[32];
static volatile long g_watchSeq;

static LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 0xF))
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = e->ContextRecord;
    c->Dr6 = 0;
    uintptr_t eip = c->Eip;
    if (g_watchSeq > 0) {
        // Sequence mode: log every access in order (with the caller chain) until the budget runs out.
        g_watchSeq--;
        uintptr_t* sp = (uintptr_t*)c->Esp;
        char stack[256];
        int k = 0, len = 0;
        for (int i = 0; i < 96 && k < 6; i++) {
            uintptr_t v = sp[i];
            if (v >= 0x10901000 && v < 0x11948000) { len += sprintf_s(stack + len, sizeof(stack) - len, " %08X", (unsigned)v); k++; }
        }
        Log("seq: EIP %08X thread %lu stack:%s", (unsigned)eip, GetCurrentThreadId(), stack);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    long n = g_watchHits;
    for (long i = 0; i < n && i < 32; i++) if (g_watchSeen[i] == eip) return EXCEPTION_CONTINUE_EXECUTION;
    if (n < 32) {
        g_watchSeen[n] = eip;
        g_watchHits = n + 1;
        uintptr_t* sp = (uintptr_t*)c->Esp;
        char stack[512];
        int k = 0, len = 0;
        for (int i = 0; i < 400 && k < 40; i++) {
            uintptr_t v = sp[i];
            if (v >= 0x10901000 && v < 0x11948000) { len += sprintf_s(stack + len, sizeof(stack) - len, " %08X", (unsigned)v); k++; }
        }
        Log("watch: access by EIP %08X ecx=%08X esi=%08X edi=%08X ebx=%08X stack:%s", (unsigned)eip, c->Ecx, c->Esi, c->Edi, c->Ebx, stack);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void SetWatch(uintptr_t addr, bool readWrite = false)
{
    static PVOID veh;
    if (!veh) veh = AddVectoredExceptionHandler(1, WatchHandler);
    g_watchAddr = addr;
    g_watchHits = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = { sizeof(te) };
    int count = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = addr;
            c.Dr7 = addr ? (1 | ((readWrite ? 3 : 1) << 16) | (3 << 18)) : 0;   // L0, write or read/write, 4 bytes
            c.Dr6 = 0;
            if (SetThreadContext(t, &c)) count++;
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
    Log("watch: %08X set on %d threads", (unsigned)addr, count);
}

// "countexec <hexaddr>": counts how often a code address runs (MinHook detour there), "countlog" prints it
static void* g_countTramp;
static volatile long g_countExec;
__declspec(naked) static void CountStub()
{
    __asm {
        lock inc dword ptr [g_countExec]
        jmp dword ptr [g_countTramp]
    }
}

static void RunLine(const char* line)
{
    char cmd[32] = {}, a[32] = {};
    float v = 0, ms = 0, s[6] = {};
    XINPUT_GAMEPAD p = {};
    if (sscanf_s(line, "press %31s %f", a, (unsigned)sizeof(a), &ms) == 2) {
        if (!_stricmp(a, "LT")) p.bLeftTrigger = 255;
        else if (!_stricmp(a, "RT")) p.bRightTrigger = 255;
        else p.wButtons = ButtonBit(a);
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
        Sleep(100);
    } else if (sscanf_s(line, "stick %31s %f %f", a, (unsigned)sizeof(a), &v, &ms) == 3) {
        SHORT s = (SHORT)(v * 32767.0f);
        if (!_stricmp(a, "LX")) p.sThumbLX = s;
        else if (!_stricmp(a, "LY")) p.sThumbLY = s;
        else if (!_stricmp(a, "RX")) p.sThumbRX = s;
        else if (!_stricmp(a, "RY")) p.sThumbRY = s;
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
    } else if (sscanf_s(line, "pad %f %f %f %f %f %f %f", &s[0], &s[1], &s[2], &s[3], &s[4], &s[5], &ms) == 7) {
        // pad <LX> <LY> <RX> <RY> <LT> <RT> <ms>: sticks and triggers at once (e.g. steering while boosting)
        p.sThumbLX = (SHORT)(s[0] * 32767.0f); p.sThumbLY = (SHORT)(s[1] * 32767.0f);
        p.sThumbRX = (SHORT)(s[2] * 32767.0f); p.sThumbRY = (SHORT)(s[3] * 32767.0f);
        p.bLeftTrigger = (BYTE)(s[4] * 255.0f); p.bRightTrigger = (BYTE)(s[5] * 255.0f);
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
    } else if (sscanf_s(line, "watchcam %f", &v) == 1) {   // reads/writes of the camera cache POV, with stacks
        void* GameCameraActor();
        uint8_t* cam = (uint8_t*)GameCameraActor();
        if (cam) { g_watchSeq = 0; SetWatch((uintptr_t)(cam + 0x300 + (int)v), true); }   // v = byte offset in the POV
    } else if (sscanf_s(line, "watchseqw %31s %f", a, (unsigned)sizeof(a), &v) == 2) {   // before "watchseq": same prefix
        g_watchSeq = (long)v;
        SetWatch((uintptr_t)strtoul(a, nullptr, 16), false);
    } else if (sscanf_s(line, "watchseq %31s %f", a, (unsigned)sizeof(a), &v) == 2) {
        g_watchSeq = (long)v;
        SetWatch((uintptr_t)strtoul(a, nullptr, 16), true);
    } else if (sscanf_s(line, "dump %31s %f", a, (unsigned)sizeof(a), &v) == 2) {   // dump <hex addr> <bytes>
        const uint8_t* base = (const uint8_t*)strtoul(a, nullptr, 16);
        __try {
            for (int o = 0; o < (int)v; o += 16) {
                const uint32_t* d = (const uint32_t*)(base + o);
                Log("dump %p+%03X: %08X %08X %08X %08X | %g %g %g %g", base, o, d[0], d[1], d[2], d[3],
                    *(const float*)&d[0], *(const float*)&d[1], *(const float*)&d[2], *(const float*)&d[3]);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { Log("dump: bad address"); }
    } else if (sscanf_s(line, "pokef %31s %f", a, (unsigned)sizeof(a), &v) == 2) {   // pokef <hex addr> <float>
        __try { *(float*)strtoul(a, nullptr, 16) = v; Log("debug: pokef %s = %g", a, v); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("debug: pokef: bad address"); }
    } else if (sscanf_s(line, "objscan %31s %f", a, (unsigned)sizeof(a), &v) == 2) {   // objscan <hex addr> <bytes>
        // the fields of an object that point at other objects (names from GNames, the FName at +4)
        const uint8_t* base = (const uint8_t*)strtoul(a, nullptr, 16);
        uint8_t** names = *(uint8_t***)0x12B2F0F4;
        int nameCount = *(int*)(0x12B2F0F4 + 4);
        for (int o = 0; o < (int)v; o += 4) {
            __try {
                const uint8_t* p = *(const uint8_t* const*)(base + o);
                if ((uintptr_t)p < 0x10000) continue;
                unsigned fn = *(const unsigned*)(p + 4);
                int i = (int)(fn >> 14);
                if (!names || i <= 0 || i >= nameCount || !names[i]) continue;
                Log("objscan %p+%03X -> %p %ls", base, o, p, (const wchar_t*)(names[i] + 8));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    } else if (sscanf_s(line, "watchrw %31s", a, (unsigned)sizeof(a)) == 1) {
        SetWatch((uintptr_t)strtoul(a, nullptr, 16), true);
    } else if (sscanf_s(line, "watch %31s", a, (unsigned)sizeof(a)) == 1) {
        SetWatch((uintptr_t)strtoul(a, nullptr, 16));
    } else if (!strncmp(line, "unwatch", 7)) {
        SetWatch(0);
    } else if (sscanf_s(line, "countexec %31s", a, (unsigned)sizeof(a)) == 1) {
        void* target = (void*)strtoul(a, nullptr, 16);
        g_countExec = 0;
        bool ok = MH_CreateHook(target, (void*)CountStub, &g_countTramp) == MH_OK && MH_EnableHook(target) == MH_OK;
        Log("debug: countexec %p %s", target, ok ? "installed" : "FAILED");
    } else if (!strncmp(line, "countlog", 8)) {
        Log("debug: countexec hits %ld", g_countExec);
    } else if (sscanf_s(line, "wheel %f %f", &v, &ms) == 2) {
        void VRDebugWheel(int hand, int hot);
        VRDebugWheel((int)v, (int)ms);
    } else if (sscanf_s(line, "calibok %f", &v) == 1) {
        void VRDebugCalib(int, int);
        VRDebugCalib(1, (int)v);
    } else if (!strncmp(line, "calib", 5)) {
        void VRDebugCalib(int, int);
        VRDebugCalib(0, 0);
    } else if (sscanf_s(line, "testview %f", &v) == 1) {
        extern float g_debugTestView;
        g_debugTestView = v;
    } else if (sscanf_s(line, "rightvs %f", &v) == 1) {
        extern int g_debugRightVS;
        g_debugRightVS = (int)v;
    } else if (sscanf_s(line, "eyeswap %f", &v) == 1) {
        extern int g_debugEyeSwap;
        g_debugEyeSwap = (int)v;
    } else if (sscanf_s(line, "windoweye %f", &v) == 1) {
        extern int g_debugWindowEye;
        g_debugWindowEye = (int)v;
    } else if (sscanf_s(line, "pass2frame %f", &v) == 1) {
        extern int g_debugPass2Frame;
        g_debugPass2Frame = (int)v;
    } else if (sscanf_s(line, "pairocc %f", &v) == 1) {
        extern int g_debugPairOcclusion;
        g_debugPairOcclusion = (int)v;
    } else if (sscanf_s(line, "eyebright %f", &v) == 1) {
        extern volatile long g_eyeBrightFrames;
        g_eyeBrightFrames = (long)v;
    } else if (sscanf_s(line, "skipdraw %f", &v) == 1) {
        extern int g_debugSkipDraw;
        g_debugSkipDraw = (int)v;
    } else if (sscanf_s(line, "rightyaw %f", &v) == 1) {
        extern float g_debugRightYaw;
        g_debugRightYaw = v;
    } else if (!strncmp(line, "pawns", 5)) {   // the other robots (needs a melee weapon in hand)
        MeleeDebug(1, nullptr);
    } else if (!strncmp(line, "bringpawn", 9)) {   // bringpawn <actor hex>: in front of the hand
        MeleeDebug(2, (void*)strtoul(line + 9, nullptr, 16));
    } else if (!strncmp(line, "meleetarget", 11)) {
        void* t;
        float h;
        MeleeDebugTarget(&t, &h);
        Log("debug: melee target %p health %.1f", t, h);
    } else if (sscanf_s(line, "melee %f", &v) == 1) {
        WeaponsSetMeleeHand((int)v);
    } else if (sscanf_s(line, "weapon %f", &v) == 1) {
        WeaponsSelect((int)v);
    } else if (!strncmp(line, "foregrip", 8)) {
        float f[3];
        if (IKForegrip(f)) Log("debug: foregrip right %.3f up %.3f forward %.3f m", f[0], f[1], -f[2]);
        else Log("debug: no foregrip");
    } else if (!strncmp(line, "gunstock", 8)) {   // gunstock <0|1|2> [smoothing 0..10]: the virtual stock (not saved)
        int n = g_cfg.gunstock;
        float s = g_cfg.weaponSmoothing;
        sscanf_s(line + 8, "%d %f", &n, &s);
        g_cfg.gunstock = n;
        g_cfg.weaponSmoothing = s;
        Log("debug: gunstock %d, weapon smoothing %.1f", n, s);
    } else if (!strncmp(line, "pickups", 7)) {
        PullDebug(1);
    } else if (!strncmp(line, "pullaim", 7)) {
        PullDebug(4);
    } else if (!strncmp(line, "pullflick", 9)) {
        PullDebug(5);
    } else if (!strncmp(line, "pullnear2", 9)) {   // ... and re-place the pawn when it lands
        PullDebug(3);
    } else if (!strncmp(line, "grenade ", 8)) {   // grenade grab | arm | release [vx vy vz (m/s, world)]
        void GrenadeDebugVelocity(const float v[3]);
        float gv[3];
        if (!strncmp(line + 8, "grab", 4)) GrenadeGrab(0);
        else if (!strncmp(line + 8, "arm", 3)) GrenadeArm();
        else if (!strncmp(line + 8, "release", 7)) {
            if (sscanf_s(line + 15, "%f %f %f", &gv[0], &gv[1], &gv[2]) == 3) GrenadeDebugVelocity(gv);
            GrenadeRelease();
        }
    } else if (!strncmp(line, "pullnear", 8)) {   // pullnear [actor hex]: the nearest pickup, or that one
        PullDebug(2, (void*)strtoul(line + 8, nullptr, 16));
    } else if (!strncmp(line, "weapons", 7)) {
        WeaponList wl;
        WeaponsGetList(wl);
        for (int i = 0; i < wl.count; i++) Log("debug: weapon %d %ls%s", i, wl.name[i], i == wl.current ? " (in hand)" : "");
        Log("debug: in hand '%ls'; melee hand %d held %d", wl.held, WeaponsMeleeHand(), WeaponsMeleeHeld());
    } else if (!strncmp(line, "turretdbg", 9)) {   // turretdbg 1|2|0: on a turret, log its aim once a second (2: its traces)
        extern int g_debugTurret;
        g_debugTurret = atoi(line + 9);
    } else if (!strncmp(line, "gfxget ", 7) || !strncmp(line, "gfxset ", 7) || !strncmp(line, "gfxcall ", 8) ||
               !strncmp(line, "gfxkids ", 8) || !strncmp(line, "gfxmovies", 9) || !strncmp(line, "gfxcursor", 9)) {
        GfxQueue(line);
    } else if (!strncmp(line, "vrmenu", 6)) {
        VRDebugMenu(line + 6);
    } else if (!strncmp(line, "hudsave", 7)) {   // the HUD layers of the next frame as hud_*.bmp
        extern volatile long g_hudSave;
        g_hudSave = 1;
    } else if (!strncmp(line, "gfxprobe", 8)) {   // which GFxMovieView methods the game calls (2 s)
        void GfxProbe();
        GfxProbe();
    } else if (sscanf_s(line, "god %f", &v) == 1) {   // god 1|0: the player's health kept up
        extern bool g_debugGod;
        g_debugGod = v != 0;
        Log("debug: god %d", g_debugGod);
    } else if (!strncmp(line, "turrets", 7)) {   // every mountable turret: distance and bearing
        void WeaponsDebugTurrets();
        WeaponsDebugTurrets();
    } else if (!strncmp(line, "turretfx", 8)) {
        void WeaponsDebugTurretFx();
        WeaponsDebugTurretFx();
    } else if (!strncmp(line, "armdump", 7)) {   // the right arm's bones as the game animates them (once)
        void IKArmDump();
        IKArmDump();
    } else if (!strncmp(line, "armbind", 7)) {   // armbind 1|0: the empty hand's arm model in the bind pose or as the game poses it
        void IKArmBindPose(bool on);
        IKArmBindPose(atoi(line + 7) != 0);
    } else if (!strncmp(line, "armfix", 6)) {    // armfix <turn 0 z|1 y> <fwd> <y> <z>: the empty hand's shell
        void IKArmFix(int turn, float fwd, float y, float z);
        int t = 1; float a = 0, b = 0, c = 0;
        sscanf_s(line + 6, "%d %f %f %f", &t, &a, &b, &c);
        IKArmFix(t, a, b, c);
    } else if (!strncmp(line, "putaway", 7)) {   // putaway 1|0: the right hand empty (the gun put away) or back
        void VRDebugPutAway(int on);
        VRDebugPutAway(atoi(line + 7));
    } else if (!strncmp(line, "ability", 7)) {
        void VRDebugAbility();
        VRDebugAbility();
    } else if (!strncmp(line, "viewoffset", 10)) {
        extern float g_debugViewOffset[4];
        float o[4] = {};
        sscanf_s(line + 10, "%f %f %f %f", &o[0], &o[1], &o[2], &o[3]);
        memcpy(g_debugViewOffset, o, sizeof(o));
    } else if (sscanf_s(line, "fakehead %f %f", &v, &ms) == 2) {
        extern float g_fakeHeadYaw, g_fakeHeadPitch;
        g_fakeHeadYaw = v;
        g_fakeHeadPitch = ms;
    } else if (sscanf_s(line, "splithook %31s", a, (unsigned)sizeof(a)) == 1) {
        void GameInstallSplitHook(uintptr_t fn);
        GameInstallSplitHook((uintptr_t)strtoul(a, nullptr, 16));
    } else if (sscanf_s(line, "splitwait %f", &v) == 1) {
        extern int g_splitWait;
        g_splitWait = (int)v;
    } else if (sscanf_s(line, "splittest %f", &v) == 1) {
        extern int g_splitTest;
        g_splitTest = (int)v;
    } else if (sscanf_s(line, "markcam %f", &v) == 1) {
        g_cfg.logCameraSeq = (int)v;
    } else if (sscanf_s(line, "cammode %f", &v) == 1) {
        g_cfg.cameraMode = (int)v;
    } else if (sscanf_s(line, "eyeheight %f", &v) == 1) {
        g_cfg.eyeHeight = v;
    } else if (sscanf_s(line, "d3dtrace %f", &v) == 1) {
        extern volatile long g_traceFrames;
        g_traceFrames = (long)v;
    } else if (sscanf_s(line, "hudflush %f", &v) == 1) {
        extern int g_hudFlush;
        g_hudFlush = (int)v;
    } else if (sscanf_s(line, "fakehand %f", &v) == 1) {
        extern float g_fakeHandYaw, g_fakeHandPitch;
        g_fakeHandYaw = v;
        g_fakeHandPitch = 0;
        sscanf_s(line, "fakehand %f %f", &v, &g_fakeHandPitch);
    } else if (sscanf_s(line, "probeyaw %f", &v) == 1) {
        extern int g_probeYaw;
        g_probeYaw = (int)v;
    } else if (!strncmp(line, "skipmovie", 9)) {
        GameMovieSkip();
    } else if (!strncmp(line, "perflog", 7)) {
        float secs = 5.0f;
        char csv[260] = "";
        sscanf_s(line + 7, "%f %259s", &secs, csv, 260u);
        PerfBegin(secs, csv[0] ? csv : nullptr);
    } else if (!strncmp(line, "stereoaudit", 11)) {
        StereoAuditDump();
    } else if (!strncmp(line, "cprops ", 7)) {
        char clsN[128] = "", filt[128] = "";
        int np = sscanf_s(line + 7, "%127s %127s", clsN, 128u, filt, 128u);
        if (np >= 1) EngineDumpClassProps(FindObject(clsN), np >= 2 ? filt : "");
    } else if (!strncmp(line, "near", 4) && (line[4] == 0 || line[4] == ' ')) {
        float rad = 30.0f; char filt[128] = ""; int mx = 30;
        sscanf_s(line + 4, "%f %127s %d", &rad, filt, 128u, &mx);
        NearActors(rad, (!strcmp(filt, "-")) ? "" : filt, mx > 0 ? mx : 30);
    } else if (!strncmp(line, "probes", 6)) {
        ProbeList();
    } else if (!strncmp(line, "probe ", 6)) {
        char pa[64] = ""; int na = 0, nc = 10;
        if (sscanf_s(line + 6, "%63s %d %d", pa, 64u, &na, &nc) >= 2) ProbeSet(ParseAddr(pa), na, nc > 0 ? nc : 10);
    } else if (!strncmp(line, "unprobe", 7)) {
        ProbeOffAll();
    } else if (!strncmp(line, "find ", 5)) {
        char q[160] = "";
        if (sscanf_s(line + 5, "%159s", q, 160u) == 1) {
            uintptr_t o = FindObject(q);
            char cn[64] = "?", op[256] = "?";
            if (o) { ObjName(ObjClass(o), cn, sizeof cn); ObjPath(o, op, sizeof op); }
            Log("find: '%s' -> %08X [%s] %s", q, (unsigned)o, cn, op);
        }
    } else if (!strncmp(line, "prop ", 5)) {
        char q[160] = "";
        if (sscanf_s(line + 5, "%159s", q, 160u) == 1) {
            uint32_t m = 0;
            int off = PropOffset(q, &m);
            Log("prop: '%s' -> +0x%X (mask=0x%X)", q, off, m);
        }
    } else if (!strncmp(line, "objs ", 5)) {
        char q[128] = ""; int mx = 30;
        if (sscanf_s(line + 5, "%127s %d", q, 128u, &mx) >= 1) ListObjs(q, mx > 0 ? mx : 30);
    } else if (!strncmp(line, "grep ", 5)) {
        char q[128] = ""; int mx = 40;
        if (sscanf_s(line + 5, "%127s %d", q, 128u, &mx) >= 1) GrepObjs(q, mx > 0 ? mx : 40);
    } else if (!strncmp(line, "what ", 5)) {
        char pa[64] = ""; int cnt = 1;
        if (sscanf_s(line + 5, "%63s %d", pa, 64u, &cnt) >= 1) WhatAt(ParseAddr(pa), cnt);
    } else if (!strncmp(line, "state", 5) || !strncmp(line, "pos", 3)) {
        StateDump();
    } else if (!strncmp(line, "mp ", 3) || !strcmp(line, "mp")) {
        NetHandleCommand(line[2] ? line + 3 : "status");
    } else if (!strncmp(line, "boss ", 5) || !strcmp(line, "boss")) {
        BossModeDebugCommand(line[4] ? line + 5 : "status");
    } else if (!strncmp(line, "sdk ", 4) || !strcmp(line, "sdk")) {
        SdkCommand(line[3] ? line + 4 : "status");
    } else if (!strncmp(line, "net ", 4) || !strcmp(line, "net")) {
        NetHandleCommand(line[3] ? line + 4 : "status");
    } else if (!strncmp(line, "physloc ", 8) || !strcmp(line, "physloc")) {
        CameraDebugPhysLoc(line[7] ? line + 8 : "status");
    } else if (!strncmp(line, "walldbg ", 8)) {
        CameraWallDebug(atoi(line + 8));
    } else if (!strcmp(line, "bones")) {
        IKDebugBones();
    } else if (!strncmp(line, "legdbg", 6)) {
        int nf = 12;
        sscanf_s(line + 6, "%d", &nf);
        IKDebugLegs(nf);
    } else if (!strncmp(line, "cutscenemode ", 13)) {
        VRDebugCutsceneMode(atoi(line + 13));
    } else if (!strncmp(line, "cubecap ", 8)) {
        // Capture 6 exact 90-deg square faces (+X,-X,+Y,-Y,+Z,-Z) to <dir>/face_0..5.bmp for 360 menu cubemap
        char dir[MAX_PATH] = {};
        sscanf_s(line + 8, "%259s", dir, (unsigned)sizeof(dir));
        if (dir[0]) {
            Log("cubecap: starting 6-face 90-deg capture to %s", dir);
            for (int f = 0; f < 6; ++f) {
                char fp[MAX_PATH * 2] = {};
                sprintf_s(fp, "%s\\face_%d.bmp", dir, f);
                VRRequestCubemapFace(f, fp);
                Sleep(380);
            }
            CameraSetCubemapFace(-1);
            Log("cubecap: finished 6 faces in %s", dir);
        }
    } else if (!strncmp(line, "vignettest", 10)) {
        float frac = 0.75f;
        sscanf_s(line + 10, "%f", &frac);
        CameraDebugDamageFlash(frac);
    } else if (!strncmp(line, "sndtest", 7)) {
        int kind = kSndTake;
        sscanf_s(line + 7, "%d", &kind);
        VRSound(kind);
        Log("debug: sndtest kind=%d played=%ld", kind, VRSoundPlayedCount());
    } else if (!strncmp(line, "wristtest", 9)) {
        VRDebugWrist(line + 9);
    } else if (!strncmp(line, "hinttest", 8)) {
        const char* p = line + 8;
        while (*p == ' ') p++;
        HintsDebugTest(*p ? p : nullptr);
    } else if (!strncmp(line, "gfxicons", 8)) {
        GfxIconsCommand(line + 8);
    } else if (!strncmp(line, "recoiltest", 10)) {
        float mul = 1.0f;
        sscanf_s(line + 10, "%f", &mul);
        VRDebugRecoil(mul);
    } else if (!strcmp(line, "ppstatus")) {
        CameraDebugPostProcess();
    } else if (!strncmp(line, "console ", 8) || !strncmp(line, "switchlevel ", 12) ||
               !strncmp(line, "servertravel ", 13) || !strncmp(line, "clienttravel ", 13) ||
               !strncmp(line, "call ", 5) || !strncmp(line, "inspecttd", 9) ||
               !strncmp(line, "takedamage ", 11) || !strncmp(line, "coltest ", 8) ||
               !strncmp(line, "rbtest", 6) || !strncmp(line, "meleetest", 9) ||
               !strncmp(line, "pullphys", 8) || !strncmp(line, "texlist", 7) ||
               !strncmp(line, "texprobe ", 9)) {
        QueueGameThread(line);
    } else if (sscanf_s(line, "wait %f", &ms) == 1) {
        Sleep((DWORD)ms);
    } else if (sscanf_s(line, "%31s", cmd, (unsigned)sizeof(cmd)) == 1 && !_stricmp(cmd, "release")) {
        SetPad({}, false);
    }
    Log("debug: %s", line);
}

static DWORD WINAPI DebugThread(LPVOID)
{
    wchar_t cmdEnv[MAX_PATH] = {};
    DWORD nCmd = GetEnvironmentVariableW(L"TWFCVR_CMD_FILE", cmdEnv, MAX_PATH);
    std::wstring path = ModDir() + ((nCmd > 0 && nCmd < MAX_PATH && cmdEnv[0]) ? std::wstring(cmdEnv) : L"twfcvr_cmd.txt");
    for (;;) {
        Sleep(200);
        FILE* f = _wfopen(path.c_str(), L"r");
        if (!f) continue;
        std::vector<std::string> lines;
        char buf[256];
        while (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\r\n")] = 0;
            if (buf[0]) lines.push_back(buf);
        }
        fclose(f);
        _wremove(path.c_str());
        for (auto& l : lines) RunLine(l.c_str());
        SetPad({}, false);
        Log("debug: script done");
    }
}

// Without a headset (FakeHmd) nobody presses the buttons weapons.cpp asks for: press them here.
static DWORD WINAPI PressRelayThread(LPVOID)
{
    for (;;) {
        Sleep(20);
        if (VRIsRunning()) continue;
        for (int melee = 0; melee < 2; melee++) {
            if (!WeaponsWantPress(melee != 0)) continue;
            XINPUT_GAMEPAD p = {};
            p.wButtons = melee ? XINPUT_GAMEPAD_RIGHT_THUMB : XINPUT_GAMEPAD_Y;
            Log("debug: relay press %s", melee ? "RS" : "Y");
            if (melee) WeaponsStrike(1);
            SetPad(p, true);
            Sleep(100);
            SetPad({}, false);
        }
    }
}

// A crash while testing: where it happened (the game itself just closes).
// "module+offset" for an address in the process.
static const char* ModuleAt(const void* p, char* buf, size_t n)
{
    HMODULE m = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m))
        GetModuleFileNameA(m, path, MAX_PATH);
    const char* base = strrchr(path, '\\');
    sprintf_s(buf, n, "%s+%X", base ? base + 1 : path, (unsigned)((const char*)p - (const char*)m));
    return buf;
}

// The game is 32-bit (4 GB with the large-address flag): what of its address space is used and the largest free block.
void LogMemory(const char* when)
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    GlobalMemoryStatusEx(&ms);
    SIZE_T largest = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (const char* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);) {
        if (mbi.State == MEM_FREE && mbi.RegionSize > largest) largest = mbi.RegionSize;
        const char* next = (const char*)mbi.BaseAddress + mbi.RegionSize;
        if (next <= p) break;
        p = next;
    }
    Log("mem: %s: %u of %u MB of the address space in use, the largest free block %u MB", when,
        (unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20), (unsigned)(ms.ullTotalVirtual >> 20),
        (unsigned)(largest >> 20));
}

static void LogException(const char* what, EXCEPTION_POINTERS* e)
{
    CONTEXT* c = e->ContextRecord;
    uintptr_t* sp = (uintptr_t*)c->Esp;
    char stack[512];
    int len = 0, k = 0;
    __try {
        for (int i = 0; i < 400 && k < 24; i++)
            if (sp[i] >= 0x10901000 && sp[i] < 0x11948000) { len += sprintf_s(stack + len, sizeof(stack) - len, " %08X", (unsigned)sp[i]); k++; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    stack[len] = 0;
    char at[MAX_PATH + 16];
    Log("%s: code %08X at %s (EIP %08X, addr %08X, thread %lu) eax=%08X ecx=%08X edx=%08X esi=%08X edi=%08X stack:%s",
        what, (unsigned)e->ExceptionRecord->ExceptionCode, ModuleAt((void*)c->Eip, at, sizeof(at)), (unsigned)c->Eip,
        (unsigned)(e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0),
        GetCurrentThreadId(), c->Eax, c->Ecx, c->Edx, c->Esi, c->Edi, stack);
}

static LONG WINAPI CrashLogger(EXCEPTION_POINTERS* e)
{
    LogException("CRASH", e);
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Always on: why the game ended, when it ends by itself ----
// The engine catches a crash itself and quits without a Windows report or a dump (the headset: gone at the first 3D
// frame, the log just stops). So the first exceptions are logged as they are raised, before any handler (a game
// session raises none normally), and so is the exit with who asked for it, with the address space at each.
static LONG CALLBACK ExceptionTrace(EXCEPTION_POINTERS* e)
{
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    DWORD code = r->ExceptionCode;
    if (code == DBG_PRINTEXCEPTION_C || code == 0x4001000A || code == 0x406D1388 || code == DBG_CONTROL_C)
        return EXCEPTION_CONTINUE_SEARCH;   // (debug output, thread names)
    // each place once: the address, and the game's code above it (RaiseException is one address for every throw)
    uintptr_t key = (uintptr_t)r->ExceptionAddress;
    __try {
        const uintptr_t* sp = (const uintptr_t*)e->ContextRecord->Esp;
        for (int k = 0; k < 64; k++)
            if (sp[k] >= 0x10901000 && sp[k] < 0x11948000) { key ^= sp[k] * 31; break; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    static uintptr_t seen[12];
    static volatile long count;
    for (long i = 0; i < count && i < 12; i++)
        if (seen[i] == key) return EXCEPTION_CONTINUE_SEARCH;
    long i = InterlockedIncrement(&count) - 1;
    if (i >= 12) return EXCEPTION_CONTINUE_SEARCH;
    seen[i] = key;
    LogException("exception", e);
    LogMemory("at the exception");
    return EXCEPTION_CONTINUE_SEARCH;
}

typedef VOID(WINAPI* PFN_ExitProcess)(UINT);
typedef BOOL(WINAPI* PFN_TerminateProcess)(HANDLE, UINT);
static PFN_ExitProcess g_origExitProcess;
static PFN_TerminateProcess g_origTerminateProcess;

static void LogExit(const char* how, UINT code, void* caller)
{
    char at[MAX_PATH + 16];
    Log("exit: %s (code %u), called from %s", how, code, ModuleAt(caller, at, sizeof(at)));
    void* frames[16];
    USHORT n = CaptureStackBackTrace(1, 16, frames, nullptr);
    char stack[1024];
    int len = 0;
    stack[0] = 0;
    for (USHORT k = 0; k < n && len < (int)sizeof(stack) - (MAX_PATH + 20); k++)
        len += sprintf_s(stack + len, sizeof(stack) - len, " %s", ModuleAt(frames[k], at, sizeof(at)));
    Log("exit: stack%s", stack);
    LogMemory("at the exit");
}

static VOID WINAPI ExitProcessHook(UINT code)
{
    LogExit("the game ends its process", code, _ReturnAddress());
    g_origExitProcess(code);
}

static BOOL WINAPI TerminateProcessHook(HANDLE h, UINT code)
{
    if (h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId())
        LogExit("the process is terminated", code, _ReturnAddress());
    return g_origTerminateProcess(h, code);
}

// From DllMain.
void CrashTraceStart()
{
    AddVectoredExceptionHandler(0, ExceptionTrace);
    MH_Initialize();
    void* ep = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ExitProcess");
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    void* tp = kb ? (void*)GetProcAddress(kb, "TerminateProcess") : nullptr;
    if (!tp) tp = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "TerminateProcess");
    bool ok = ep && MH_CreateHook(ep, (void*)ExitProcessHook, (void**)&g_origExitProcess) == MH_OK && MH_EnableHook(ep) == MH_OK;
    bool ok2 = tp && MH_CreateHook(tp, (void*)TerminateProcessHook, (void**)&g_origTerminateProcess) == MH_OK &&
               MH_EnableHook(tp) == MH_OK;
    if (!ok || !ok2) Log("debug: exit hooks %d %d", ok, ok2);
}

void DebugStart()
{
    SetUnhandledExceptionFilter(CrashLogger);
    CloseHandle(CreateThread(nullptr, 0, DebugThread, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, PressRelayThread, nullptr, 0, nullptr));
}

// ---- The Steam version, started from BinariesVR ----
// Steam starts a game with SteamAppId / SteamGameId in its environment; the DRM wrapper (SteamStub) and steam_api look
// for them (and steam_appid.txt) to see whether the game came from Steam. Without them the copy can be refused
// ("Application load error 3:0000065432") or handed back to Steam, which starts its own exe - the flat game in
// Binaries\ (issue #1: the VR copy then sat ~60 s without a window and ended with code 1). So they are set here,
// before the wrapper runs. And if the game's window does not come, the log says where its main thread waits and
// which other TWFC.exe runs.

static DWORD g_mainThread;

static bool IsSteamCopy(const std::wstring& dir)
{
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS32*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (!memcmp(s->Name, ".bind", 6)) return true;
    return GetFileAttributesW((dir + L"steam_api.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesW((dir + L"Steam.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesW((dir + L"steam_appid.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Other processes: the exe name of the parent, every TWFC.exe / steam.exe.
static void LogProcesses(bool parent)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe = { sizeof(pe) };
    DWORD me = GetCurrentProcessId(), parentId = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (pe.th32ProcessID == me) parentId = pe.th32ParentProcessID;
    bool steam = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (parent && pe.th32ProcessID == parentId) Log("steam: started by %ls (pid %lu)", pe.szExeFile, parentId);
        if (!_wcsicmp(pe.szExeFile, L"steam.exe")) steam = true;
        if (pe.th32ProcessID != me && !_wcsicmp(pe.szExeFile, L"TWFC.exe")) {
            wchar_t path[MAX_PATH] = L"?";
            DWORD n = MAX_PATH;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (h) { QueryFullProcessImageNameW(h, 0, path, &n); CloseHandle(h); }
            Log("steam: another TWFC.exe runs (pid %lu): %ls", pe.th32ProcessID, path);
        }
    }
    CloseHandle(snap);
    if (!steam) Log("steam: WARNING Steam is not running - start Steam first (the Steam version needs it)");
}

static BOOL CALLBACK FindGameWindow(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    wchar_t cls[64];
    if (pid == GetCurrentProcessId() && GetClassNameW(w, cls, 64) && wcsstr(cls, L"Unreal")) { *(HWND*)out = w; return FALSE; }
    return TRUE;
}

static void LogMainThread()
{
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_mainThread);
    if (!t) return;
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    char line[1024], at[MAX_PATH + 16];
    int len = 0;
    line[0] = 0;
    // (copied while it is suspended, looked up after: it may hold the loader lock that GetModuleHandleEx takes)
    static uintptr_t stack[2048];
    int n = 0;
    bool got = false;
    if (SuspendThread(t) != (DWORD)-1) {
        got = GetThreadContext(t, &c) != 0;
        if (got) {
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((void*)c.Esp, &mbi, sizeof(mbi))) {
                size_t room = ((uintptr_t)mbi.BaseAddress + mbi.RegionSize - c.Esp) / sizeof(uintptr_t);
                n = (int)std::min<size_t>(room, 2048);
                memcpy(stack, (void*)c.Esp, n * sizeof(uintptr_t));
            }
        }
        ResumeThread(t);
    }
    CloseHandle(t);
    if (!got) return;
    len = sprintf_s(line, "at %s, stack:", ModuleAt((void*)c.Eip, at, sizeof(at)));
    for (int i = 0, k = 0; i < n && k < 14 && len < (int)sizeof(line) - (MAX_PATH + 20); i++) {
        HMODULE m = nullptr;
        if (stack[i] > 0x10000 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)stack[i], &m) && m != (HMODULE)stack[i]) {
            len += sprintf_s(line + len, sizeof(line) - len, " %s", ModuleAt((void*)stack[i], at, sizeof(at)));
            k++;
        }
    }
    Log("steam: the game's main thread %s", line);
}

static DWORD WINAPI StartupWatch(LPVOID)
{
    for (int s = 1; s <= 60; s++) {
        Sleep(1000);
        HWND w = nullptr;
        EnumWindows(FindGameWindow, (LPARAM)&w);
        if (w) return 0;
        if (s == 20 || s == 45) {
            Log("steam: no game window %d s after the start", s);
            LogMainThread();
            LogProcesses(false);
        }
    }
    return 0;
}

// From DllMain (before the DRM wrapper runs).
void SteamCopyStart()
{
    g_mainThread = GetCurrentThreadId();
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    if (!IsSteamCopy(dir)) return;
    char id[32] = "42650";   // Transformers: War for Cybertron
    FILE* f = _wfopen((dir + L"steam_appid.txt").c_str(), L"rb");
    if (f) {
        char buf[32] = {};
        fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        int n = atoi(buf);
        if (n > 0) sprintf_s(id, "%d", n);
    } else Log("steam: WARNING no steam_appid.txt next to TWFC.exe - reinstall with TWFC-VR-Setup-Steam.exe");
    char cur[32];
    if (!GetEnvironmentVariableA("SteamAppId", cur, sizeof(cur))) {
        SetEnvironmentVariableA("SteamAppId", id);
        SetEnvironmentVariableA("SteamGameId", id);
        Log("steam: the Steam version - SteamAppId/SteamGameId = %s set (as Steam does when it starts a game)", id);
    } else Log("steam: the Steam version, SteamAppId %s already set", cur);
    LogProcesses(true);
    CloseHandle(CreateThread(nullptr, 0, StartupWatch, nullptr, 0, nullptr));
}
