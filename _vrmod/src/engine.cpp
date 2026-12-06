// UE3 engine reflection, ProcessEvent, TakeDamage, travel, collision & PhysX RB helpers for TWFC.exe.
// Verified on retail TWFC.exe (ImageBase 0x10900000, PE timestamp 1274231782):
//   GNames       = exe + 0x222F0F4 (0x12B2F0F4): TArray<FNameEntry*>, wide string at entry+8, FName = (idx << 14) | num
//   GObjects     = exe + 0x222F0A4 (0x12B2F0A4): TArray<UObject*>
//   g_classTab   = exe + 0x2129FD4 (0x12A29FD4): UClass*[4096], index = UObject+0x14 & 0xFFF
//   ObjArchetype = (UObject+0x14 >> 12) & 0x3FFFF (1-based index into GObjects)
//   ObjIndex     = UObject+0x18 & 0x3FFFF (1-based index into GObjects)
//   ObjOuter     = (UObject+0x24 >> 4) & 0x3FFFF (1-based index into GObjects)
//   UStruct      : SuperField +0x28, Next +0x2C, Children +0x30, PropertiesSize +0x34 (uint16)
//   UProperty    : packed +0x30 (ArrayDim &0x3FF, ElemSize >>10 &0x3FF, Offset >>20), UBoolProperty::BitMask +0x40
//   UFunction    : FunctionFlags +0x54, iNative +0x58, ParmsSize +0x5E, ReturnValueOffset +0x60, Func +0x68
//   ProcessEvent = exe + 0xDE6900 (0x116E6900): LTCG custom __stdcall (EAX = UFunction*, stack: obj, parms; ret 8)
//
// All speculative reads use ReadProcessMemory(GetCurrentProcess(), ...) rather than __try so dgVoodoo's VEH is never tripped.
#include "common.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <vector>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <string>

namespace {

// Verified TWFC.exe RVAs (ImageBase = 0x10900000)
const uintptr_t kRvaGObjects      = 0x222F0A4;   // 0x12B2F0A4
const uintptr_t kRvaGNames        = 0x222F0F4;   // 0x12B2F0F4
const uintptr_t kRvaClassTab      = 0x2129FD4;   // 0x12A29FD4
const uintptr_t kRvaProcessEvent  = 0x0DE6900;   // 0x116E6900
const uintptr_t kRvaGWorld        = 0x2210A9C;   // 0x12B10A9C
const uintptr_t kRvaFarMoveActor  = 0x0D89630;   // 0x11689630
const uintptr_t kRvaPlayCustAnim  = 0x0BFBF80;   // 0x114FBF80 (UAnimNodeSlot::PlayCustomAnim)

// Packed UObject / UStruct / UProperty / UFunction layout (verified from TWFC.exe disassembly)
const uint32_t kClassIdMask  = 0x0FFFu;          // 12-bit class id (4096 classes max)
const uint32_t kIndexMask    = 0x3FFFFu;         // 18-bit 1-based GObjects index
const int kOffName           = 0x04;
const int kOffClassArch      = 0x14;             // bits 0..11 = classId, bits 12..29 = archetype index+1
const int kOffIndex          = 0x18;             // bits 0..17 = own GObjects index+1
const int kOffOuterHi        = 0x24;             // bits 4..21 = outer GObjects index+1 (64-bit [+0x20] >> 36)
const int kOffSuper          = 0x28;             // UStruct::SuperField
const int kOffNext           = 0x2C;             // UField::Next
const int kOffChildren       = 0x30;             // UStruct::Children
const int kOffPropSize       = 0x34;             // UStruct::PropertiesSize (uint16)
const int kOffPropPacked     = 0x30;             // UProperty: bits 0..9 dim, 10..19 elemSize, 20..31 offset
const int kOffBoolMask       = 0x40;             // UBoolProperty::BitMask
const int kOffFuncFlags      = 0x54;             // UFunction::FunctionFlags
const int kOffFuncNative     = 0x58;             // UFunction::iNative (uint16)
const int kOffFuncParmsSize  = 0x5E;             // UFunction::ParmsSize (uint16)
const int kOffFuncRetOff     = 0x60;             // UFunction::ReturnValueOffset (uint16)
const int kOffFuncPtr        = 0x68;             // UFunction::Func

const float kU2PScale = 0.01f;                   // PhysX meters per Unreal unit (verified at 0x1259F93C)
const float kP2UScale = 100.0f;                  // Unreal units per PhysX meter (verified at 0x1259FBD4)

struct TArr { uintptr_t addr, data; uint32_t num, max; };

uintptr_t g_imgLo, g_imgHi, g_dataLo, g_dataHi;
TArr g_names, g_objs;
uintptr_t g_classTab;
volatile long g_ready;

bool Rd(uintptr_t addr, void* dst, size_t n)
{
    if (addr < 0x10000) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, dst, n, &got) && got == n;
}

uint32_t U32(uintptr_t addr)
{
    uint32_t v = 0;
    Rd(addr, &v, 4);
    return v;
}

bool ReadArr(uintptr_t addr, TArr& out)
{
    uint32_t v[3];
    if (!Rd(addr, v, sizeof v)) return false;
    out = { addr, v[0], v[1], v[2] };
    return true;
}

bool NameStr(uint32_t idx, char* out, int n)
{
    if (!g_names.data) return false;
    if (idx >= g_names.num) {
        TArr t;
        if (ReadArr(g_names.addr, t) && t.data >= 0x10000 && t.num > g_names.num && t.num < 2000000)
            g_names = t;
    }
    if (idx >= g_names.num) return false;
    uintptr_t e = U32(g_names.data + idx * 4);
    if (e < 0x10000) return false;
    wchar_t w[256];
    SIZE_T got = 0;
    ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(e + 8), w, sizeof w - 2, &got);
    if (got < 2) return false;
    w[got / 2] = 0;
    int i = 0;
    for (; i < n - 1 && w[i]; i++) {
        if (w[i] < 0x20 || w[i] > 0x7E) return false;
        out[i] = (char)w[i];
    }
    out[i] = 0;
    return i > 0;
}

bool IsObj(uintptr_t p)
{
    if (p < 0x10000 || (p & 3)) return false;
    uintptr_t vt = U32(p);
    return vt >= g_imgLo && vt < g_imgHi;
}

void RefreshObjs()
{
    if (!g_objs.addr) return;
    TArr t;
    if (ReadArr(g_objs.addr, t) && t.data >= 0x10000 && t.num <= t.max && t.max < 2000000)
        g_objs = t;
}

bool SubCI(const char* hay, const char* needle)
{
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p)
        if (!_strnicmp(p, needle, nl)) return true;
    return false;
}

// ---- Incremental FName & GObjects indices for <0.3 ms FindObject() ----
std::mutex g_idxMu;
std::unordered_map<std::string, uint32_t> g_nameIdx;
uint32_t g_nameIdxCount = 0;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_byFName;
uint32_t g_byFNameObjs = 0;
uintptr_t g_byFNameData = 0;

std::string LowerStr(const char* s)
{
    std::string r;
    if (!s) return r;
    r.reserve(strlen(s));
    for (; *s; ++s) r.push_back((char)tolower((unsigned char)*s));
    return r;
}

void SyncNameIndex()
{
    if (!g_names.addr) return;
    TArr t;
    if (ReadArr(g_names.addr, t) && t.data >= 0x10000 && t.num <= t.max && t.num < 2000000)
        g_names = t;
    if (!g_names.data || g_names.num <= g_nameIdxCount) return;
    std::lock_guard<std::mutex> lk(g_idxMu);
    if (g_names.num <= g_nameIdxCount) return;
    uint32_t start = g_nameIdxCount, total = g_names.num;
    char s[256];
    for (uint32_t i = start; i < total; ++i) {
        if (NameStr(i, s, sizeof s))
            g_nameIdx[LowerStr(s)] = i;
    }
    g_nameIdxCount = total;
}

void SyncObjIndex()
{
    RefreshObjs();
    if (!g_objs.data || g_objs.num == 0) return;
    std::lock_guard<std::mutex> lk(g_idxMu);
    bool rebuild = (g_byFNameData != g_objs.data || g_objs.num < g_byFNameObjs || g_byFNameObjs == 0);
    if (!rebuild && g_objs.num == g_byFNameObjs) return;
    uint32_t start = rebuild ? 0u : g_byFNameObjs;
    if (rebuild) g_byFName.clear();
    uintptr_t ptrs[512];
    for (uint32_t base = start; base < g_objs.num; ) {
        uint32_t want = std::min<uint32_t>(512u, g_objs.num - base);
        if (!Rd(g_objs.data + base * 4, ptrs, want * 4)) { base += want; continue; }
        for (uint32_t k = 0; k < want; ++k) {
            uintptr_t o = ptrs[k];
            if (!IsObj(o)) continue;
            uint32_t fn = U32(o + kOffName);
            uint32_t ni = fn >> 14;
            if (ni > 0 && ni < g_names.num)
                g_byFName[ni].push_back(base + k);
        }
        base += want;
    }
    g_byFNameData = g_objs.data;
    g_byFNameObjs = g_objs.num;
}

}   // namespace

void EngineInvalidateObjIndex()
{
    std::lock_guard<std::mutex> lk(g_idxMu);
    g_byFNameObjs = 0;
    g_byFNameData = 0;
}

