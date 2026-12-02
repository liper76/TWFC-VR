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
    bool rebuild = (g_byFNameData != g_objs.data || g_objs.num < g_byFNameObjs);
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
    static bool init;
    static uintptr_t fnStop;
    static uint16_t psz;
    static int oBlend = -1;
    if (!init) {
        init = true;
        fnStop = FindObject("Engine.AnimNodeSlot.StopCustomAnim");
        if (fnStop) {
            psz = EngineFuncParmsSize(fnStop);
            oBlend = EngineFuncParamOffset(fnStop, "BlendOutTime");
            if (oBlend < 0 && psz >= 4) oBlend = 0;
        }
    }
    if (!fnStop || psz > 32) return false;
    alignas(16) uint8_t buf[32] = {};
    if (oBlend >= 0 && (uint16_t)(oBlend + 4) <= psz) memcpy(buf + oBlend, &blendOut, 4);
    return EngineProcessEvent(animNodeSlot, fnStop, buf);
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

// =================================================================================================
// World collision traces (Stage 3: Boneworks/Bonelab floor, ceiling, climb, hand & weapon sweeps)
// Uses verified TWFC.exe UWorld::SingleLineCheck (0x1167C9B0) via WeaponsWorldLineCheck.
// =================================================================================================

static bool IsInvisibleWallHit(uintptr_t actor, uintptr_t comp)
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
    int kind = 0;   // 1=volume/trigger, 2=neverSkipWorld, 3=checkHidden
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
        }
        s_invisCls[c] = kind;
    }
    if (kind == 1) return true;
    if (kind == 2) return false;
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
                         float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor, bool skipVolumes)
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
        if (skipVolumes && IsInvisibleWallHit(outA, outC)) {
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
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, true);
}