namespace {

bool LookupNameIndex(const char* name, uint32_t& outIdx)
{
    if (!name || !*name) return false;
    SyncNameIndex();
    std::string key = LowerStr(name);
    std::lock_guard<std::mutex> lk(g_idxMu);
    auto it = g_nameIdx.find(key);
    if (it != g_nameIdx.end()) { outIdx = it->second; return true; }
    return false;
}

// ---- Startup table verification & fallback scanning ----
bool VerifyNamesAt(uintptr_t addr)
{
    TArr t;
    if (!ReadArr(addr, t) || t.data < 0x10000 || t.num < 200 || t.num > t.max || t.max > 2000000) return false;
    g_names = t;
    char s0[64] = "", s1[64] = "";
    if (!NameStr(0, s0, sizeof s0) || _stricmp(s0, "None") != 0) { g_names = {}; return false; }
    int ok = 0;
    for (uint32_t i = 1; i < 16 && i < t.num; ++i)
        if (NameStr(i, s1, sizeof s1)) ok++;
    if (ok < 4) { g_names = {}; return false; }
    Log("engine: GNames at exe+%X (%u/%u entries, data %08X)", (unsigned)(addr - g_imgLo), t.num, t.max, (unsigned)t.data);
    return true;
}

bool FindNames()
{
    if (VerifyNamesAt(g_imgLo + kRvaGNames)) return true;
    for (uintptr_t a = g_dataLo; a + 12 <= g_dataHi; a += 4)
        if (VerifyNamesAt(a)) return true;
    return false;
}

bool VerifyObjectsAt(uintptr_t addr)
{
    TArr t;
    if (!ReadArr(addr, t) || t.data < 0x10000 || t.num < 500 || t.num > t.max || t.max > 2000000) return false;
    uintptr_t sample[64];
    if (!Rd(t.data, sample, sizeof sample)) return false;
    int valid = 0, idxMatch = 0;
    for (int i = 0; i < 64; ++i) {
        if (!sample[i]) continue;
        if (!IsObj(sample[i])) continue;
        valid++;
        if ((U32(sample[i] + kOffIndex) & kIndexMask) == (uint32_t)(i + 1)) idxMatch++;
    }
    if (valid < 16 || idxMatch < 12) return false;
    g_objs = t;
    Log("engine: GObjects at exe+%X (%u/%u slots, data %08X)", (unsigned)(addr - g_imgLo), t.num, t.max, (unsigned)t.data);
    return true;
}

bool FindObjects()
{
    if (VerifyObjectsAt(g_imgLo + kRvaGObjects)) return true;
    for (uintptr_t a = g_dataLo; a + 12 <= g_dataHi; a += 4)
        if (VerifyObjectsAt(a)) return true;
    return false;
}

bool FindClassTable()
{
    g_classTab = g_imgLo + kRvaClassTab;
    // Verify at least one low entry (class id 1..16) points to UClass "Class" whose own class is itself
    for (uint32_t id = 1; id < 32; ++id) {
        uintptr_t c = U32(g_classTab + id * 4);
        if (!IsObj(c)) continue;
        char n[64] = "";
        if (ObjName(c, n, sizeof n) && !strcmp(n, "Class") && ObjClass(c) == c) {
            Log("engine: g_classTab at exe+%X (Class id=%u ptr=%08X)", (unsigned)kRvaClassTab, id, (unsigned)c);
            return true;
        }
    }
    static int said;
    if (said++ % 20 == 0)
        Log("engine: g_classTab at exe+%X not populated with Class yet", (unsigned)kRvaClassTab);
    g_classTab = 0;
    return false;
}

// ---- ProcessEvent (exe + 0xDE6900) ----
// LTCG custom __stdcall: EAX = UFunction*, stack = (UObject* obj, void* parms), callee cleans 8 bytes (ret 8).
static int g_peVerified = 0;   // 0 = unchecked, 1 = ok, -1 = mismatch

static void __declspec(noinline) InvokeWfcProcessEvent(uintptr_t fnAddr, uintptr_t obj, uintptr_t func, void* parms)
{
    __asm {
        push parms
        push obj
        mov  eax, func
        call fnAddr
    }
}

static bool SehProcessEvent(uintptr_t fnAddr, uintptr_t obj, uintptr_t func, void* parms)
{
    __try {
        InvokeWfcProcessEvent(fnAddr, obj, func, parms);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool VerifyProcessEvent()
{
    if (g_peVerified != 0) return g_peVerified > 0;
    if (!g_imgLo) return false;
    uintptr_t fn = g_imgLo + kRvaProcessEvent;
    // 55 8B EC 83 EC 44 53 56 57 8B F8 (push ebp; mov ebp,esp; sub esp,44h; push ebx; push esi; push edi; mov edi,eax)
    static const uint8_t kSig[11] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44, 0x53, 0x56, 0x57, 0x8B, 0xF8 };
    uint8_t got[11] = {};
    bool ok = Rd(fn, got, sizeof got) && !memcmp(got, kSig, sizeof kSig);
    g_peVerified = ok ? 1 : -1;
    Log("engine: UObject::ProcessEvent at exe+%X (%08X) -> %s", (unsigned)kRvaProcessEvent, (unsigned)fn, ok ? "verified" : "MISMATCH");
    return ok;
}

// ---- Cached SuperField for fast IsA() ----
std::mutex g_superMu;
std::unordered_map<uintptr_t, uintptr_t> g_superCache;

uintptr_t ClassParent(uintptr_t c)
{
    if (!c) return 0;
    {
        std::lock_guard<std::mutex> lk(g_superMu);
        auto it = g_superCache.find(c);
        if (it != g_superCache.end()) return it->second;
    }
    uintptr_t sup = U32(c + kOffSuper);
    if (!IsObj(sup)) sup = 0;
    std::lock_guard<std::mutex> lk(g_superMu);
    g_superCache[c] = sup;
    return sup;
}

// ---- Cached PropOffset ----
std::mutex g_propMu;
struct PropCacheEntry { int offset; uint32_t mask; };
std::unordered_map<std::string, PropCacheEntry> g_propCache;

// ---- Dump tables on request ----
void DumpTables(const char* why)
{
    TArr t;
    if (ReadArr(g_names.addr, t)) g_names = t;
    RefreshObjs();
    bool files = g_cfg.debugDumps || !strcmp(why, "request");
    std::wstring dir = ModDir();
    if (files) {
        FILE* f = _wfopen((dir + L"twfcvr_names.txt").c_str(), L"w");
        if (f) {
            char s[256];
            for (uint32_t i = 0; i < g_names.num; ++i)
                if (NameStr(i, s, sizeof s)) fprintf(f, "%u %s\n", i, s);
            fclose(f);
        }
    }
    std::map<uintptr_t, int> classes;
    uint32_t live = 0, badIdx = 0;
    FILE* f = files ? _wfopen((dir + L"twfcvr_objects.txt").c_str(), L"w") : nullptr;
    if (f) fprintf(f, "# index address vtableRVA class path\n");
    for (uint32_t i = 0; i < g_objs.num; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o) continue;
        live++;
        if ((U32(o + kOffIndex) & kIndexMask) != ((i + 1) & kIndexMask)) badIdx++;
        uintptr_t c = ObjClass(o);
        classes[c]++;
        if (f) {
            char cn[128] = "?", path[512] = "?";
            ObjName(c, cn, sizeof cn);
            ObjPath(o, path, sizeof path);
            fprintf(f, "%u %08X %06X %s %s\n", i, (unsigned)o, (unsigned)(U32(o) - g_imgLo), cn, path);
        }
    }
    if (f) fclose(f);
    std::vector<std::pair<int, uintptr_t>> top;
    for (auto& kv : classes) top.push_back({ kv.second, kv.first });
    std::sort(top.rbegin(), top.rend());
    std::string topS;
    for (size_t i = 0; i < top.size() && i < 6; ++i) {
        char b[160], n[128] = "?";
        ObjName(top[i].second, n, sizeof n);
        sprintf_s(b, "%s x%d, ", n, top[i].first);
        topS += b;
    }
    Log("engine: dump (%s): %u names, %u live objects of %u (%u bad index), %u classes; top: %s",
        why, g_names.num, live, g_objs.num, badIdx, (unsigned)classes.size(), topS.c_str());
}

DWORD WINAPI ScanThread(LPVOID)
{
    DWORD t0 = GetTickCount();
    while (!FindNames()) {
        if (GetTickCount() - t0 > 120000) { Log("engine: GNames not found in 120 s"); return 0; }
        Sleep(500);
    }
    while (!FindObjects()) {
        if (GetTickCount() - t0 > 180000) { Log("engine: GObjects not found in 180 s"); return 0; }
        Sleep(500);
    }
    while (!FindClassTable() && GetTickCount() - t0 < 240000) Sleep(500);
    VerifyProcessEvent();
    SyncNameIndex();
    SyncObjIndex();
    InterlockedExchange(&g_ready, 1);
    DumpTables("startup");

    std::wstring req = ModDir() + L"twfcvr_dump.txt";
    uint32_t lastBgObjs = ObjCount();
    for (;;) {
        Sleep(1000);
        uint32_t curObjs = ObjCount();
        if (curObjs > lastBgObjs + 1000u || curObjs + 1000u < lastBgObjs) {
            SyncNameIndex();
            SyncObjIndex();
            lastBgObjs = curObjs;
        }
        if (GetFileAttributesW(req.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(req.c_str());
            DumpTables("request");
        }
    }
}

// ---- SEH helpers for native virtual calls ----
uintptr_t SehGetNxActor(uintptr_t fn, uintptr_t primComp, uint32_t boneName)
{
    __try {
        return ((uintptr_t(__thiscall*)(uintptr_t, uint32_t))fn)(primComp, boneName);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SehNxIsDynamic(uintptr_t nxActor)
{
    __try {
        uintptr_t vt = *(uintptr_t*)nxActor;
        typedef bool(__thiscall* IsDynFn)(uintptr_t);
        typedef bool(__thiscall* ReadFlagFn)(uintptr_t, uint32_t);
        if (!((IsDynFn)(*(uintptr_t*)(vt + 0x74)))(nxActor)) return false;
        // NX_BF_KINEMATIC = 0x80 (verified at 0x11557CDF)
        if (((ReadFlagFn)(*(uintptr_t*)(vt + 0x16C)))(nxActor, 0x80u)) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehPrimCallU32(uintptr_t fn, uintptr_t primComp, uint32_t a1)
{
    __try {
        ((void(__thiscall*)(uintptr_t, uint32_t))fn)(primComp, a1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehPrimCallPtrU32(uintptr_t fn, uintptr_t primComp, const float* p, uint32_t boneName)
{
    __try {
        ((void(__thiscall*)(uintptr_t, const float*, uint32_t))fn)(primComp, p, boneName);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehNxVec3(uintptr_t nxActor, uint32_t vtOff, const float v[3])
{
    __try {
        uintptr_t vt = *(uintptr_t*)nxActor;
        ((void(__thiscall*)(uintptr_t, const float*))(*(uintptr_t*)(vt + vtOff)))(nxActor, v);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehNxAddForce(uintptr_t nxActor, const float v[3], uint32_t mode, bool wakeup)
{
    __try {
        uintptr_t vt = *(uintptr_t*)nxActor;
        typedef void(__thiscall* AddForceFn)(uintptr_t, const float*, uint32_t, uint32_t);
        ((AddForceFn)(*(uintptr_t*)(vt + 0x120)))(nxActor, v, mode, wakeup ? 1u : 0u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehNxBodyFlag(uintptr_t nxActor, bool raiseFlag, uint32_t flag)
{
    __try {
        uintptr_t vt = *(uintptr_t*)nxActor;
        uint32_t off = raiseFlag ? 0x164u : 0x168u;
        ((void(__thiscall*)(uintptr_t, uint32_t))(*(uintptr_t*)(vt + off)))(nxActor, flag);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehSetCylinderSize(uintptr_t fn, uintptr_t cylComp, float r, float h)
{
    __try {
        ((void(__thiscall*)(uintptr_t, float, float))fn)(cylComp, r, h);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

float SehPlayCustomAnim(uintptr_t fn, uintptr_t slot, uint32_t animFName, float rate, float blendIn, float blendOut, uint32_t bLooping)
{
    __try {
        typedef float(__thiscall* PlayFn)(uintptr_t, uint32_t, float, float, float, uint32_t);
        return ((PlayFn)fn)(slot, animFName, rate, blendIn, blendOut, bLooping);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0.0f;
    }
}

uintptr_t SehLoadPackage(uintptr_t fn, const wchar_t* filename)
{
    __try {
        typedef uintptr_t(__cdecl* LoadPackageFn)(uintptr_t inOuter, const wchar_t* filename, uint32_t loadFlags);
        return ((LoadPackageFn)fn)(0, filename, 0u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SehGameRestartPlayer(uintptr_t fn, void* gameVfs, void* ctrlVfs)
{
    __try {
        ((void(__thiscall*)(void*, void*))fn)(gameVfs, ctrlVfs);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehGameEndGame(uintptr_t fn, void* gameVfs, void* winnerVfs, const void* fstrReason)
{
    __try {
        ((void(__thiscall*)(void*, void*, const void*))fn)(gameVfs, winnerVfs, fstrReason);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t PrimCls()
{
    static uintptr_t cls;
    static bool init;
    if (!init) { init = true; cls = FindObject("Engine.PrimitiveComponent"); }
    return cls;
}

}   // namespace

// =================================================================================================
// Public Engine API
// =================================================================================================

void EngineScanStart()
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS32*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    g_imgLo = (uintptr_t)base;
    g_imgHi = g_imgLo + nt->OptionalHeader.SizeOfImage;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!memcmp(sec[i].Name, ".data", 6)) {
            g_dataLo = g_imgLo + sec[i].VirtualAddress;
            g_dataHi = g_dataLo + sec[i].Misc.VirtualSize;
        }
    }
    if (!g_dataLo) { Log("engine: no .data section"); return; }
    CloseHandle(CreateThread(nullptr, 0, ScanThread, nullptr, 0, nullptr));
}

bool EngineReady() { return g_ready != 0; }

bool ReadMem(uintptr_t addr, void* dst, size_t n) { return Rd(addr, dst, n); }

uint32_t ReadU32(uintptr_t addr, bool* ok)
{
    uint32_t v = 0;
    bool r = Rd(addr, &v, 4);
    if (ok) *ok = r;
    return v;
}

uint32_t ObjCount()
{
    RefreshObjs();
    return g_objs.num;
}

uintptr_t ObjAt(uint32_t index)
{
    if (!g_objs.data || index >= g_objs.num) return 0;
    uintptr_t o = U32(g_objs.data + index * 4);
    return IsObj(o) ? o : 0;
}

uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds)
{
    if (!g_objs.data || first >= g_objs.num || !objs || count == 0) return 0;
    uint32_t want = std::min<uint32_t>(count, g_objs.num - first);
    if (!Rd(g_objs.data + first * 4, objs, want * 4)) return 0;
    for (uint32_t i = 0; i < want; ++i) {
        uintptr_t o = objs[i];
        if (!IsObj(o)) {
            objs[i] = 0;
            if (classIds) classIds[i] = 0;
        } else if (classIds) {
            classIds[i] = (uint16_t)(U32(o + kOffClassArch) & kClassIdMask);
        }
    }
    return want;
}

bool IsLiveObject(uintptr_t obj)
{
    if (!IsObj(obj) || !g_objs.data) return false;
    uint32_t idx1 = U32(obj + kOffIndex) & kIndexMask;
    if (idx1 == 0 || idx1 > g_objs.num) return false;
    return U32(g_objs.data + (idx1 - 1) * 4) == obj;
}

uintptr_t ClassById(uint16_t id)
{
    if (!g_classTab || id == 0 || id > kClassIdMask) return 0;
    uintptr_t c = U32(g_classTab + id * 4);
    return IsObj(c) ? c : 0;
}

uintptr_t ClassByIdFast(uint16_t id)
{
    if (!g_classTab || id == 0 || id > kClassIdMask) return 0;
    return *(const uintptr_t*)(g_classTab + id * 4);
}

uintptr_t ObjClass(uintptr_t obj)
{
    if (!obj || !g_classTab) return 0;
    uint16_t id = (uint16_t)(U32(obj + kOffClassArch) & kClassIdMask);
    return ClassById(id);
}

uintptr_t ObjArchetype(uintptr_t obj)
{
    if (!obj || !g_objs.data) return 0;
    uint32_t idx1 = (U32(obj + kOffClassArch) >> 12) & kIndexMask;
    if (idx1 == 0 || idx1 > g_objs.num) return 0;
    return ObjAt(idx1 - 1);
}

uintptr_t ObjOuter(uintptr_t obj)
{
    if (!obj || !g_objs.data) return 0;
    uint32_t idx1 = (U32(obj + kOffOuterHi) >> 4) & kIndexMask;
    if (idx1 == 0 || idx1 > g_objs.num) return 0;
    return ObjAt(idx1 - 1);
}

bool FNameStr(uint32_t fname, char* out, int n)
{
    if (!out || n <= 0) return false;
    out[0] = 0;
    uint32_t idx = fname >> 14;
    uint32_t num = fname & 0x3FFFu;
    char base[220];
    if (!NameStr(idx, base, sizeof base)) return false;
    if (num > 0) sprintf_s(out, (size_t)n, "%s_%u", base, num - 1);
    else strncpy_s(out, (size_t)n, base, _TRUNCATE);
    return true;
}

bool ObjName(uintptr_t obj, char* out, int n)
{
    if (!out || n <= 0) return false;
    out[0] = 0;
    if (!obj) return false;
    return FNameStr(U32(obj + kOffName), out, n);
}

bool ObjPath(uintptr_t obj, char* out, int n)
{
    if (!out || n <= 0) return false;
    out[0] = 0;
    if (!obj) return false;
    std::string parts[16];
    int depth = 0;
    uintptr_t cur = obj;
    while (cur && depth < 16) {
        char nm[160] = "";
        if (!ObjName(cur, nm, sizeof nm)) break;
        parts[depth++] = nm;
        uintptr_t nxt = ObjOuter(cur);
        if (nxt == cur) break;
        cur = nxt;
    }
    if (depth == 0) return false;
    std::string full;
    for (int i = depth - 1; i >= 0; --i) {
        if (!full.empty()) full.push_back('.');
        full += parts[i];
    }
    strncpy_s(out, (size_t)n, full.c_str(), _TRUNCATE);
    return true;
}

bool IsA(uintptr_t obj, uintptr_t cls)
{
    if (!obj || !cls) return false;
    uintptr_t c = ObjClass(obj);
    for (int depth = 0; c && depth < 32; ++depth) {
        if (c == cls) return true;
        c = ClassParent(c);
    }
    return false;
}

uintptr_t FindObject(const char* pathOrName, uintptr_t cls)
{
    if (!pathOrName || !*pathOrName || !g_objs.data) return 0;
    // Allow optional "Class Engine.Pawn" prefix
    const char* q = pathOrName;
    if (!_strnicmp(q, "Class ", 6)) {
        q += 6;
        if (!cls) cls = FindObject("Class");
    }
    const char* dot = strrchr(q, '.');
    const char* leaf = dot ? dot + 1 : q;
    bool hasPath = dot != nullptr;

    // Strip optional "_N" numeric suffix for FName base lookup
    char leafBase[160] = "";
    strncpy_s(leafBase, leaf, _TRUNCATE);
    uint32_t wantNum = 0;
    bool hasNum = false;
    if (char* us = strrchr(leafBase, '_')) {
        bool allDig = us[1] != 0;
        for (const char* p = us + 1; *p; ++p) if (!isdigit((unsigned char)*p)) { allDig = false; break; }
        if (allDig) { wantNum = (uint32_t)atoi(us + 1) + 1; hasNum = true; *us = 0; }
    }

    auto tryName = [&](const char* baseName) -> uintptr_t {
        uint32_t ni = 0;
        if (!LookupNameIndex(baseName, ni)) return 0;
        SyncObjIndex();
        std::vector<uint32_t> slots;
        {
            std::lock_guard<std::mutex> lk(g_idxMu);
            auto it = g_byFName.find(ni);
            if (it != g_byFName.end()) slots = it->second;
        }
        uintptr_t best = 0;
        for (uint32_t s : slots) {
            uintptr_t o = ObjAt(s);
            if (!o) continue;
            if (cls && !IsA(o, cls)) continue;
            char buf[512] = "";
            if (hasPath) {
                if (ObjPath(o, buf, sizeof buf) && !_stricmp(buf, q)) return o;
            } else {
                if (ObjName(o, buf, sizeof buf) && !_stricmp(buf, leaf)) {
                    // Prefer Class / Struct / Function / Package over transient instances if unambiguous
                    if (!best) best = o;
                    uintptr_t oc = ObjClass(o);
                    char cn[64] = "";
                    if (oc && ObjName(oc, cn, sizeof cn) && (!strcmp(cn, "Class") || !strcmp(cn, "ScriptStruct")))
                        return o;
                }
            }
        }
        return best;
    };

    if (uintptr_t r = tryName(leaf)) return r;
    if (hasNum) {
        if (uintptr_t r = tryName(leafBase)) return r;
    }
    return 0;
}

static int FindPropInStruct(uintptr_t st, const char* propName, uint32_t* boolMask, bool* outIsFloat = nullptr)
{
    if (outIsFloat) *outIsFloat = false;
    for (int depth = 0; st && depth < 32; ++depth) {
        uintptr_t f = U32(st + kOffChildren);
        for (int guard = 0; IsObj(f) && guard < 2048; ++guard) {
            char fn[160] = "";
            if (ObjName(f, fn, sizeof fn) && !_stricmp(fn, propName)) {
                uint32_t packed = U32(f + kOffPropPacked);
                int off = (int)(packed >> 20);
                char cn[64] = "";
                ObjName(ObjClass(f), cn, sizeof cn);
                if (boolMask) *boolMask = !strcmp(cn, "BoolProperty") ? U32(f + kOffBoolMask) : 0;
                if (outIsFloat) *outIsFloat = (!strcmp(cn, "FloatProperty"));
                return off;
            }
            f = U32(f + kOffNext);
        }
        st = ClassParent(st);
    }
    return -1;
}

int PropOffset(const char* path, uint32_t* boolMask)
{
    if (boolMask) *boolMask = 0;
    if (!path || !*path) return -1;
    {
        std::lock_guard<std::mutex> lk(g_propMu);
        auto it = g_propCache.find(path);
        if (it != g_propCache.end()) {
            if (boolMask) *boolMask = it->second.mask;
            return it->second.offset;
        }
    }
    const char* dot = strrchr(path, '.');
    if (!dot || dot == path || !dot[1]) return -1;
    std::string ownerPath(path, (size_t)(dot - path));
    const char* propName = dot + 1;
    uintptr_t st = FindObject(ownerPath.c_str());
    if (!st) return -1;
    uint32_t mask = 0;
    int off = FindPropInStruct(st, propName, &mask);
    if (off >= 0) {
        std::lock_guard<std::mutex> lk(g_propMu);
        g_propCache[path] = { off, mask };
    }
    if (boolMask) *boolMask = mask;
    return off;
}

int EngineFindPropOnClass(uintptr_t cls, const char* nameSubstr, const char* typeSubstr, char* outName, int outCap)
{
    if (outName && outCap > 0) outName[0] = 0;
    if (!cls || !IsObj(cls)) return -1;
    for (int depth = 0; cls && depth < 32; ++depth) {
        uintptr_t f = U32(cls + kOffChildren);
        for (int guard = 0; IsObj(f) && guard < 2048; ++guard) {
            char cn[64] = "", fn[160] = "";
            ObjName(ObjClass(f), cn, sizeof cn);
            if (strstr(cn, "Property") && ObjName(f, fn, sizeof fn)) {
                if (SubCI(fn, nameSubstr) && (!typeSubstr || !*typeSubstr || SubCI(cn, typeSubstr))) {
                    if (outName && outCap > 0) strncpy_s(outName, (size_t)outCap, fn, _TRUNCATE);
                    return (int)(U32(f + kOffPropPacked) >> 20);
                }
            }
            f = U32(f + kOffNext);
        }
        cls = ClassParent(cls);
    }
    return -1;
}

uintptr_t EngineFindFunctionOnClass(uintptr_t cls, const char* funcName)
{
    if (!cls || !IsObj(cls) || !funcName || !funcName[0]) return 0;
    for (int depth = 0; cls && depth < 32; ++depth) {
        uintptr_t f = U32(cls + kOffChildren);
        for (int guard = 0; IsObj(f) && guard < 2048; ++guard) {
            char cn[64] = "", fn[160] = "";
            ObjName(ObjClass(f), cn, sizeof cn);
            if (!strcmp(cn, "Function") && ObjName(f, fn, sizeof fn) && !_stricmp(fn, funcName))
                return f;
            f = U32(f + kOffNext);
        }
        cls = ClassParent(cls);
    }
    return 0;
}

void EngineDumpClassProps(uintptr_t cls, const char* filter)
{
    if (!cls || !IsObj(cls)) { Log("cprops: class not found"); return; }
    char clsPath[256] = "?";
    ObjPath(cls, clsPath, sizeof clsPath);
    Log("cprops: %s (%08X, propsSize=0x%X):", clsPath, (unsigned)cls, (unsigned)(U32(cls + kOffPropSize) & 0xFFFFu));
    int shown = 0;
    for (int depth = 0; cls && depth < 32; ++depth) {
        char cn0[96] = "?";
        ObjName(cls, cn0, sizeof cn0);
        uintptr_t f = U32(cls + kOffChildren);
        for (int guard = 0; IsObj(f) && guard < 2048; ++guard) {
            char fc[64] = "", fn[160] = "";
            ObjName(ObjClass(f), fc, sizeof fc);
            ObjName(f, fn, sizeof fn);
            if (!filter || !*filter || SubCI(fn, filter) || SubCI(fc, filter)) {
                if (strstr(fc, "Property")) {
                    uint32_t pk = U32(f + kOffPropPacked);
                    uint32_t dim = pk & 0x3FFu, esz = (pk >> 10) & 0x3FFu, off = pk >> 20;
                    if (!strcmp(fc, "BoolProperty")) {
                        Log("  +0x%04X %-18s %s.%s (mask=0x%X)", off, fc, cn0, fn, U32(f + kOffBoolMask));
                    } else {
                        Log("  +0x%04X %-18s %s.%s (dim=%u sz=%u)", off, fc, cn0, fn, dim, esz);
                    }
                    shown++;
                } else if (!strcmp(fc, "Function")) {
                    uint32_t fl = U32(f + kOffFuncFlags);
                    uint16_t psz = (uint16_t)(U32(f + kOffFuncParmsSize) & 0xFFFFu);
                    uint32_t fp = U32(f + kOffFuncPtr);
                    Log("  FUNC    flags=%08X parms=0x%02X ptr=%08X %s.%s", fl, (unsigned)psz, fp, cn0, fn);
                    shown++;
                }
            }
            f = U32(f + kOffNext);
        }
        cls = ClassParent(cls);
    }
    Log("cprops: total %d entries", shown);
}

// =================================================================================================
// ProcessEvent & UFunction helpers (0.4)
// =================================================================================================

uint16_t EngineFuncParmsSize(uintptr_t func)
{
    if (!func || !IsObj(func)) return 0;
    uint16_t sz = 0;
    return Rd(func + kOffFuncParmsSize, &sz, 2) ? sz : 0;
}

int EngineFuncParamOffset(uintptr_t func, const char* paramName, uint32_t* boolMask)
{
    if (boolMask) *boolMask = 0;
    if (!func || !paramName || !*paramName || !IsObj(func)) return -1;
    uintptr_t f = U32(func + kOffChildren);
    for (int guard = 0; IsObj(f) && guard < 128; ++guard) {
        char fn[128] = "";
        if (ObjName(f, fn, sizeof fn) && !_stricmp(fn, paramName)) {
            uint32_t pk = U32(f + kOffPropPacked);
            if (boolMask) {
                char cn[64] = "";
                ObjName(ObjClass(f), cn, sizeof cn);
                *boolMask = !strcmp(cn, "BoolProperty") ? U32(f + kOffBoolMask) : 0;
            }
            return (int)(pk >> 20);
        }
        f = U32(f + kOffNext);
    }
    return -1;
}

bool EngineProcessEvent(uintptr_t obj, uintptr_t func, void* parms)
{
    if (!obj || !func || !IsObj(obj) || !IsObj(func)) return false;
    if (!VerifyProcessEvent()) return false;
    uintptr_t peAddr = g_imgLo + kRvaProcessEvent;
    uint8_t dummy[16] = {};
    if (!parms) parms = dummy;
    bool ok = SehProcessEvent(peAddr, obj, func, parms);
    if (!ok) {
        char op[128] = "?", fp[128] = "?";
        ObjName(obj, op, sizeof op);
        ObjPath(func, fp, sizeof fp);
        Log("engine: ProcessEvent EXCEPTION on %s (%08X) -> %s (%08X)", op, (unsigned)obj, fp, (unsigned)func);
    }
    return ok;
}

// =================================================================================================
// Damage helpers (0.5): TakeDamage & HurtRadius
// =================================================================================================

bool EngineHurtRadius(uintptr_t causer, uintptr_t controller, float baseDamage, float radius,
                      uintptr_t damageTypeClass, float momentum, const float origin[3],
                      uintptr_t ignoredActor, bool fullDamage)
{
    if (!causer || !origin || !IsObj(causer)) return false;
    static bool init;
    static uintptr_t fnHurt;
    static uint16_t parmsSz;
    static int oDmg = -1, oRad = -1, oType = -1, oMom = -1, oOrig = -1, oIgn = -1, oCtrl = -1, oFull = -1;
    static uint32_t mFull = 1;
    if (!init) {
        init = true;
        fnHurt = FindObject("Engine.Actor.HurtRadius");
        if (fnHurt) {
            parmsSz = EngineFuncParmsSize(fnHurt);
            oDmg = EngineFuncParamOffset(fnHurt, "BaseDamage");
            oRad = EngineFuncParamOffset(fnHurt, "DamageRadius");
            oType = EngineFuncParamOffset(fnHurt, "DamageType");
            oMom = EngineFuncParamOffset(fnHurt, "Momentum");
            oOrig = EngineFuncParamOffset(fnHurt, "HurtOrigin");
            oIgn = EngineFuncParamOffset(fnHurt, "IgnoredActor");
            oCtrl = EngineFuncParamOffset(fnHurt, "InstigatedByController");
            oFull = EngineFuncParamOffset(fnHurt, "bDoFullDamage", &mFull);
            if (!mFull) mFull = 1;
            if (oDmg < 0 && parmsSz >= 0x28 && parmsSz <= 0x48) {
                oDmg = 0x00; oRad = 0x04; oType = 0x08; oMom = 0x0C;
                oOrig = 0x10; oIgn = 0x1C; oCtrl = 0x20; oFull = 0x24; mFull = 1;
            }
            Log("engine: HurtRadius %08X (parms %u): dmg+%X rad+%X type+%X mom+%X orig+%X ign+%X ctrl+%X full+%X/%X",
                (unsigned)fnHurt, (unsigned)parmsSz, oDmg, oRad, oType, oMom, oOrig, oIgn, oCtrl, oFull, mFull);
        } else {
            Log("engine: Engine.Actor.HurtRadius not found");
        }
    }
    if (!fnHurt || parmsSz == 0 || parmsSz > 256 || oDmg < 0 || oRad < 0 || oOrig < 0) return false;
    alignas(16) uint8_t buf[256] = {};
    auto putF = [&](int o, float v) { if (o >= 0 && o + 4 <= parmsSz) memcpy(buf + o, &v, 4); };
    auto putU = [&](int o, uint32_t v) { if (o >= 0 && o + 4 <= parmsSz) memcpy(buf + o, &v, 4); };
    putF(oDmg, baseDamage);
    putF(oRad, radius);
    putU(oType, (uint32_t)damageTypeClass);
    putF(oMom, momentum);
    if (oOrig + 12 <= parmsSz) memcpy(buf + oOrig, origin, 12);
    putU(oIgn, (uint32_t)ignoredActor);
    putU(oCtrl, (uint32_t)controller);
    if (oFull >= 0 && oFull + 4 <= parmsSz && fullDamage) {
        uint32_t cur = 0; memcpy(&cur, buf + oFull, 4); cur |= mFull; memcpy(buf + oFull, &cur, 4);
    }
    return EngineProcessEvent(causer, fnHurt, buf);
}

// Direct native AActor::TakeDamage via VfTranslatedScriptObject (UObject+0x10) vtable slot +0x104.
// Verified in TWFC.exe: TnPawn::TakeDamage at 0x10B09350 (vtable 0x12688E18 + 0x104, calls APawn::TakeDamage 0x11388D30).
typedef void(__thiscall* ActorTakeDamageFn)(
    void* targetVfs,
    float damage,
    void* instigatorVfs,
    const float* hitLocation,
    const float* momentum,
    void* damageTypeClassVfs,
    const void* traceHitInfo,
    void* damageCauserVfs);

static bool SehActorTakeDamage(uintptr_t fnAddr, void* targetVfs, float damage, void* instVfs,
                               const float* hitPos, const float* mom, void* dtVfs,
                               const void* hitInfo, void* causerVfs)
{
    __try {
        ((ActorTakeDamageFn)fnAddr)(targetVfs, damage, instVfs, hitPos, mom, dtVfs, hitInfo, causerVfs);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineTakeDamage(uintptr_t targetActor, uintptr_t instigatorCtrl, uintptr_t damageCauser,
                      uintptr_t hitComp, const float hitPos[3], const float momentum[3],
                      float damage, uintptr_t damageTypeClass)
{
    static bool init;
    static uintptr_t actorCls, pawnCls;
    static int oHitComp = -1, oHitItem = -1, oPawnCtrl = -1;
    if (!init) {
        init = true;
        actorCls = FindObject("Engine.Actor");
        pawnCls = FindObject("Engine.Pawn");
        oHitComp = PropOffset("Engine.Actor.TraceHitInfo.HitComponent");
        oHitItem = PropOffset("Engine.Actor.TraceHitInfo.Item");
        oPawnCtrl = PropOffset("Engine.Pawn.Controller");
        Log("engine: TakeDamage init: Actor=%08X Pawn=%08X HitComp+%X HitItem+%X PawnCtrl+%X",
            (unsigned)actorCls, (unsigned)pawnCls, oHitComp, oHitItem, oPawnCtrl);
    }
    if (!g_imgLo || !targetActor || !IsObj(targetActor) || (actorCls && !IsA(targetActor, actorCls)))
        return false;
    if (!instigatorCtrl && damageCauser && IsObj(damageCauser) && pawnCls && IsA(damageCauser, pawnCls) && oPawnCtrl > 0)
        instigatorCtrl = U32(damageCauser + oPawnCtrl);

    uintptr_t vfs = targetActor + 0x10;
    uintptr_t vt = U32(vfs);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    uintptr_t fnAddr = U32(vt + 0x104);   // VfTranslatedScriptObject::TakeDamage (verified +0x104)
    if (fnAddr < g_imgLo || fnAddr >= g_imgHi) return false;

    alignas(16) uint8_t hitInfo[32] = {};
    int32_t negOne = -1;
    int itemOff = (oHitItem >= 0 && oHitItem <= 24) ? oHitItem : 8;
    memcpy(hitInfo + itemOff, &negOne, 4);
    if (hitComp && oHitComp >= 0 && oHitComp <= 24) {
        uint32_t hc = (uint32_t)hitComp;
        memcpy(hitInfo + oHitComp, &hc, 4);
    }

    void* instVfs = (void*)((instigatorCtrl && IsObj(instigatorCtrl)) ? (instigatorCtrl + 0x10) : (uintptr_t)0x10);
    void* dtVfs = (void*)((damageTypeClass && IsObj(damageTypeClass)) ? (damageTypeClass + 0x10) : (uintptr_t)0x10);
    void* causerVfs = (void*)((damageCauser && IsObj(damageCauser)) ? (damageCauser + 0x10) : (uintptr_t)0x10);
    float zeroV[3] = { 0.0f, 0.0f, 0.0f };
    const float* pHit = hitPos ? hitPos : zeroV;
    const float* pMom = momentum ? momentum : zeroV;

    static int s_tdLogs;
    bool ok = SehActorTakeDamage(fnAddr, (void*)vfs, damage, instVfs, pHit, pMom, dtVfs, hitInfo, causerVfs);
    if (s_tdLogs < 12 || !ok) {
        s_tdLogs++;
        char cn[64] = "?";
        ObjName(ObjClass(targetActor), cn, sizeof cn);
        Log("engine: TakeDamage #%d -> %s %08X (fn=%08X ok=%d dmg=%.1f inst=%08X comp=%08X dt=%08X)",
            s_tdLogs, cn, (unsigned)targetActor, (unsigned)fnAddr, ok ? 1 : 0,
            damage, (unsigned)instigatorCtrl, (unsigned)hitComp, (unsigned)damageTypeClass);
    }
    return ok;
}

// =================================================================================================
// Travel, Console, Weapon, Collision, Animation & Actor Move helpers (0.6)
// =================================================================================================

bool EngineSwitchLevel(uintptr_t pc, const char* url)
{
    if (!pc || !url || !*url || !IsObj(pc)) return false;
    static bool init;
    static uintptr_t fnSwitch;
    static uint16_t parmsSz;
    static int oUrl = -1;
    if (!init) {
        init = true;
        fnSwitch = FindObject("Engine.PlayerController.SwitchLevel");
        if (fnSwitch) {
            parmsSz = EngineFuncParmsSize(fnSwitch);
            oUrl = EngineFuncParamOffset(fnSwitch, "URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            Log("engine: SwitchLevel %08X (parms %u): URL+%X", (unsigned)fnSwitch, (unsigned)parmsSz, oUrl);
        }
    }
    if (!fnSwitch || parmsSz < 12 || parmsSz > 96 || oUrl < 0) return false;
    wchar_t wbuf[1024] = {};
    int n = 0;
    for (; url[n] && n < 1022; ++n) wbuf[n] = (wchar_t)(unsigned char)url[n];
    struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[96] = {};
    memcpy(buf + oUrl, &fs, sizeof fs);
    Log("engine: SwitchLevel(\"%s\") on PC %08X", url, (unsigned)pc);
    return EngineProcessEvent(pc, fnSwitch, buf);
}

bool EngineClientTravel(uintptr_t pc, const char* url)
{
    if (!pc || !url || !*url || !IsObj(pc)) return false;
    EngineDisableNetDownloads();
    static bool init;
    static uintptr_t fnTravel;
    static uint16_t parmsSz;
    static int oUrl = -1, oType = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnTravel = FindObject("Engine.PlayerController.ClientTravel", fnCls);
        if (!fnTravel) fnTravel = FindObject("Engine.PlayerController.ClientTravel");
        if (fnTravel) {
            parmsSz = EngineFuncParmsSize(fnTravel);
            oUrl = EngineFuncParamOffset(fnTravel, "URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            oType = EngineFuncParamOffset(fnTravel, "TravelType");
            Log("engine: ClientTravel %08X (parms %u): URL+%X TravelType+%X",
                (unsigned)fnTravel, (unsigned)parmsSz, oUrl, oType);
        }
    }
    if (!fnTravel || parmsSz < 12 || parmsSz > 256 || oUrl < 0) return false;
    wchar_t wbuf[1024] = {};
    int n = 0;
    for (; url[n] && n < 1022; ++n) wbuf[n] = (wchar_t)(unsigned char)url[n];
    struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[256] = {};
    memcpy(buf + oUrl, &fs, sizeof fs);
    if (oType >= 0 && (uint16_t)oType < parmsSz) buf[oType] = 0;   // TRAVEL_Absolute
    Log("engine: ClientTravel(\"%s\") on PC %08X", url, (unsigned)pc);
    return EngineProcessEvent(pc, fnTravel, buf);
}

bool EngineServerTravel(uintptr_t pc, const char* url, bool bAbsolute, bool bSkipGameNotify)
{
    if (!pc || !url || !*url || !IsObj(pc)) return false;
    EngineDisableNetDownloads();
    static bool init;
    static int oWi = -1;
    static uintptr_t fnTravel;
    static uint16_t parmsSz;
    static int oUrl = -1, oAbs = -1, oSkip = -1;
    static uint32_t mAbs = 0, mSkip = 0;
    if (!init) {
        init = true;
        oWi = PropOffset("Engine.Actor.WorldInfo");
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnTravel = FindObject("Engine.WorldInfo.ServerTravel", fnCls);
        if (!fnTravel) fnTravel = FindObject("Engine.WorldInfo.ServerTravel");
        if (fnTravel) {
            parmsSz = EngineFuncParmsSize(fnTravel);
            oUrl = EngineFuncParamOffset(fnTravel, "InURL");
            if (oUrl < 0) oUrl = EngineFuncParamOffset(fnTravel, "URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            oAbs = EngineFuncParamOffset(fnTravel, "bAbsolute", &mAbs);
            oSkip = EngineFuncParamOffset(fnTravel, "bShouldSkipGameNotify", &mSkip);
            Log("engine: ServerTravel %08X (parms %u): URL+%X Abs+%X/%X Skip+%X/%X",
                (unsigned)fnTravel, (unsigned)parmsSz, oUrl, oAbs, mAbs, oSkip, mSkip);
        }
    }
    uintptr_t wi = (oWi >= 0) ? U32(pc + oWi) : 0;

    // Clear GameInfo.bHasNetworkError if present (offline Demonware can set it and block travel)
    if (wi && IsObj(wi)) {
        static int oGame = -2, oNetErr = -1;
        static uint32_t mNetErr = 0;
        if (oGame == -2) {
            oGame = PropOffset("Engine.WorldInfo.Game");
            oNetErr = PropOffset("Engine.GameInfo.bHasNetworkError", &mNetErr);
        }
        uintptr_t game = (oGame >= 0) ? U32(wi + oGame) : 0;
        uint32_t v = 0;
        if (game && IsObj(game) && oNetErr >= 0 && mNetErr && Rd(game + oNetErr, &v, 4) && (v & mNetErr)) {
            *(volatile uint32_t*)(game + oNetErr) = v & ~mNetErr;
            Log("engine: ServerTravel: cleared GameInfo.bHasNetworkError on %08X", (unsigned)game);
        }
    }

    if (wi && IsObj(wi) && fnTravel && parmsSz >= 12 && parmsSz <= 256 && oUrl >= 0) {
        wchar_t wbuf[512] = {};
        int n = 0;
        for (; url[n] && n < 510; ++n) wbuf[n] = (wchar_t)(unsigned char)url[n];
        struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
        alignas(16) uint8_t buf[256] = {};
        memcpy(buf + oUrl, &fs, sizeof fs);
        if (oAbs >= 0 && bAbsolute && (uint16_t)oAbs + 4 <= parmsSz) {
            uint32_t v = 0; memcpy(&v, buf + oAbs, 4); v |= (mAbs ? mAbs : 1u); memcpy(buf + oAbs, &v, 4);
        }
        if (oSkip >= 0 && bSkipGameNotify && (uint16_t)oSkip + 4 <= parmsSz) {
            uint32_t v = 0; memcpy(&v, buf + oSkip, 4); v |= (mSkip ? mSkip : 1u); memcpy(buf + oSkip, &v, 4);
        }
        bool ok = EngineProcessEvent(wi, fnTravel, buf);
        Log("engine: ServerTravel(\"%s\") on WorldInfo %08X -> ok=%d", url, (unsigned)wi, ok ? 1 : 0);
        if (ok) return true;
    }

    // Cooked WFC strips WorldInfo.ServerTravel and its native Tn*Game::ProcessServerTravel hits offline Demonware code;
    // travel cleanly via ClientTravel (preserving ?listen and all URL parameters).
    return EngineClientTravel(pc, url);
}

// A UnrealScript call with one FString parameter at oCmd (ConsoleCommand's)
static bool CallWithCommand(uintptr_t obj, uintptr_t fn, int oCmd, const char* cmd)
{
    wchar_t wbuf[260] = {};
    int n = 0;
    for (; cmd[n] && n < 258; ++n) wbuf[n] = (wchar_t)(unsigned char)cmd[n];
    struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[96] = {};
    memcpy(buf + oCmd, &fs, sizeof fs);
    return EngineProcessEvent(obj, fn, buf);
}

// This build has no Actor / PlayerController.ConsoleCommand: the Scaleform debug binding's
// (TnDebugActionScriptBinding.ConsoleCommand, a live instance of the front end's / the HUD's movie) runs it
bool EngineDebugConsoleCommand(const char* cmd)
{
    if (!cmd || !*cmd || !ObjCount()) return false;
    static uintptr_t cls, fn, inst;
    static int oCmd = -1;
    if (!fn) {
        cls = FindObject("TransGame.TnDebugActionScriptBinding", FindObject("Class"));
        fn = cls ? FindObject("TransGame.TnDebugActionScriptBinding.ConsoleCommand", FindObject("Function", FindObject("Class"))) : 0;
        if (!fn) return false;
        const uint16_t sz = EngineFuncParmsSize(fn);
        oCmd = EngineFuncParamOffset(fn, "Cmd");
        if (oCmd < 0) oCmd = EngineFuncParamOffset(fn, "Command");
        if (sz < 12 || sz > 96) oCmd = -1;
        Log("engine: debug binding ConsoleCommand %08X (parms %u): Cmd+%X", (unsigned)fn, (unsigned)sz, oCmd);
    }
    if (oCmd < 0) return false;
    if (!inst || !IsObj(inst) || ObjClass(inst) != cls) {
        inst = 0;
        char path[256];
        for (uint32_t i = 0, n = ObjCount(); i < n && !inst; i++) {
            const uintptr_t o = ObjAt(i);
            if (o && ObjClass(o) == cls && ObjPath(o, path, sizeof path) && !strstr(path, "Default__")) inst = o;
        }
    }
    if (!inst) { Log("engine: console \"%s\": no live TnDebugActionScriptBinding", cmd); return false; }
    Log("engine: console \"%s\" via TnDebugActionScriptBinding %08X", cmd, (unsigned)inst);
    return CallWithCommand(inst, fn, oCmd, cmd);
}

bool EngineConsoleCommand(uintptr_t pc, const char* cmd)
{
    if (!pc || !cmd || !*cmd || !IsObj(pc)) return false;
    static bool init;
    static uintptr_t fnCmd;
    static uint16_t parmsSz;
    static int oCmd = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnCmd = FindObject("Engine.PlayerController.ConsoleCommand", fnCls);
        if (!fnCmd) fnCmd = FindObject("Engine.Actor.ConsoleCommand", fnCls);
        if (fnCmd) {
            parmsSz = EngineFuncParmsSize(fnCmd);
            oCmd = EngineFuncParamOffset(fnCmd, "Command");
            if (oCmd < 0 && parmsSz >= 12) oCmd = 0;
            char fp[160] = ""; ObjPath(fnCmd, fp, sizeof fp);
            Log("engine: ConsoleCommand %08X (%s, parms %u): Command+%X", (unsigned)fnCmd, fp, (unsigned)parmsSz, oCmd);
        } else {
            Log("engine: no Actor.ConsoleCommand in this build: the debug binding's is used");
        }
    }
    if (!fnCmd) return EngineDebugConsoleCommand(cmd);
    if (parmsSz < 12 || parmsSz > 96 || oCmd < 0) return false;
    wchar_t wbuf[1024] = {};
    int n = 0;
    for (; cmd[n] && n < 1022; ++n) wbuf[n] = (wchar_t)(unsigned char)cmd[n];
    struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[96] = {};
    memcpy(buf + oCmd, &fs, sizeof fs);
    Log("engine: ConsoleCommand(\"%s\") on PC %08X", cmd, (unsigned)pc);
    return EngineProcessEvent(pc, fnCmd, buf);
}

bool EngineCauseEvent(uintptr_t pc, const char* evName)
{
    if (!pc || !evName || !*evName || !IsObj(pc)) return false;
    static bool init;
    static uintptr_t fnEv;
    static uint16_t parmsSz;
    static int oName = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnEv = FindObject("Engine.PlayerController.CauseEvent", fnCls);
        if (!fnEv) fnEv = FindObject("Engine.PlayerController.ServerCauseEvent", fnCls);
        if (fnEv) {
            parmsSz = EngineFuncParmsSize(fnEv);
            oName = EngineFuncParamOffset(fnEv, "EventName");
            if (oName < 0) oName = 0;
        }
    }
    if (!fnEv || parmsSz > 64) return false;
    uint32_t ni = 0;
    if (!LookupNameIndex(evName, ni)) return false;
    alignas(16) uint8_t buf[64] = {};
    uint32_t packed = (ni << 14);
    memcpy(buf + oName, &packed, 4);
    return EngineProcessEvent(pc, fnEv, buf);
}

bool EngineSetCurrentWeapon(uintptr_t invManager, uintptr_t desiredWeapon)
{
    if (!invManager || !IsObj(invManager)) return false;
    static bool init;
    static uintptr_t fnSet;
    static uint16_t parmsSz;
    static int oWep = -1;
    if (!init) {
        init = true;
        fnSet = FindObject("Engine.InventoryManager.SetCurrentWeapon");
        if (fnSet) {
            parmsSz = EngineFuncParmsSize(fnSet);
            oWep = EngineFuncParamOffset(fnSet, "DesiredWeapon");
            if (oWep < 0 && parmsSz >= 4 && parmsSz <= 32) oWep = 0;
        }
    }
    if (!fnSet || parmsSz == 0 || parmsSz > 64 || oWep < 0) return false;
    alignas(16) uint8_t buf[64] = {};
    uint32_t w = (uint32_t)desiredWeapon;
    memcpy(buf + oWep, &w, 4);
    return EngineProcessEvent(invManager, fnSet, buf);
}

void* EngineRealloc(void* ptr, uint32_t newBytes)
{
    if (!g_imgLo || newBytes == 0) return nullptr;
    __try {
        void* gmalloc = *(void**)(g_imgLo + 0x2200204u);
        if (!gmalloc || (uintptr_t)gmalloc < 0x10000u) return nullptr;
        typedef void* (__thiscall* ReallocFn)(void*, void*, uint32_t, uint32_t);
        ReallocFn reallocFn = (*(ReallocFn**)gmalloc)[3];   // FMalloc::Realloc (vtable + 0x0C)
        return reallocFn ? reallocFn(gmalloc, ptr, newBytes, 8u) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

uintptr_t EngineCreateInventory(uintptr_t invManager, uintptr_t itemClass)
{
    if (!invManager || !itemClass || !IsObj(invManager) || !IsObj(itemClass)) return 0;
    static bool init;
    static uintptr_t fnCreate;
    static uint16_t parmsSz;
    static int oCls = -1, oDoNotAct = -1, oRet = -1;
    if (!init) {
        init = true;
        fnCreate = FindObject("Engine.InventoryManager.CreateInventory");
        if (fnCreate) {
            parmsSz = EngineFuncParmsSize(fnCreate);
            oCls = EngineFuncParamOffset(fnCreate, "NewInventoryItemClass");
            if (oCls < 0) oCls = EngineFuncParamOffset(fnCreate, "InventoryItemClass");
            oDoNotAct = EngineFuncParamOffset(fnCreate, "bDoNotActivate");
            oRet = EngineFuncParamOffset(fnCreate, "ReturnValue");
            if (oCls < 0 && parmsSz >= 8 && parmsSz <= 48) oCls = 0;
            if (oRet < 0 && parmsSz >= 8 && parmsSz <= 48) oRet = parmsSz - 4;
        }
    }
    if (!fnCreate || parmsSz == 0 || parmsSz > 64 || oCls < 0 || oRet < 0 || (uint32_t)(oRet + 4) > parmsSz)
        return 0;
    alignas(16) uint8_t buf[64] = {};
    uint32_t clsVal = (uint32_t)itemClass;
    memcpy(buf + oCls, &clsVal, 4);
    if (oDoNotAct >= 0 && (uint32_t)(oDoNotAct + 4) <= parmsSz) {
        uint32_t one = 1u;
        memcpy(buf + oDoNotAct, &one, 4);
    }
    if (!EngineProcessEvent(invManager, fnCreate, buf)) return 0;
    uint32_t ret = 0;
    memcpy(&ret, buf + oRet, 4);
    return (uintptr_t)ret;
}

bool EngineSetCylinderSize(uintptr_t cylComp, float newRadius, float newHeight)
{
    static uintptr_t cylCls;
    static bool init;
    if (!init) { init = true; cylCls = FindObject("Engine.CylinderComponent"); }
    if (!g_imgLo || !cylComp || !IsObj(cylComp) || (cylCls && !IsA(cylComp, cylCls))) return false;
    if (!isfinite(newRadius) || !isfinite(newHeight) || newRadius < 1.0f || newHeight < 1.0f) return false;
    uintptr_t vt = U32(cylComp);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    uintptr_t fn = U32(vt + 0x208);   // UCylinderComponent::SetCylinderSize(float, float) verified from execSetCylinderSize
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    return SehSetCylinderSize(fn, cylComp, newRadius, newHeight);
}

// Resizes pawn collision cylinder natively via AActor::SetCollisionSize (vtable +0x174, verified from
// intAActorexecSetCollisionSize at 0x10D33610) WITHOUT ever calling InitComponentRBPhys(1).
bool EngineSetPawnCollisionSize(uintptr_t pawn, float newRadius, float newHeight)
{
    static bool init;
    static uintptr_t pawnCls;
    static int oCyl = -1;
    if (!init) {
        init = true;
        pawnCls = FindObject("Engine.Pawn");
        oCyl = PropOffset("Engine.Pawn.CylinderComponent");
    }
    if (!g_imgLo || !pawn || !IsObj(pawn) || (pawnCls && !IsA(pawn, pawnCls))) return false;
    if (!isfinite(newRadius) || !isfinite(newHeight) || newRadius < 4.0f || newHeight < 12.0f) return false;
    uintptr_t vt = U32(pawn);
    if (vt >= g_imgLo && vt < g_imgHi) {
        uintptr_t fn = U32(vt + 0x174);   // AActor::SetCollisionSize(float NewRadius, float NewHeight)
        if (fn >= g_imgLo && fn < g_imgHi && SehSetCylinderSize(fn, pawn, newRadius, newHeight))
            return true;
    }
    uintptr_t cyl = (oCyl >= 0) ? U32(pawn + oCyl) : 0;
    return cyl && EngineSetCylinderSize(cyl, newRadius, newHeight);
}

bool EngineActorMoveTo(uintptr_t actor, const float pos[3], bool noCheck)
{
    if (!actor || !pos || !IsObj(actor)) return false;
    return MoveActorTo((void*)actor, pos, noCheck);
}

float EnginePlaySlotAnim(uintptr_t animNodeSlot, uint32_t animFName, float rate, float blendIn, float blendOut, bool looping)
{
    if (!g_imgLo || !animNodeSlot || !animFName || !IsObj(animNodeSlot)) return 0.0f;
    uintptr_t fn = g_imgLo + kRvaPlayCustAnim;
    return SehPlayCustomAnim(fn, animNodeSlot, animFName, rate, blendIn, blendOut, looping ? 1u : 0u);
}

bool EngineStopSlotAnim(uintptr_t animNodeSlot, float blendOut)
{
    if (!animNodeSlot || !IsObj(animNodeSlot)) return false;
    static int oIsCustom = -2, oPendOut = -2, oTgtIdx = -2, oTgtW = -2, oBlendGo = -2;
    static uint32_t mIsCustom = 0;
    if (oIsCustom == -2) {
        oIsCustom = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &mIsCustom);
        oPendOut  = PropOffset("Engine.AnimNodeSlot.PendingBlendOutTime");
        oTgtIdx   = PropOffset("Engine.AnimNodeSlot.TargetChildIndex");
        oTgtW     = PropOffset("Engine.AnimNodeSlot.TargetWeight");
        oBlendGo  = PropOffset("Engine.AnimNodeSlot.BlendTimeToGo");
    }
    if (oTgtIdx < 0 || oBlendGo < 0) return false;

    int wasCustom = 0;
    if (oIsCustom >= 0 && mIsCustom) {
        uint32_t fl = U32(animNodeSlot + oIsCustom);
        wasCustom = (fl & mIsCustom) ? 1 : 0;
        *(volatile uint32_t*)(animNodeSlot + oIsCustom) = fl & ~mIsCustom;
    }
    if (oPendOut >= 0) {
        float z = 0.0f;
        memcpy((void*)(animNodeSlot + oPendOut), &z, 4);
    }
    int32_t zeroIdx = 0;
    memcpy((void*)(animNodeSlot + oTgtIdx), &zeroIdx, 4);
    float bTime = (blendOut > 0.01f) ? blendOut : 0.01f;
    memcpy((void*)(animNodeSlot + oBlendGo), &bTime, 4);

    uint32_t numW = 0;
    if (oTgtW >= 0) {
        TArr wArr = {};
        if (ReadArr(animNodeSlot + oTgtW, wArr) && wArr.data >= 0x10000 && wArr.num > 0 && wArr.num <= 32) {
            numW = wArr.num;
            float w0 = 1.0f, wRest = 0.0f;
            memcpy((void*)wArr.data, &w0, 4);
            for (uint32_t i = 1; i < wArr.num; ++i) {
                memcpy((void*)(wArr.data + i * 4u), &wRest, 4);
            }
        }
    }
    static uintptr_t s_loggedSlot = 0;
    if (s_loggedSlot != animNodeSlot || wasCustom) {
        s_loggedSlot = animNodeSlot;
        Log("engine: StopSlotAnim slot=%08X wasCustom=%d numW=%u blendOut=%.2f",
            (unsigned)animNodeSlot, wasCustom, numW, bTime);
    }
    return true;
}

uint32_t EngineFindAnimSeqFName(const char* seqObjPathOrSubstr)
{
    if (!EngineReady() || !seqObjPathOrSubstr || !seqObjPathOrSubstr[0]) return 0;
    struct SeqCacheEnt { char key[96]; uint32_t fn; };
    static SeqCacheEnt s_cache[16] = {};
    static int s_cacheN = 0;
    for (int i = 0; i < s_cacheN; ++i) {
        if (!_stricmp(s_cache[i].key, seqObjPathOrSubstr)) {
            char chk[96] = "";
            if (s_cache[i].fn && FNameStr(s_cache[i].fn, chk, sizeof chk))
                return s_cache[i].fn;
        }
    }
    static int oSeqName = -2;
    if (oSeqName == -2) oSeqName = PropOffset("Engine.AnimSequence.SequenceName");
    if (oSeqName < 0) oSeqName = 0x28;
    static uintptr_t clsSeq = 0;
    if (!clsSeq || !IsObj(clsSeq)) clsSeq = FindObject("AnimSequence", FindObject("Class"));
    uintptr_t seq = FindObject(seqObjPathOrSubstr, clsSeq);
    uint32_t foundFn = 0;
    if (!seq) {
        uint32_t cnt = ObjCount();
        for (uint32_t i = 0; i < cnt; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsObj(o) || (clsSeq && !IsA(o, clsSeq))) continue;
            uint32_t fn = U32(o + oSeqName);
            char sn[128] = "";
            if (fn && FNameStr(fn, sn, sizeof sn) && SubCI(sn, seqObjPathOrSubstr)) {
                foundFn = fn;
                break;
            }
            char nm[128] = "";
            if (ObjName(o, nm, sizeof nm) && SubCI(nm, seqObjPathOrSubstr)) {
                seq = o;
                break;
            }
        }
    }
    if (!foundFn && seq && IsObj(seq)) {
        foundFn = U32(seq + oSeqName);
    }
    if (foundFn) {
        int slot = s_cacheN < 16 ? s_cacheN++ : 15;
        strncpy_s(s_cache[slot].key, seqObjPathOrSubstr, _TRUNCATE);
        s_cache[slot].fn = foundFn;
    }
    return foundFn;
}

static void CollectAnimNodes(uintptr_t skelComp, std::vector<uintptr_t>& out)
{
    out.clear();
    if (!skelComp || !IsObj(skelComp)) return;
    static int oAnims = -2, oChildren = -2, oChildAnim = -2;
    static uint16_t childStride = 0;
    static uintptr_t clsBlend = 0;
    static bool s_logged = false;
    if (oAnims == -2) {
        oAnims = PropOffset("Engine.SkeletalMeshComponent.Animations");
        oChildren = PropOffset("Engine.AnimNodeBlendBase.Children");
        clsBlend = FindObject("AnimNodeBlendBase", FindObject("Class"));
        uintptr_t stChild = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        if (!stChild) stChild = FindObject("AnimBlendChild");
        if (stChild && IsObj(stChild)) {
            uint16_t ps = 0;
            if (Rd(stChild + kOffPropSize, &ps, 2) && ps >= 12 && ps <= 128) childStride = ps;
            oChildAnim = FindPropInStruct(stChild, "Anim", nullptr);
            if (oChildAnim < 0 || oChildAnim + 4 > (int)childStride) { childStride = 0; oChildAnim = -1; }
        }
    }
    if (oAnims < 0) return;
    uintptr_t root = U32(skelComp + oAnims);
    if (root && IsObj(root)) {
        std::vector<uintptr_t> stack;
        stack.reserve(64);
        out.reserve(64);
        stack.push_back(root);
        while (!stack.empty() && out.size() < 256) {
            uintptr_t n = stack.back();
            stack.pop_back();
            if (!n || !IsObj(n)) continue;
            bool seen = false;
            for (uintptr_t v : out) { if (v == n) { seen = true; break; } }
            if (seen) continue;
            out.push_back(n);
            if (oChildren >= 0 && childStride > 0 && oChildAnim >= 0 && clsBlend && IsA(n, clsBlend)) {
                TArr ch = {};
                if (ReadArr(n + oChildren, ch) && ch.data >= 0x10000 && ch.num > 0 && ch.num <= 64) {
                    for (uint32_t k = 0; k < ch.num; ++k) {
                        uintptr_t c = U32(ch.data + k * (uint32_t)childStride + (uint32_t)oChildAnim);
                        if (c && IsObj(c)) stack.push_back(c);
                    }
                }
            }
        }
    }
    if (!s_logged) {
        s_logged = true;
        Log("engine: CollectAnimNodes comp=%08X root=%08X visited=%u stride=%u oAnim=%d",
            (unsigned)skelComp, (unsigned)root, (unsigned)out.size(), (unsigned)childStride, oChildAnim);
    }
}

uintptr_t EngineFindAnimSlotOnComp(uintptr_t skelComp)
{
    if (!EngineReady() || !skelComp || !IsObj(skelComp)) return 0;
    static int oNodeSkel = -2;
    static uintptr_t clsSlot = 0;
    if (oNodeSkel == -2) {
        oNodeSkel = PropOffset("Engine.AnimNode.SkelComponent");
    }
    if (!clsSlot || !IsObj(clsSlot)) clsSlot = FindObject("AnimNodeSlot", FindObject("Class"));
    if (oNodeSkel < 0 || !clsSlot) return 0;

    struct SlotCacheEnt { uintptr_t comp; uintptr_t slot; };
    static SlotCacheEnt s_slotCache[4] = {};
    static int s_slotHead = 0;
    for (int i = 0; i < 4; ++i) {
        if (s_slotCache[i].comp == skelComp && s_slotCache[i].slot && IsObj(s_slotCache[i].slot) &&
            U32(s_slotCache[i].slot + oNodeSkel) == skelComp) {
            return s_slotCache[i].slot;
        }
    }

    uintptr_t best = 0, first = 0;
    int bestScore = -1;
    auto consider = [&](uintptr_t o) {
        if (!o || !IsObj(o) || !IsA(o, clsSlot)) return;
        if (U32(o + oNodeSkel) != skelComp) return;
        if (!first) first = o;
        char nm[96] = "";
        ObjName(o, nm, sizeof nm);
        int score = 0;
        if (SubCI(nm, "FullBody") || SubCI(nm, "Transform") || SubCI(nm, "Base") || SubCI(nm, "Main")) score = 10;
        else if (!SubCI(nm, "Upper") && !SubCI(nm, "Face") && !SubCI(nm, "Additive") && !SubCI(nm, "Weapon")) score = 5;
        if (score > bestScore) { bestScore = score; best = o; }
    };

    std::vector<uintptr_t> nodes;
    CollectAnimNodes(skelComp, nodes);
    for (uintptr_t o : nodes) consider(o);
    if (!best && !first) {
        Log("engine: EngineFindAnimSlotOnComp fell back to ObjCount scan (visited=%u)", (unsigned)nodes.size());
        uint32_t cnt = ObjCount();
        for (uint32_t i = 0; i < cnt; ++i) consider(ObjAt(i));
    }
    uintptr_t res = best ? best : first;
    if (res) {
        s_slotCache[s_slotHead] = { skelComp, res };
        s_slotHead = (s_slotHead + 1) & 3;
    }
    return res;
}

bool EngineTickReverseSlotAnim(uintptr_t skelComp, uint32_t animFName, float normForward01)
{
    if (!EngineReady() || !skelComp || !animFName || !IsObj(skelComp)) return false;
    static int oNodeSkel = -2, oSeqName = -2, oRate = -2, oPlay = -2, oLoop = -2, oCurT = -2, oPrevT = -2, oAnimSeq = -2, oSeqLen = -2, oNotifies = -2;
    static uint32_t mPlay = 0, mLoop = 0;
    static uintptr_t clsNodeSeq = 0;
    if (oNodeSkel == -2) {
        oNodeSkel = PropOffset("Engine.AnimNode.SkelComponent");
        oSeqName  = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        oRate     = PropOffset("Engine.AnimNodeSequence.Rate");
        oPlay     = PropOffset("Engine.AnimNodeSequence.bPlaying", &mPlay);
        oLoop     = PropOffset("Engine.AnimNodeSequence.bLooping", &mLoop);
        oCurT     = PropOffset("Engine.AnimNodeSequence.CurrentTime");
        oPrevT    = PropOffset("Engine.AnimNodeSequence.PreviousTime");
        oAnimSeq  = PropOffset("Engine.AnimNodeSequence.AnimSeq");
        oSeqLen   = PropOffset("Engine.AnimSequence.SequenceLength");
        oNotifies = PropOffset("Engine.AnimSequence.Notifies");
        clsNodeSeq = FindObject("AnimNodeSequence", FindObject("Class"));
    }
    if (oNodeSkel < 0 || oSeqName < 0 || oCurT < 0 || !clsNodeSeq) return false;

    static uintptr_t s_cachedComp = 0, s_cachedNode = 0, s_cachedSeq = 0;
    static uint32_t  s_cachedFN = 0;
    static float     s_cachedStartT = 0.0f;
    uintptr_t node = s_cachedNode;
    if (!node || !IsObj(node) || s_cachedComp != skelComp || s_cachedFN != animFName ||
        U32(node + oNodeSkel) != skelComp || U32(node + oSeqName) != animFName) {
        node = 0;
        std::vector<uintptr_t> nodes;
        CollectAnimNodes(skelComp, nodes);
        for (uintptr_t o : nodes) {
            if (!o || !IsObj(o) || !IsA(o, clsNodeSeq)) continue;
            if (U32(o + oNodeSkel) != skelComp) continue;
            if (U32(o + oSeqName) != animFName) continue;
            node = o;
            break;
        }
        if (!node) {
            Log("engine: EngineTickReverseSlotAnim fell back to ObjCount scan (visited=%u)", (unsigned)nodes.size());
            uint32_t cnt = ObjCount();
            for (uint32_t i = 0; i < cnt; ++i) {
                uintptr_t o = ObjAt(i);
                if (!o || !IsObj(o) || !IsA(o, clsNodeSeq)) continue;
                if (U32(o + oNodeSkel) != skelComp) continue;
                if (U32(o + oSeqName) != animFName) continue;
                node = o;
                break;
            }
        }
        s_cachedComp = skelComp;
        s_cachedFN = animFName;
        s_cachedNode = node;
        s_cachedSeq = 0;
        s_cachedStartT = 0.0f;
    }
    if (!node) return false;

    float p01 = std::min(std::max(normForward01, 0.0f), 1.0f);
    float len = 5.667f;
    uintptr_t sq = (oAnimSeq >= 0) ? U32(node + oAnimSeq) : 0;
    if (sq && IsObj(sq) && oSeqLen >= 0) {
        float l = 0.0f;
        if (Rd(sq + oSeqLen, &l, 4) && isfinite(l) && l > 0.1f && l < 60.0f) len = l;
    }
    if (s_cachedStartT <= 0.05f || (sq && sq != s_cachedSeq)) {
        s_cachedSeq = sq;
        float tHide = -1.0f;
        if (sq && IsObj(sq) && oNotifies >= 0) {
            TArr notifies = {};
            if (ReadArr(sq + oNotifies, notifies) && notifies.data >= 0x10000 && notifies.num > 0 && notifies.num <= 64) {
                uint32_t maxWords = std::min(notifies.num * 8u, 256u);
                for (uint32_t w = 0; w < maxWords; ++w) {
                    uintptr_t cand = U32(notifies.data + w * 4u);
                    if (cand < 0x10000 || !IsObj(cand)) continue;
                    char cn[96] = "", on[96] = "";
                    ObjName(ObjClass(cand), cn, sizeof cn);
                    ObjName(cand, on, sizeof on);
                    if (w > 0) {
                        float nt = -1.0f;
                        if (Rd(notifies.data + (w - 1u) * 4u, &nt, 4) && isfinite(nt) && nt > 0.05f && nt < len) {
                            Log("engine: AnimSequence notify t=%.3f cls=%s obj=%s", nt, cn, on);
                            if ((SubCI(cn, "ToggleHidden") || SubCI(on, "ToggleHidden")) && (tHide < 0.0f || nt < tHide)) {
                                tHide = nt;
                            }
                        }
                    }
                }
            }
        }
        float startT = (tHide > 0.35f) ? std::min(tHide - 0.05f, len * 0.85f) : (len * 0.85f);
        startT = std::min(std::max(startT, 0.65f), len * 0.92f);
        s_cachedStartT = startT;
        Log("engine: reverse tf window startT=%.3fs (tHide=%.3fs, len=%.3fs)", startT, tHide, len);
    }
    // Scrub smoothly back to t=0.0f (the pristine assembled Tank pose) via SetPosition(revT, false)
    // so UE3 invalidates the bone pose cache every frame WITHOUT firing ToggleHidden notifies!
    float revT = s_cachedStartT * (1.0f - p01);
    if (oRate >= 0) {
        float tiny = 0.0001f;
        memcpy((void*)(node + oRate), &tiny, 4);
    }
    if (oPlay >= 0 && mPlay) *(volatile uint32_t*)(node + oPlay) |= mPlay;
    if (oLoop >= 0 && mLoop) *(volatile uint32_t*)(node + oLoop) &= ~mLoop;
    static uintptr_t s_fnSetPos = 0;
    static uint16_t s_szSetPos = 0;
    static bool s_setPosSearched = false;
    if (!s_setPosSearched || (s_fnSetPos && !IsObj(s_fnSetPos))) {
        s_setPosSearched = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        s_fnSetPos = fnCls ? FindObject("Engine.AnimNodeSequence.SetPosition", fnCls) : 0;
        if (s_fnSetPos) s_szSetPos = EngineFuncParmsSize(s_fnSetPos);
    }
    if (s_fnSetPos && s_szSetPos >= 4 && s_szSetPos <= 16) {
        alignas(16) uint8_t pbuf[16] = {};
        memcpy(pbuf, &revT, 4);
        // bFireNotifies = false (zeroed)
        EngineProcessEvent(node, s_fnSetPos, pbuf);
    } else {
        if (oPrevT >= 0) memcpy((void*)(node + oPrevT), &revT, 4);
        memcpy((void*)(node + oCurT), &revT, 4);
    }
    return true;
}

// =================================================================================================
// PhysX NxActor Rigid-Body Helpers (0.6)
// Verified from TWFC.exe UPrimitiveComponent vtable & PhysX 2.8 NxActor vtable:
//   UPrimitiveComponent: +0x184 SetRBPosition, +0x18C SetRBRotationQuat, +0x190 WakeRigidBody, +0x1EC GetNxActor
//   NxActor: +0x74 isDynamic, +0xE0 setLinearVelocity, +0xE4 setAngularVelocity, +0x120 addForce(v, mode, wake),
//            +0x164 raiseBodyFlag, +0x168 clearBodyFlag, +0x16C readBodyFlag (0x1=DISABLE_GRAVITY, 0x80=KINEMATIC)
// =================================================================================================

uintptr_t EngineRBGetBody(uintptr_t primComp, uint32_t boneName)
{
    uintptr_t pCls = PrimCls();
    if (!g_imgLo || !primComp || !IsObj(primComp) || (pCls && !IsA(primComp, pCls))) return 0;
    uintptr_t vt = U32(primComp);
    if (vt < g_imgLo || vt >= g_imgHi) return 0;
    uintptr_t fn = U32(vt + 0x1EC);   // UPrimitiveComponent::GetNxActor(FName BoneName)
    if (fn < g_imgLo || fn >= g_imgHi) return 0;
    uintptr_t nx = SehGetNxActor(fn, primComp, boneName);
    return nx >= 0x10000 ? nx : 0;
}

bool EngineRBIsDynamic(uintptr_t primComp, uint32_t boneName)
{
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    return nx != 0 && SehNxIsDynamic(nx);
}

bool EngineRBWake(uintptr_t primComp, uint32_t boneName)
{
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x190) : 0;
    return fn >= g_imgLo && fn < g_imgHi && SehPrimCallU32(fn, primComp, boneName);
}

bool EngineRBSetPosition(uintptr_t primComp, const float posUU[3], uint32_t boneName)
{
    if (!posUU || !isfinite(posUU[0]) || !isfinite(posUU[1]) || !isfinite(posUU[2])) return false;
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x184) : 0;
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    float p[3] = { posUU[0], posUU[1], posUU[2] };
    return SehPrimCallPtrU32(fn, primComp, p, boneName);
}

bool EngineRBSetRotation(uintptr_t primComp, const float quatXYZW[4], uint32_t boneName)
{
    if (!quatXYZW || !isfinite(quatXYZW[0]) || !isfinite(quatXYZW[1]) || !isfinite(quatXYZW[2]) || !isfinite(quatXYZW[3]))
        return false;
    float l2 = quatXYZW[0] * quatXYZW[0] + quatXYZW[1] * quatXYZW[1] + quatXYZW[2] * quatXYZW[2] + quatXYZW[3] * quatXYZW[3];
    if (l2 < 1e-6f) return false;
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x18C) : 0;
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    float inv = 1.0f / sqrtf(l2);
    float q[4] = { quatXYZW[0] * inv, quatXYZW[1] * inv, quatXYZW[2] * inv, quatXYZW[3] * inv };
    return SehPrimCallPtrU32(fn, primComp, q, boneName);
}

bool EngineRBSetLinearVelocity(uintptr_t primComp, const float velUU[3], uint32_t boneName)
{
    if (!velUU || !isfinite(velUU[0]) || !isfinite(velUU[1]) || !isfinite(velUU[2])) return false;
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    if (!nx || !SehNxIsDynamic(nx)) return false;
    float v[3] = { velUU[0] * kU2PScale, velUU[1] * kU2PScale, velUU[2] * kU2PScale };
    float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (sp > 120.0f) { float s = 120.0f / sp; v[0] *= s; v[1] *= s; v[2] *= s; }
    return SehNxVec3(nx, 0xE0u, v);
}

bool EngineRBSetAngularVelocity(uintptr_t primComp, const float angVelRad[3], uint32_t boneName)
{
    if (!angVelRad || !isfinite(angVelRad[0]) || !isfinite(angVelRad[1]) || !isfinite(angVelRad[2])) return false;
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    if (!nx || !SehNxIsDynamic(nx)) return false;
    float w[3] = { angVelRad[0], angVelRad[1], angVelRad[2] };
    float sp = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (sp > 25.0f) { float s = 25.0f / sp; w[0] *= s; w[1] *= s; w[2] *= s; }
    return SehNxVec3(nx, 0xE4u, w);
}

bool EngineRBApplyLinearImpulse(uintptr_t primComp, const float impMeters[3], uint32_t boneName)
{
    if (!impMeters || !isfinite(impMeters[0]) || !isfinite(impMeters[1]) || !isfinite(impMeters[2])) return false;
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    if (!nx || !SehNxIsDynamic(nx)) return false;
    float imp[3] = { impMeters[0], impMeters[1], impMeters[2] };
    float sp = sqrtf(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
    if (sp > 80.0f) { float s = 80.0f / sp; imp[0] *= s; imp[1] *= s; imp[2] *= s; }
    return SehNxAddForce(nx, imp, 1u /* NX_IMPULSE */, true);
}

bool EngineRBAddVelDelta(uintptr_t primComp, const float dvUU[3], uint32_t boneName)
{
    if (!dvUU || !isfinite(dvUU[0]) || !isfinite(dvUU[1]) || !isfinite(dvUU[2])) return false;
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    if (!nx || !SehNxIsDynamic(nx)) return false;
    float dv[3] = { dvUU[0] * kU2PScale, dvUU[1] * kU2PScale, dvUU[2] * kU2PScale };
    float sp = sqrtf(dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2]);
    if (sp > 60.0f) { float s = 60.0f / sp; dv[0] *= s; dv[1] *= s; dv[2] *= s; }
    return SehNxAddForce(nx, dv, 2u /* NX_VELOCITY_CHANGE */, true);
}

bool EngineRBSetGravityFactor(uintptr_t primComp, float factor, uint32_t boneName)
{
    uintptr_t nx = EngineRBGetBody(primComp, boneName);
    if (!nx || !SehNxIsDynamic(nx)) return false;
    // PhysX NX_BF_DISABLE_GRAVITY = 0x1
    return SehNxBodyFlag(nx, factor <= 0.01f, 0x1u);
}

bool EngineRBClampUpwardVel(uintptr_t primComp, const float curVelUU[3], float maxUpZ, float maxAngSpeed)
{
    if (!primComp || !curVelUU || !IsObj(primComp)) return false;
    bool did = false;
    if (curVelUU[2] > maxUpZ) {
        float clamped[3] = { curVelUU[0], curVelUU[1], maxUpZ };
        if (EngineRBSetLinearVelocity(primComp, clamped, 0)) did = true;
    }
    if (maxAngSpeed >= 0.0f && maxAngSpeed <= 1.0f) {
        float zeroW[3] = { 0.0f, 0.0f, 0.0f };
        if (EngineRBSetAngularVelocity(primComp, zeroW, 0)) did = true;
    }
    return did;
}

bool EngineRBLevelOrientation(uintptr_t primComp, float yawRad, float maxTiltRad)
{
    if (!primComp || !IsObj(primComp)) return false;
    float m[16] = {};
    if (!EngineCompLocalToWorld(primComp, m)) return false;
    // Local Z axis in world space is m[8..10]; check if tilted past maxTiltRad
    float zLen = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    if (zLen < 1e-4f) return false;
    float upZ = m[10] / zLen;
    if (upZ >= cosf(maxTiltRad)) return false;
    float halfY = yawRad * 0.5f;
    float levelQ[4] = { 0.0f, 0.0f, sinf(halfY), cosf(halfY) };
    bool ok = EngineRBSetRotation(primComp, levelQ, 0);
    float zeroW[3] = { 0.0f, 0.0f, 0.0f };
    EngineRBSetAngularVelocity(primComp, zeroW, 0);
    return ok;
}

uintptr_t EngineFindShockwaveParticleSystem()
{
    static uintptr_t s_cached = 0;
    if (s_cached && IsObj(s_cached)) return s_cached;
    s_cached = 0;
    uintptr_t clsPS = FindObject("ParticleSystem", FindObject("Class"));
    if (!clsPS) return 0;
    struct Cand { uintptr_t obj; int score; char path[192]; };
    Cand top[8] = {};
    int topN = 0;
    uint32_t cnt = ObjCount();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsObj(o) || !IsA(o, clsPS)) continue;
        char path[192] = "";
        if (!ObjPath(o, path, sizeof path) || !path[0]) continue;
        if (SubCI(path, "Default__")) continue;
        int score = 0;
        if (SubCI(path, "Shockwave")) score += 45;
        if (SubCI(path, "Stomp") || SubCI(path, "GroundSlam") || SubCI(path, "Slam")) score += 40;
        if (SubCI(path, "SoldierTank")) score += 20;
        if (SubCI(path, "Explosion") || SubCI(path, "Explode")) score += 22;
        if (SubCI(path, "TankCannon") || SubCI(path, "Rocket")) score += 16;
        if (SubCI(path, "Impact") || SubCI(path, "Debris") || SubCI(path, "Blast")) score += 14;
        if (SubCI(path, "Warcry") || SubCI(path, "Ring") || SubCI(path, "Wave")) score += 12;
        if (SubCI(path, "_Trail") || SubCI(path, "Tracer") || SubCI(path, "Muzzle") ||
            SubCI(path, "Casing") || SubCI(path, "Shell") || SubCI(path, "HUD") || SubCI(path, "Icon"))
            score -= 35;
        if (score <= 0) continue;
        if (topN < 8 || score > top[topN - 1].score) {
            int pos = topN < 8 ? topN++ : 7;
            while (pos > 0 && score > top[pos - 1].score) {
                top[pos] = top[pos - 1];
                --pos;
            }
            top[pos].obj = o;
            top[pos].score = score;
            memcpy(top[pos].path, path, sizeof(path));
        }
    }
    uintptr_t best = (topN > 0) ? top[0].obj : 0;
    int bestScore = (topN > 0) ? top[0].score : 0;
    if (!best) {
        uintptr_t warCdo = FindObject("TransGame.Default__TnAbilityWarcry");
        int oEff = PropOffset("TransGame.TnAbility.OnTriggerEffect");
        if (warCdo && oEff >= 0) {
            uintptr_t eff = U32(warCdo + oEff);
            if (eff && IsObj(eff) && IsA(eff, clsPS)) best = eff;
        }
    }
    s_cached = best;
    for (int i = 0; i < topN; ++i) {
        Log("engine: ps cand[%d] score=%d obj=%08X path=%s", i, top[i].score, (unsigned)top[i].obj, top[i].path);
    }
    if (best) {
        char p[192] = "";
        ObjPath(best, p, sizeof p);
        Log("engine: shockwave ParticleSystem=%08X (score=%d, path=%s)", (unsigned)best, bestScore, p);
    }
    return best;
}

uintptr_t EngineFindExplosionParticleSystem()
{
    static uintptr_t s_cachedExp = 0;
    if (s_cachedExp && IsObj(s_cachedExp)) return s_cachedExp;
    s_cachedExp = 0;
    uintptr_t clsPS = FindObject("ParticleSystem", FindObject("Class"));
    if (!clsPS) return 0;
    struct Cand { uintptr_t obj; int score; char path[192]; };
    Cand top[5] = {};
    int topN = 0;
    uint32_t cnt = ObjCount();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsObj(o) || !IsA(o, clsPS)) continue;
        char path[192] = "";
        if (!ObjPath(o, path, sizeof path) || !path[0]) continue;
        if (SubCI(path, "Default__")) continue;
        int score = 0;
        if (SubCI(path, "Explosion") || SubCI(path, "Explode")) score += 45;
        if (SubCI(path, "Blast") || SubCI(path, "Detonat")) score += 30;
        if (SubCI(path, "TankCannon") || SubCI(path, "Rocket") || SubCI(path, "Artillery") || SubCI(path, "Grenade")) score += 24;
        if (SubCI(path, "SoldierTank") || SubCI(path, "Destroyer")) score += 16;
        if (SubCI(path, "Shockwave") || SubCI(path, "Fire") || SubCI(path, "Burst")) score += 12;
        if (SubCI(path, "_Trail") || SubCI(path, "Tracer") || SubCI(path, "Muzzle") ||
            SubCI(path, "Casing") || SubCI(path, "Shell") || SubCI(path, "HUD") ||
            SubCI(path, "Icon") || SubCI(path, "Small") || SubCI(path, "Sparks"))
            score -= 40;
        if (score <= 0) continue;
        if (topN < 5 || score > top[topN - 1].score) {
            int pos = topN < 5 ? topN++ : 4;
            while (pos > 0 && score > top[pos - 1].score) {
                top[pos] = top[pos - 1];
                --pos;
            }
            top[pos].obj = o;
            top[pos].score = score;
            memcpy(top[pos].path, path, sizeof(path));
        }
    }
    uintptr_t best = (topN > 0) ? top[0].obj : 0;
    s_cachedExp = best;
    for (int i = 0; i < topN; ++i) {
        Log("engine: exp cand[%d] score=%d obj=%08X path=%s", i, top[i].score, (unsigned)top[i].obj, top[i].path);
    }
    return best;
}

uintptr_t EngineFindProjectileTrailParticleSystem()
{
    static uintptr_t s_cachedTrail = 0;
    if (s_cachedTrail && IsObj(s_cachedTrail)) return s_cachedTrail;
    s_cachedTrail = 0;
    uintptr_t clsPS = FindObject("ParticleSystem", FindObject("Class"));
    if (!clsPS) return EngineFindExplosionParticleSystem();
    uintptr_t best = 0;
    int bestScore = 0;
    char bestPath[192] = "";
    uint32_t cnt = ObjCount();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsObj(o) || !IsA(o, clsPS)) continue;
        char path[192] = "";
        if (!ObjPath(o, path, sizeof path) || !path[0]) continue;
        if (SubCI(path, "Default__")) continue;
        int score = 0;
        if (SubCI(path, "Trail_MangaRocket") || SubCI(path, "Trail_Corruptor")) score += 55;
        if (SubCI(path, "TankCannon") && SubCI(path, "Trail")) score += 50;
        if (SubCI(path, "Trail_") || SubCI(path, "Tracer") || SubCI(path, "Missile") ||
            SubCI(path, "Rocket") || SubCI(path, "Plasma") || SubCI(path, "Laser") || SubCI(path, "Beam"))
            score += 35;
        if (SubCI(path, "Shell") || SubCI(path, "Bullet") || SubCI(path, "Projectile") || SubCI(path, "FX_TankCannon"))
            score += 20;
        if (SubCI(path, "HUD") || SubCI(path, "Icon") || SubCI(path, "Smoke") || SubCI(path, "Dust") ||
            SubCI(path, "Steam") || SubCI(path, "Water") || SubCI(path, "Snow") || SubCI(path, "Rain") ||
            SubCI(path, "Casing"))
            score -= 40;
        if (score > bestScore) {
            bestScore = score;
            best = o;
            memcpy(bestPath, path, sizeof(bestPath));
        }
    }
    if (!best) best = EngineFindExplosionParticleSystem();
    s_cachedTrail = best;
    if (best) Log("engine: projectile trail ParticleSystem=%08X (score=%d, path=%s)", (unsigned)best, bestScore, bestPath);
    return best;
}

uintptr_t EngineFindMuzzleFlashParticleSystem()
{
    static uintptr_t s_cachedMuzzle = 0;
    if (s_cachedMuzzle && IsObj(s_cachedMuzzle)) return s_cachedMuzzle;
    s_cachedMuzzle = 0;
    uintptr_t clsPS = FindObject("ParticleSystem", FindObject("Class"));
    if (!clsPS) return EngineFindExplosionParticleSystem();
    uintptr_t best = 0;
    int bestScore = 0;
    char bestPath[192] = "";
    uint32_t cnt = ObjCount();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsObj(o) || !IsA(o, clsPS)) continue;
        char path[192] = "";
        if (!ObjPath(o, path, sizeof path) || !path[0]) continue;
        if (SubCI(path, "Default__")) continue;
        int score = 0;
        if (SubCI(path, "Muzzle") || SubCI(path, "Squib_HomRocket") || SubCI(path, "OS_Rocket_Blast")) score += 50;
        if (SubCI(path, "TankCannon") || SubCI(path, "Flash") || SubCI(path, "Fire") || SubCI(path, "Burst")) score += 35;
        if (SubCI(path, "Explosion_GrenadeLauncher") || SubCI(path, "Blast")) score += 20;
        if (SubCI(path, "HUD") || SubCI(path, "Icon") || SubCI(path, "Trail") || SubCI(path, "Smoke")) score -= 40;
        if (score > bestScore) {
            bestScore = score;
            best = o;
            memcpy(bestPath, path, sizeof(bestPath));
        }
    }
    if (!best) best = EngineFindExplosionParticleSystem();
    s_cachedMuzzle = best;
    if (best) Log("engine: muzzle flash ParticleSystem=%08X (score=%d, path=%s)", (unsigned)best, bestScore, bestPath);
    return best;
}

bool EngineSpawnEmitterAtLocation(uintptr_t worldInfo, uintptr_t particleSys, const float loc[3], const int rot[3], float scale, uintptr_t* outActor, float lifeSpan)
{
    if (!worldInfo || !particleSys || !loc || !IsObj(worldInfo) || !IsObj(particleSys)) return false;
    if (!isfinite(loc[0]) || !isfinite(loc[1]) || !isfinite(loc[2])) return false;

    static bool s_init = false;
    static uintptr_t s_emCls = 0, s_defEm = 0, s_defPsc = 0;
    static uintptr_t s_fnSetTpl = 0, s_fnActSys = 0, s_fnSetHidden = 0;
    static uint16_t s_szSetTpl = 0, s_szActSys = 0, s_szSetHidden = 0;
    static int s_offSetTpl = -1, s_offActReset = -1, s_offHidden = -1;
    static uint32_t mActReset = 0, mHiddenArg = 0;
    static int oPsc = -1, oTpl = -1, oDrawScale = -1, oLifeSpan = -1, oAutoAct = -1;
    static int oPscScale = -1, oPscNeedsReatt = -1, oEmInst = -1, oPscIsAct = -1, oPscAtt = -1, oPscSup = -1;
    static uint32_t mAutoAct = 0, mPscNeedsReatt = 0, mPscIsAct = 0, mPscAtt = 0, mPscSup = 0;
    static bool s_loggedOnce = false;

    auto resolvePscFuncs = [&](uintptr_t pscCls) {
        if (!pscCls || !IsObj(pscCls)) return;
        if (!s_fnSetTpl) {
            s_fnSetTpl = EngineFindFunctionOnClass(pscCls, "SetTemplate");
            if (s_fnSetTpl) {
                s_szSetTpl  = EngineFuncParmsSize(s_fnSetTpl);
                s_offSetTpl = EngineFuncParamOffset(s_fnSetTpl, "NewTemplate");
                if (s_offSetTpl < 0) s_offSetTpl = EngineFuncParamOffset(s_fnSetTpl, "Template");
                if (s_offSetTpl < 0 && s_szSetTpl >= 4 && s_szSetTpl <= 32) s_offSetTpl = 0;
            }
        }
        if (!s_fnActSys) {
            s_fnActSys = EngineFindFunctionOnClass(pscCls, "ActivateSystem");
            if (s_fnActSys) {
                s_szActSys = EngineFuncParmsSize(s_fnActSys);
                s_offActReset = EngineFuncParamOffset(s_fnActSys, "bReset", &mActReset);
            }
        }
    };

    if (!s_init) {
        s_init = true;
        s_emCls  = FindObject("Engine.EmitterSpawnable");
        s_defEm  = s_emCls ? FindObject("Engine.Default__EmitterSpawnable") : 0;
        s_defPsc = s_defEm ? FindObject("Engine.Default__EmitterSpawnable.ParticleSystemComponent0") : 0;
        if (!s_emCls) {
            s_emCls  = FindObject("Engine.Emitter");
            s_defEm  = s_emCls ? FindObject("Engine.Default__Emitter") : 0;
            s_defPsc = s_defEm ? FindObject("Engine.Default__Emitter.ParticleSystemComponent0") : 0;
        }
        oPsc           = PropOffset("Engine.Emitter.ParticleSystemComponent");
        oTpl           = PropOffset("Engine.ParticleSystemComponent.Template");
        oDrawScale     = PropOffset("Engine.Actor.DrawScale");
        oLifeSpan      = PropOffset("Engine.Actor.LifeSpan");
        oAutoAct       = PropOffset("Engine.ParticleSystemComponent.bAutoActivate", &mAutoAct);
        oPscScale      = PropOffset("Engine.PrimitiveComponent.Scale");
        oPscNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mPscNeedsReatt);
        oEmInst        = PropOffset("Engine.ParticleSystemComponent.EmitterInstances");
        oPscIsAct      = PropOffset("Engine.ParticleSystemComponent.bIsActive", &mPscIsAct);
        oPscAtt        = PropOffset("Engine.ActorComponent.bAttached", &mPscAtt);
        oPscSup        = PropOffset("Engine.ParticleSystemComponent.bSuppressSpawning", &mPscSup);
        uintptr_t pscCls = FindObject("Engine.ParticleSystemComponent");
        if (!pscCls && s_defPsc && IsObj(s_defPsc)) pscCls = ObjClass(s_defPsc);
        resolvePscFuncs(pscCls);
        if (s_emCls) {
            s_fnSetHidden = EngineFindFunctionOnClass(s_emCls, "SetHidden");
            if (s_fnSetHidden) {
                s_szSetHidden = EngineFuncParmsSize(s_fnSetHidden);
                s_offHidden = EngineFuncParamOffset(s_fnSetHidden, "bNewHidden", &mHiddenArg);
            }
        }
        Log("engine: EmitterSpawnable=%08X def=%08X defPsc=%08X oPsc=0x%X oTpl=0x%X setTpl=%08X(%u) act=%08X(%u)",
            (unsigned)s_emCls, (unsigned)s_defEm, (unsigned)s_defPsc, oPsc, oTpl,
            (unsigned)s_fnSetTpl, (unsigned)s_szSetTpl, (unsigned)s_fnActSys, (unsigned)s_szActSys);
    }
    if (!s_emCls || !IsObj(s_emCls)) return false;

    const float wantScale = fminf(fmaxf(scale, 0.1f), 12.0f);
    uint32_t origTpl = 0;
    float origScale = 1.0f, origPscScale = 1.0f;
    uint32_t origAuto = 0, origDefFlags = 0, origPscFlags = 0;
    const bool tweakTpl      = (s_defPsc && IsObj(s_defPsc) && oTpl >= 0);
    const bool tweakDs       = (s_defEm  && IsObj(s_defEm)  && oDrawScale >= 0);
    const bool tweakAuto     = (s_defPsc && IsObj(s_defPsc) && oAutoAct >= 0 && mAutoAct);
    const bool tweakDefHid   = (s_defEm  && IsObj(s_defEm));
    const bool tweakPscHid   = (s_defPsc && IsObj(s_defPsc));
    const bool tweakPscScale = (s_defPsc && IsObj(s_defPsc) && oPscScale >= 0);
    if (tweakTpl)      { origTpl = U32(s_defPsc + oTpl); *(volatile uint32_t*)(s_defPsc + oTpl) = (uint32_t)particleSys; }
    if (tweakDs)       { Rd(s_defEm + oDrawScale, &origScale, 4); *(volatile float*)(s_defEm + oDrawScale) = wantScale; }
    if (tweakPscScale) { Rd(s_defPsc + oPscScale, &origPscScale, 4); *(volatile float*)(s_defPsc + oPscScale) = wantScale; }
    if (tweakAuto)     { origAuto = U32(s_defPsc + oAutoAct); *(volatile uint32_t*)(s_defPsc + oAutoAct) = (origAuto | mAutoAct) & ~mPscSup; }
    if (tweakDefHid)   { origDefFlags = U32(s_defEm + 0x78u); *(volatile uint32_t*)(s_defEm + 0x78u) = origDefFlags & ~5u; }
    if (tweakPscHid)   { origPscFlags = U32(s_defPsc + 0xF0u); *(volatile uint32_t*)(s_defPsc + 0xF0u) = origPscFlags & ~4u; }

    int useRot[3] = { rot ? rot[0] : 0, rot ? rot[1] : 0, rot ? rot[2] : 0 };
    uintptr_t act = EngineSpawnActor(s_emCls, loc, useRot, 0, true);

    if (tweakTpl)      *(volatile uint32_t*)(s_defPsc + oTpl) = origTpl;
    if (tweakDs)       *(volatile float*)(s_defEm + oDrawScale) = origScale;
    if (tweakPscScale) *(volatile float*)(s_defPsc + oPscScale) = origPscScale;
    if (tweakAuto)     *(volatile uint32_t*)(s_defPsc + oAutoAct) = origAuto;
    if (tweakDefHid)   *(volatile uint32_t*)(s_defEm + 0x78u) = origDefFlags;
    if (tweakPscHid)   *(volatile uint32_t*)(s_defPsc + 0xF0u) = origPscFlags;

    if (!act || !IsObj(act)) return false;

    *(volatile uint32_t*)(act + 0x78u) &= ~5u;   // clear bStatic + bHidden fallback
    if (s_fnSetHidden && s_szSetHidden <= 16) {
        alignas(16) uint8_t hbuf[16] = {};
        (void)s_offHidden; (void)mHiddenArg;
        EngineProcessEvent(act, s_fnSetHidden, hbuf);
    }
    if (oDrawScale >= 0) *(volatile float*)(act + oDrawScale) = wantScale;
    const float wantLife = fminf(fmaxf(lifeSpan, 0.05f), 10.0f);
    if (oLifeSpan >= 0)  *(volatile float*)(act + oLifeSpan)  = wantLife;
    if (outActor) *outActor = act;

    uintptr_t psc = (oPsc >= 0) ? U32(act + oPsc) : 0;
    if (psc && IsObj(psc)) {
        if (!s_fnSetTpl || !s_fnActSys) resolvePscFuncs(ObjClass(psc));
        *(volatile uint32_t*)(psc + 0xF0u) &= ~4u;   // clear PrimitiveComponent.HiddenGame
        if (oPscScale >= 0) *(volatile float*)(psc + oPscScale) = wantScale;
        if (oAutoAct >= 0 && mAutoAct) {
            uint32_t av = U32(psc + oAutoAct) | mAutoAct;
            *(volatile uint32_t*)(psc + oAutoAct) = av;
        }
        if (s_fnSetTpl && s_szSetTpl >= 4 && s_szSetTpl <= 64 && s_offSetTpl >= 0 && (uint16_t)(s_offSetTpl + 4) <= s_szSetTpl) {
            if (oTpl >= 0) *(volatile uint32_t*)(psc + oTpl) = 0;   // ensure SetTemplate initializes rather than early-returning
            alignas(16) uint8_t tbuf[64] = {};
            uint32_t ps32 = (uint32_t)particleSys;
            memcpy(tbuf + s_offSetTpl, &ps32, 4);
            EngineProcessEvent(psc, s_fnSetTpl, tbuf);
        } else if (oTpl >= 0) {
            *(volatile uint32_t*)(psc + oTpl) = (uint32_t)particleSys;
        }
        if (s_fnActSys && s_szActSys <= 64) {
            alignas(16) uint8_t abuf[64] = {};
            if (s_offActReset >= 0 && mActReset && (uint16_t)(s_offActReset + 4) <= s_szActSys) {
                memcpy(abuf + s_offActReset, &mActReset, 4);
            } else if (s_szActSys >= 4) {
                uint32_t one = 1;
                memcpy(abuf, &one, 4);
            }
            EngineProcessEvent(psc, s_fnActSys, abuf);
        }
        if (oPscNeedsReatt >= 0 && mPscNeedsReatt) {
            uint32_t nv = U32(psc + oPscNeedsReatt) | mPscNeedsReatt;
            *(volatile uint32_t*)(psc + oPscNeedsReatt) = nv;
        }
    }

    if (!s_loggedOnce) {
        s_loggedOnce = true;
        uint32_t postTpl = (psc && IsObj(psc) && oTpl >= 0) ? U32(psc + oTpl) : 0;
        uint32_t emInstN = (psc && IsObj(psc) && oEmInst >= 0) ? U32(psc + oEmInst + 4) : 0;
        int isAtt = (psc && IsObj(psc) && oPscAtt >= 0 && mPscAtt && (U32(psc + oPscAtt) & mPscAtt)) ? 1 : 0;
        int isAct = (psc && IsObj(psc) && oPscIsAct >= 0 && mPscIsAct && (U32(psc + oPscIsAct) & mPscIsAct)) ? 1 : 0;
        int isHid = (psc && IsObj(psc) && (U32(psc + 0xF0u) & 4u)) ? 1 : 0;
        int isSup = (psc && IsObj(psc) && oPscSup >= 0 && mPscSup && (U32(psc + oPscSup) & mPscSup)) ? 1 : 0;
        Log("engine: spawned EmitterSpawnable=%08X psc=%08X ps=%08X postTpl=%08X emInst=%u att=%d act=%d hid=%d sup=%d scale=%.2f at (%.0f,%.0f,%.0f)",
            (unsigned)act, (unsigned)psc, (unsigned)particleSys, (unsigned)postTpl,
            emInstN, isAtt, isAct, isHid, isSup, wantScale, loc[0], loc[1], loc[2]);
    }
    return true;
}

bool EngineApplySkeletalMeshKit(uintptr_t skelComp, uintptr_t skelMesh, uintptr_t physAsset, uintptr_t animTree, uintptr_t animSet0)
{
    if (!skelComp || !skelMesh || !IsObj(skelComp) || !IsObj(skelMesh)) return false;

    static int oMats = -2, oSkel = -2, oPhys = -2, oAnimSets = -2, oNeedsReatt = -2;
    static uint32_t mNeedsReatt = 0;
    if (oMats == -2) {
        oMats       = PropOffset("Engine.MeshComponent.Materials");
        oSkel       = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oPhys       = PropOffset("Engine.SkeletalMeshComponent.PhysicsAsset");
        oAnimSets   = PropOffset("Engine.SkeletalMeshComponent.AnimSets");
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
    }

    // Clear Barricade/donor material overrides so the new SkeletalMesh uses its own Destroyer materials
    if (oMats >= 0) {
        TArr mats = {};
        if (ReadArr(skelComp + oMats, mats) && mats.num > 0 && mats.num <= 64) {
            uint32_t zero = 0;
            memcpy((void*)(skelComp + oMats + 4), &zero, 4);
        }
    }

    uintptr_t cls = ObjClass(skelComp);
    uintptr_t fnSetSkel = EngineFindFunctionOnClass(cls, "SetSkeletalMesh");
    if (fnSetSkel) {
        uint16_t sz = EngineFuncParmsSize(fnSetSkel);
        int oNewMesh = EngineFuncParamOffset(fnSetSkel, "NewMesh");
        if (oNewMesh < 0) oNewMesh = 0;
        if (sz >= 4 && sz <= 64 && (uint16_t)(oNewMesh + 4) <= sz) {
            alignas(16) uint8_t buf[64] = {};
            uint32_t m32 = (uint32_t)skelMesh;
            memcpy(buf + oNewMesh, &m32, 4);
            EngineProcessEvent(skelComp, fnSetSkel, buf);
        }
    } else if (oSkel >= 0) {
        uint32_t m32 = (uint32_t)skelMesh;
        memcpy((void*)(skelComp + oSkel), &m32, 4);
    }

    if (physAsset && IsObj(physAsset)) {
        uintptr_t fnSetPhys = EngineFindFunctionOnClass(cls, "SetPhysicsAsset");
        if (fnSetPhys) {
            uint16_t sz = EngineFuncParmsSize(fnSetPhys);
            int oNewPa = EngineFuncParamOffset(fnSetPhys, "NewPhysicsAsset");
            if (oNewPa < 0) oNewPa = 0;
            uint32_t mForce = 0;
            int oForce = EngineFuncParamOffset(fnSetPhys, "bForceReInit", &mForce);
            if (sz >= 4 && sz <= 64 && (uint16_t)(oNewPa + 4) <= sz) {
                alignas(16) uint8_t buf[64] = {};
                uint32_t p32 = (uint32_t)physAsset;
                memcpy(buf + oNewPa, &p32, 4);
                if (oForce >= 0 && mForce && (uint16_t)(oForce + 4) <= sz) memcpy(buf + oForce, &mForce, 4);
                EngineProcessEvent(skelComp, fnSetPhys, buf);
            }
        }
        if (oPhys >= 0 && U32(skelComp + oPhys) != (uint32_t)physAsset) {
            uint32_t p32 = (uint32_t)physAsset;
            memcpy((void*)(skelComp + oPhys), &p32, 4);
        }
    }

    if (animTree && IsObj(animTree)) {
        uintptr_t fnSetAt = EngineFindFunctionOnClass(cls, "SetAnimTreeTemplate");
        if (fnSetAt) {
            uint16_t sz = EngineFuncParmsSize(fnSetAt);
            int oNewAt = EngineFuncParamOffset(fnSetAt, "NewTemplate");
            if (oNewAt < 0) oNewAt = 0;
            if (sz >= 4 && sz <= 64 && (uint16_t)(oNewAt + 4) <= sz) {
                alignas(16) uint8_t buf[64] = {};
                uint32_t a32 = (uint32_t)animTree;
                memcpy(buf + oNewAt, &a32, 4);
                EngineProcessEvent(skelComp, fnSetAt, buf);
            }
        }
    }

    if (animSet0 && IsObj(animSet0) && oAnimSets >= 0) {
        TArr sets = {};
        if (ReadArr(skelComp + oAnimSets, sets) && sets.data >= 0x10000 && sets.max >= 1 && sets.max <= 64) {
            uint32_t a32 = (uint32_t)animSet0;
            memcpy((void*)sets.data, &a32, 4);
            uint32_t one = 1;
            memcpy((void*)(skelComp + oAnimSets + 4), &one, 4);
        }
        uintptr_t fnUpd = EngineFindFunctionOnClass(cls, "UpdateAnimations");
        if (fnUpd) {
            uint16_t sz = EngineFuncParmsSize(fnUpd);
            if (sz <= 32) {
                alignas(16) uint8_t buf[32] = {};
                EngineProcessEvent(skelComp, fnUpd, buf);
            }
        }
    }

    if (oNeedsReatt >= 0 && mNeedsReatt) {
        uint32_t nv = U32(skelComp + oNeedsReatt) | mNeedsReatt;
        memcpy((void*)(skelComp + oNeedsReatt), &nv, 4);
    }

    uintptr_t postSkel = (oSkel >= 0) ? U32(skelComp + oSkel) : 0;
    char smName[96] = "none";
    if (postSkel && IsObj(postSkel)) ObjName(postSkel, smName, sizeof smName);
    Log("engine: applied SkeletalMeshKit comp=%08X skel=%08X phys=%08X at=%08X aset=%08X -> postSkel=%08X (%s)",
        (unsigned)skelComp, (unsigned)skelMesh, (unsigned)physAsset, (unsigned)animTree, (unsigned)animSet0,
        (unsigned)postSkel, smName);
    return postSkel == skelMesh;
}

void EngineDumpMeshBones(uintptr_t skelMesh, const char* tag)
{
    if (!skelMesh || !IsObj(skelMesh)) return;
    uintptr_t refData = U32(skelMesh + 0x68);
    uint32_t nRef = U32(skelMesh + 0x6C);
    if (!refData || nRef == 0 || nRef > 400) return;
    char smPath[128] = "?";
    ObjPath(skelMesh, smPath, sizeof smPath);
    Log("engine: boneDump[%s] %s (%u bones):", tag ? tag : "?", smPath, nRef);
    for (uint32_t i = 0; i < nRef; ++i) {
        uint32_t fn = U32(refData + i * 0x40);
        int32_t parent = -1;
        Rd(refData + i * 0x40 + 0x34, &parent, 4);
        char bname[96] = "?";
        if (fn) FNameStr(fn, bname, sizeof bname);
        Log("engine:   bone[%02u] parent=%2d name=%s", i, parent, bname);
    }
}

bool EngineCompLocalToWorld(uintptr_t primComp, float outL2W[16])
{
    if (!primComp || !outL2W || !IsObj(primComp)) return false;
    static int oL2W = -2;
    if (oL2W == -2) oL2W = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (oL2W <= 0 || !Rd(primComp + oL2W, outL2W, 16 * sizeof(float))) return false;
    for (int i = 0; i < 16; ++i) if (!isfinite(outL2W[i])) return false;
    return true;
}

static void Mat33ToQuatXYZW(const float r[3][3], float q[4])
{
    float tr = r[0][0] + r[1][1] + r[2][2];
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (r[2][1] - r[1][2]) / s;
        q[1] = (r[0][2] - r[2][0]) / s;
        q[2] = (r[1][0] - r[0][1]) / s;
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        float s = sqrtf(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f;
        q[3] = (r[2][1] - r[1][2]) / s;
        q[0] = 0.25f * s;
        q[1] = (r[0][1] + r[1][0]) / s;
        q[2] = (r[0][2] + r[2][0]) / s;
    } else if (r[1][1] > r[2][2]) {
        float s = sqrtf(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f;
        q[3] = (r[0][2] - r[2][0]) / s;
        q[0] = (r[0][1] + r[1][0]) / s;
        q[1] = 0.25f * s;
        q[2] = (r[1][2] + r[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f;
        q[3] = (r[1][0] - r[0][1]) / s;
        q[0] = (r[0][2] + r[2][0]) / s;
        q[1] = (r[1][2] + r[2][1]) / s;
        q[2] = 0.25f * s;
    }
    float l = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-6f) { q[0] /= l; q[1] /= l; q[2] /= l; q[3] /= l; }
    else { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
}

bool EngineFindClosestRBBone(uintptr_t primComp, const float posUU[3], uint32_t& outBoneFN,
                             float outPosUU[3], float outQuat[4], char* outName, int outNameCap)
{
    outBoneFN = 0;
    if (!primComp || !posUU || !IsObj(primComp)) return false;
    float l2w[16] = {};
    if (!EngineCompLocalToWorld(primComp, l2w)) return false;
    // WFC SkeletalMeshComponent offsets (verified in ik.cpp): SkelMesh +0x1BC, SpaceBases +0x1EC, RefSkeleton +0x68 (stride 0x40)
    uintptr_t skel = U32(primComp + 0x1BC);
    uintptr_t bases = U32(primComp + 0x1EC);
    uint32_t nBases = U32(primComp + 0x1F0);
    if (!skel || !bases || nBases == 0 || nBases > 400) return false;
    uintptr_t refData = U32(skel + 0x68);
    uint32_t nRef = U32(skel + 0x6C);
    if (!refData || nRef == 0 || nRef > 400) return false;
    uint32_t cnt = nBases < nRef ? nBases : nRef;

    float bestD2 = 1e18f;
    uint32_t bestFN = 0;
    float bestPos[3] = {}, bestM[16] = {};
    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t fn = U32(refData + i * 0x40);
        if (!fn || !EngineRBIsDynamic(primComp, fn)) continue;
        float bm[16] = {};
        if (!Rd(bases + i * 64, bm, 64)) continue;
        float wx = bm[12] * l2w[0] + bm[13] * l2w[4] + bm[14] * l2w[8]  + l2w[12];
        float wy = bm[12] * l2w[1] + bm[13] * l2w[5] + bm[14] * l2w[9]  + l2w[13];
        float wz = bm[12] * l2w[2] + bm[13] * l2w[6] + bm[14] * l2w[10] + l2w[14];
        if (!isfinite(wx) || !isfinite(wy) || !isfinite(wz)) continue;
        float dx = wx - posUU[0], dy = wy - posUU[1], dz = wz - posUU[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < bestD2) {
            bestD2 = d2;
            bestFN = fn;
            bestPos[0] = wx; bestPos[1] = wy; bestPos[2] = wz;
            memcpy(bestM, bm, sizeof bestM);
        }
    }
    if (!bestFN) return false;
    outBoneFN = bestFN;
    if (outPosUU) { outPosUU[0] = bestPos[0]; outPosUU[1] = bestPos[1]; outPosUU[2] = bestPos[2]; }
    if (outQuat) {
        // World rotation = orthonormalized (L2W_3x3 * Bone_3x3)
        float wm[3][3] = {};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                wm[r][c] = l2w[0 * 4 + r] * bestM[c * 4 + 0] +
                           l2w[1 * 4 + r] * bestM[c * 4 + 1] +
                           l2w[2 * 4 + r] * bestM[c * 4 + 2];
        // Normalize columns
        for (int c = 0; c < 3; ++c) {
            float l = sqrtf(wm[0][c] * wm[0][c] + wm[1][c] * wm[1][c] + wm[2][c] * wm[2][c]);
            if (l > 1e-5f) { wm[0][c] /= l; wm[1][c] /= l; wm[2][c] /= l; }
        }
        Mat33ToQuatXYZW(wm, outQuat);
    }
    if (outName && outNameCap > 0) {
        if (!FNameStr(bestFN, outName, outNameCap)) outName[0] = 0;
    }
    return true;
}

// =================================================================================================
// Multiplayer / Network query helpers (ready for Stage 2)
// =================================================================================================

int EngineWorldNetMode(uintptr_t actor)
{
    if (!actor || !IsObj(actor)) return 0;
    static int oWi = -2, oNm = -2;
    if (oWi == -2) {
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oNm = PropOffset("Engine.WorldInfo.NetMode");
    }
    if (oWi < 0 || oNm < 0) return 0;
    uintptr_t wi = U32(actor + oWi);
    if (!wi || !IsObj(wi)) return 0;
    uint8_t nm = 0;
    return (Rd(wi + oNm, &nm, 1) && nm <= 3) ? (int)nm : 0;
}

int EngineActorRole(uintptr_t actor)
{
    if (!actor || !IsObj(actor)) return 3;
    static int oRole = -2;
    if (oRole == -2) oRole = PropOffset("Engine.Actor.Role");
    if (oRole < 0) return 3;
    uint8_t r = 3;
    return Rd(actor + oRole, &r, 1) ? (int)r : 3;
}

int EngineActorRemoteRole(uintptr_t actor)
{
    if (!actor || !IsObj(actor)) return 0;
    static int oRemRole = -2;
    if (oRemRole == -2) oRemRole = PropOffset("Engine.Actor.RemoteRole");
    if (oRemRole < 0) return 0;
    uint8_t r = 0;
    return Rd(actor + oRemRole, &r, 1) ? (int)r : 0;
}

bool EngineIsMultiplayer(uintptr_t actor) { return EngineWorldNetMode(actor) != 0; }

bool EngineIsNetworkClient(uintptr_t actor) { return EngineWorldNetMode(actor) == 3 || EngineActorRole(actor) < 3; }

bool EngineIsPvpFreeForAll(uintptr_t actor)
{
    if (!actor || !IsObj(actor)) return false;
    static int oWi = -2, oGame = -2, oGri = -2, oGameCls = -2;
    if (oWi == -2) {
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
        oGri = PropOffset("Engine.WorldInfo.GRI");
        oGameCls = PropOffset("Engine.GameReplicationInfo.GameClass");
    }
    uintptr_t wi = (oWi >= 0) ? U32(actor + oWi) : 0;
    if (!wi || !IsObj(wi)) return false;
    auto hasFfaName = [](uintptr_t cls) -> bool {
        char cn[128] = "";
        return cls && IsObj(cls) && ObjName(cls, cn, sizeof cn) && (SubCI(cn, "FreeForAll") || SubCI(cn, "DeathMatch"));
    };
    uintptr_t g = (oGame >= 0) ? U32(wi + oGame) : 0;
    if (g && IsObj(g) && hasFfaName(ObjClass(g))) return true;
    uintptr_t gri = (oGri >= 0) ? U32(wi + oGri) : 0;
    uintptr_t gc = (gri && IsObj(gri) && oGameCls >= 0) ? U32(gri + oGameCls) : 0;
    return hasFfaName(gc);
}

bool EngineReadPawnHealth(uintptr_t pawn, float& outHp, float* outShield)
{
    outHp = 0.0f;
    if (outShield) *outShield = 0.0f;
    if (!pawn || !IsObj(pawn)) return false;
    static int oHp = -2, oSh = -2;
    static bool hpIsFloat = false, shIsFloat = true;
    if (oHp == -2) {
        uintptr_t pawnCls = FindObject("Engine.Pawn");
        oHp = pawnCls ? FindPropInStruct(pawnCls, "Health", nullptr, &hpIsFloat) : PropOffset("Engine.Pawn.Health");
        if (oHp < 0) { oHp = 0x35C; hpIsFloat = false; }
        Log("engine: Pawn.Health offset +0x%X (%s)", oHp, hpIsFloat ? "float" : "int32");
    }
    auto decodeVal = [](uint32_t raw, bool isFlt) -> float {
        if (isFlt) {
            float fv = 0.0f;
            memcpy(&fv, &raw, 4);
            if (isfinite(fv) && fabsf(fv) <= 100000.0f) return fv;
        }
        int32_t iv = 0;
        memcpy(&iv, &raw, 4);
        if (iv >= -10000 && iv <= 100000) return (float)iv;
        float fv = 0.0f;
        memcpy(&fv, &raw, 4);
        return isfinite(fv) ? fv : 0.0f;
    };
    uint32_t rawHp = 0;
    if (!Rd(pawn + oHp, &rawHp, 4)) return false;
    outHp = decodeVal(rawHp, hpIsFloat);

    if (outShield) {
        if (oSh == -2) {
            uintptr_t cls = ObjClass(pawn);
            oSh = -1;
            const char* candidates[] = { "Armor", "Shield", "Energy", "Overshield" };
            for (const char* nm : candidates) {
                bool isF = true;
                int off = FindPropInStruct(cls, nm, nullptr, &isF);
                if (off < 0) {
                    char buf[64] = "";
                    off = EngineFindPropOnClass(cls, nm, "FloatProperty", buf, sizeof buf);
                    isF = true;
                    if (off < 0) {
                        off = EngineFindPropOnClass(cls, nm, "IntProperty", buf, sizeof buf);
                        isF = false;
                    }
                    if (off >= 0 && (SubCI(buf, "Max") || SubCI(buf, "Rate") || SubCI(buf, "Delay") || SubCI(buf, "Time")))
                        off = -1;
                }
                if (off >= 0) {
                    oSh = off;
                    shIsFloat = isF;
                    Log("engine: discovered pawn shield prop (%s) at +0x%X (%s)", nm, oSh, shIsFloat ? "float" : "int32");
                    break;
                }
            }
        }
        if (oSh >= 0) {
            uint32_t rawSh = 0;
            if (Rd(pawn + oSh, &rawSh, 4)) *outShield = decodeVal(rawSh, shIsFloat);
        }
    }
    return true;
}

int EnginePawnTeamId(uintptr_t pawn)
{
    if (!pawn || !IsObj(pawn)) return -1;
    static int oPri = -2, oTeam = -2, oIdx = -2;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oTeam = PropOffset("Engine.PlayerReplicationInfo.Team");
        oIdx = PropOffset("Engine.TeamInfo.TeamIndex");
    }
    if (oPri < 0 || oTeam < 0 || oIdx < 0) return -1;
    uintptr_t pri = U32(pawn + oPri);
    if (!pri || !IsObj(pri)) return -1;
    uintptr_t team = U32(pri + oTeam);
    if (!team || !IsObj(team)) return -1;
    int32_t idx = -1;
    return Rd(team + oIdx, &idx, 4) ? (int)idx : -1;
}

uint32_t EnginePawnPlayerNameHash(uintptr_t pawn)
{
    if (!pawn || !IsObj(pawn)) return 0;
    static int oPri = -2, oName = -2;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oName = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
    }
    if (oPri < 0 || oName < 0) return 0;
    uintptr_t pri = U32(pawn + oPri);
    if (!pri || !IsObj(pri)) return 0;
    struct FStrRaw { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!Rd(pri + oName, &fs, sizeof fs) || !fs.ptr || fs.num <= 1 || fs.num > 128) return 0;
    wchar_t wb[128] = {};
    int take = std::min((int)fs.num, 127);
    if (!Rd(fs.ptr, wb, (size_t)take * 2)) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < take && wb[i]; ++i) {
        h ^= (uint32_t)towlower(wb[i]);
        h *= 16777619u;
    }
    return h;
}

bool EngineDisableNetDownloads()
{
    uint32_t cnt = ObjCount();
    if (cnt == 0) return false;
    static int oDl = -1;
    static uint32_t mDl = 0;
    static uintptr_t netCls = 0;
    if (oDl < 0 || !mDl) oDl = PropOffset("Engine.NetDriver.AllowDownloads", &mDl);
    if (!netCls) {
        uintptr_t cc = FindObject("Class");
        netCls = cc ? FindObject("Engine.NetDriver", cc) : FindObject("Engine.NetDriver");
    }
    if (oDl < 0 || !mDl || !netCls) return false;
    int cleared = 0;
    std::vector<int8_t> isNetCid(0x1000, -1);
    for (uint32_t base = 0; base < cnt; ) {
        uintptr_t objs[256];
        uint16_t cids[256];
        uint32_t got = ObjRun(base, 256, objs, cids);
        if (!got) { base += 256; continue; }
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o) continue;
            uint16_t cid = cids[k];
            bool match = false;
            if (cid < 0x1000) {
                if (isNetCid[cid] < 0) isNetCid[cid] = IsA(o, netCls) ? 1 : 0;
                match = (isNetCid[cid] != 0);
            } else {
                match = IsA(o, netCls);
            }
            if (!match) continue;
            uint32_t v = 0;
            if (Rd(o + oDl, &v, 4) && (v & mDl)) {
                *(volatile uint32_t*)(o + oDl) = v & ~mDl;
                cleared++;
            }
        }
        base += got;
    }
    if (cleared > 0) Log("engine: security: disabled Engine.NetDriver.AllowDownloads on %d object(s)", cleared);
    return true;
}

static bool IsDestroyerKeepPath(const char* path, bool autobot)
{
    if (!path || !*path) return false;
    static const char* kDecPrefixes[] = {
        "TR_SoldierTankDec_", "WEP_SoldierTank_p", "WEP_TankCannon", "FX_TankCannon_p",
        "WEP_TransformDisruptor_p", "WEP_AbilityJammer_p", "VEH_Proxy_p.VH_SoldierTank", "TR_Shared_"
    };
    static const char* kAutPrefixes[] = {
        "TR_SoldierTankAut_", "WEP_SoldierTank_p", "WEP_TankCannon", "FX_TankCannon_p",
        "WEP_TransformDisruptor_p", "WEP_AbilityJammer_p", "VEH_Proxy_p.VH_SoldierTank", "TR_Shared_"
    };
    const char** prefixes = autobot ? kAutPrefixes : kDecPrefixes;
    const int nPrefixes = autobot ? (int)(sizeof(kAutPrefixes) / sizeof(kAutPrefixes[0]))
                                  : (int)(sizeof(kDecPrefixes) / sizeof(kDecPrefixes[0]));
    for (int i = 0; i < nPrefixes; ++i) {
        if (!_strnicmp(path, prefixes[i], strlen(prefixes[i]))) return true;
    }
    // Root shared combat/destructible/fuel-cell archetypes belonging to Destroyer (without pinning entire campaign maps)
    const bool isDonorMap = (_strnicmp(path, "MP_ESC_BrokenHope", 17) == 0 ||
                             _strnicmp(path, "MP_ESC_Remnant", 14) == 0 ||
                             _strnicmp(path, "D3A_IAC_", 8) == 0);
    if (!isDonorMap) {
        if (SubCI(path, "SoldierTank") || SubCI(path, "TankAiPawn") ||
            SubCI(path, "FuelCell") || SubCI(path, "VH_SoldierTank"))
            return true;
    } else {
        // Inside donor sublevels, root only TnTankAiPawn / FuelCell / SoldierTank blueprints (not map geometry!)
        if (SubCI(path, "SoldierTank") || SubCI(path, "FuelCell") || SubCI(path, "TankDestruct"))
            return true;
    }
    return false;
}

static void AddToRootSafe(uintptr_t obj)
{
    if (!obj || !IsObj(obj)) return;
    // Verified TWFC.exe UObject::AddToRoot(): UObject+0x08 |= RF_RootSet (0x4000)
    *(volatile uint32_t*)(obj + 0x08) |= 0x4000u;
}

uintptr_t EngineDestroyerChassis(bool autobot)
{
    if (!ObjCount()) return 0;
    static uintptr_t s_dec = 0, s_aut = 0;
    static uint32_t s_decFN = 0, s_autFN = 0;
    uintptr_t& cached = autobot ? s_aut : s_dec;
    uint32_t& cachedFN = autobot ? s_autFN : s_decFN;
    if (cached && IsLiveObject(cached) && U32(cached + kOffName) == cachedFN) return cached;

    const char* exactPaths[2][3] = {
        {
            "TR_SoldierTankDec_ROBODEF_p.SoldierTankDec_ROBODEF",
            "TR_SoldierTankDec_ROBODEF_p.SoldierTankDec_ROBODEF_MP",
            nullptr
        },
        {
            "TR_SoldierTankAut_ROBODEF_p.SoldierTankAut_ROBODEF",
            "TR_SoldierTankAut_ROBODEF_p.SoldierTankAut_ROBODEF_MP",
            nullptr
        }
    };
    const int idx = autobot ? 1 : 0;
    for (int i = 0; exactPaths[idx][i]; ++i) {
        uintptr_t o = FindObject(exactPaths[idx][i]);
        if (o && IsLiveObject(o)) {
            cached = o;
            cachedFN = U32(o + kOffName);
            return o;
        }
    }

    uintptr_t transCls = FindObject("TransGame.TnTransformer");
    if (!transCls) return 0;
    uint32_t cnt = ObjCount();
    const char* tag = autobot ? "SoldierTankAut" : "SoldierTankDec";
    for (uint32_t base = 0; base < cnt; ) {
        uintptr_t objs[256];
        uint16_t cids[256];
        uint32_t got = ObjRun(base, 256, objs, cids);
        if (!got) { base += 256; continue; }
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o || !IsA(o, transCls)) continue;
            char p[256] = "";
            if (!ObjPath(o, p, sizeof p)) continue;
            if (SubCI(p, tag) && !SubCI(p, "Default__")) {
                cached = o;
                cachedFN = U32(o + kOffName);
                return o;
            }
        }
        base += got;
    }
    return 0;
}

bool EngineDestroyerLoaded(bool autobot)
{
    return EngineDestroyerChassis(autobot) != 0;
}

bool EnginePreloadDestroyer(bool autobot, bool applyBossBalance)
{
    if (!g_imgLo || !ObjCount()) return false;
    auto nt = (IMAGE_NT_HEADERS*)(g_imgLo + ((IMAGE_DOS_HEADER*)g_imgLo)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1274231782u) {
        Log("engine: Destroyer preload skipped (unknown TWFC.exe timestamp %u)", nt->FileHeader.TimeDateStamp);
        return false;
    }

    uintptr_t chassis = EngineDestroyerChassis(autobot);
    if (!chassis) {
        // Verified TWFC.exe UObject::LoadPackage(0, filename, 0) at exe + 0xDF4AF0
        const uintptr_t loadPkgFn = g_imgLo + 0x0DF4AF0u;
        const uint32_t beforeCnt = ObjCount();
        uintptr_t pRobo = 0, pVeh = 0, pDonor = 0, pFallback = 0;
        if (!autobot) {
            pRobo  = SehLoadPackage(loadPkgFn, L"TR_SoldierTankDec_ROBO_p");
            pVeh   = SehLoadPackage(loadPkgFn, L"TR_SoldierTankDec_VEH_p");
            pDonor = SehLoadPackage(loadPkgFn, L"MP_ESC_BrokenHope_Base_m");
        } else {
            pRobo  = SehLoadPackage(loadPkgFn, L"TR_SoldierTankAut_ROBO_p");
            pVeh   = SehLoadPackage(loadPkgFn, L"TR_SoldierTankAut_VEH_p");
            pDonor = SehLoadPackage(loadPkgFn, L"D3A_IAC_CityTank_DESIGN_m");
            chassis = EngineDestroyerChassis(true);
            if (!chassis) {
                pFallback = SehLoadPackage(loadPkgFn, L"MP_ESC_Remnant_BASE_m");
            }
        }
        const uint32_t afterCnt = ObjCount();
        EngineInvalidateObjIndex();
        int rooted = 0;
        static constexpr uint32_t kRun = 4096;
        std::vector<uintptr_t> objs(kRun);
        std::vector<uint16_t> cids(kRun);
        for (uint32_t first = 0, n = 0; first < afterCnt && (n = ObjRun(first, kRun, objs.data(), cids.data())) > 0; first += n) {
            for (uint32_t i = 0; i < n; ++i) {
                uintptr_t o = objs[i];
                if (!o || !IsObj(o)) continue;
                char path[256] = "";
                if (!ObjPath(o, path, sizeof path)) continue;
                if (IsDestroyerKeepPath(path, autobot)) {
                    AddToRootSafe(o);
                    ++rooted;
                }
            }
        }
        chassis = EngineDestroyerChassis(autobot);
        Log("engine: Destroyer LoadPackage(autobot=%d robo=%08X veh=%08X donor=%08X fb=%08X) objs %u->%u rooted=%d chassis=%08X",
            autobot ? 1 : 0, (unsigned)pRobo, (unsigned)pVeh, (unsigned)pDonor, (unsigned)pFallback,
            beforeCnt, afterCnt, rooted, (unsigned)chassis);
    }

    if (!chassis) {
        Log("engine: Destroyer preload FAILED (autobot=%d) - no TnTransformer chassis found", autobot ? 1 : 0);
        return false;
    }

    // Ensure native Destroyer Robot & Tank weapon/FX packages are loaded & rooted (never swap out to Shotgun/AR)
    const uintptr_t loadPkgFn = g_imgLo + 0x0DF4AF0u;
    const char* robCanPath = autobot ? "TransContent.TnWeaponTankRobotCannonHeavyAutobot"
                                     : "TransContent.TnWeaponTankRobotCannonHeavyDecepticon";
    const char* robGatPath = autobot ? "TransContent.TnWeaponTankRobotGatlingGunAutobot"
                                     : "TransContent.TnWeaponTankRobotGatlingGunDecepticon";
    const char* robMgPath  = autobot ? "TransContent.TnWeaponTankRobotMachineGunAutobot"
                                     : "TransContent.TnWeaponTankRobotMachineGunDecepticon";
    auto findAny = [](const char* const* list, size_t n) -> uintptr_t {
        for (size_t i = 0; i < n; ++i) {
            if (uintptr_t o = FindObject(list[i])) return o;
        }
        return 0;
    };
    const char* const gatFallbacks[] = {
        robGatPath,
        robMgPath,
        "TransContent.TnWeaponGatlingGun",
        "TransContent.TnWeaponHeavyMG",
        "TransContent.TnWeaponRocketLauncher",
        "TransContent.TnWeaponPlasmaCannon"
    };
    const char* const tkCanFallbacks[] = {
        "TransContent.TnWeaponTankCannonHeavy",
        "TransContent.TnWeaponTankVehicleCannonHeavy",
        "TransContent.TnWeaponTankCannonAi",
        "TransContent.TnWeaponTankCannon"
    };
    uintptr_t clsRobCan = FindObject(robCanPath);
    uintptr_t clsGat    = findAny(gatFallbacks, _countof(gatFallbacks));
    uintptr_t clsTkCan  = findAny(tkCanFallbacks, _countof(tkCanFallbacks));
    uintptr_t clsTkMg   = FindObject("TransContent.TnWeaponTankMachineGun");
    uintptr_t clsShell  = FindObject("TransContent.TnProjectileTankRobotShellFrenzy");
    {
        const wchar_t* const kWepPkgs[] = {
            L"WEP_SoldierTank_p", L"WEP_TankCannon_AI_p", L"WEP_TankCannon_p", L"FX_TankCannon_p",
            L"WEP_HeavyMG_p", L"WEP_TransformDisruptor_p", L"WEP_AbilityJammer_p"
        };
        const uint32_t beforeW = ObjCount();
        for (const wchar_t* pn : kWepPkgs) SehLoadPackage(loadPkgFn, pn);
        const uint32_t afterW = ObjCount();
        EngineInvalidateObjIndex();
        if (afterW > beforeW) {
            static constexpr uint32_t kRun = 4096;
            std::vector<uintptr_t> objs(kRun);
            std::vector<uint16_t> cids(kRun);
            for (uint32_t first = beforeW, n = 0; first < afterW && (n = ObjRun(first, kRun, objs.data(), cids.data())) > 0; first += n) {
                for (uint32_t i = 0; i < n; ++i) {
                    uintptr_t o = objs[i];
                    if (!o || !IsObj(o)) continue;
                    char path[256] = "";
                    if (ObjPath(o, path, sizeof path) && IsDestroyerKeepPath(path, autobot))
                        AddToRootSafe(o);
                }
            }
        }
        clsRobCan = FindObject(robCanPath);
        clsGat    = findAny(gatFallbacks, _countof(gatFallbacks));
        clsTkCan  = findAny(tkCanFallbacks, _countof(tkCanFallbacks));
        clsTkMg   = FindObject("TransContent.TnWeaponTankMachineGun");
        clsShell  = FindObject("TransContent.TnProjectileTankRobotShellFrenzy");
    }

    static const char* const kNativeRootList[] = {
        "TransContent.TnWeaponTankRobotCannonHeavyDecepticon",
        "TransContent.Default__TnWeaponTankRobotCannonHeavyDecepticon",
        "TransContent.TnWeaponTankRobotCannonHeavyAutobot",
        "TransContent.Default__TnWeaponTankRobotCannonHeavyAutobot",
        "TransContent.TnWeaponTankRobotGatlingGunDecepticon",
        "TransContent.Default__TnWeaponTankRobotGatlingGunDecepticon",
        "TransContent.TnWeaponTankRobotGatlingGunAutobot",
        "TransContent.Default__TnWeaponTankRobotGatlingGunAutobot",
        "TransContent.TnWeaponTankRobotMachineGunDecepticon",
        "TransContent.Default__TnWeaponTankRobotMachineGunDecepticon",
        "TransContent.TnWeaponTankRobotMachineGunAutobot",
        "TransContent.Default__TnWeaponTankRobotMachineGunAutobot",
        "TransContent.TnProjectileTankRobotShellFrenzy",
        "TransContent.Default__TnProjectileTankRobotShellFrenzy",
        "TransContent.TnWeaponGatlingGun",
        "TransContent.Default__TnWeaponGatlingGun",
        "TransContent.TnWeaponHeavyMG",
        "TransContent.Default__TnWeaponHeavyMG",
        "TransContent.TnWeaponPlasmaCannon",
        "TransContent.Default__TnWeaponPlasmaCannon",
        "TransContent.TnWeaponRocketLauncher",
        "TransContent.Default__TnWeaponRocketLauncher",
        "TransContent.TnWeaponTankCannonHeavy",
        "TransContent.Default__TnWeaponTankCannonHeavy",
        "TransContent.TnWeaponTankVehicleCannonHeavy",
        "TransContent.Default__TnWeaponTankVehicleCannonHeavy",
        "TransContent.TnWeaponTankCannonAi",
        "TransContent.Default__TnWeaponTankCannonAi",
        "TransContent.TnWeaponTankCannon",
        "TransContent.Default__TnWeaponTankCannon",
        "TransContent.TnWeaponTankMachineGun",
        "TransContent.Default__TnWeaponTankMachineGun",
        "TransGame.TnAbilityShockwave",
        "TransGame.Default__TnAbilityShockwave",
        "TransGame.TnAbilityShockwaveAi",
        "TransGame.Default__TnAbilityShockwaveAi",
        "TransGame.TnAbilityTransformDisruptor",
        "TransGame.Default__TnAbilityTransformDisruptor",
        "TransGame.TnAbilityAbilityJammer",
        "TransGame.Default__TnAbilityAbilityJammer",
        "TransGame.TnAbilityWhirlwind",
        "TransGame.Default__TnAbilityWhirlwind",
        "TransGame.TnAbilityWarcry",
        "TransGame.Default__TnAbilityWarcry",
        "TransGame.TnAbilityBarrier",
        "TransGame.Default__TnAbilityBarrier",
    };
    int rootedNative = 0;
    for (const char* p : kNativeRootList) {
        uintptr_t o = FindObject(p);
        if (o && IsObj(o)) { AddToRootSafe(o); ++rootedNative; }
    }
    Log("engine: Destroyer native kit rooted=%d robCan=%08X gat=%08X tkCan=%08X tkMg=%08X shell=%08X",
        rootedNative, (unsigned)clsRobCan, (unsigned)clsGat, (unsigned)clsTkCan, (unsigned)clsTkMg, (unsigned)clsShell);

    // Explicitly root chassis + core skeletal mesh, physics asset, anim tree/sets, vehicle blueprint, and melee set.
    static int oSkel = -2, oPhys = -2, oAt = -2, oAsets = -2, oVeh = -2, oMset = -2;
    static int oCol = -2, oColR = -2, oColH = -2, oVehSkel = -2, oVehAt = -2, oVehAsets = -2, oSkelMats = -2;
    if (oSkel == -2) {
        oSkel     = PropOffset("TransGame.TnTransformer.SkelMesh");
        oPhys     = PropOffset("TransGame.TnTransformer.PhysicsAsset");
        oAt       = PropOffset("TransGame.TnTransformer.AnimTree");
        oAsets    = PropOffset("TransGame.TnTransformer.AnimSets");
        oVeh      = PropOffset("TransGame.TnTransformer.TransformerVehicle");
        oMset     = PropOffset("TransGame.TnTransformer.MeleeSet");
        oCol      = PropOffset("TransGame.TnTransformer.collision");
        oColR     = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionRadius");
        oColH     = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionHeight");
        oVehSkel  = PropOffset("TransGame.TnVehicleFormBlueprint.SkeletalMesh");
        oVehAt    = PropOffset("TransGame.TnVehicleFormBlueprint.AnimTree");
        oVehAsets = PropOffset("TransGame.TnVehicleFormBlueprint.AnimSets");
        oSkelMats = PropOffset("Engine.SkeletalMesh.Materials");
    }

    auto rootArr = [](uintptr_t baseObj, int off) {
        if (!baseObj || off < 0) return;
        TArr arr = {};
        if (!ReadArr(baseObj + off, arr) || arr.data < 0x10000 || arr.num == 0 || arr.num > 128) return;
        for (uint32_t i = 0; i < arr.num; ++i) {
            uintptr_t item = U32(arr.data + i * 4);
            if (IsObj(item)) AddToRootSafe(item);
        }
    };
    auto rootSkelAndMats = [&](uintptr_t sm) {
        if (!sm || !IsObj(sm)) return;
        AddToRootSafe(sm);
        rootArr(sm, oSkelMats);
    };

    AddToRootSafe(chassis);
    if (oSkel >= 0) rootSkelAndMats(U32(chassis + oSkel));
    if (oPhys >= 0) AddToRootSafe(U32(chassis + oPhys));
    if (oAt >= 0)   AddToRootSafe(U32(chassis + oAt));
    rootArr(chassis, oAsets);
    if (oMset >= 0) AddToRootSafe(U32(chassis + oMset));
    uintptr_t vehBp = (oVeh >= 0) ? U32(chassis + oVeh) : 0;
    if (vehBp && IsObj(vehBp)) {
        AddToRootSafe(vehBp);
        if (oVehSkel >= 0) rootSkelAndMats(U32(vehBp + oVehSkel));
        if (oVehAt >= 0)   AddToRootSafe(U32(vehBp + oVehAt));
        rootArr(vehBp, oVehAsets);
    }

    float colR = 0.0f, colH = 0.0f, meshTrans[3] = {};
    if (oCol >= 0 && oColR >= 0) Rd(chassis + oCol + oColR, &colR, 4);
    if (oCol >= 0 && oColH >= 0) Rd(chassis + oCol + oColH, &colH, 4);
    int oMeshTrans = PropOffset("TransGame.TnTransformer.MeshTranslation");
    if (oMeshTrans >= 0) Rd(chassis + oMeshTrans, meshTrans, 12);

    static bool s_loggedAnimDump = false;
    if (!s_loggedAnimDump) {
        s_loggedAnimDump = true;
        auto dumpAnimSets = [](uintptr_t baseObj, int off, const char* tag) {
            if (!baseObj || off < 0) return;
            int oSeqs = PropOffset("Engine.AnimSet.Sequences");
            int oSeqName = PropOffset("Engine.AnimSequence.SequenceName");
            int oSeqLen = PropOffset("Engine.AnimSequence.SequenceLength");
            if (oSeqs < 0 || oSeqName < 0) return;
            TArr sets = {};
            if (!ReadArr(baseObj + off, sets) || sets.data < 0x10000 || sets.num == 0 || sets.num > 64) return;
            for (uint32_t i = 0; i < sets.num; ++i) {
                uintptr_t aset = U32(sets.data + i * 4);
                if (!aset || !IsObj(aset)) continue;
                char ap[160] = ""; ObjPath(aset, ap, sizeof ap);
                TArr seqs = {};
                if (!ReadArr(aset + oSeqs, seqs) || seqs.data < 0x10000 || seqs.num > 512) continue;
                Log("engine: %s AnimSet[%u]=%s (%u seqs)", tag, i, ap, seqs.num);
                for (uint32_t j = 0; j < seqs.num; ++j) {
                    uintptr_t seq = U32(seqs.data + j * 4);
                    if (!seq || !IsObj(seq)) continue;
                    char sn[128] = "?";
                    uint32_t sfn = U32(seq + oSeqName);
                    if (sfn) FNameStr(sfn, sn, sizeof sn);
                    float slen = 0.0f;
                    if (oSeqLen >= 0) Rd(seq + oSeqLen, &slen, 4);
                    if (SubCI(sn, "Trans") || SubCI(sn, "Veh") || SubCI(sn, "Rob") ||
                        SubCI(sn, "Shock") || SubCI(sn, "Slam") || SubCI(sn, "Melee") || SubCI(sn, "Ability")) {
                        Log("engine:   seq[%u] '%s' len=%.3fs (%08X)", j, sn, slen, (unsigned)seq);
                    }
                }
            }
        };
        dumpAnimSets(chassis, oAsets, "ROBO");
        dumpAnimSets(vehBp, oVehAsets, "VEH");
        if (oVehSkel >= 0 && vehBp) {
            uintptr_t vsm = U32(vehBp + oVehSkel);
            if (vsm && IsObj(vsm)) EngineDumpMeshBones(vsm, "VH_SoldierTank");
        }
    }

    if (applyBossBalance) {
        static int oDmgMul = -2, oDisTr = -2;
        static uint32_t mDisTr = 0;
        if (oDmgMul == -2) {
            oDmgMul = PropOffset("TransGame.TnTransformer.DamageMultiplier");
            oDisTr  = PropOffset("TransGame.TnTransformer.DisableTransformationControl", &mDisTr);
        }
        if (oDmgMul >= 0) {
            float one = 1.0f;
            memcpy((void*)(chassis + oDmgMul), &one, 4);
        }
        if (oDisTr >= 0 && mDisTr) {
            uint32_t bv = U32(chassis + oDisTr) & ~mDisTr;
            *(volatile uint32_t*)(chassis + oDisTr) = bv;
        }
    }

    char chPath[160] = "?", vehPath[160] = "none";
    ObjPath(chassis, chPath, sizeof chPath);
    if (vehBp && IsObj(vehBp)) ObjPath(vehBp, vehPath, sizeof vehPath);
    Log("engine: Destroyer ready: %s (%08X) veh=%s (%08X) col=(%.1f x %.1f) meshTrans=(%.1f,%.1f,%.1f)",
        chPath, (unsigned)chassis, vehPath, (unsigned)vehBp, colR, colH, meshTrans[0], meshTrans[1], meshTrans[2]);
    return true;
}

uintptr_t EngineFindArticulatedHandDonorMesh(bool autobot)
{
    if (!EngineReady() || !g_imgLo) return 0;
    static uintptr_t s_decMesh = 0, s_autMesh = 0;
    uintptr_t& cached = autobot ? s_autMesh : s_decMesh;
    if (cached && IsObj(cached)) return cached;

    static DWORD s_nextRetryTick = 0;
    static bool s_triedLoad[2] = { false, false };
    const DWORD now = GetTickCount();
    if (s_nextRetryTick && (int32_t)(now - s_nextRetryTick) < 0) return 0;
    s_nextRetryTick = now + 5000u;

    uintptr_t smCls = FindObject("Engine.SkeletalMesh");
    if (!smCls) return 0;

    auto meshHasBothHandsAndFingers = [&](uintptr_t sm, int* outScore) -> bool {
        if (!sm || !IsObj(sm)) return false;
        uintptr_t bones = U32(sm + 0x68u);
        int n = (int)U32(sm + 0x6Cu);
        if (bones < 0x10000 || n <= 12 || n > 400) return false;
        bool hasLH = false, hasRH = false, hasLF = false, hasRF = false;
        for (int i = 0; i < n; ++i) {
            uint32_t fn = U32(bones + (size_t)i * 0x40u);
            char bn[96] = "";
            if (!FNameStr(fn, bn, sizeof bn)) continue;
            if (!_strnicmp(bn, "L_Arm04_Hand_XB", 15)) hasLH = true;
            else if (!_strnicmp(bn, "R_Arm04_Hand_XB", 15)) hasRH = true;
            else if (!_strnicmp(bn, "L_Finger02_Index01", 18)) hasLF = true;
            else if (!_strnicmp(bn, "R_Finger02_Index01", 18)) hasRF = true;
        }
        if (!(hasLH && hasRH && hasLF && hasRF)) return false;
        if (outScore) {
            char p[256] = "";
            ObjPath(sm, p, sizeof p);
            if (SubCI(p, "SoldierTank") || SubCI(p, "Default__") || SubCI(p, "WEP_") || SubCI(p, "VH_")) return false;
            int sc = 100;
            if (!SubCI(p, "WeaponArm")) sc += 30;
            if (!autobot && (SubCI(p, "Brawl") || SubCI(p, "Megatron") || SubCI(p, "Barricade") || SubCI(p, "Breakdown"))) sc += 50;
            if (autobot && (SubCI(p, "Ironhide") || SubCI(p, "Warpath") || SubCI(p, "Optimus"))) sc += 50;
            if (SubCI(p, "Heavy") || SubCI(p, "Brawl") || SubCI(p, "Ironhide") || SubCI(p, "Megatron")) sc += 25;
            if (SubCI(p, "RB_")) sc += 20;
            *outScore = sc;
        }
        return true;
    };

    auto scanBest = [&]() -> uintptr_t {
        uintptr_t best = 0;
        int bestScore = -1;
        uint32_t cnt = ObjCount();
        for (uint32_t i = 0; i < cnt; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsObj(o) || ObjClass(o) != smCls) continue;
            int sc = 0;
            if (meshHasBothHandsAndFingers(o, &sc) && sc > bestScore) {
                bestScore = sc;
                best = o;
            }
        }
        return best;
    };

    uintptr_t picked = scanBest();
    const int sideIdx = autobot ? 1 : 0;
    if (!picked && !s_triedLoad[sideIdx]) {
        s_triedLoad[sideIdx] = true;
        const uintptr_t loadPkgFn = g_imgLo + 0x0DF4AF0u;
        const wchar_t* const pkgs[] = {
            autobot ? L"TR_Ironhide_ROBO_p" : L"TR_Brawl_ROBO_p",
            L"TR_HeavyMedium_ROBO_p", L"TR_Skeletons_p", L"TR_Megatron_ROBO_p"
        };
        for (const wchar_t* pn : pkgs) {
            SehLoadPackage(loadPkgFn, pn);
        }
        EngineInvalidateObjIndex();
        picked = scanBest();
    }
    auto rootMeshAndMats = [](uintptr_t sm) {
        if (!sm || !IsObj(sm)) return;
        AddToRootSafe(sm);
        static int oMats = -2;
        if (oMats == -2) oMats = PropOffset("Engine.SkeletalMesh.Materials");
        if (oMats >= 0) {
            TArr mats = {};
            if (ReadArr(sm + oMats, mats) && mats.data >= 0x10000 && mats.num <= 64) {
                for (uint32_t i = 0; i < mats.num; ++i) {
                    uintptr_t m = U32(mats.data + i * 4);
                    if (m && IsObj(m)) AddToRootSafe(m);
                }
            }
        }
    };
    if (picked && IsObj(picked)) {
        rootMeshAndMats(picked);
        cached = picked;
        char path[200] = "?";
        ObjPath(picked, path, sizeof path);
        int nb = (int)U32(picked + 0x6Cu);
        Log("engine: Destroyer articulated hand donor = %s (%d bones, ptr=%08X)", path, nb, (unsigned)picked);
    } else {
        Log("engine: WARNING no articulated hand donor SkeletalMesh found (autobot=%d)", autobot ? 1 : 0);
    }
    return picked;
}

uintptr_t EngineFindRightArmHandDonorMesh(uintptr_t leftDonorMesh, bool autobot)
{
    if (!EngineReady() || !leftDonorMesh || !IsObj(leftDonorMesh)) return 0;
    const int side = autobot ? 1 : 0;
    static uintptr_t s_decRMesh = 0, s_autRMesh = 0;
    static uintptr_t s_searchedForLeft[2] = { 0, 0 };
    static uint32_t  s_searchedObjCount[2] = { 0, 0 };
    uintptr_t& cached = autobot ? s_autRMesh : s_decRMesh;
    if (cached && IsObj(cached)) return cached;
    if (s_searchedForLeft[side] == leftDonorMesh && ObjCount() <= s_searchedObjCount[side] + 2000u)
        return 0;

    char lPath[256] = "";
    if (!ObjPath(leftDonorMesh, lPath, sizeof lPath)) return 0;
    // Non-WeaponArm full-body meshes render both L & R hands from one SkeletalMesh
    if (!SubCI(lPath, "WeaponArm")) {
        s_searchedForLeft[side] = leftDonorMesh;
        s_searchedObjCount[side] = ObjCount();
        return 0;
    }

    s_searchedForLeft[side] = leftDonorMesh;
    s_searchedObjCount[side] = ObjCount();

    uintptr_t smCls = FindObject("Engine.SkeletalMesh");
    if (!smCls) return 0;

    uintptr_t best = 0;
    int bestScore = -1;
    uint32_t cnt = ObjCount();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t sm = ObjAt(i);
        if (!sm || !IsObj(sm) || ObjClass(sm) != smCls) continue;
        uintptr_t bones = U32(sm + 0x68u);
        int n = (int)U32(sm + 0x6Cu);
        if (bones < 0x10000 || n <= 8 || n > 400) continue;
        bool hasRH = false, hasRF = false;
        for (int b = 0; b < n; ++b) {
            uint32_t fn = U32(bones + (size_t)b * 0x40u);
            char bn[96] = "";
            if (!FNameStr(fn, bn, sizeof bn)) continue;
            if (!_strnicmp(bn, "R_Arm04_Hand_XB", 15)) hasRH = true;
            else if (!_strnicmp(bn, "R_Finger02_Index01", 18)) hasRF = true;
        }
        if (!(hasRH && hasRF)) continue;
        char p[256] = "";
        ObjPath(sm, p, sizeof p);
        if (SubCI(p, "SoldierTank") || SubCI(p, "Default__") || SubCI(p, "WEP_") || SubCI(p, "VH_") || SubCI(p, "WeaponArm"))
            continue;
        int sc = 100;
        if (SubCI(p, "CP_") && SubCI(p, "Arm_SKEL")) sc += 100;
        if (SubCI(lPath, "Brawl") && SubCI(p, "Brawl")) sc += 80;
        if (SubCI(lPath, "Barricade") && SubCI(p, "Barricade")) sc += 80;
        if (SubCI(lPath, "Ironhide") && SubCI(p, "Ironhide")) sc += 80;
        if (!autobot && (SubCI(p, "Brawl") || SubCI(p, "Barricade") || SubCI(p, "Megatron"))) sc += 30;
        if (autobot && (SubCI(p, "Ironhide") || SubCI(p, "Warpath") || SubCI(p, "Optimus"))) sc += 30;
        if (sc > bestScore) {
            bestScore = sc;
            best = sm;
        }
    }
    if (best && IsObj(best)) {
        AddToRootSafe(best);
        static int oMats = -2;
        if (oMats == -2) oMats = PropOffset("Engine.SkeletalMesh.Materials");
        if (oMats >= 0) {
            TArr mats = {};
            if (ReadArr(best + oMats, mats) && mats.data >= 0x10000 && mats.num <= 64) {
                for (uint32_t j = 0; j < mats.num; ++j) {
                    uintptr_t m = U32(mats.data + j * 4);
                    if (m && IsObj(m)) AddToRootSafe(m);
                }
            }
        }
        cached = best;
        char path[200] = "?";
        ObjPath(best, path, sizeof path);
        int nb = (int)U32(best + 0x6Cu);
        Log("engine: Destroyer right-hand donor = %s (%d bones, ptr=%08X)", path, nb, (unsigned)best);
    } else {
        static bool s_loggedNoR = false;
        if (!s_loggedNoR) {
            s_loggedNoR = true;
            Log("engine: no separate non-WeaponArm right-hand mesh found for %s (will mirror left donor)", lPath);
        }
    }
    return best;
}

bool EngineGameRestartPlayer(uintptr_t gameInfo, uintptr_t pc)
{
    if (!g_imgLo || !gameInfo || !pc || !IsLiveObject(gameInfo) || !IsLiveObject(pc)) return false;
    uintptr_t vfs = gameInfo + 0x10;
    uintptr_t vt = U32(vfs);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    // Verified in TWFC.exe (0x1177C0C4): AGameInfo::RestartPlayer is VfTranslatedScriptObject vtable + 0x244
    uintptr_t fn = U32(vt + 0x244u);
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    return SehGameRestartPlayer(fn, (void*)vfs, (void*)(pc + 0x10));
}

bool EngineGameEndGame(uintptr_t gameInfo, uintptr_t winnerPri, const char* reason)
{
    if (!g_imgLo || !gameInfo || !IsLiveObject(gameInfo)) return false;
    uintptr_t vfs = gameInfo + 0x10;
    uintptr_t vt = U32(vfs);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    // Verified in TWFC.exe (0x10B4983A): AGameInfo::EndGame is VfTranslatedScriptObject vtable + 0x288
    uintptr_t fn = U32(vt + 0x288u);
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    void* winVfs = (void*)((winnerPri && IsLiveObject(winnerPri)) ? (winnerPri + 0x10) : (uintptr_t)0x10);
    wchar_t wbuf[128] = {};
    int n = 0;
    if (reason) {
        for (; reason[n] && n < 126; ++n) wbuf[n] = (wchar_t)(unsigned char)reason[n];
    }
    struct FStr { wchar_t* data; int32_t num; int32_t max; } fs = { wbuf, n + 1, n + 1 };
    return SehGameEndGame(fn, (void*)vfs, winVfs, &fs);
}

bool EngineFStringSet(void* fstrAddr, const wchar_t* text)
{
    if (!fstrAddr || !text || !g_imgLo) return false;
    __try {
        struct FStrMem { wchar_t* data; int32_t num; int32_t max; };
        FStrMem* fs = (FStrMem*)fstrAddr;
        const int32_t len = (int32_t)wcslen(text);
        const int32_t need = (len > 0) ? (len + 1) : 0;
        if (need == 0) {
            fs->num = 0;
            return true;
        }
        if (fs->data && (uintptr_t)fs->data >= 0x10000u && fs->max >= need && fs->max < 4096) {
            memcpy(fs->data, text, (size_t)need * 2u);
            fs->num = need;
            return true;
        }
        void* gmalloc = *(void**)(g_imgLo + 0x2200204u);
        if (!gmalloc || (uintptr_t)gmalloc < 0x10000u) return false;
        void* existing = (fs->data && (uintptr_t)fs->data >= 0x10000u && fs->max > 0 && fs->max < 4096) ? fs->data : nullptr;
        typedef void* (__thiscall* ReallocFn)(void*, void*, uint32_t, uint32_t);
        ReallocFn reallocFn = (*(ReallocFn**)gmalloc)[3];   // FMalloc::Realloc (vtable + 0x0C)
        if (!reallocFn) return false;
        wchar_t* newBuf = (wchar_t*)reallocFn(gmalloc, existing, (uint32_t)(need * 2), 8u);
        if (!newBuf) return false;
        memcpy(newBuf, text, (size_t)need * 2u);
        fs->data = newBuf;
        fs->num = need;
        fs->max = need;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineFindBoneWorldPos(uintptr_t pawn, const char* boneSubstr, float outPos[3])
{
    if (!pawn || !boneSubstr || !*boneSubstr || !outPos || !IsObj(pawn)) return false;
    static int oMesh = -2;
    if (oMesh == -2) oMesh = PropOffset("Engine.Pawn.Mesh");
    uintptr_t mesh = (oMesh >= 0) ? U32(pawn + oMesh) : 0;
    if (!mesh || !IsObj(mesh)) return false;
    float l2w[16] = {};
    if (!EngineCompLocalToWorld(mesh, l2w)) return false;
    uintptr_t skel = U32(mesh + 0x1BC);
    uintptr_t bases = U32(mesh + 0x1EC);
    uint32_t nBases = U32(mesh + 0x1F0);
    if (!skel || !bases || nBases == 0 || nBases > 400) return false;
    uintptr_t refData = U32(skel + 0x68);
    uint32_t nRef = U32(skel + 0x6C);
    if (!refData || nRef == 0 || nRef > 400) return false;
    uint32_t cnt = nBases < nRef ? nBases : nRef;
    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t fn = U32(refData + i * 0x40);
        if (!fn) continue;
        char bname[96] = "";
        if (!FNameStr(fn, bname, sizeof bname) || !SubCI(bname, boneSubstr)) continue;
        float bm[16] = {};
        if (!Rd(bases + i * 64, bm, 64)) continue;
        float wx = bm[12] * l2w[0] + bm[13] * l2w[4] + bm[14] * l2w[8]  + l2w[12];
        float wy = bm[12] * l2w[1] + bm[13] * l2w[5] + bm[14] * l2w[9]  + l2w[13];
        float wz = bm[12] * l2w[2] + bm[13] * l2w[6] + bm[14] * l2w[10] + l2w[14];
        if (!isfinite(wx) || !isfinite(wy) || !isfinite(wz)) continue;
        outPos[0] = wx; outPos[1] = wy; outPos[2] = wz;
        return true;
    }
    return false;
}

bool EngineFindBoneWorldMatrix(uintptr_t pawn, const char* boneSubstr, float outMat16[16])
{
    if (!pawn || !boneSubstr || !*boneSubstr || !outMat16 || !IsObj(pawn)) return false;
    static int oMesh = -2;
    if (oMesh == -2) oMesh = PropOffset("Engine.Pawn.Mesh");
    uintptr_t mesh = (oMesh >= 0) ? U32(pawn + oMesh) : 0;
    if (!mesh || !IsObj(mesh)) return false;
    float l2w[16] = {};
    if (!EngineCompLocalToWorld(mesh, l2w)) return false;
    uintptr_t skel = U32(mesh + 0x1BC);
    uintptr_t bases = U32(mesh + 0x1EC);
    uint32_t nBases = U32(mesh + 0x1F0);
    if (!skel || !bases || nBases == 0 || nBases > 400) return false;
    uintptr_t refData = U32(skel + 0x68);
    uint32_t nRef = U32(skel + 0x6C);
    if (!refData || nRef == 0 || nRef > 400) return false;
    uint32_t cnt = nBases < nRef ? nBases : nRef;
    auto trySub = [&](const char* q) -> bool {
        if (!q || !*q) return false;
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t fn = U32(refData + i * 0x40);
            if (!fn) continue;
            char bname[96] = "";
            if (!FNameStr(fn, bname, sizeof bname) || !SubCI(bname, q)) continue;
            float bm[16] = {};
            if (!Rd(bases + i * 64, bm, 64)) continue;
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    outMat16[r * 4 + c] = bm[r * 4 + 0] * l2w[0 * 4 + c] +
                                          bm[r * 4 + 1] * l2w[1 * 4 + c] +
                                          bm[r * 4 + 2] * l2w[2 * 4 + c] +
                                          bm[r * 4 + 3] * l2w[3 * 4 + c];
                }
            }
            return isfinite(outMat16[12]) && isfinite(outMat16[13]) && isfinite(outMat16[14]);
        }
        return false;
    };
    if (trySub(boneSubstr)) return true;
    // Support user-friendly SDK / Blender bone aliases -> real WFC skeleton bone names
    if (SubCI(boneSubstr, "Head")) return trySub("C_Spine04_Head_XB");
    if (SubCI(boneSubstr, "Spine2") || SubCI(boneSubstr, "Spine")) return trySub("C_Spine02") || trySub("C_Spine03");
    if (SubCI(boneSubstr, "RightForeArm") || SubCI(boneSubstr, "R_ForeArm")) return trySub("R_Arm03_Elbow_XB");
    if (SubCI(boneSubstr, "LeftForeArm") || SubCI(boneSubstr, "L_ForeArm")) return trySub("L_Arm03_Elbow_XB");
    if (SubCI(boneSubstr, "RightHand") || SubCI(boneSubstr, "R_Hand")) return trySub("R_Arm04_Hand_XB") || trySub("R_Weapon01_Wpn");
    if (SubCI(boneSubstr, "LeftHand") || SubCI(boneSubstr, "L_Hand")) return trySub("L_Arm04_Hand_XB");
    if (SubCI(boneSubstr, "Hips") || SubCI(boneSubstr, "Pelvis")) return trySub("C_Spine00_Hips");
    return false;
}

bool EngineSuppressActorPawnCollision(uintptr_t actor, uintptr_t pawn, SavedActorCollision& outSaved)
{
    outSaved = {};
    if (!g_imgLo || !actor || !IsObj(actor) || !ObjCount()) return false;
    static bool init = false;
    static uintptr_t actorCls = 0, primCls = 0;
    static int oActBlock = -1, oActBlockRB = -1, oComps = -1, oColComp = -1, oBase = -1, oPawnMesh = -1;
    static int oCompBlock = -1, oCompNonZero = -1, oRBChan = -1, oRBChans = -1;
    static uint32_t mActBlock = 0, mActBlockRB = 0, mCompBlock = 0, mCompNonZero = 0, mChPawn = 0, mChVeh = 0;
    if (!init) {
        init = true;
        actorCls     = FindObject("Engine.Actor");
        primCls      = PrimCls();
        oActBlock    = PropOffset("Engine.Actor.bBlockActors", &mActBlock);
        oActBlockRB  = PropOffset("Engine.Actor.bBlockRigidBody", &mActBlockRB);
        if (oActBlockRB < 0) oActBlockRB = PropOffset("Engine.Actor.BlockRigidBody", &mActBlockRB);
        oComps       = PropOffset("Engine.Actor.Components");
        oColComp     = PropOffset("Engine.Actor.CollisionComponent");
        oBase        = PropOffset("Engine.Actor.Base");
        oPawnMesh    = PropOffset("Engine.Pawn.Mesh");
        oCompBlock   = PropOffset("Engine.PrimitiveComponent.BlockActors", &mCompBlock);
        oCompNonZero = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mCompNonZero);
        oRBChan      = PropOffset("Engine.PrimitiveComponent.RBChannel");
        oRBChans     = PropOffset("Engine.PrimitiveComponent.RBCollideWithChannels");
        PropOffset("Engine.PrimitiveComponent.RBCollisionChannelContainer.Pawn", &mChPawn);
        PropOffset("Engine.PrimitiveComponent.RBCollisionChannelContainer.Vehicle", &mChVeh);
        if (!mChPawn) mChPawn = (1u << 2);
    }
    if (actorCls && !IsA(actor, actorCls)) return false;

    uint32_t clearMask = mChPawn | mChVeh;
    if (pawn && IsObj(pawn) && oRBChan >= 0) {
        auto addPawnCh = [&](uintptr_t pc) {
            if (!pc || !IsObj(pc) || (primCls && !IsA(pc, primCls))) return;
            uint8_t ch = 0;
            if (Rd(pc + oRBChan, &ch, 1) && ch > 0 && ch < 32) clearMask |= (1u << ch);
        };
        if (oColComp >= 0) addPawnCh(U32(pawn + oColComp));
        if (oPawnMesh >= 0) addPawnCh(U32(pawn + oPawnMesh));
    }
    clearMask &= ~1u;

    outSaved.actor = actor;
    outSaved.saved = true;

    if (oActBlock >= 0 && mActBlock) {
        uint32_t v = 0;
        if (Rd(actor + oActBlock, &v, 4)) {
            outSaved.origActorBlock = v & mActBlock;
            *(volatile uint32_t*)(actor + oActBlock) = v & ~mActBlock;
        }
    }
    if (oActBlockRB >= 0 && mActBlockRB) {
        uint32_t v = 0;
        if (Rd(actor + oActBlockRB, &v, 4)) {
            outSaved.origActorBlockRB = v & mActBlockRB;
            *(volatile uint32_t*)(actor + oActBlockRB) = v & ~mActBlockRB;
        }
    }

    auto processComp = [&](uintptr_t c) {
        if (!c || !IsObj(c) || (primCls && !IsA(c, primCls))) return;
        for (int i = 0; i < outSaved.compCount; ++i)
            if (outSaved.comps[i].comp == c) return;
        if (outSaved.compCount >= 12) return;
        auto& cs = outSaved.comps[outSaved.compCount++];
        cs.comp = c;
        if (oCompBlock >= 0 && mCompBlock) {
            uint32_t v = 0;
            if (Rd(c + oCompBlock, &v, 4)) {
                cs.origCompBlock = v & mCompBlock;
                *(volatile uint32_t*)(c + oCompBlock) = v & ~mCompBlock;
            }
        }
        if (oCompNonZero >= 0 && mCompNonZero) {
            uint32_t v = 0;
            if (Rd(c + oCompNonZero, &v, 4)) {
                cs.origCompNonZero = v & mCompNonZero;
                *(volatile uint32_t*)(c + oCompNonZero) = v & ~mCompNonZero;
            }
        }
        if (oRBChans >= 0) {
            uint32_t ch = 0;
            if (Rd(c + oRBChans, &ch, 4)) {
                cs.origRBChans = ch;
                *(volatile uint32_t*)(c + oRBChans) = ch & ~clearMask;
            }
        }
    };

    if (oColComp >= 0) processComp(U32(actor + oColComp));
    if (oComps >= 0) {
        TArr arr = {};
        if (ReadArr(actor + oComps, arr) && arr.data >= 0x10000 && arr.num > 0) {
            uint32_t take = arr.num < 64u ? arr.num : 64u;
            for (uint32_t i = 0; i < take; ++i) processComp(U32(arr.data + i * 4));
        }
    }
    if (pawn && IsObj(pawn) && oBase >= 0 && U32(pawn + oBase) == actor)
        *(volatile uint32_t*)(pawn + oBase) = 0;
    return true;
}

void EngineRestoreActorPawnCollision(SavedActorCollision& saved)
{
    if (!saved.saved) return;
    static bool init = false;
    static uintptr_t primCls = 0;
    static int oActBlock = -1, oActBlockRB = -1, oCompBlock = -1, oCompNonZero = -1, oRBChans = -1;
    static uint32_t mActBlock = 0, mActBlockRB = 0, mCompBlock = 0, mCompNonZero = 0;
    if (!init) {
        init = true;
        primCls      = PrimCls();
        oActBlock    = PropOffset("Engine.Actor.bBlockActors", &mActBlock);
        oActBlockRB  = PropOffset("Engine.Actor.bBlockRigidBody", &mActBlockRB);
        if (oActBlockRB < 0) oActBlockRB = PropOffset("Engine.Actor.BlockRigidBody", &mActBlockRB);
        oCompBlock   = PropOffset("Engine.PrimitiveComponent.BlockActors", &mCompBlock);
        oCompNonZero = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mCompNonZero);
        oRBChans     = PropOffset("Engine.PrimitiveComponent.RBCollideWithChannels");
    }
    if (saved.actor && IsObj(saved.actor)) {
        if (oActBlock >= 0 && mActBlock) {
            uint32_t v = 0;
            if (Rd(saved.actor + oActBlock, &v, 4))
                *(volatile uint32_t*)(saved.actor + oActBlock) = (v & ~mActBlock) | (saved.origActorBlock & mActBlock);
        }
        if (oActBlockRB >= 0 && mActBlockRB) {
            uint32_t v = 0;
            if (Rd(saved.actor + oActBlockRB, &v, 4))
                *(volatile uint32_t*)(saved.actor + oActBlockRB) = (v & ~mActBlockRB) | (saved.origActorBlockRB & mActBlockRB);
        }
        for (int i = 0; i < saved.compCount; ++i) {
            const auto& cs = saved.comps[i];
            if (!cs.comp || !IsObj(cs.comp) || (primCls && !IsA(cs.comp, primCls))) continue;
            if (oCompBlock >= 0 && mCompBlock) {
                uint32_t v = 0;
                if (Rd(cs.comp + oCompBlock, &v, 4))
                    *(volatile uint32_t*)(cs.comp + oCompBlock) = (v & ~mCompBlock) | (cs.origCompBlock & mCompBlock);
            }
            if (oCompNonZero >= 0 && mCompNonZero) {
                uint32_t v = 0;
                if (Rd(cs.comp + oCompNonZero, &v, 4))
                    *(volatile uint32_t*)(cs.comp + oCompNonZero) = (v & ~mCompNonZero) | (cs.origCompNonZero & mCompNonZero);
            }
            if (oRBChans >= 0) *(volatile uint32_t*)(cs.comp + oRBChans) = cs.origRBChans;
        }
    }
    saved = {};
}

// =================================================================================================
// World collision traces (Stage 3: Boneworks/Bonelab floor, ceiling, climb, hand & weapon sweeps)
// Uses verified TWFC.exe UWorld::SingleLineCheck (0x1167C9B0) via WeaponsWorldLineCheck.
// =================================================================================================

static bool IsInvisibleWallHit(uintptr_t actor, uintptr_t comp, bool skipDynamic = false)
{
    static int oCompHid = -2, oActHid = -2;
    static uint32_t mCompHid = 0, mActHid = 0;
    if (oCompHid == -2) {
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oActHid  = PropOffset("Engine.Actor.bHidden", &mActHid);
    }
    if (comp && IsLiveObject(comp) && oCompHid >= 0 && mCompHid) {
        if (ReadU32(comp + oCompHid) & mCompHid) return true;
    }
    if (!actor || !IsLiveObject(actor)) return false;
    uintptr_t c = ObjClass(actor);
    if (!c) return false;
    static std::unordered_map<uintptr_t, int> s_invisCls;
    int kind = 0;   // 1=volume/trigger, 2=neverSkipWorld, 3=checkHidden, 4=dynamicActor
    auto it = s_invisCls.find(c);
    if (it != s_invisCls.end()) {
        kind = it->second;
    } else {
        if (s_invisCls.size() > 4096) s_invisCls.clear();
        char cn[96] = "";
        kind = 3;
        if (ObjName(c, cn, sizeof cn)) {
            if (strstr(cn, "Volume") || strstr(cn, "Trigger")) kind = 1;
            else if (strstr(cn, "WorldInfo") || strstr(cn, "Terrain") || strstr(cn, "Landscape") ||
                     strstr(cn, "Level") || strstr(cn, "Brush") || strstr(cn, "StaticMeshCollection") ||
                     strstr(cn, "CollectionActor") || strstr(cn, "StaticMeshActor") || strstr(cn, "InterpActor")) kind = 2;
            else if (strstr(cn, "Pawn") || strstr(cn, "Weapon") || strstr(cn, "KActor") ||
                     strstr(cn, "SkeletalMeshActor") || strstr(cn, "DynamicSMActor") ||
                     strstr(cn, "Projectile") || strstr(cn, "Emitter")) kind = 4;
        }
        s_invisCls[c] = kind;
    }
    if (kind == 1) return true;
    if (kind == 2) return false;
    if (kind == 4 && skipDynamic) {
        static uintptr_t s_logSkipA = 0;
        if (s_logSkipA != actor) {
            s_logSkipA = actor;
            char cn[64] = "", an[64] = "";
            ObjName(c, cn, sizeof cn);
            ObjName(actor, an, sizeof an);
            Log("engine: floor sweep skipped dynamic actor %s (%s)", an, cn);
        }
        return true;
    }
    if (oActHid >= 0 && mActHid && (ReadU32(actor + oActHid) & mActHid)) return true;
    return false;
}

bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor)
{
    if (!a || !b) return false;
    alignas(16) uint8_t res[512] = {};
    float ext[3] = { 0.0f, 0.0f, 0.0f };
    if (WeaponsWorldLineCheck(res, (void*)source, b, a, 0x20DEu, ext) != 0) return false;
    float h[3] = {}, d2 = 0.0f, l2 = 0.0f;
    memcpy(h, res + 8, 12);
    for (int k = 0; k < 3; ++k) {
        d2 += (h[k] - a[k]) * (h[k] - a[k]);
        l2 += (b[k] - a[k]) * (b[k] - a[k]);
    }
    if (t) *t = l2 > 0.0f ? sqrtf(d2 / l2) : 0.0f;
    if (actor) { uint32_t ha = 0; memcpy(&ha, res + 4, 4); *actor = ha; }
    return true;
}

static bool WorldSweepEx(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                         float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor,
                         bool skipVolumes, bool skipDynamic = false)
{
    if (!a || !b) return false;
    float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float l2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    float len = sqrtf(l2);
    float he = fmaxf(halfExtent, 0.0f);
    float dir[3] = { len > 1e-4f ? d[0] / len : 1.0f, len > 1e-4f ? d[1] / len : 0.0f, len > 1e-4f ? d[2] / len : 0.0f };
    const unsigned traceFlags = skipVolumes ? 0x20D6u : 0x20DEu;

    auto parseHit = [&](const uint8_t res[512], const float curO[3], const float fullO[3], float fullLen,
                        float rayLen, float padDist,
                        float outH[3], float outN[3], float& outT, uintptr_t& outA, uintptr_t& outC) -> int {
        float h[3] = {}, n[3] = {}, rt = -1.0f;
        uint32_t ra = 0, rc = 0;
        memcpy(h, res + 8, 12);
        memcpy(n, res + 20, 12);
        memcpy(&rt, res + 32, 4);
        memcpy(&ra, res + 4, 4);
        memcpy(&rc, res + 0x30, 4);
        outA = ra; outC = rc;
        if (skipVolumes && IsInvisibleWallHit(outA, outC, skipDynamic)) {
            memcpy(outH, h, 12);
            return -1;
        }
        float n2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        if (isfinite(n2) && n2 > 0.25f && n2 < 4.0f) {
            float inv = 1.0f / sqrtf(n2);
            n[0] *= inv; n[1] *= inv; n[2] *= inv;
        } else if (fullLen > 1e-4f) {
            float inv = -1.0f / fullLen;
            n[0] = d[0] * inv; n[1] = d[1] * inv; n[2] = d[2] * inv;
        } else {
            n[0] = 0.0f; n[1] = 0.0f; n[2] = 1.0f;
        }
        float hitDist = 0.0f;
        if (fullLen > 1e-4f) {
            if (padDist <= 0.0f && he > 0.5f && isfinite(rt) && rt >= 0.0f && rt <= 1.0f) {
                float ox = curO[0] - fullO[0], oy = curO[1] - fullO[1], oz = curO[2] - fullO[2];
                hitDist = (ox * dir[0] + oy * dir[1] + oz * dir[2]) + rt * rayLen;
            } else {
                float hx = h[0] - fullO[0], hy = h[1] - fullO[1], hz = h[2] - fullO[2];
                hitDist = hx * dir[0] + hy * dir[1] + hz * dir[2];
                if (!isfinite(hitDist) || hitDist < 0.0f) {
                    if (!isfinite(rt) || rt < 0.0f || rt > 1.0f) rt = 0.0f;
                    float ox = curO[0] - fullO[0], oy = curO[1] - fullO[1], oz = curO[2] - fullO[2];
                    hitDist = (ox * dir[0] + oy * dir[1] + oz * dir[2]) + rt * rayLen;
                }
            }
        }
        if (padDist > 0.0f && fullLen > 1e-4f) {
            float dirDotN = fabsf(dir[0] * n[0] + dir[1] * n[1] + dir[2] * n[2]);
            float stand = fminf(padDist / fmaxf(dirDotN, 0.45f), padDist * 1.65f);
            if (hitDist - stand >= fullLen) return 0;
            outT = fminf(fmaxf((hitDist - stand) / fullLen, 0.0f), 1.0f);
        } else {
            outT = fullLen > 1e-4f ? fminf(fmaxf(hitDist / fullLen, 0.0f), 1.0f) : 0.0f;
        }
        memcpy(outH, h, 12);
        memcpy(outN, n, 12);
        return 1;
    };

    bool bestOk = false;
    float bestH[3] = {}, bestN[3] = {}, bestT = 2.0f;
    uintptr_t bestA = 0;

    // 1) Non-zero-extent swept box (BSP / simple convex hulls)
    if (he > 0.5f) {
        float curFrom[3] = { a[0], a[1], a[2] };
        float extBox[3] = { he, he, he };
        const int maxSteps = skipVolumes ? 5 : 1;
        for (int step = 0; step < maxSteps; ++step) {
            alignas(16) uint8_t resBox[512] = {};
            if (WeaponsWorldLineCheck(resBox, (void*)source, b, curFrom, traceFlags, extBox) != 0) break;
            float curLen = sqrtf((b[0] - curFrom[0]) * (b[0] - curFrom[0]) +
                                 (b[1] - curFrom[1]) * (b[1] - curFrom[1]) +
                                 (b[2] - curFrom[2]) * (b[2] - curFrom[2]));
            float rh[3] = {}, rn[3] = {}, rt = 1.0f;
            uintptr_t ra = 0, rc = 0;
            int st = parseHit(resBox, curFrom, a, len, curLen, 0.0f, rh, rn, rt, ra, rc);
            if (st == 1) { memcpy(bestH, rh, 12); memcpy(bestN, rn, 12); bestT = rt; bestA = ra; bestOk = true; break; }
            if (st == 0) break;
            float nxt[3] = { rh[0] + dir[0] * 4.0f, rh[1] + dir[1] * 4.0f, rh[2] + dir[2] * 4.0f };
            float rem = (b[0] - nxt[0]) * dir[0] + (b[1] - nxt[1]) * dir[1] + (b[2] - nxt[2]) * dir[2];
            if (rem <= 2.0f) break;
            memcpy(curFrom, nxt, 12);
        }
    }

    // 2) Radius-padded zero-extent ray (per-poly StaticMesh walls via TRACE_ComplexCollision 0x20000)
    {
        float extZero[3] = { 0.0f, 0.0f, 0.0f };
        float toPad[3] = { b[0], b[1], b[2] };
        if (he > 0.5f && len > 1e-4f) {
            float inv = (he * (skipVolumes ? 1.15f : 1.65f)) / len;
            toPad[0] += d[0] * inv; toPad[1] += d[1] * inv; toPad[2] += d[2] * inv;
        }
        float curFrom[3] = { a[0], a[1], a[2] };
        const int maxSteps = skipVolumes ? 6 : 1;
        for (int step = 0; step < maxSteps; ++step) {
            alignas(16) uint8_t resRay[512] = {};
            if (WeaponsWorldLineCheck(resRay, (void*)source, toPad, curFrom, traceFlags, extZero) != 0) break;
            float curLen = sqrtf((toPad[0] - curFrom[0]) * (toPad[0] - curFrom[0]) +
                                 (toPad[1] - curFrom[1]) * (toPad[1] - curFrom[1]) +
                                 (toPad[2] - curFrom[2]) * (toPad[2] - curFrom[2]));
            float rh[3] = {}, rn[3] = {}, rt = 1.0f;
            uintptr_t ra = 0, rc = 0;
            int st = parseHit(resRay, curFrom, a, len, curLen, he, rh, rn, rt, ra, rc);
            if (st == 1) {
                if (!bestOk || rt < bestT) {
                    bestOk = true;
                    memcpy(bestH, rh, 12);
                    memcpy(bestN, rn, 12);
                    bestT = rt;
                    bestA = ra;
                }
                break;
            }
            if (st == 0) break;
            float nxt[3] = { rh[0] + dir[0] * 4.0f, rh[1] + dir[1] * 4.0f, rh[2] + dir[2] * 4.0f };
            float rem = (toPad[0] - nxt[0]) * dir[0] + (toPad[1] - nxt[1]) * dir[1] + (toPad[2] - nxt[2]) * dir[2];
            if (rem <= 2.0f) break;
            memcpy(curFrom, nxt, 12);
        }
    }

    if (!bestOk) return false;
    if (hitPos) memcpy(hitPos, bestH, 12);
    if (hitNormal) memcpy(hitNormal, bestN, 12);
    if (hitTime) *hitTime = bestT;
    if (actor) *actor = bestA;
    return true;
}

bool WorldWallSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, false);
}

bool WorldHandSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, true, false);
}

bool WorldFloorSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                     float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, true, true);
}

// =================================================================================================
// Runtime Actor Spawner & Physical Armor Debris (Stage 6: Destroyer 1v4 destructible chunks)
// Verified TWFC.exe UWorld::SpawnActor at RVA 0x0D8A030 (0x1168A030, ret 0x38, LTCG ESI = UClass*).
// =================================================================================================

namespace {

constexpr uint32_t kRvaWorldSpawnActor = 0x0D8A030u;
constexpr uintptr_t kVaGWorldPtr       = 0x12B10A9Cu;

uintptr_t SehCallSpawnActor(uintptr_t fn, uintptr_t world, uintptr_t cls,
                            const float* loc, const int* rot, uintptr_t instigator, uint32_t noColFail)
{
    uintptr_t res = 0;
    __try {
        __asm {
            push esi
            mov esi, cls
            push 0              // arg13
            push 0              // arg12
            push 0              // arg11
            push 0              // arg10
            push 0              // arg9
            push instigator     // arg8 (Instigator)
            push 0              // arg7
            push 0              // arg6
            push noColFail      // arg5 (bNoCollisionFail)
            push 0              // arg4 (Template = NULL -> Class CDO)
            push rot            // arg3 (const FRotator*)
            push loc            // arg2 (const FVector*)
            push 0              // arg1 (FName InName = NAME_None)
            push world          // arg0 (UWorld*)
            mov eax, fn
            call eax
            pop esi
            mov res, eax
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = 0;
    }
    return res;
}

}  // namespace

uintptr_t EngineSpawnActor(uintptr_t cls, const float loc[3], const int rot[3], uintptr_t instigator, bool noCollisionFail)
{
    if (!EngineReady() || !cls || !IsObj(cls) || !loc || !rot) return 0;
    uintptr_t world = U32(kVaGWorldPtr);
    if (!world || !IsObj(world)) return 0;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return 0;
    float p[3] = { loc[0], loc[1], loc[2] };
    int r[3] = { rot[0], rot[1], rot[2] };
    uintptr_t spawned = SehCallSpawnActor(base + kRvaWorldSpawnActor, world, cls, p, r, instigator, noCollisionFail ? 1u : 0u);
    return (spawned && IsObj(spawned)) ? spawned : 0;
}

uintptr_t EngineSpawnArmorDebris(const float pos[3], const float vel[3], int plateIdx, bool autobot)
{
    if (!EngineReady() || !pos || !vel) return 0;
    if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return 0;

    static uintptr_t kActorCls = 0, defKActor = 0, defSmc = 0, primCls = 0, fnDestroy = 0, fnSetRBVel = 0;
    static int oStaticMesh = -2, oDrawScale = -2, oComps = -2, oWorldInfo = -2, oLifeSpan = -2, oVelParam = -1;
    static uint16_t szDestroy = 0, szSetRBVel = 0;
    if (!kActorCls || !IsObj(kActorCls)) {
        kActorCls = FindObject("Engine.KActorSpawnable");
        defKActor = FindObject("Engine.Default__KActorSpawnable");
        defSmc = FindObject("Engine.Default__KActorSpawnable.StaticMeshComponent0");
        primCls = PrimCls();
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = fnCls ? FindObject("Engine.Actor.DestroyActor", fnCls) : 0;
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
        fnSetRBVel = fnCls ? FindObject("Engine.PrimitiveComponent.SetRBLinearVelocity", fnCls) : 0;
        if (fnSetRBVel) {
            szSetRBVel = EngineFuncParmsSize(fnSetRBVel);
            oVelParam = EngineFuncParamOffset(fnSetRBVel, "NewVel");
            if (oVelParam < 0) oVelParam = 0;
        }
    }
    if (oStaticMesh == -2) {
        oStaticMesh = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oDrawScale = PropOffset("Engine.Actor.DrawScale");
        oComps = PropOffset("Engine.Actor.Components");
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oLifeSpan = PropOffset("Engine.Actor.LifeSpan");
    }
    if (!kActorCls || !defKActor || !defSmc || oStaticMesh < 0) return 0;

    static const char* const kMeshNames[] = {
        "TR_Death_Gibs_p.Static.RB_Gib_01_STAT",
        "TR_Death_Gibs_p.Static.RB_Gib_02_STAT",
        "TR_Death_Gibs_p.Static.RB_Gib_03_STAT",
        "DES_IAC_Destructibles_p.BrokenWall.BrokenWall_Debri01_STAT",
        "DES_IAC_Destructibles_p.BrokenWall.BrokenWall_Debri02_STAT",
    };
    const int nMeshes = (int)(sizeof(kMeshNames) / sizeof(kMeshNames[0]));
    const int startIdx = ((plateIdx >= 0 ? plateIdx : 0) + (autobot ? 1 : 0)) % nMeshes;
    uintptr_t pickMesh = 0;
    const char* pickName = "";
    for (int k = 0; k < nMeshes; ++k) {
        const char* nm = kMeshNames[(startIdx + k) % nMeshes];
        uintptr_t m = FindObject(nm);
        if (m && IsObj(m)) {
            pickMesh = m;
            pickName = nm;
            break;
        }
    }
    if (!pickMesh) return 0;

    // Ring buffer (max 12 live debris actors per match)
    constexpr int kMaxDebris = 12;
    static uintptr_t s_debris[kMaxDebris] = {};
    static uintptr_t s_debrisWi = 0;
    static int s_debrisHead = 0;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    uintptr_t wi = (pc && IsObj(pc) && oWorldInfo >= 0) ? U32(pc + oWorldInfo) : 0;
    if (wi && wi != s_debrisWi) {
        s_debrisWi = wi;
        memset(s_debris, 0, sizeof(s_debris));
        s_debrisHead = 0;
    }
    uintptr_t oldDebris = s_debris[s_debrisHead];
    if (oldDebris && IsObj(oldDebris) && fnDestroy && szDestroy <= 16) {
        alignas(16) uint8_t dbuf[16] = {};
        EngineProcessEvent(oldDebris, fnDestroy, dbuf);
        s_debris[s_debrisHead] = 0;
    }

    uint32_t origMesh = U32(defSmc + oStaticMesh);
    float origScale = 1.0f;
    if (oDrawScale >= 0) Rd(defKActor + oDrawScale, &origScale, sizeof(origScale));

    uint32_t mVal = (uint32_t)pickMesh;
    *(volatile uint32_t*)(defSmc + oStaticMesh) = mVal;
    float wantScale = (plateIdx == 5) ? 2.4f : 1.9f;
    if (oDrawScale >= 0) *(volatile float*)(defKActor + oDrawScale) = wantScale;

    int rot[3] = { (plateIdx * 8192) & 0xFFFF, (plateIdx * 12288) & 0xFFFF, 4096 };
    uintptr_t actor = EngineSpawnActor(kActorCls, pos, rot, 0, true);

    *(volatile uint32_t*)(defSmc + oStaticMesh) = origMesh;
    if (oDrawScale >= 0) *(volatile float*)(defKActor + oDrawScale) = origScale;

    if (!actor || !IsObj(actor)) return 0;

    // Ensure debris chunk is never flagged bStatic and stays alive until the ring buffer recycles it
    *(volatile uint32_t*)(actor + 0x78u) &= ~1u;
    if (oLifeSpan >= 0) *(volatile float*)(actor + oLifeSpan) = 0.0f;

    s_debris[s_debrisHead] = actor;
    s_debrisHead = (s_debrisHead + 1) % kMaxDebris;

    // Wake PhysX body & impart outward spin velocity
    uintptr_t rbComp = 0;
    if (oComps >= 0) {
        uintptr_t* comps = (uintptr_t*)U32(actor + oComps);
        uint32_t nComps = U32(actor + oComps + 4);
        for (uint32_t i = 0; comps && i < nComps && i < 16; ++i) {
            uintptr_t c = comps[i];
            if (!c || !IsObj(c) || (primCls && !IsA(c, primCls))) continue;
            if (EngineRBIsDynamic(c, 0)) { rbComp = c; break; }
        }
    }
    const char* velPath = "none";
    if (rbComp) {
        EngineRBWake(rbComp, 0);
        if (fnSetRBVel && szSetRBVel >= 12 && szSetRBVel <= 32 && oVelParam >= 0 && (uint16_t)(oVelParam + 12) <= szSetRBVel) {
            alignas(16) uint8_t vbuf[32] = {};
            memcpy(vbuf + oVelParam, vel, 12);
            EngineProcessEvent(rbComp, fnSetRBVel, vbuf);
            velPath = "pe";
        } else {
            EngineRBAddVelDelta(rbComp, vel, 0);
            velPath = "delta";
        }
    }

    float curLoc[3] = { pos[0], pos[1], pos[2] };
    Rd(actor + 0xD8u, curLoc, 12);
    uint32_t flags1 = U32(actor + 0x78u);
    Log("engine: spawned armor debris KActorSpawnable=%08X plate=%d mesh=%s rb=%08X velPath=%s flags1=0x%X oComps=0x%X pos=(%.0f,%.0f,%.0f) cur=(%.0f,%.0f,%.0f)",
        (unsigned)actor, plateIdx, pickName, (unsigned)rbComp, velPath, flags1, oComps, pos[0], pos[1], pos[2], curLoc[0], curLoc[1], curLoc[2]);
    return actor;
}

int EngineFindBoneIndexOnSkel(uintptr_t skelMesh, const char* boneNameOrSub)
{
    if (!skelMesh || !IsObj(skelMesh) || !boneNameOrSub || !*boneNameOrSub) return -1;
    uintptr_t refData = U32(skelMesh + 0x68u);
    uint32_t nRef = U32(skelMesh + 0x6Cu);
    if (refData < 0x10000 || nRef == 0 || nRef > 400) return -1;
    int subMatch = -1;
    for (uint32_t i = 0; i < nRef; ++i) {
        uint32_t fn = U32(refData + i * 0x40u);
        char bn[96] = "";
        if (!fn || !FNameStr(fn, bn, sizeof bn)) continue;
        if (!_stricmp(bn, boneNameOrSub)) return (int)i;
        if (subMatch < 0 && SubCI(bn, boneNameOrSub)) subMatch = (int)i;
    }
    return subMatch;
}

static uint32_t FindBoneFNameOnSkel(uintptr_t skelMesh, const char* boneNameOrSub)
{
    int idx = EngineFindBoneIndexOnSkel(skelMesh, boneNameOrSub);
    if (idx < 0) return 0;
    uintptr_t refData = U32(skelMesh + 0x68u);
    return U32(refData + (uint32_t)idx * 0x40u);
}

bool EngineAttachCompToSkelBone(uintptr_t skelMeshComp, uintptr_t childComp, const char* boneNameOrSub,
                                uint32_t exactBoneFN, const float loc[3], const int rot[3], const float scale[3])
{
    if (!EngineReady() || !skelMeshComp || !childComp || !IsObj(skelMeshComp) || !IsObj(childComp)) return false;
    uint32_t boneFN = exactBoneFN;
    if (!boneFN && boneNameOrSub && *boneNameOrSub) {
        uintptr_t skel = U32(skelMeshComp + 0x1BCu);
        boneFN = FindBoneFNameOnSkel(skel, boneNameOrSub);
    }
    if (!boneFN) return false;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return false;
    typedef void(__fastcall* AttachFn)(uintptr_t mesh, uintptr_t comp, uint32_t bone, const float* l, const int* r, const float* s);
    AttachFn attachFn = (AttachFn)(base + 0x0D3EF00u);
    float l3[3] = { loc ? loc[0] : 0.0f, loc ? loc[1] : 0.0f, loc ? loc[2] : 0.0f };
    int r3[3]   = { rot ? rot[0] : 0,    rot ? rot[1] : 0,    rot ? rot[2] : 0 };
    float s3[3] = { scale ? scale[0] : 1.0f, scale ? scale[1] : 1.0f, scale ? scale[2] : 1.0f };
    __try {
        attachFn(skelMeshComp, childComp, boneFN, l3, r3, s3);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void EngineDetachCompFromSkel(uintptr_t skelMeshComp, uintptr_t childComp)
{
    if (!EngineReady() || !skelMeshComp || !childComp || !IsObj(skelMeshComp) || !IsObj(childComp)) return;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return;
    uintptr_t fn = base + 0x0D3B730u;
    __try {
        __asm {
            push edi
            mov eax, skelMeshComp
            mov edi, childComp
            call fn
            pop edi
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int EngineQueryDestroyerArmorAssets(bool autobot, DestroyerArmorMeshInfo* out, int maxOut)
{
    if (!EngineReady() || !out || maxOut <= 0) return 0;

    static int oTfSkel = -2, oTfVeh = -2, oVfSkel = -2, oSockets = -2;
    static int oSockName = -2, oBoneName = -2, oRelLoc = -2, oRelRot = -2, oRelScale = -2;
    static int oChest1 = -2, oChest2 = -2, oBack = -2, oAttSock = -2, oAttBp = -2;
    static int oPieceBps = -2, oPieceName = -2, oPieceTrans = -2, oStateBps = -2, oInitState = -2;
    static int oEffFacs = -2, oFacTrans = -2, oStMeshProp = -2, oCompTpls = -2, oAnimCompTpl = -2;
    static int oSmcMesh = -2, oSkcMesh = -2, oMcMats = -2, oCompTrans = -2, oCompRot = -2, oCompScale = -2, oCompScale3D = -2;
    if (oTfSkel == -2) {
        oTfSkel     = PropOffset("TransGame.TnTransformer.SkelMesh");
        oTfVeh      = PropOffset("TransGame.TnTransformer.TransformerVehicle");
        oVfSkel     = PropOffset("TransGame.TnVehicleFormBlueprint.SkeletalMesh");
        oSockets    = PropOffset("Engine.SkeletalMesh.Sockets");
        oSockName   = PropOffset("Engine.SkeletalMeshSocket.SocketName");
        oBoneName   = PropOffset("Engine.SkeletalMeshSocket.BoneName");
        oRelLoc     = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
        oRelRot     = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
        oRelScale   = PropOffset("Engine.SkeletalMeshSocket.RelativeScale");
        oChest1     = PropOffset("TransGame.TnTransformerExtensionTank.ChestArmor1");
        oChest2     = PropOffset("TransGame.TnTransformerExtensionTank.ChestArmor2");
        oBack       = PropOffset("TransGame.TnTransformerExtensionTank.BackArmor");
        oAttSock    = PropOffset("TransGame.TnTransformerExtensionTank.TnAttachedDestructible.AttachSocketName");
        oAttBp      = PropOffset("TransGame.TnTransformerExtensionTank.TnAttachedDestructible.DestructibleBlueprint");
        if (oAttSock < 0) oAttSock = 0;
        if (oAttBp < 0)   oAttBp   = 4;
        oPieceBps   = PropOffset("HM_Engine.HmDestructibleBlueprint.PieceBlueprints");
        oPieceName  = PropOffset("HM_Engine.HmDestructiblePieceBlueprint.PieceName");
        oPieceTrans = PropOffset("HM_Engine.HmDestructiblePieceBlueprint.transform");
        oStateBps   = PropOffset("HM_Engine.HmDestructiblePieceBlueprint.StateBlueprints");
        oInitState  = PropOffset("HM_Engine.HmDestructiblePieceBlueprint.InitialStateHandle");
        oEffFacs    = PropOffset("HM_Engine.HmDestructionStateBlueprint.EffectFactories");
        oFacTrans   = PropOffset("HM_Engine.HmDestructionEffectFactory.transform");
        oStMeshProp = PropOffset("HM_Engine.HmStaticMeshDestructionEffectFactory.Mesh");
        oCompTpls   = PropOffset("HM_Engine.HmStaticMeshDestructionEffectFactory.ComponentTemplates");
        oAnimCompTpl= PropOffset("HM_Engine.HmAnimatedMeshDestructionEffectFactory.ComponentTemplate");
        oSmcMesh    = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oSkcMesh    = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oMcMats     = PropOffset("Engine.MeshComponent.Materials");
        oCompTrans  = PropOffset("Engine.ActorComponent.Translation");
        if (oCompTrans < 0) oCompTrans = PropOffset("Engine.PrimitiveComponent.Translation");
        oCompRot    = PropOffset("Engine.ActorComponent.Rotation");
        if (oCompRot < 0) oCompRot = PropOffset("Engine.PrimitiveComponent.Rotation");
        oCompScale  = PropOffset("Engine.ActorComponent.Scale");
        oCompScale3D= PropOffset("Engine.PrimitiveComponent.Scale3D");
        if (oCompScale3D < 0) oCompScale3D = PropOffset("Engine.ActorComponent.Scale3D");
    }

    uintptr_t chassis = EngineDestroyerChassis(autobot);
    uintptr_t roboSkel = (chassis && oTfSkel >= 0) ? U32(chassis + oTfSkel) : 0;
    uintptr_t vehBp = (chassis && oTfVeh >= 0) ? U32(chassis + oTfVeh) : 0;
    uintptr_t vehSkel = (vehBp && oVfSkel >= 0) ? U32(vehBp + oVfSkel) : 0;

    static bool s_loggedSockets[2] = { false, false };
    auto dumpSockets = [&](uintptr_t sk, const char* tag) {
        if (!sk || !IsObj(sk) || oSockets < 0 || oSockName < 0 || oBoneName < 0) return;
        TArr arr = {};
        if (!ReadArr(sk + oSockets, arr) || arr.data < 0x10000 || arr.num > 128) return;
        Log("engine: %s sockets (%u):", tag, arr.num);
        for (uint32_t i = 0; i < arr.num; ++i) {
            uintptr_t s = U32(arr.data + i * 4);
            if (!s || !IsObj(s)) continue;
            char sn[64] = "?", bn[64] = "?";
            uint32_t sfn = U32(s + oSockName), bfn = U32(s + oBoneName);
            if (sfn) FNameStr(sfn, sn, sizeof sn);
            if (bfn) FNameStr(bfn, bn, sizeof bn);
            float loc[3] = {}, sc[3] = { 1,1,1 }; int rot[3] = {};
            if (oRelLoc >= 0) Rd(s + oRelLoc, loc, 12);
            if (oRelRot >= 0) Rd(s + oRelRot, rot, 12);
            if (oRelScale >= 0) Rd(s + oRelScale, sc, 12);
            Log("engine:   sock[%u] '%s' bone='%s' loc=(%.1f,%.1f,%.1f) rot=(%d,%d,%d) sc=(%.2f,%.2f,%.2f)",
                i, sn, bn, loc[0], loc[1], loc[2], rot[0], rot[1], rot[2], sc[0], sc[1], sc[2]);
        }
    };
    const int sideI = autobot ? 1 : 0;
    if (!s_loggedSockets[sideI] && roboSkel) {
        s_loggedSockets[sideI] = true;
        dumpSockets(roboSkel, autobot ? "RB_SoldierTankAut" : "RB_SoldierTankDec");
        dumpSockets(vehSkel, autobot ? "VH_SoldierTankAut" : "VH_SoldierTankDec");
    }

    auto resolveSocket = [&](uintptr_t sk, uint32_t wantSockFN, const char* fallbackSub, DestroyerArmorMeshInfo& dst) {
        if (!sk || !IsObj(sk) || oSockets < 0) return;
        TArr arr = {};
        if (!ReadArr(sk + oSockets, arr) || arr.data < 0x10000 || arr.num > 128) return;
        uintptr_t picked = 0;
        for (uint32_t i = 0; i < arr.num; ++i) {
            uintptr_t s = U32(arr.data + i * 4);
            if (!s || !IsObj(s)) continue;
            uint32_t sfn = (oSockName >= 0) ? U32(s + oSockName) : 0;
            if (wantSockFN && sfn == wantSockFN) { picked = s; break; }
            if (!picked && fallbackSub && *fallbackSub && sfn) {
                char sn[64] = "";
                if (FNameStr(sfn, sn, sizeof sn) && SubCI(sn, fallbackSub)) picked = s;
            }
        }
        if (!picked) return;
        uint32_t sfn = (oSockName >= 0) ? U32(picked + oSockName) : 0;
        uint32_t bfn = (oBoneName >= 0) ? U32(picked + oBoneName) : 0;
        if (sfn) FNameStr(sfn, dst.socketName, sizeof dst.socketName);
        if (bfn) { FNameStr(bfn, dst.boneName, sizeof dst.boneName); dst.boneFName = bfn; }
        if (oRelLoc >= 0) Rd(picked + oRelLoc, dst.sockLoc, 12);
        if (oRelRot >= 0) Rd(picked + oRelRot, dst.sockRot, 12);
        if (oRelScale >= 0) Rd(picked + oRelScale, dst.sockScale, 12);
    };

    uintptr_t extCls = FindObject("TransGame.TnTransformerExtensionTank");
    uintptr_t stFacCls = FindObject("HM_Engine.HmStaticMeshDestructionEffectFactory");
    uintptr_t anFacCls = FindObject("HM_Engine.HmAnimatedMeshDestructionEffectFactory");
    uintptr_t smCompCls = FindObject("Engine.StaticMeshComponent");
    uintptr_t skCompCls = FindObject("Engine.SkeletalMeshComponent");

    uintptr_t extObj = 0;
    const uint32_t cnt = ObjCount();
    if (extCls) {
        const char* wantSub = autobot ? "SoldierTankAut" : "SoldierTankDec";
        for (uint32_t i = 0; i < cnt; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsObj(o) || ObjClass(o) != extCls) continue;
            char p[200] = "";
            if (!ObjPath(o, p, sizeof p) || SubCI(p, "Default__")) continue;
            if (SubCI(p, wantSub)) { extObj = o; break; }
        }
    }

    struct GroupSpec { int group; uint32_t sockFN; const char* fallbackSub; uintptr_t bp; };
    GroupSpec groups[4] = {};
    int nGroups = 0;
    if (extObj) {
        const int offs[3] = { oChest1, oChest2, oBack };
        for (int g = 0; g < 3; ++g) {
            if (offs[g] < 0) continue;
            uint32_t sfn = U32(extObj + offs[g] + oAttSock);
            uintptr_t bp = U32(extObj + offs[g] + oAttBp);
            if (bp && IsObj(bp)) {
                groups[nGroups++] = { g, sfn, (g < 2) ? "Chest" : "Back", bp };
            }
        }
    }
    if (nGroups == 0) {
        const char* f1 = autobot ? "TR_SoldierTankAut_ROBO_p.RB_SoldierTankAut_Front_Stage01_DSYS" : "TR_SoldierTankDec_ROBO_p.RB_SoldierTankDec_Front_Stage01_DSYS";
        const char* f2 = autobot ? "TR_SoldierTankAut_ROBO_p.RB_SoldierTankAut_Front_Stage02_DSYS" : "TR_SoldierTankDec_ROBO_p.RB_SoldierTankDec_Front_Stage02_DSYS";
        const char* b1 = autobot ? "TR_SoldierTankAut_ROBO_p.RB_SoldierTankAut_Back_Stage01_DSYS"  : "TR_SoldierTankDec_ROBO_p.RB_SoldierTankDec_Back_Stage01_DSYS";
        if (uintptr_t bp = FindObject(f1)) groups[nGroups++] = { 0, 0, "Chest", bp };
        if (uintptr_t bp = FindObject(f2)) groups[nGroups++] = { 1, 0, "Chest", bp };
        if (uintptr_t bp = FindObject(b1)) groups[nGroups++] = { 2, 0, "Back", bp };
    }
    {
        const char* fcPath = autobot ? "TR_SoldierTankAut_VEH_p.DES_TankFuelCell" : "TR_SoldierTankDec_VEH_p.DES_TankFuelCell";
        if (uintptr_t fcBp = FindObject(fcPath)) {
            groups[nGroups++] = { 3, 0, "Fuel", fcBp };
        }
    }

    int outCnt = 0;
    for (int gi = 0; gi < nGroups && outCnt < maxOut; ++gi) {
        const auto& gs = groups[gi];
        uintptr_t skTarget = (gs.group == 3) ? vehSkel : roboSkel;
        DestroyerArmorMeshInfo baseInfo;
        baseInfo.group = gs.group;
        if (gs.sockFN) FNameStr(gs.sockFN, baseInfo.socketName, sizeof baseInfo.socketName);
        resolveSocket(skTarget, gs.sockFN, gs.fallbackSub, baseInfo);
        if (!baseInfo.boneFName && skTarget) {
            const char* fbBone = (gs.group == 3) ? "C_Body_XB" : "C_Spine02_Lumbar02_XB";
            baseInfo.boneFName = FindBoneFNameOnSkel(skTarget, fbBone);
            if (!baseInfo.boneFName && gs.group != 3) baseInfo.boneFName = FindBoneFNameOnSkel(skTarget, "Spine02");
            if (baseInfo.boneFName) FNameStr(baseInfo.boneFName, baseInfo.boneName, sizeof baseInfo.boneName);
        }

        if (oPieceBps < 0) continue;
        TArr pArr = {};
        if (!ReadArr(gs.bp + oPieceBps, pArr) || pArr.data < 0x10000 || pArr.num == 0 || pArr.num > 32) continue;

        for (uint32_t pi = 0; pi < pArr.num && outCnt < maxOut; ++pi) {
            uintptr_t piece = U32(pArr.data + pi * 4);
            if (!piece || !IsObj(piece)) continue;
            DestroyerArmorMeshInfo info = baseInfo;
            info.pieceIdx = (int)pi;
            if (oPieceName >= 0) {
                uint32_t pfn = U32(piece + oPieceName);
                if (pfn) FNameStr(pfn, info.pieceName, sizeof info.pieceName);
            }
            if (oPieceTrans >= 0) {
                Rd(piece + oPieceTrans, info.pieceLoc, 12);
                Rd(piece + oPieceTrans + 12, info.pieceRot, 12);
            }
            int initH = (oInitState >= 0) ? (int)U32(piece + oInitState) : 0;
            TArr stArr = {};
            if (oStateBps < 0 || !ReadArr(piece + oStateBps, stArr) || stArr.data < 0x10000 || stArr.num == 0 || stArr.num > 32) continue;
            if (initH < 0 || (uint32_t)initH >= stArr.num) initH = 0;
            uintptr_t stObj = U32(stArr.data + (uint32_t)initH * 4);
            if (!stObj || !IsObj(stObj) || oEffFacs < 0) continue;

            TArr efArr = {};
            if (!ReadArr(stObj + oEffFacs, efArr) || efArr.data < 0x10000 || efArr.num > 64) continue;
            for (uint32_t ei = 0; ei < efArr.num && outCnt < maxOut; ++ei) {
                uintptr_t fac = U32(efArr.data + ei * 4);
                if (!fac || !IsObj(fac)) continue;
                uintptr_t fCls = ObjClass(fac);
                if (stFacCls && fCls == stFacCls) {
                    uintptr_t directMesh = (oStMeshProp >= 0) ? U32(fac + oStMeshProp) : 0;
                    bool emittedTpl = false;
                    if (oCompTpls >= 0) {
                        uintptr_t seenSm[3] = {};
                        int seenCnt = 0;
                        for (int tc = 0; tc < 3 && outCnt < maxOut; ++tc) {
                            uintptr_t c = U32(fac + oCompTpls + tc * 4);
                            if (!c || !IsObj(c) || (smCompCls && !IsA(c, smCompCls))) continue;
                            uintptr_t sm = (oSmcMesh >= 0) ? U32(c + oSmcMesh) : 0;
                            if (!sm || !IsObj(sm)) sm = directMesh;
                            if (!sm || !IsObj(sm)) continue;
                            bool dup = false;
                            for (int si = 0; si < seenCnt; ++si) if (seenSm[si] == sm) { dup = true; break; }
                            if (dup) continue;
                            seenSm[seenCnt++] = sm;
                            emittedTpl = true;
                            DestroyerArmorMeshInfo item = info;
                            item.staticMesh = sm;
                            AddToRootSafe(sm);
                            ObjName(sm, item.meshName, sizeof item.meshName);
                            if (oFacTrans >= 0) {
                                Rd(fac + oFacTrans, item.facLoc, 12);
                                Rd(fac + oFacTrans + 12, item.facRot, 12);
                            }
                            if (oCompTrans >= 0) Rd(c + oCompTrans, item.compLoc, 12);
                            if (oCompRot >= 0)   Rd(c + oCompRot,   item.compRot, 12);
                            if (oCompScale >= 0) Rd(c + oCompScale, &item.compScale, 4);
                            if (oCompScale3D >= 0) Rd(c + oCompScale3D, item.compScale3D, 12);
                            if (oMcMats >= 0) {
                                TArr mats = {};
                                if (ReadArr(c + oMcMats, mats) && mats.data >= 0x10000 && mats.num >= 1 && mats.num <= 16) {
                                    item.mat0 = U32(mats.data);
                                    if (item.mat0 && IsObj(item.mat0)) AddToRootSafe(item.mat0);
                                }
                            }
                            out[outCnt++] = item;
                        }
                    }
                    if (!emittedTpl && directMesh && IsObj(directMesh) && outCnt < maxOut) {
                        DestroyerArmorMeshInfo item = info;
                        item.staticMesh = directMesh;
                        AddToRootSafe(directMesh);
                        ObjName(directMesh, item.meshName, sizeof item.meshName);
                        if (oFacTrans >= 0) {
                            Rd(fac + oFacTrans, item.facLoc, 12);
                            Rd(fac + oFacTrans + 12, item.facRot, 12);
                        }
                        out[outCnt++] = item;
                    }
                } else if (anFacCls && fCls == anFacCls) {
                    uintptr_t tplComp = (oAnimCompTpl >= 0) ? U32(fac + oAnimCompTpl) : 0;
                    uintptr_t sk = (tplComp && IsObj(tplComp) && (!skCompCls || IsA(tplComp, skCompCls)) && oSkcMesh >= 0)
                                   ? U32(tplComp + oSkcMesh) : 0;
                    if (!sk || !IsObj(sk)) continue;
                    DestroyerArmorMeshInfo item = info;
                    item.skelMesh = sk;
                    AddToRootSafe(sk);
                    ObjName(sk, item.meshName, sizeof item.meshName);
                    if (oFacTrans >= 0) {
                        Rd(fac + oFacTrans, item.facLoc, 12);
                        Rd(fac + oFacTrans + 12, item.facRot, 12);
                    }
                    if (tplComp) {
                        if (oCompTrans >= 0) Rd(tplComp + oCompTrans, item.compLoc, 12);
                        if (oCompRot >= 0)   Rd(tplComp + oCompRot,   item.compRot, 12);
                        if (oCompScale >= 0) Rd(tplComp + oCompScale, &item.compScale, 4);
                        if (oCompScale3D >= 0) Rd(tplComp + oCompScale3D, item.compScale3D, 12);
                        if (oMcMats >= 0) {
                            TArr mats = {};
                            if (ReadArr(tplComp + oMcMats, mats) && mats.data >= 0x10000 && mats.num >= 1 && mats.num <= 16) {
                                item.mat0 = U32(mats.data);
                                if (item.mat0 && IsObj(item.mat0)) AddToRootSafe(item.mat0);
                            }
                        }
                    }
                    out[outCnt++] = item;
                }
            }
        }
    }

    static bool s_loggedArmor[2] = { false, false };
    if (!s_loggedArmor[sideI]) {
        s_loggedArmor[sideI] = true;
        Log("engine: Destroyer armor query aut=%d ext=%08X count=%d", autobot ? 1 : 0, (unsigned)extObj, outCnt);
        for (int i = 0; i < outCnt; ++i) {
            const auto& a = out[i];
            Log("engine:   armor[%d] grp=%d pc=%d('%s') sock='%s' bone='%s'(0x%X) %s=%s mat=%08X sockLoc=(%.1f,%.1f,%.1f) sockRot=(%d,%d,%d) pcLoc=(%.1f,%.1f,%.1f) pcRot=(%d,%d,%d) facLoc=(%.1f,%.1f,%.1f) facRot=(%d,%d,%d) cLoc=(%.1f,%.1f,%.1f) cSc=%.2f",
                i, a.group, a.pieceIdx, a.pieceName, a.socketName, a.boneName, a.boneFName,
                a.staticMesh ? "SM" : "SK", a.meshName, (unsigned)a.mat0,
                a.sockLoc[0], a.sockLoc[1], a.sockLoc[2], a.sockRot[0], a.sockRot[1], a.sockRot[2],
                a.pieceLoc[0], a.pieceLoc[1], a.pieceLoc[2], a.pieceRot[0], a.pieceRot[1], a.pieceRot[2],
                a.facLoc[0], a.facLoc[1], a.facLoc[2], a.facRot[0], a.facRot[1], a.facRot[2],
                a.compLoc[0], a.compLoc[1], a.compLoc[2], a.compScale);
        }
    }
    return outCnt;
}
