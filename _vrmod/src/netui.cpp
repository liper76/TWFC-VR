// TWFC-VR netplay in the game's own Scaleform front end (port of the TFOC-VR netui).
//
// Entry point: a detour of UObject::ProcessEvent (exe + 0xDE6900). In TWFC.exe that function has an LTCG custom
// convention: EAX = UFunction*, stack = (UObject* obj, void* parms), callee pops 8 bytes (ret 8). The detour is a
// naked stub that keeps every register, calls PePre(func, obj, parms) and either runs the original through the
// MinHook trampoline (EAX intact) or returns on its own when PePre handled the call.
//
// "mp astrace [ms] [filter] [all|fn]" logs the calls whose function path has <filter> ("*" = all), each distinct
// call (function + arguments + results) once; "fn" logs each distinct function once; "all" every call.
// "mp asfuncs <filter>" lists the UFunctions whose path has <filter> with their parameters.
// UProperty layout (same as TFOC): UStruct::Children +0x30, UField::Next +0x2C, UProperty +0x30 (Offset << 20),
// +0x38 PropertyFlags, UBoolProperty +0x40 BitMask; UFunction +0x54 FunctionFlags, +0x5E ParmsSize, +0x68 Func.
#include "common.h"
#include "net.h"
#include "netui.h"
#include "serverbrowser.h"
#include "MinHook.h"
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace {

const uint32_t kExpectedTimestamp = 1274231782u;   // TWFC.exe PE TimeDateStamp
const uintptr_t kRvaProcessEvent = 0x0DE6900;

uintptr_t g_peTramp = 0;      // MinHook trampoline = the original ProcessEvent
bool g_peHooked = false;

std::mutex g_traceMu;
volatile bool g_asTraceActive = false;
volatile int g_asTraceMode = 0;            // 0 each distinct call once, 1 every call, 2 each function once
volatile DWORD g_asTraceUntil = 0;
char g_asTraceFilter[64] = "ActionScript";
std::unordered_map<uintptr_t, uint8_t> g_asFuncFilter;   // g_traceMu
std::unordered_map<std::string, int> g_asSeen;           // g_traceMu
volatile long g_asLogged = 0;
const long kAsLogCap = 2500;

constexpr uint32_t kCpfParm = 0x80u, kCpfOutParm = 0x100u, kCpfReturnParm = 0x400u;

bool ContainsCI(const char* hay, const char* needle)
{
    if (!hay || !needle) return false;
    if (!*needle) return true;
    for (const char* h = hay; *h; ++h) {
        const char* a = h;
        const char* b = needle;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

bool ContainsCI(const std::string& s, const char* what) { return ContainsCI(s.c_str(), what); }

// ---- calling the original ----
void __declspec(noinline) CallOrigPe(uintptr_t obj, uintptr_t func, void* parms)
{
    uintptr_t fn = g_peTramp;
    __asm {
        push parms
        push obj
        mov  eax, func
        call fn
    }
}

// ---- reflection helpers ----
bool ClassNameIs(uintptr_t o, const char* name)
{
    char cn[48];
    return o && ObjName(ObjClass(o), cn, sizeof cn) && !_stricmp(cn, name);
}

uintptr_t ClassNamed(const char* n) { return FindObject(n, FindObject("Class")); }

// a class's first live instance (not its Default__ object)
uintptr_t FirstInstance(uintptr_t cls)
{
    for (uint32_t i = 0, n = cls ? ObjCount() : 0; i < n; i++) {
        const uintptr_t x = ObjAt(i);
        if (!x || ObjClass(x) != cls) continue;
        char nm[96];
        if (ObjName(x, nm, sizeof nm) && strncmp(nm, "Default__", 9)) return x;
    }
    return 0;
}

// UStruct.SuperField's offset, from a known pair; Children right after it (+8)
int SuperOff()
{
    static int superOff = -2;
    if (superOff == -2) {
        int found = -1;
        uintptr_t child = ClassNamed("SeqVar_Player"), parent = ClassNamed("SeqVar_Object");
        for (int off = 0x20; child && parent && off <= 0x80; off += 4)
            if (ReadU32(child + off) == parent) { found = off; break; }
        if (found < 0) return -1;   // not loaded yet: try again later
        superOff = found;
    }
    return superOff;
}

// a UFunction by name on a class or its parents
uintptr_t FuncOnClass(uintptr_t cls, const char* name)
{
    int so = SuperOff();
    if (so < 0) return 0;
    char nm[96];
    for (int g = 0; cls && g < 32; g++, cls = ReadU32(cls + so)) {
        uintptr_t f = ReadU32(cls + so + 8);
        for (int k = 0; f && k < 4096; k++, f = ReadU32(f + 0x2C))
            if (ObjName(f, nm, sizeof nm) && !_stricmp(nm, name) && ClassNameIs(f, "Function")) return f;
    }
    return 0;
}

struct Parm {
    uintptr_t field = 0;
    int off = -1;
    uint32_t flags = 0, mask = 0;
    char cls[40] = "";
    char name[64] = "";
};

// a function's parameters in order (the CPF_Parm ones)
std::vector<Parm> Parms(uintptr_t func)
{
    std::vector<Parm> v;
    uintptr_t f = ReadU32(func + 0x30);
    for (int g = 0; f && g < 64; g++, f = ReadU32(f + 0x2C)) {
        uint32_t flags = ReadU32(f + 0x38);
        if (!(flags & kCpfParm)) continue;
        Parm p;
        p.field = f;
        p.flags = flags;
        p.off = (int)(ReadU32(f + 0x30) >> 20);
        p.mask = ReadU32(f + 0x40);
        ObjName(ObjClass(f), p.cls, sizeof p.cls);
        ObjName(f, p.name, sizeof p.name);
        v.push_back(p);
    }
    return v;
}

int ParmsSize(uintptr_t func)
{
    uint16_t s = 0;
    ReadMem(func + 0x5E, &s, 2);
    return s;
}

void SetBool(uint8_t* base, const Parm& p, bool v)
{
    uint32_t* w = (uint32_t*)(base + p.off);
    uint32_t m = p.mask ? p.mask : 1u;
    *w = v ? (*w | m) : (*w & ~m);
}

std::wstring ReadFStrW(const uint8_t* a)
{
    struct { const wchar_t* p; int32_t num, max; } fs;
    memcpy(&fs, a, sizeof fs);
    if (!fs.p || fs.num <= 0 || fs.num > 2048) return {};
    std::wstring w;
    w.resize((size_t)fs.num);
    if (!ReadMem((uintptr_t)fs.p, &w[0], (size_t)fs.num * 2)) return {};
    while (!w.empty() && !w.back()) w.pop_back();
    return w;
}

std::string U8(const std::wstring& w)
{
    char out[1024] = "";
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out, sizeof out, nullptr, nullptr);
    return out;
}

std::string ReadFStr(const uint8_t* a) { return U8(ReadFStrW(a)); }

std::wstring W(const std::string& s)
{
    wchar_t w[512] = L"";
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w, 511);
    return w;
}

// "a b \"c d\"" -> a, b, c d
std::vector<std::string> Tokens(const char* s)
{
    std::vector<std::string> v;
    while (*s) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        std::string t;
        if (*s == '"') {
            s++;
            while (*s && *s != '"') t += *s++;
            if (*s == '"') s++;
        } else {
            while (*s && *s != ' ' && *s != '\t') t += *s++;
        }
        v.push_back(t);
    }
    return v;
}

// ---- the game's Scaleform (GFx 2.x: GFxValue {type @0, value @8}, no managed objects) ----
// GGFxEngine (0x12B000B4) +0x40 TArray<FGFxMovie*>; FGFxMovie +0x34 GFxMovieView*, +0x50 its UObject (GFxMovie).
// GFxMovieView vtable: SetVariable +0x2C (path, const GFxValue&, setType), GetVariable +0x38 (GFxValue* out, path),
// Invoke +0x60 (method path, GFxValue* result, const GFxValue* args, n; the args' stride is 0x20).
const uintptr_t kGFxEngine = 0x12B000B4;
const int kEngineMovies = 0x40, kMovieView = 0x34, kMovieObject = 0x50;
const int kVtSetVariable = 0x2C, kVtGetVariable = 0x38, kVtInvoke = 0x60;
struct GxVal {
    unsigned type;
    unsigned pad;
    union { double n; bool b; const char* s; const wchar_t* w; void* p; };
    uint8_t rest[0x30];
};
struct GxArg {
    unsigned type;
    unsigned pad;
    union { double n; bool b; const char* s; };
    uint8_t rest[0x10];
};
typedef bool(__fastcall* GxSetFn)(void* view, void* edx, const char* path, const GxVal* v, int setType);
typedef bool(__fastcall* GxGetFn)(void* view, void* edx, GxVal* out, const char* path);
typedef bool(__fastcall* GxInvokeFn)(void* view, void* edx, const char* method, GxVal* result, const GxArg* args,
                                     unsigned n);

struct MovieRef { void* view; uintptr_t obj; };
int MoviesRaw(MovieRef* out, int cap)
{
    int k = 0;
    __try {
        uint8_t* eng = *(uint8_t**)kGFxEngine;
        if (!eng) return 0;
        uint8_t** movies = *(uint8_t***)(eng + kEngineMovies);
        int n = *(int*)(eng + kEngineMovies + 4);
        for (int i = 0; movies && i < n && i < 64 && k < cap; i++) {
            if (!movies[i]) continue;
            out[k].view = *(void**)(movies[i] + kMovieView);
            out[k].obj = *(uintptr_t*)(movies[i] + kMovieObject);
            k++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return k;
}

std::vector<MovieRef> Movies()
{
    MovieRef raw[64];
    int n = MoviesRaw(raw, 64);
    return std::vector<MovieRef>(raw, raw + n);
}

bool GxGet(void* view, const char* path, GxVal* out)
{
    memset(out, 0, sizeof *out);
    __try {
        return ((GxGetFn)(*(uintptr_t**)view)[kVtGetVariable / 4])(view, nullptr, out, path);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool GxSet(void* view, const char* path, const GxVal* v)
{
    __try {
        return ((GxSetFn)(*(uintptr_t**)view)[kVtSetVariable / 4])(view, nullptr, path, v, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool GxInvoke(void* view, const char* method, GxVal* res, const GxArg* args, unsigned n)
{
    memset(res, 0, sizeof *res);
    __try {
        return ((GxInvokeFn)(*(uintptr_t**)view)[kVtInvoke / 4])(view, nullptr, method, res, args, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// true/false -> bool, a number -> number, else text
void GxParse(const char* text, unsigned* type, double* n, bool* b, const char** s)
{
    char* end = nullptr;
    double d = strtod(text, &end);
    if (!_stricmp(text, "true") || !_stricmp(text, "false")) { *type = 2; *b = !_stricmp(text, "true"); }
    else if (*text && end && !*end) { *type = 3; *n = d; }
    else { *type = 4; *s = text; }
}

void GxDescribeRaw(const GxVal& v, char* out, size_t cap)
{
    __try {
        switch (v.type & 0xF) {
        case 0: _snprintf_s(out, cap, _TRUNCATE, "undefined"); break;
        case 1: _snprintf_s(out, cap, _TRUNCATE, "null"); break;
        case 2: _snprintf_s(out, cap, _TRUNCATE, "bool %s", v.b ? "true" : "false"); break;
        case 3: _snprintf_s(out, cap, _TRUNCATE, "number %g", v.n); break;
        case 4: _snprintf_s(out, cap, _TRUNCATE, "string \"%.240s\"", v.s ? v.s : ""); break;
        case 5: _snprintf_s(out, cap, _TRUNCATE, "wstring \"%.240ls\"", v.w ? v.w : L""); break;
        default: _snprintf_s(out, cap, _TRUNCATE, "type %u (%p)", v.type, v.p); break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        _snprintf_s(out, cap, _TRUNCATE, "type %u (unreadable)", v.type);
    }
}

std::string GxDescribe(const GxVal& v)
{
    char out[300] = "";
    GxDescribeRaw(v, out, sizeof out);
    return out;
}

// a string value's text (copied; "" if none)
bool GxCopyStr(const GxVal& v, char* out, size_t cap)
{
    out[0] = 0;
    if ((v.type & 0xF) != 4 || !v.s) return false;
    __try {
        strncpy_s(out, cap, v.s, _TRUNCATE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
    return true;
}

std::string GxGetStr(void* view, const std::string& path)
{
    GxVal v;
    if (!GxGet(view, path.c_str(), &v)) return "(failed)";
    return GxDescribe(v);
}

// the clip at this depth of a clip (its path, "_root." for "_level0.") or ""
std::string GxClipAtDepth(void* view, const std::string& parent, int depth)
{
    GxArg a = {};
    a.type = 3;
    a.n = depth;
    GxVal r;
    char buf[512];
    if (!GxInvoke(view, (parent + ".getInstanceAtDepth").c_str(), &r, &a, 1) || !GxCopyStr(r, buf, sizeof buf)) return "";
    std::string p = buf;
    if (!strncmp(p.c_str(), "_level0.", 8)) p = "_root." + p.substr(8);
    return p;
}

// "gfx kids": the clips in a clip - its timeline's depths 1..n and the ones attached at run time
void GxKids(void* view, const std::string& path, int timeline)
{
    GxVal r;
    int next = -1;
    if (GxInvoke(view, (path + ".getNextHighestDepth").c_str(), &r, nullptr, 0) && (r.type & 0xF) == 3) next = (int)r.n;
    Log("netui: gfx clips in %s (next highest depth %d):", path.c_str(), next);
    auto one = [&](int depth, int shown) {
        std::string p = GxClipAtDepth(view, path, depth);
        if (p.empty()) return;
        Log("netui: gfx   depth %d: %s  visible %s, x %s, y %s, text %s", shown, p.c_str(),
            GxGetStr(view, p + "._visible").c_str(), GxGetStr(view, p + "._x").c_str(),
            GxGetStr(view, p + "._y").c_str(), GxGetStr(view, p + ".text").c_str());
    };
    for (int d = 1; d <= timeline; d++) one(d - 16384, d);
    for (int d = 0; d < next && d < 400; d++) one(d, d);
}

// a movie's UObject: the objects it points at whose class name has "Swf" (its movie file)
std::string MovieSwfName(uintptr_t obj)
{
    std::string out;
    for (int off = 0x28; obj && off < 0x140; off += 4) {
        uintptr_t p = ReadU32(obj + off);
        if (!p || !IsLiveObject(p)) continue;
        char cn[48] = "", nm[96] = "";
        if (!ObjName(ObjClass(p), cn, sizeof cn) || (!ContainsCI(cn, "Swf") && !ContainsCI(cn, "MovieInfo")) ||
            !ObjName(p, nm, sizeof nm)) continue;
        char b[160];
        _snprintf_s(b, _TRUNCATE, "%s%s +0x%X=%s", out.empty() ? "" : ", ", cn, off, nm);
        out += b;
    }
    return out;
}

void* ViewArg(const std::string& t)
{
    std::vector<MovieRef> m = Movies();
    if (t.size() <= 2) {
        int i = atoi(t.c_str());
        return i >= 0 && i < (int)m.size() ? m[i].view : nullptr;
    }
    void* v = (void*)(uintptr_t)strtoul(t.c_str(), nullptr, 16);
    for (const MovieRef& r : m) if (r.view == v) return v;
    return nullptr;
}

// "gfx list|kids|get|set|call ..." (game thread)
void GxCommand(const std::vector<std::string>& tk)
{
    if (tk.size() < 2 || tk[1] == "list") {
        std::vector<MovieRef> m = Movies();
        Log("netui: gfx %u movie(s)", (unsigned)m.size());
        for (size_t i = 0; i < m.size(); i++) {
            char on[96] = "?";
            ObjName(m[i].obj, on, sizeof on);
            Log("netui: gfx [%u] view=%p obj=%08X %s  %s", (unsigned)i, m[i].view, (unsigned)m[i].obj, on,
                MovieSwfName(m[i].obj).c_str());
        }
        return;
    }
    if (tk.size() < 4) { Log("netui: gfx usage: gfx kids|get|set|call <movie# or view> <path> [...]"); return; }
    void* view = ViewArg(tk[2]);
    if (!view) { Log("netui: gfx: no movie %s", tk[2].c_str()); return; }
    const std::string& path = tk[3];
    if (tk[1] == "kids") {
        GxKids(view, path, tk.size() > 4 ? std::max(1, atoi(tk[4].c_str())) : 64);
    } else if (tk[1] == "get") {
        Log("netui: gfx %s = %s", path.c_str(), GxGetStr(view, path).c_str());
    } else if (tk[1] == "set" && tk.size() > 4) {
        GxVal v = {};
        GxParse(tk[4].c_str(), &v.type, &v.n, &v.b, &v.s);
        bool ok = GxSet(view, path.c_str(), &v);
        Log("netui: gfx %s := %s%s", path.c_str(), GxDescribe(v).c_str(), ok ? "" : " (failed)");
    } else if (tk[1] == "call") {
        GxArg args[8] = {};
        unsigned n = 0;
        const size_t end = tk.size() > 4 && tk.back()[0] == '>' ? tk.size() - 1 : tk.size();
        for (size_t i = 4; i < end && n < 8; i++, n++) {
            GxVal ref;
            if (tk[i].size() > 1 && tk[i][0] == '@' && GxGet(view, tk[i].c_str() + 1, &ref))   // "@path": its value
                memcpy(&args[n], &ref, sizeof args[n]);
            else
                GxParse(tk[i].c_str(), &args[n].type, &args[n].n, &args[n].b, &args[n].s);
        }
        GxVal r;
        bool ok = GxInvoke(view, path.c_str(), &r, args, n);
        const uint32_t* w = (const uint32_t*)&r;
        Log("netui: gfx %s(%u args) -> %s%s [%08X %08X %08X %08X %08X %08X]", path.c_str(), n, GxDescribe(r).c_str(),
            ok ? "" : " (failed)", w[0], w[1], w[2], w[3], w[4], w[5]);
        if (ok && end < tk.size() && tk.back().size() > 1) {   // "... >path": the result kept there
            const bool set = GxSet(view, tk.back().c_str() + 1, &r);
            Log("netui: gfx result -> %s: %s", tk.back().c_str() + 1, set ? "set" : "failed");
        }
    } else if (tk[1] == "raw") {
        GxVal v;
        bool ok = GxGet(view, path.c_str(), &v);
        const uint32_t* w = (const uint32_t*)&v;
        Log("netui: gfx raw %s ok=%d: %08X %08X %08X %08X %08X %08X", path.c_str(), ok, w[0], w[1], w[2], w[3], w[4],
            w[5]);
    } else if (tk[1] == "copy" && tk.size() > 4) {
        GxVal v;
        bool got = GxGet(view, path.c_str(), &v);
        bool ok = got && GxSet(view, tk[4].c_str(), &v);
        Log("netui: gfx copy %s -> %s: %s%s", path.c_str(), tk[4].c_str(), GxDescribe(v).c_str(), ok ? "" : " (failed)");
    }
}

// "swfdump <name|*> [dir]": the loaded movies' bytes (GFxRawData.RawData) to <dir>\<name>.gfx
void SwfDump(const std::string& filter, const std::string& dir)
{
    uintptr_t cls = ClassNamed("GFxMovieInfo");     // WFC (2010 GFxUI); later UE3 builds call it SwfMovie
    if (!cls) cls = ClassNamed("SwfMovie");
    if (!cls) { Log("netui: no GFxMovieInfo / SwfMovie class"); return; }
    int off = EngineFindPropOnClass(cls, "RawData", "Array");
    if (off <= 0) off = 0x28;
    CreateDirectoryA(dir.c_str(), nullptr);
    int n = 0;
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        const uintptr_t x = ObjAt(i);
        if (!x || !IsA(x, cls)) continue;
        char nm[96] = "";
        if (!ObjName(x, nm, sizeof nm) || !strncmp(nm, "Default__", 9)) continue;
        if (filter != "*" && !ContainsCI(nm, filter.c_str())) continue;
        const uintptr_t data = ReadU32(x + off);
        const uint32_t num = ReadU32(x + off + 4);
        if (!data || !num || num > 64u * 1024 * 1024) { Log("netui: swf %s: no data", nm); continue; }
        std::vector<uint8_t> b(num);
        if (!ReadMem(data, b.data(), num)) { Log("netui: swf %s: unreadable", nm); continue; }
        const std::string path = dir + "\\" + nm + ".gfx";
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") || !f) { Log("netui: swf %s: can't write %s", nm, path.c_str()); continue; }
        fwrite(b.data(), 1, b.size(), f);
        fclose(f);
        Log("netui: swf %s %u bytes (%.3s) -> %s", nm, num, (const char*)b.data(), path.c_str());
        n++;
    }
    Log("netui: %d movies dumped (RawData at +0x%X)", n, off);
}

// ---- "call <object|class|0xADDR> <function> [args]": a UnrealScript function called on the game thread ----
void FormatFuncParms(uintptr_t func, uintptr_t parms, bool outs, char* out, int cap);
uintptr_t ParseObj(const std::string& t)
{
    if (t.size() >= 3 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) return (uintptr_t)strtoul(t.c_str() + 2, nullptr, 16);
    uintptr_t o = FindObject(t.c_str());
    return o && ClassNameIs(o, "Class") ? FirstInstance(o) : o;   // a class name: its first live instance
}

void RunCallNow(const std::vector<std::string>& tk)
{
    if (tk.size() < 3) { Log("netui: usage: call <object|class|0xADDR> <function> [args]"); return; }
    uintptr_t obj = ParseObj(tk[1]);
    if (!obj || !IsLiveObject(obj)) { Log("netui: call: object %s not found", tk[1].c_str()); return; }
    uintptr_t func = strchr(tk[2].c_str(), '.') ? FindObject(tk[2].c_str(), ClassNamed("Function"))
                                                : FuncOnClass(ObjClass(obj), tk[2].c_str());
    if (!func) { Log("netui: call: function %s not found on %s", tk[2].c_str(), tk[1].c_str()); return; }
    std::vector<uint8_t> parms((size_t)std::max(ParmsSize(func), 4) + 16, 0);
    std::vector<std::wstring> strs;
    strs.reserve(16);
    std::vector<int> strOffs;
    size_t ai = 3;
    for (const Parm& p : Parms(func)) {
        if (p.flags & kCpfReturnParm) continue;
        if (ai >= tk.size()) break;
        const std::string& a = tk[ai++];
        if (p.off < 0 || p.off + 12 > (int)parms.size()) continue;
        uint8_t* d = parms.data() + p.off;
        if (!_stricmp(p.cls, "StrProperty")) {
            strs.push_back(W(a));
            const std::wstring& s = strs.back();
            uint32_t v[3] = { (uint32_t)(uintptr_t)s.c_str(), (uint32_t)s.size() + 1, (uint32_t)s.size() + 1 };
            memcpy(d, v, 12);
            strOffs.push_back(p.off);
        } else if (!_stricmp(p.cls, "IntProperty")) {
            int v = (int)strtol(a.c_str(), nullptr, 0); memcpy(d, &v, 4);
        } else if (!_stricmp(p.cls, "FloatProperty")) {
            float v = (float)atof(a.c_str()); memcpy(d, &v, 4);
        } else if (!_stricmp(p.cls, "BoolProperty")) {
            SetBool(parms.data(), p, a == "1" || !_stricmp(a.c_str(), "true"));
        } else if (!_stricmp(p.cls, "ByteProperty")) {
            *d = (uint8_t)strtoul(a.c_str(), nullptr, 0);
        } else if (!_stricmp(p.cls, "ObjectProperty") || !_stricmp(p.cls, "ClassProperty")) {
            uint32_t o = (a == "None" || a == "0") ? 0 : (uint32_t)ParseObj(a);
            memcpy(d, &o, 4);
        } else {
            Log("netui: call: parameter %s (%s) left empty", p.name, p.cls);
        }
    }
    char ins[700] = "", outs[900] = "", on[96] = "?";
    FormatFuncParms(func, (uintptr_t)parms.data(), false, ins, sizeof ins);
    CallOrigPe(obj, func, parms.data());
    FormatFuncParms(func, (uintptr_t)parms.data(), true, outs, sizeof outs);
    ObjName(obj, on, sizeof on);
    Log("netui: call %s.%s(%s) -> %s", on, tk[2].c_str(), ins, *outs ? outs : "(no outputs)");
    for (int o : strOffs) memset(parms.data() + o, 0, 12);   // ours, not the engine's allocator
}

// ---- commands run on the game thread (from a PlayerTick: outside the movies' ActionScript) ----
std::mutex g_qMu;
std::vector<std::string> g_cmdQueue;   // g_qMu
volatile bool g_cmdPending = false;
volatile DWORD g_cmdSince = 0;          // when the oldest queued command came
std::unordered_map<uintptr_t, uint8_t> g_tickFn;   // game thread: 1 = an actor timer / tick (no ActionScript under it)
DWORD g_gameTid = 0;                    // the game thread (the process's first thread)

DWORD MainThreadId()
{
    DWORD pid = GetCurrentProcessId(), best = 0;
    ULONGLONG bestTime = ~0ull;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te = { sizeof te };
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u)) {
            ULONGLONG t = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
            if (t < bestTime) { bestTime = t; best = te.th32ThreadID; }
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    return best;
}

bool IsTickFn(uintptr_t func)
{
    auto it = g_tickFn.find(func);
    if (it != g_tickFn.end()) return it->second != 0;
    char nm[64] = "";
    uint8_t is = ObjName(func, nm, sizeof nm) &&
                 (!_stricmp(nm, "PlayerTick") || !_stricmp(nm, "UpdateHeadset") || !_stricmp(nm, "Timer")) ? 1 : 0;
    if (g_tickFn.size() > 8192) g_tickFn.clear();
    g_tickFn[func] = is;
    return is != 0;
}

void RunQueued(const std::string& line)
{
    std::vector<std::string> tk = Tokens(line.c_str());
    if (tk.empty()) return;
    if (tk[0] == "gfx") GxCommand(tk);
    else if (tk[0] == "call") RunCallNow(tk);
    else if (tk[0] == "swfdump") SwfDump(tk.size() > 1 ? tk[1] : "*", tk.size() > 2 ? tk[2] : "C:\\tmp_vr\\wfcswf");
}

void DrainQueue()
{
    std::vector<std::string> q;
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        q.swap(g_cmdQueue);
        g_cmdPending = false;
    }
    for (const std::string& line : q) RunQueued(line);
}

void QueueCmd(const char* line)
{
    std::lock_guard<std::mutex> lk(g_qMu);
    if (!g_cmdPending) g_cmdSince = GetTickCount();
    g_cmdQueue.push_back(line);
    g_cmdPending = true;
}

// ---- parameter decoding ----
void FStrUtf8(uintptr_t addr, char* out, int cap)
{
    out[0] = 0;
    struct FStrRaw { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(addr, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 0 || fs.num > 4096) return;
    wchar_t wbuf[256] = {};
    int take = std::min((int)fs.num, 255);
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return;
    wbuf[take] = 0;
    for (int i = 0; i < take && wbuf[i]; i++) if (wbuf[i] == L'\r' || wbuf[i] == L'\n') wbuf[i] = L' ';
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out, cap, nullptr, nullptr);
    out[cap - 1] = 0;
}

// UStructProperty's UScriptStruct*: the first pointer after the UProperty part that is a ScriptStruct (found once)
int g_structPropOff = 0;
uintptr_t StructOfProp(uintptr_t field)
{
    char cn[32];
    if (g_structPropOff > 0) {
        uintptr_t s = ReadU32(field + g_structPropOff);
        return (s && ObjName(ObjClass(s), cn, sizeof cn) && !_stricmp(cn, "ScriptStruct")) ? s : 0;
    }
    for (int off = 0x3C; off <= 0x50; off += 4) {
        uintptr_t s = ReadU32(field + off);
        if (s && ObjName(ObjClass(s), cn, sizeof cn) && !_stricmp(cn, "ScriptStruct")) {
            g_structPropOff = off;
            Log("astrace: StructProperty's struct at +0x%X", off);
            return s;
        }
    }
    return 0;
}

// "Name=value, ..." of a property chain at base: mode 0 in parameters, 1 out/return parameters, 2 every field (a
// struct's members; empty / zero ones left out)
void FormatFields(uintptr_t first, uintptr_t base, int mode, char* out, int cap, int depth)
{
    int o = 0;
    out[0] = 0;
    uintptr_t field = first;
    for (int guard = 0; field && guard < 48 && o < cap - 8; guard++, field = ReadU32(field + 0x2C)) {
        uint32_t flags = ReadU32(field + 0x38);
        if (mode != 2) {
            if (!(flags & kCpfParm)) continue;
            const bool isOut = (flags & (kCpfOutParm | kCpfReturnParm)) != 0;
            if ((mode == 1) != isOut) continue;
        }
        char nm[64] = "?", cls[48] = "?", val[300] = "";
        ObjName(field, nm, sizeof nm);
        ObjName(ObjClass(field), cls, sizeof cls);
        if (!strstr(cls, "Property")) continue;
        uintptr_t a = base + (ReadU32(field + 0x30) >> 20);
        if (mode == 2) {
            uint32_t v0 = ReadU32(a), v1 = ReadU32(a + 4);
            if (!_stricmp(cls, "StrProperty") || !_stricmp(cls, "ArrayProperty")) { if (!v1) continue; }
            else if (!_stricmp(cls, "ByteProperty")) { if (!(v0 & 0xFF)) continue; }
            else if (!_stricmp(cls, "BoolProperty")) { uint32_t m = ReadU32(field + 0x40); if (!(v0 & (m ? m : 1))) continue; }
            else if (_stricmp(cls, "StructProperty") && !v0) continue;
        }
        if (!_stricmp(cls, "StrProperty")) {
            char s[280];
            FStrUtf8(a, s, sizeof s);
            _snprintf_s(val, _TRUNCATE, "\"%s\"", s);
        } else if (!_stricmp(cls, "IntProperty")) {
            _snprintf_s(val, _TRUNCATE, "%d", (int)ReadU32(a));
        } else if (!_stricmp(cls, "FloatProperty")) {
            float f = 0; ReadMem(a, &f, 4);
            _snprintf_s(val, _TRUNCATE, "%g", f);
        } else if (!_stricmp(cls, "BoolProperty")) {
            uint32_t m = ReadU32(field + 0x40);
            _snprintf_s(val, _TRUNCATE, "%s", (ReadU32(a) & (m ? m : 1)) ? "true" : "false");
        } else if (!_stricmp(cls, "ByteProperty")) {
            uint8_t b = 0; ReadMem(a, &b, 1);
            _snprintf_s(val, _TRUNCATE, "%u", b);
        } else if (!_stricmp(cls, "NameProperty")) {
            char s[96] = "?"; FNameStr(ReadU32(a), s, sizeof s);
            _snprintf_s(val, _TRUNCATE, "'%s'", s);
        } else if (!_stricmp(cls, "ObjectProperty") || !_stricmp(cls, "ClassProperty") || !_stricmp(cls, "ComponentProperty")) {
            uintptr_t p = ReadU32(a);
            char s[128] = "None";
            if (p && !ObjName(p, s, sizeof s)) _snprintf_s(s, _TRUNCATE, "%08X", (unsigned)p);
            _snprintf_s(val, _TRUNCATE, "%s", s);
        } else if (!_stricmp(cls, "ArrayProperty")) {
            _snprintf_s(val, _TRUNCATE, "[%d]", (int)ReadU32(a + 4));
        } else if (!_stricmp(cls, "StructProperty") && depth < 2) {
            uintptr_t st = StructOfProp(field);
            char sub[290] = "";
            if (st) FormatFields(ReadU32(st + 0x30), a, 2, sub, sizeof sub, depth + 1);
            if (st) _snprintf_s(val, _TRUNCATE, "{%s}", sub);
            else _snprintf_s(val, _TRUNCATE, "<%s>", cls);
        } else {
            _snprintf_s(val, _TRUNCATE, "<%s>", cls);
        }
        int w = _snprintf_s(out + o, cap - o, _TRUNCATE, "%s%s=%s", o ? ", " : "", nm, val);
        if (w < 0) break;
        o += w;
    }
}

void FormatFuncParms(uintptr_t func, uintptr_t parms, bool outs, char* out, int cap)
{
    FormatFields(ReadU32(func + 0x30), parms, outs ? 1 : 0, out, cap, 0);
}

// true: func is a traced call and has been run (logged around the call)
bool AsTraceCall(uintptr_t obj, uintptr_t func, void* parms)
{
    uint8_t match = 0;
    {
        std::lock_guard<std::mutex> lk(g_traceMu);
        auto it = g_asFuncFilter.find(func);
        if (it != g_asFuncFilter.end()) {
            match = it->second;
        } else {
            char path[192] = "";
            if (ObjPath(func, path, sizeof path) &&
                (!strcmp(g_asTraceFilter, "*") || ContainsCI(path, g_asTraceFilter)))
                match = 1;
            if (g_asFuncFilter.size() > 16384) g_asFuncFilter.clear();
            g_asFuncFilter[func] = match;
        }
        if (match && g_asTraceMode == 2) {   // each function once: decided before the call
            char key[16];
            _snprintf_s(key, _TRUNCATE, "%08X", (unsigned)func);
            if (g_asSeen[key]++) return false;
        }
    }
    if (!match || g_asLogged >= kAsLogCap) return false;
    char ins[700] = "";
    if (parms) FormatFuncParms(func, (uintptr_t)parms, false, ins, sizeof ins);
    CallOrigPe(obj, func, parms);
    char outs[700] = "", path[192] = "?", objName[96] = "?";
    if (parms) FormatFuncParms(func, (uintptr_t)parms, true, outs, sizeof outs);
    ObjPath(func, path, sizeof path);
    ObjName(obj, objName, sizeof objName);
    int n = 1;
    if (g_asTraceMode == 0) {
        std::string key = std::string(path) + "(" + ins + ")" + outs;
        std::lock_guard<std::mutex> lk(g_traceMu);
        n = ++g_asSeen[key];
    }
    if (n == 1 && InterlockedIncrement(&g_asLogged) <= kAsLogCap)
        Log("astrace: %s.%s(%s)%s%s", objName, path, ins, *outs ? " -> " : "", outs);
    return true;
}

// ---- the game's own multiplayer menus, offline ----
// OpenPartyLobby (native, exe+0x1EACD0) refuses without a Demonware login (a "log in to play online" box) and, while
// the campaign is unplayed, shows a "play the campaign first" prompt instead. Both branches are jumped over in
// memory (the bytes checked first); then it builds the party lobby URL and travels as the game does (a listen
// TnPartyLobbyGame on UI_PartyLobby_m, which survives its OnLoginFailed and the beacon's chat failure).
struct BytePatch { uint32_t rva; int n; uint8_t want[6]; uint8_t put[6]; const char* what; };
const BytePatch kLobbyPatches[] = {
    { 0x1EACE6, 2, { 0x75, 0x5C }, { 0xEB, 0x5C }, "login check" },
    { 0x1EADE9, 6, { 0x0F, 0x85, 0x1E, 0x01, 0x00, 0x00 }, { 0xE9, 0x1F, 0x01, 0x00, 0x00, 0x90 }, "campaign hint" },
};
bool g_lobbyPatched = false;
bool g_acctPopupPatched = false;

uint32_t ExeTimestamp(uintptr_t base)
{
    auto dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->FileHeader.TimeDateStamp : 0;
}

// Language selection:
// - languageMode == 1 ("Language=en" in ini): always English (safe on INT builds whose SWF fonts lack Cyrillic).
// - languageMode == 2 ("Language=ru" in ini): force Russian even if Russian localization files were renamed to .int.
// - languageMode == 0 ("auto"): match GLanguage @ exe+0x21051F0 (RUS -> ru, otherwise -> en).
bool NetUiUseEnglish()
{
    if (g_cfg.languageMode == 1) return true;
    if (g_cfg.languageMode == 2) return false;
    static bool s_logged = false;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base || ExeTimestamp(base) != kExpectedTimestamp) return true;
    wchar_t lang[12] = {};
    if (!ReadMem(base + 0x21051F0u, lang, sizeof lang - sizeof(wchar_t))) return true;
    lang[11] = 0;
    if (!lang[0]) return false;
    const bool en = _wcsicmp(lang, L"RUS") != 0;
    if (!s_logged) {
        s_logged = true;
        Log("netui: game language \"%ls\" -> UI %s", lang, en ? "en" : "ru");
    }
    return en;
}

const wchar_t* NuTr(const wchar_t* ru, const wchar_t* en) { return NetUiUseEnglish() ? en : ru; }

// OnReadProductKeyAccountNamesComplete (+0x28AF70) checks [ebp+8] at +0x28B004 (cmp byte ptr [ebp+8], 0; je +0x56)
// and pops up AccountNamesFailed ("Failed to get list of usernames...") when Demonware is offline. Switching je->jmp
// skips the popup while preserving normal delegate cleanup.
void PatchAccountNamesPopup()
{
    if (g_acctPopupPatched) return;
    g_acctPopupPatched = true;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base || ExeTimestamp(base) != kExpectedTimestamp) return;
    uint8_t* at = (uint8_t*)(base + 0x28B004u);
    static const uint8_t kWant[6] = { 0x80, 0x7D, 0x08, 0x00, 0x74, 0x56 };
    static const uint8_t kPatched[6] = { 0x80, 0x7D, 0x08, 0x00, 0xEB, 0x56 };
    if (!memcmp(at, kPatched, sizeof kPatched)) return;
    if (memcmp(at, kWant, sizeof kWant)) {
        Log("netui: AccountNamesFailed bytes differ at +0x28B004, not patched");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(at + 4, 2, PAGE_EXECUTE_READWRITE, &old)) return;
    at[4] = 0xEB;
    VirtualProtect(at + 4, 2, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at + 4, 2);
    Log("netui: suppressed offline Demonware AccountNamesFailed popup (+0x28B008)");
}

static uint32_t __fastcall HookDemonwareNatType(void* self, void* /*edx*/)
{
    if (!self) return 1; // NAT_Open when offline Demonware NAT client is NULL (prevents EditGameMode C0000005 crash)
    return *(uint32_t*)((uint8_t*)self + 0x1C);
}

void PatchLobbyChecks()
{
    if (g_lobbyPatched) return;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    for (const BytePatch& p : kLobbyPatches) {
        uint8_t* at = (uint8_t*)(base + p.rva);
        if (!memcmp(at, p.put, p.n)) continue;
        if (memcmp(at, p.want, p.n)) { Log("netui: %s bytes differ at +0x%X, not patched", p.what, p.rva); continue; }
        DWORD old = 0;
        if (!VirtualProtect(at, p.n, PAGE_EXECUTE_READWRITE, &old)) continue;
        memcpy(at, p.put, p.n);
        VirtualProtect(at, p.n, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, p.n);
        Log("netui: OpenPartyLobby %s skipped (+0x%X)", p.what, p.rva);
    }
    // Fix offline Demonware GetNATType null-deref crash at TWFC.exe+92079A when opening "Create Server"
    {
        static const uint8_t kNatSig[17] = {
            0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC, 0x8B, 0x45, 0xFC,
            0x8B, 0x40, 0x1C, 0x8B, 0xE5, 0x5D, 0xC3
        };
        uint8_t* natFn = (uint8_t*)(base + 0x920790);
        uint8_t cur[17] = {};
        if (ReadMem((uintptr_t)natFn, cur, sizeof cur) && !memcmp(cur, kNatSig, sizeof kNatSig)) {
            void* origNat = nullptr;
            if (MH_CreateHook(natFn, (void*)HookDemonwareNatType, &origNat) == MH_OK &&
                MH_EnableHook(natFn) == MH_OK) {
                Log("netui: patched offline Demonware GetNATType null-deref (+0x920790)");
            }
        }
    }
    g_lobbyPatched = true;
}

enum NuFn {
    kFnCheckCanPlayOnline, kFnOpenPartyLobby, kFnPlayPlaylist, kFnPlayPrivateGame, kFnEditPlaylist,
    kFnRowCount, kFnRowEnabled, kFnReadColl, kFnReadValue, kFnEditGameMode, kFnWriteValue,
    kFnStoreFields, kFnColHeader, kFnColTag,   // optional (the host settings' rows of ours)
    kFnSwitchTeam,                             // optional (the pause menu's rows of ours)
    kFnSetMapId, kFnDecCountdown,              // optional (the game lobby's map row and countdown)
    kFnCount
};
constexpr int kFnRequired = kFnStoreFields;
struct FnDef { const char* name; const char* cls; };
const FnDef kFns[kFnCount] = {
    { "CheckCanPlayOnlineModes", "TnOnlineActionScriptBinding" },
    { "OpenPartyLobby", "TnOnlineActionScriptBinding" },
    { "PlayPlaylist", "TnOnlineActionScriptBinding" },
    { "PlayPrivateGame", "TnOnlineActionScriptBinding" },
    { "EditPlaylist", "TnOnlineActionScriptBinding" },
    { "GetCollectionRowCount", "HmDataStoreActionScriptBinding" },
    { "IsCollectionValueEnabled", "HmDataStoreActionScriptBinding" },
    { "ReadCollectionValue", "HmDataStoreActionScriptBinding" },
    { "ReadValue", "HmDataStoreActionScriptBinding" },
    { "EditGameMode", "TnOnlineActionScriptBinding" },
    { "WriteValue", "HmDataStoreActionScriptBinding" },
    { "GetDataStoreFields", "HmDataStoreActionScriptBinding" },
    { "GetCollectionColumnHeader", "HmDataStoreActionScriptBinding" },
    { "GetCollectionColumnTag", "HmDataStoreActionScriptBinding" },
    { "SwitchTeam", "TnOnlineActionScriptBinding" },
    { "SetSelectedMapID", "TnOnlineActionScriptBinding" },
    { "DecrementCountdown", "TnGameReplicationInfo" },
};
uintptr_t g_fn[kFnCount] = {};
bool g_fnResolved = false;
DWORD g_fnTry = 0;

void ResolveFns()
{
    DWORD now = GetTickCount();
    if (g_fnResolved || now - g_fnTry < 2000) return;
    g_fnTry = now;
    int got = 0, req = 0;
    for (int i = 0; i < kFnCount; i++) {
        if (!g_fn[i]) {
            uintptr_t cls = ClassNamed(kFns[i].cls);
            if (cls) g_fn[i] = FuncOnClass(cls, kFns[i].name);
        }
        if (g_fn[i]) got++, req += i < kFnRequired;
    }
    static int s_reqTries = 0;   // the optional ones: a few more tries once the required are there
    g_fnResolved = got == kFnCount || (req == kFnRequired && ++s_reqTries > 5);
    if (g_fnResolved) {
        Log("netui: front-end bindings resolved (%d of %d)", got, kFnCount);
        for (int i = kFnRequired; i < kFnCount; i++)
            if (!g_fn[i]) Log("netui: no %s.%s", kFns[i].cls, kFns[i].name);
    }
}

bool SetRetBool(uintptr_t func, void* parms, bool v)
{
    for (const Parm& p : Parms(func))
        if (p.flags & kCpfReturnParm) { SetBool((uint8_t*)parms, p, v); return true; }
    return false;
}

// ---- engine strings: an FString / ASValue return the caller frees with the engine's allocator ----
// appRealloc (TWFC.exe RVA 0xE3FEA0, cdecl (orig, bytes), align 8): mov edx,[esp+8]; mov ecx,[GMalloc]; mov eax,[ecx];
// mov eax,[eax+0C] (Realloc); push 8; push edx ...
typedef void* (__cdecl* AppReallocFn)(void* orig, uint32_t bytes);
AppReallocFn AppRealloc()
{
    static AppReallocFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const uintptr_t p = (uintptr_t)GetModuleHandleW(nullptr) + 0xE3FEA0;
        static const uint8_t sig[18] = { 0x8B, 0x54, 0x24, 0x08, 0x8B, 0x0D, 0x04, 0x02, 0xB0, 0x12,
                                         0x8B, 0x01, 0x8B, 0x40, 0x0C, 0x6A, 0x08, 0x52 };
        uint8_t b[18] = {};
        if (ReadMem(p, b, sizeof b) && !memcmp(b, sig, sizeof sig)) fn = (AppReallocFn)p;
        else Log("netui: appRealloc not at +E3FEA0 - the native list texts stay the game's");
    }
    return fn;
}

bool WriteFStr(uint8_t* at, const std::wstring& s)
{
    AppReallocFn re = AppRealloc();
    if (!re) return false;
    struct { wchar_t* p; int32_t num, max; } fs;
    memcpy(&fs, at, sizeof fs);
    const int n = (int)s.size() + 1;
    wchar_t* p = (wchar_t*)re(fs.p, (uint32_t)n * 2);
    if (!p) return false;
    memcpy(p, s.c_str(), (size_t)n * 2);
    fs.p = p;
    fs.num = fs.max = n;
    memcpy(at, &fs, sizeof fs);
    return true;
}

// GFxMovie.ASValue's members Type (byte, AS_String = 3) and S (string), found from the struct once
int g_asTypeOff = -1, g_asStrOff = -1;
bool AsOffsets(const Parm& p)
{
    if (g_asStrOff >= 0 && g_asTypeOff >= 0) return true;
    uintptr_t st = StructOfProp(p.field);
    if (!st) return false;
    char nm[32];
    uintptr_t f = ReadU32(st + 0x30);
    for (int g = 0; f && g < 16; g++, f = ReadU32(f + 0x2C)) {
        if (!ObjName(f, nm, (int)sizeof nm)) continue;
        const int off = (int)(ReadU32(f + 0x30) >> 20);
        if (!_stricmp(nm, "Type")) g_asTypeOff = off;
        else if (!_stricmp(nm, "S")) g_asStrOff = off;
    }
    Log("netui: ASValue Type@%d S@%d", g_asTypeOff, g_asStrOff);
    return g_asStrOff >= 0 && g_asTypeOff >= 0;
}

// a return / out value: StrProperty = an FString, else an ASValue struct
void SetRetStr(void* parms, const Parm* p, const std::wstring& s)
{
    uint8_t* at = (uint8_t*)parms + p->off;
    if (!_stricmp(p->cls, "StrProperty")) { WriteFStr(at, s); return; }
    if (AsOffsets(*p) && WriteFStr(at + g_asStrOff, s)) at[g_asTypeOff] = 3;
}

// ---- per-function parameter tables (game thread) ----
std::vector<Parm> g_parms[kFnCount];

const Parm* FnParm(int fn, const char* name, const char* cls = nullptr, uint32_t needFlag = 0)
{
    if (g_parms[fn].empty() && g_fn[fn]) g_parms[fn] = Parms(g_fn[fn]);
    for (const Parm& p : g_parms[fn]) {
        if (needFlag && !(p.flags & needFlag)) continue;
        if (!needFlag && (p.flags & kCpfReturnParm)) continue;
        if (name && _stricmp(p.name, name)) continue;
        if (cls && _stricmp(p.cls, cls)) continue;
        return &p;
    }
    return nullptr;
}
const Parm* FnRet(int fn) { return FnParm(fn, nullptr, nullptr, kCpfReturnParm); }
std::string StrArg(int fn, void* parms, const char* name = nullptr)
{
    const Parm* p = FnParm(fn, name, "StrProperty");
    return p ? ReadFStr((const uint8_t*)parms + p->off) : std::string();
}
int IntArg(int fn, void* parms)
{
    const Parm* p = FnParm(fn, nullptr, "IntProperty");
    return p ? *(int*)((uint8_t*)parms + p->off) : -1;
}

// ---- RU/EN UI texts (\u escapes for Russian: sources are not compiled with /utf-8) ----
const wchar_t* const kTxtRefreshRu     = L"\u041E\u0431\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u043F\u0438\u0441\u043E\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432";
const wchar_t* const kTxtRefreshEn     = L"Refresh server list";
const wchar_t* const kTxtSearchingRu   = L"\u041F\u043E\u0438\u0441\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432...";
const wchar_t* const kTxtSearchingEn   = L"Scanning servers...";
const wchar_t* const kTxtDirectRu      = L"\u0412\u0445\u043E\u0434 \u043F\u043E IP: ";
const wchar_t* const kTxtDirectEn      = L"Direct IP: ";
const wchar_t* const kTxtFilterRu      = L"\u0424\u0438\u043B\u044C\u0442\u0440 \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432: ";
const wchar_t* const kTxtFilterEn      = L"Server filter: ";
const wchar_t* const kTxtAllRu         = L"\u0432\u0441\u0435";
const wchar_t* const kTxtAllEn         = L"all";
const wchar_t* const kTxtSavedRu       = L"\u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435";
const wchar_t* const kTxtSavedEn       = L"saved";
const wchar_t* const kTxtDescRefreshRu = L"\u0418\u0441\u043A\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u0432 Steam, \u0432 \u043B\u043E\u043A\u0430\u043B\u044C\u043D\u043E\u0439 \u0441\u0435\u0442\u0438 \u0438 \u0432 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u043E\u043C \u0441\u043F\u0438\u0441\u043A\u0435.";
const wchar_t* const kTxtDescRefreshEn = L"Scan for Steam, LAN, and saved IP servers.";
const wchar_t* const kTxtDescDirectRu  = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043A \u0430\u0434\u0440\u0435\u0441\u0443 \u0438\u0437 twfcvr.ini ([Network] NetDirectAddr).";
const wchar_t* const kTxtDescDirectEn  = L"Connect to the address in twfcvr.ini ([Network] NetDirectAddr).";
const wchar_t* const kTxtDescFilterRu  = L"\u041A\u0430\u043A\u0438\u0435 \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u043F\u043E\u043A\u0430\u0437\u044B\u0432\u0430\u0442\u044C: \u0432\u0441\u0435, Steam, LAN \u0438\u043B\u0438 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435.";
const wchar_t* const kTxtDescFilterEn  = L"Which servers to show: all, Steam, LAN, or saved.";
const wchar_t* const kTxtStSteam       = L"Steam: ";
const wchar_t* const kTxtStNoSteamRu   = L"\u0411\u0435\u0437 Steam (LAN \u0438 IP)";
const wchar_t* const kTxtStNoSteamEn   = L"No Steam (LAN & IP)";
const wchar_t* const kTxtStFoundRu     = L"  |  \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432: %d";
const wchar_t* const kTxtStFoundEn     = L"  |  servers: %d";
const wchar_t* const kTxtStSearchRu    = L"  |  \u043F\u043E\u0438\u0441\u043A...";
const wchar_t* const kTxtStSearchEn    = L"  |  scanning...";
const wchar_t* const kTxtDescStatus    = L"Steam %d, LAN %d, IP %d. Steam AppID %u.";
const wchar_t* const kTxtSelfRu        = L" (\u0432\u0430\u0448)";
const wchar_t* const kTxtSelfEn        = L" (you)";
const wchar_t* const kTxtUnchecked     = L" (?)";
const wchar_t* const kTxtNoMapRu       = L" [\u041D\u0435\u0442 \u043A\u0430\u0440\u0442\u044B]";
const wchar_t* const kTxtNoMapEn       = L" [No map]";
const wchar_t* const kTxtDescNoMapRu   = L"\u041D\u0435\u0442 \u0444\u0430\u0439\u043B\u0430 \u043A\u0430\u0440\u0442\u044B: %s.xxx \u0432 TransGame\\CookedPC. ";
const wchar_t* const kTxtDescNoMapEn   = L"Missing map file: %s.xxx in TransGame\\CookedPC. ";
const wchar_t* const kTxtDescUnchkRu   = L"\u041D\u0435 \u043F\u0440\u043E\u0432\u0435\u0440\u0435\u043D (\u043D\u0435 \u043E\u0442\u0432\u0435\u0442\u0438\u043B). ";
const wchar_t* const kTxtDescUnchkEn   = L"Unchecked (no reply). ";
const wchar_t* const kTxtDescHostRu    = L"\u0425\u043E\u0441\u0442: ";
const wchar_t* const kTxtDescHostEn    = L"Host: ";
const wchar_t* const kTxtDescAddrRu    = L"\u0410\u0434\u0440\u0435\u0441: ";
const wchar_t* const kTxtDescAddrEn    = L"Address: ";
const wchar_t* const kTxtViaSteamRu    = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u0447\u0435\u0440\u0435\u0437 Steam.";
const wchar_t* const kTxtViaSteamEn    = L"Connects via Steam.";
const wchar_t* const kTxtMsRu          = L" \u043C\u0441";
const wchar_t* const kTxtMsEn          = L" ms";
const wchar_t* const kTxtEmptyRu       = L"\u0421\u0435\u0440\u0432\u0435\u0440\u043E\u0432 \u043D\u0435 \u043D\u0430\u0439\u0434\u0435\u043D\u043E";
const wchar_t* const kTxtEmptyEn       = L"No servers found";
const wchar_t* const kTxtDescEmptyRu   = L"\u041D\u0430\u0436\u043C\u0438\u0442\u0435, \u0447\u0442\u043E\u0431\u044B \u0438\u0441\u043A\u0430\u0442\u044C \u0441\u043D\u043E\u0432\u0430. \u0421\u0432\u043E\u0439 \u0441\u0435\u0440\u0432\u0435\u0440 - \u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440, \u0447\u0443\u0436\u043E\u0439 - \u043F\u043E IP \u043D\u0438\u0436\u0435.";
const wchar_t* const kTxtDescEmptyEn   = L"Click to scan again. Use Create Server to host, or Direct IP below.";
const wchar_t* const kTxtTcpRu         = L"\u0421\u0435\u0442\u0435\u0432\u043E\u0439 \u0434\u0440\u0430\u0439\u0432\u0435\u0440 TCP: ";
const wchar_t* const kTxtTcpEn         = L"TCP NetDriver: ";
const wchar_t* const kTxtOnRu          = L"\u0432\u043A\u043B";
const wchar_t* const kTxtOnEn          = L"on";
const wchar_t* const kTxtOffRu         = L"\u0432\u044B\u043A\u043B";
const wchar_t* const kTxtOffEn         = L"off";
const wchar_t* const kTxtDescTcpRu     = L"\u0414\u0440\u0430\u0439\u0432\u0435\u0440 IpDrv.TcpNetDriver \u0434\u043B\u044F Steam \u0438 LAN. \u0414\u0435\u0439\u0441\u0442\u0432\u0443\u0435\u0442 \u0434\u043E \u0432\u044B\u0445\u043E\u0434\u0430 \u0438\u0437 \u0438\u0433\u0440\u044B.";
const wchar_t* const kTxtDescTcpEn     = L"IpDrv.TcpNetDriver for Steam & LAN. Active until game exit.";
constexpr size_t kRowMax = 36;

// s cut to n characters, "..." at its end when it was longer
std::wstring Clip(const std::wstring& s, size_t n)
{
    if (s.size() <= n) return s;
    return n <= 3 ? s.substr(0, n) : s.substr(0, n - 3) + L"...";
}

// s without a trailing " (...)" (a map's English name: "Radar (Array)" -> "Radar")
std::wstring NoParens(const std::wstring& s)
{
    if (s.empty() || s.back() != L')') return s;
    const size_t open = s.rfind(L" (");
    return open == std::wstring::npos || open == 0 ? s : s.substr(0, open);
}

// "mode <middle dot> map" with a "-": the menus' row font may have no middle dot
std::wstring Dash(std::wstring s)
{
    for (wchar_t& c : s)
        if (c == (wchar_t)0x00B7) c = L'-';
    return s;
}

// ---- Find Game: our servers as the playlist rows ----
enum RowKind { kRowServer, kRowRefresh, kRowDirect, kRowFilter, kRowStatus, kRowEmpty, kRowTcp };
struct Row {
    RowKind kind; std::string id; std::wstring text; std::string modeTag; int players = 0; std::wstring desc;
    std::wstring same;  // SameRows compares this one when it's set (a server's row without its ping)
    std::wstring who;   // a server's / the direct row's: its name or address (the join watch's "connecting: <who>")
    bool missingMap = false;
};
std::vector<Row> g_rows;          // as last counted (GetCollectionRowCount): the reads and PlayPlaylist index it
constexpr int kRowIdBase = 9000;  // PlaylistId of row i
int g_descRow = -1;               // the row the menu selected (EditPlaylist): the description read next is its
bool g_searching = false;         // our refresh runs (net.cpp's busy is also set by hosting / joining)
DWORD g_fgAutoNext = 0;           // FindGameWatch: the list searched again by itself while Find Game is open
// the join watch (JoinWatch): the row that started the last join says it waits / got no answer
bool g_joinRowSet = false;
RowKind g_joinKind = kRowDirect;
std::string g_joinId;
std::wstring g_joinWhoW;
DWORD g_pendSince = 0;            // the engine's pending connection, first seen
DWORD g_joinFailUntil = 0;        // "no answer" shown until
const wchar_t* const kTxtJoiningRu    = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435: ";
const wchar_t* const kTxtJoiningEn    = L"Connecting: ";
const wchar_t* const kTxtNoAnswerRu   = L"\u041D\u0435\u0442 \u043E\u0442\u0432\u0435\u0442\u0430: ";
const wchar_t* const kTxtNoAnswerEn   = L"No answer: ";
const wchar_t* const kTxtDescNoAnsRu  = L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043D\u0435 \u043E\u0442\u0432\u0435\u0442\u0438\u043B \u0437\u0430 25 \u0441: \u043F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u043E\u0442\u043C\u0435\u043D\u0435\u043D\u043E.";
const wchar_t* const kTxtDescNoAnsEn  = L"Server did not reply in 25 s: connection cancelled.";

Row MkRow(RowKind k, const std::wstring& text, const std::wstring& desc)
{
    Row r;
    r.kind = k;
    r.text = text;
    r.desc = desc;
    return r;
}

std::vector<Row> MakeRows()
{
    NetUiState st = NetGetUiState();
    if (!st.busy) g_searching = false;
    const bool en = NetUiUseEnglish();
    std::vector<Row> rows, found;
    int nSrc[3] = {};
    for (const NetServerEntry& s : st.servers) {
        if (st.serverFilter == 1 && s.source != kSrvSteam) continue;
        if (st.serverFilter == 2 && s.source != kSrvLan) continue;
        if (st.serverFilter == 3 && s.source != kSrvSaved) continue;
        if ((int)found.size() >= 40) break;
        if (s.source >= kSrvSteam && s.source <= kSrvSaved) nSrc[s.source]++;
        Row r;
        r.kind = kRowServer;
        r.id = s.id;
        r.modeTag = s.mode;
        r.players = s.players;
        const bool noMap = !s.map.empty() && s.map != "?" && !NetHasMapPackage(s.map.c_str());
        r.missingMap = noMap;
        const std::wstring who = W(s.name.empty() ? s.address : s.name);
        const std::wstring mm = NetFormatServerModeMap(s.mode, s.map, s.address, en);
        std::wstring core = s.source == kSrvSteam ? L"[Steam] " : s.source == kSrvLan ? L"[LAN] " : L"[IP] ";
        core += s.mode.empty() && s.map.empty() ? who : Dash(NoParens(mm));
        wchar_t num[48] = L"";
        std::wstring tail;
        if (s.maxPlayers > 0) { swprintf_s(num, L"  %d/%d", s.players, s.maxPlayers); tail = num; }
        const wchar_t* sfx = s.isLocalSelf ? NuTr(kTxtSelfRu, kTxtSelfEn)
                           : noMap ? NuTr(kTxtNoMapRu, kTxtNoMapEn)
                           : !s.online ? kTxtUnchecked : L"";
        std::wstring ping;
        if (s.pingMs >= 0) { swprintf_s(num, L"  %d", s.pingMs); ping = num; ping += NuTr(kTxtMsRu, kTxtMsEn); }
        const std::wstring full = tail + ping + sfx;
        const size_t room = kRowMax > full.size() + 8 ? kRowMax - full.size() : 8;
        r.text = Clip(core, room) + full;
        r.same = Clip(core, room) + tail + sfx;   // (a new ping alone doesn't redraw the list)
        std::wstring d = NuTr(kTxtDescHostRu, kTxtDescHostEn) + Clip(who, 24) + L". ";
        if (noMap) {
            wchar_t mb[160];
            swprintf_s(mb, NuTr(kTxtDescNoMapRu, kTxtDescNoMapEn), W(s.map).c_str());
            d += mb;
        } else if (!s.online && !s.isLocalSelf) {
            d += NuTr(kTxtDescUnchkRu, kTxtDescUnchkEn);
        }
        if (!s.mode.empty() || !s.map.empty()) d += mm + L". ";
        d += s.address.empty() ? std::wstring(NuTr(kTxtViaSteamRu, kTxtViaSteamEn))
                               : std::wstring(NuTr(kTxtDescAddrRu, kTxtDescAddrEn)) + W(s.address);
        r.desc = d;
        r.who = who;
        found.push_back(r);
    }
    {   // the status row first: who Steam knows us as, what was found
        std::wstring t = st.bridgeOnline ? kTxtStSteam + Clip(W(st.steamName), 12) : std::wstring(NuTr(kTxtStNoSteamRu, kTxtStNoSteamEn));
        wchar_t b[192];
        const std::wstring migNote = NetMigrNote(en);   // the host left: seeking / joining its successor's server
        if (!migNote.empty()) t = migNote + L"  |  " + t;
        if (g_searching) t += NuTr(kTxtStSearchRu, kTxtStSearchEn);
        else { swprintf_s(b, NuTr(kTxtStFoundRu, kTxtStFoundEn), (int)found.size()); t += b; }
        swprintf_s(b, kTxtDescStatus, nSrc[kSrvSteam], nSrc[kSrvLan], nSrc[kSrvSaved], st.appId);
        rows.push_back(MkRow(kRowStatus, t, b));
        for (const Row& f : found) rows.back().players += f.players;   // (its "players" line: all found)
    }
    rows.insert(rows.end(), found.begin(), found.end());
    if (found.empty()) rows.push_back(MkRow(kRowEmpty, NuTr(g_searching ? kTxtSearchingRu : kTxtEmptyRu, g_searching ? kTxtSearchingEn : kTxtEmptyEn), NuTr(kTxtDescEmptyRu, kTxtDescEmptyEn)));
    rows.push_back(MkRow(kRowRefresh, NuTr(g_searching ? kTxtSearchingRu : kTxtRefreshRu, g_searching ? kTxtSearchingEn : kTxtRefreshEn), NuTr(kTxtDescRefreshRu, kTxtDescRefreshEn)));
    const std::wstring direct = W(g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777");
    rows.push_back(MkRow(kRowDirect, NuTr(kTxtDirectRu, kTxtDirectEn) + direct, NuTr(kTxtDescDirectRu, kTxtDescDirectEn)));
    rows.back().who = direct;
    const wchar_t* fl = st.serverFilter == 1 ? L"Steam" : st.serverFilter == 2 ? L"LAN" : st.serverFilter == 3 ? NuTr(kTxtSavedRu, kTxtSavedEn) : NuTr(kTxtAllRu, kTxtAllEn);
    rows.push_back(MkRow(kRowFilter, std::wstring(NuTr(kTxtFilterRu, kTxtFilterEn)) + fl, NuTr(kTxtDescFilterRu, kTxtDescFilterEn)));
    rows.push_back(MkRow(kRowTcp, std::wstring(NuTr(kTxtTcpRu, kTxtTcpEn)) + (st.tcpDriver ? NuTr(kTxtOnRu, kTxtOnEn) : NuTr(kTxtOffRu, kTxtOffEn)), NuTr(kTxtDescTcpRu, kTxtDescTcpEn)));
    const bool failed = g_joinFailUntil && (int)(GetTickCount() - g_joinFailUntil) < 0;
    for (Row& r : rows)
        if (g_joinRowSet && (g_pendSince || failed) && r.kind == g_joinKind && r.id == g_joinId) {
            r.text = Clip((g_pendSince ? NuTr(kTxtJoiningRu, kTxtJoiningEn) : NuTr(kTxtNoAnswerRu, kTxtNoAnswerEn)) + r.who + (g_pendSince ? L"..." : L""), kRowMax);
            r.same.clear();
            if (!g_pendSince) r.desc = NuTr(kTxtDescNoAnsRu, kTxtDescNoAnsEn);
        }
    return rows;
}

bool SameRows(const std::vector<Row>& a, const std::vector<Row>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].kind != b[i].kind || a[i].id != b[i].id || a[i].modeTag != b[i].modeTag ||
            (a[i].same.empty() || b[i].same.empty() ? a[i].text != b[i].text : a[i].same != b[i].same)) return false;
    return true;
}

void RefreshServers()
{
    g_searching = true;
    g_fgAutoNext = GetTickCount() + 15000;
    NetUiRefreshServers();
}

// ---- the party lobby movie (PartyLobby_GFX): the one that has the lobby's menu anchor ----
const char* const kPlaylistsMenu = "_root.lobby_mc.menuAnchor_mc.menuMultiplayerPlaylists_mc";
const char* const kPartyMenu = "_root.lobby_mc.menuAnchor_mc.menu_mc";

void* LobbyView()
{
    for (const MovieRef& r : Movies()) {
        GxVal v;
        if (r.view && GxGet(r.view, "_root.lobby_mc.menuAnchor_mc._visible", &v) && (v.type & 0xF) == 2) return r.view;
    }
    return nullptr;
}

bool GxCall(void* view, const char* path)
{
    GxVal r;
    return GxInvoke(view, path, &r, nullptr, 0);
}

bool GxSetText(void* view, const char* path, const char* text)
{
    GxVal v = {};
    v.type = 4;
    v.s = text;
    return GxSet(view, path, &v);
}

bool GxReadBool(void* view, const char* path, bool* out)
{
    GxVal v;
    if (!GxGet(view, path, &v) || (v.type & 0xF) != 2) return false;
    *out = v.b;
    return true;
}

// ---- Find Game redrawn when its rows change (a refresh's results, the filter row) ----
// The playlists menu (attached as menuAnchor_mc.menuMultiplayerPlaylists_mc) reads its rows once, in its frame
// script. Its closeMenu() and the party menu's findGame_mc.onClick() open it anew, and its currentFocus setter puts
// the focus back on the row it was on. Done from an actor timer's ProcessEvent (not under the movie's own
// ActionScript: PlayPlaylist comes from the row's onClick, the menu can't be removed under it).
uint32_t g_fgVer = 0;
DWORD g_fgNext = 0;
int g_fgFocus = -1;          // the row to put the focus back on, once the menu opened anew has read its rows
bool g_fgCounted = false;    // (it has: OnRowCount)
DWORD g_fgFocusUntil = 0;

bool PlaylistsOpen(void* view)
{
    char path[160];
    bool open = false;
    sprintf_s(path, "%s._visible", kPlaylistsMenu);
    return view && GxReadBool(view, path, &open) && open;
}

// Rename native "Закрытый матч" / "Закрытая игра" / "Private Match" / "Private Game" -> "Создать игру" / "Create Game"
std::string GxReadStr(void* view, const std::string& path);

static bool RewritePrivateMatchStr(std::wstring& s)
{
    if (s.empty()) return false;
    std::wstring lo = s;
    for (wchar_t& c : lo) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        else if (c >= 0x0410 && c <= 0x042F) c = (wchar_t)(c - 0x0410 + 0x0430);
        else if (c == 0x0401) c = 0x0451;
    }
    const bool isRu = (lo.find(L"\x0437\x0430\x043A\x0440\x044B\x0442") != std::wstring::npos &&
                       (lo.find(L"\x043C\x0430\x0442\x0447") != std::wstring::npos ||
                        lo.find(L"\x0438\x0433\x0440") != std::wstring::npos));
    const bool isEn = (lo.find(L"private match") != std::wstring::npos ||
                       lo.find(L"private game") != std::wstring::npos ||
                       lo.find(L"hostprivategame") != std::wstring::npos ||
                       lo.find(L"hostprivatematch") != std::wstring::npos);
    if (!isRu && !isEn) return false;
    // Preserve uppercase if the original was uppercase
    bool upper = true;
    int letters = 0;
    for (wchar_t c : s) {
        if ((c >= L'a' && c <= L'z') || (c >= 0x0430 && c <= 0x044F) || c == 0x0451) { upper = false; letters++; break; }
        if ((c >= L'A' && c <= L'Z') || (c >= 0x0410 && c <= 0x042F) || c == 0x0401) letters++;
    }
    if (letters == 0) upper = false;
    if (isRu) {
        s = upper ? L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x0421\x0415\x0420\x0412\x0415\x0420"
                  : L"\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0441\x0435\x0440\x0432\x0435\x0440";
    } else {
        s = upper ? L"CREATE SERVER" : L"Create Server";
    }
    return true;
}

static bool RewriteLobbyBannerStr(std::wstring& s)
{
    if (s.empty()) return false;
    std::wstring lo = s;
    for (wchar_t& c : lo) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        else if (c >= 0x0410 && c <= 0x042F) c = (wchar_t)(c - 0x0410 + 0x0430);
        else if (c == 0x0401) c = 0x0451;
    }
    const bool isWarnRu = lo.find(L"\x0432\x043E\x0439\x0442\x0438 \x0432 \x0441\x0438\x0441\x0442\x0435\x043C") != std::wstring::npos;
    const bool isWarnEn = lo.find(L"must be signed in") != std::wstring::npos;
    if (isWarnRu) {
        s = L"\x0421\x0415\x0422\x042C TWFC-VR \x0413\x041E\x0422\x041E\x0412\x0410 \x00B7 STEAM P2P / LAN / \x041F\x0420\x042F\x041C\x041E\x0419 IP";
        return true;
    }
    if (isWarnEn) {
        s = L"TWFC-VR MULTIPLAYER READY \x00B7 STEAM P2P / LAN / DIRECT IP";
        return true;
    }
    const bool isXpRu = lo.find(L"\x0434\x0435\x0441\x044F\x0442\x0438\x043A\x0440\x0430\x0442") != std::wstring::npos;
    const bool isXpEn = lo.find(L"tenfold") != std::wstring::npos || lo.find(L"double xp") != std::wstring::npos;
    if (isXpRu) {
        s = L"TWFC-VR";
        return true;
    }
    if (isXpEn) {
        s = L"TWFC-VR";
        return true;
    }
    return false;
}

static void* CursorMovieView()
{
    for (const MovieRef& r : Movies())
        if (r.view && ContainsCI(MovieSwfName(r.obj), "Cursor")) return r.view;
    return nullptr;
}

static void PatchPrivateMatchMenuLabels(void* view)
{
    static void* s_lastPatchedView = nullptr;
    static DWORD s_nextPatch = 0;
    if (!view) { s_lastPatchedView = nullptr; return; }
    const DWORD now = GetTickCount();
    const bool en = NetUiUseEnglish();
    const char* targetUtf8 = en ? "Create Server" : "\xD0\xA1\xD0\xBE\xD0\xB7\xD0\xB4\xD0\xB0\xD1\x82\xD1\x8C \xD1\x81\xD0\xB5\xD1\x80\xD0\xB2\xD0\xB5\xD1\x80";
    const std::string hostClip = std::string(kPartyMenu) + ".hostGame_mc";
    bool hostNeedsPatch = (view != s_lastPatchedView);
    auto checkHostProp = [&](const std::string& p) {
        std::string cur = GxReadStr(view, p);
        if (cur.empty()) return false;
        int wn = MultiByteToWideChar(CP_UTF8, 0, cur.c_str(), -1, nullptr, 0);
        if (wn <= 1) return false;
        std::wstring ws(wn - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, cur.c_str(), -1, &ws[0], wn);
        return RewritePrivateMatchStr(ws);
    };
    if (checkHostProp(hostClip + ".label_txt.text") || checkHostProp(hostClip + ".text") || checkHostProp(hostClip + "._text")) {
        // Writing to HmTextLabel._text + text and calling updateTextLabel() preserves Scaleform Font/TextFormat!
        GxSetText(view, (hostClip + "._text").c_str(), targetUtf8);
        GxSetText(view, (hostClip + ".text").c_str(), targetUtf8);
        GxSetText(view, (hostClip + ".label_txt.text").c_str(), targetUtf8);
        GxVal res;
        GxInvoke(view, (hostClip + ".updateTextLabel").c_str(), &res, nullptr, 0);
        s_lastPatchedView = view;
    }
    if (!hostNeedsPatch && (int)(now - s_nextPatch) < 0) return;
    s_nextPatch = now + 200;
    static const char* const kBtns[] = {
        "privateGame_mc", "privateMatch_mc", "hostGame_mc", "createGame_mc",
        "listItem0_mc", "listItem1_mc", "listItem2_mc", "listItem3_mc",
        "listItem4_mc", "listItem5_mc", "listItem6_mc", "listItem7_mc"
    };
    static const char* const kFields[] = {
        "text", "label_txt.text", "textField.text", "button_mc.label_txt.text", "text_txt.text", "label.text"
    };
    auto tryPatchClip = [&](const std::string& clipPath) {
        for (const char* fld : kFields) {
            std::string path = clipPath + "." + fld;
            std::string cur = GxReadStr(view, path);
            if (cur.empty()) continue;
            int wn = MultiByteToWideChar(CP_UTF8, 0, cur.c_str(), -1, nullptr, 0);
            if (wn <= 1) continue;
            std::wstring ws(wn - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, cur.c_str(), -1, &ws[0], wn);
            const bool isPrivate = RewritePrivateMatchStr(ws);
            const bool isBanner = !isPrivate && RewriteLobbyBannerStr(ws);
            if (isPrivate || isBanner) {
                int un = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (un > 1) {
                    std::string utf8(un - 1, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, &utf8[0], un, nullptr, nullptr);
                    GxSetText(view, path.c_str(), utf8.c_str());
                    if (isPrivate && (!strcmp(fld, "label_txt.text") || !strcmp(fld, "text"))) {
                        GxSetText(view, (clipPath + "._text").c_str(), utf8.c_str());
                        GxSetText(view, (clipPath + ".text").c_str(), utf8.c_str());
                        GxSetText(view, (clipPath + ".label_txt.text").c_str(), utf8.c_str());
                        GxVal res;
                        GxInvoke(view, (clipPath + ".updateTextLabel").c_str(), &res, nullptr, 0);
                    }
                }
            }
        }
    };
    for (const char* btn : kBtns)
        tryPatchClip(std::string(kPartyMenu) + "." + btn);
    tryPatchClip("_root.lobby_mc.progressStatus_txt");
    tryPatchClip("_root.lobby_mc");
    for (int d = 1; d <= 40; ++d) {
        std::string p = GxClipAtDepth(view, kPartyMenu, d - 16384);
        if (!p.empty()) tryPatchClip(p);
    }
    for (int d = 0; d <= 20; ++d) {
        std::string p = GxClipAtDepth(view, kPartyMenu, d);
        if (!p.empty()) tryPatchClip(p);
    }
    for (int d = 0; d <= 20; ++d) {
        std::string p = GxClipAtDepth(view, "_root.lobby_mc", d);
        if (!p.empty()) tryPatchClip(p);
    }
    for (int d = 0; d <= 16; ++d) {
        std::string p = GxClipAtDepth(view, "_root.lobby_mc.instance8", d);
        if (!p.empty()) tryPatchClip(p);
    }
}

void SyncServerBrowserNative()
{
    static bool s_cursorHiddenBySb = false;
    static DWORD s_openClassicHostAt = 0;
    void* view = LobbyView();
    PatchPrivateMatchMenuLabels(view);
    if (s_openClassicHostAt && (int)(GetTickCount() - s_openClassicHostAt) >= 0) {
        s_openClassicHostAt = 0;
        if (view) {
            char click[160];
            sprintf_s(click, "%s.hostGame_mc.onClick", kPartyMenu);
            GxCall(view, click);
        }
    }
    const bool open = PlaylistsOpen(view);
    if (open && ServerBrowserConsumeHostMenuRequest()) {
        char path[160];
        sprintf_s(path, "%s._alpha", kPlaylistsMenu);
        GxVal a = {}; a.type = 3; a.n = 100.0;
        GxSet(view, path, &a);
        GxSet(view, "_root.lobby_mc._alpha", &a);
        sprintf_s(path, "%s.closeMenu", kPlaylistsMenu);
        GxCall(view, path);
        ServerBrowserSetOpen(false);
        s_openClassicHostAt = GetTickCount() + 90u;
    } else if (open && ServerBrowserConsumeCloseRequest()) {
        char path[160];
        sprintf_s(path, "%s._alpha", kPlaylistsMenu);
        GxVal a = {}; a.type = 3; a.n = 100.0;
        GxSet(view, path, &a);
        GxSet(view, "_root.lobby_mc._alpha", &a);
        sprintf_s(path, "%s.closeMenu", kPlaylistsMenu);
        GxCall(view, path);
        ServerBrowserSetOpen(false);
    } else {
        if (!ServerBrowserIsDemoMode()) ServerBrowserSetOpen(open);
    }
    const bool sbNow = ServerBrowserIsOpen();
    if (view) {
        char path[160];
        sprintf_s(path, "%s._alpha", kPlaylistsMenu);
        GxVal a = {}; a.type = 3; a.n = sbNow ? 0.0 : 100.0;
        GxSet(view, path, &a);
        GxSet(view, "_root.lobby_mc._alpha", &a);
    }
    if (void* curView = CursorMovieView()) {
        if (sbNow && !VRIsRunningOrFake()) {
            GxVal v = {}; v.type = 2; v.b = false;
            GxSet(curView, "_root._visible", &v);
            s_cursorHiddenBySb = true;
        } else if (s_cursorHiddenBySb) {
            GxVal v = {}; v.type = 2; v.b = true;
            GxSet(curView, "_root._visible", &v);
            s_cursorHiddenBySb = false;
        }
    }
    ServerBrowserGameTick();
}

void FindGameWatch()
{
    SyncServerBrowserNative();
    // When our CS-style Server Browser is active, it updates in-place without closing/reopening Scaleform!
    if (ServerBrowserIsOpen()) return;
    const DWORD now = GetTickCount();
    if (g_fgFocus >= 0 && (g_fgCounted || (int)(now - g_fgFocusUntil) > 0)) {
        char path[160], item[32];
        sprintf_s(item, "listItem%d_mc", g_fgFocus);
        sprintf_s(path, "%s.currentFocus", kPlaylistsMenu);
        void* view = g_fgCounted ? LobbyView() : nullptr;
        Log("netui: Find Game focus back on row %d%s", g_fgFocus, view && GxSetText(view, path, item) ? "" : " - failed");
        g_fgFocus = -1;
    }
    // while Find Game is open the list searches again every 15 s, quietly (only new results redraw it)
    if ((int)(now - g_fgAutoNext) >= 0) {
        g_fgAutoNext = now + 1000;
        if (PlaylistsOpen(LobbyView()) && !NetGetUiState().busy) {
            g_fgAutoNext = now + 15000;
            Log("netui: Find Game open: servers searched again");
            NetUiRefreshServers();
        }
    }
    if ((int)(now - g_fgNext) < 0) return;
    g_fgNext = now + 200;
    const uint32_t ver = NetUiVersion();
    if (ver == g_fgVer) return;
    const std::vector<Row> rows = MakeRows();
    if (SameRows(rows, g_rows)) { g_fgVer = ver; return; }
    void* view = LobbyView();
    if (!PlaylistsOpen(view)) { g_fgVer = ver; return; }   // read when it opens
    char path[160], focus[64] = "";
    sprintf_s(path, "%s._currentFocus._name", kPlaylistsMenu);
    int cur = 0;
    GxVal fv;
    if (GxGet(view, path, &fv) && GxCopyStr(fv, focus, sizeof focus)) sscanf_s(focus, "listItem%d_mc", &cur);
    int to = std::max(0, std::min(cur, (int)rows.size() - 1));
    if (cur >= 0 && cur < (int)g_rows.size())
        for (int i = 0; i < (int)rows.size(); i++)
            if (rows[i].kind == g_rows[cur].kind && rows[i].id == g_rows[cur].id) { to = i; break; }
    g_fgVer = ver;
    g_fgNext = now + 600;
    const int had = (int)g_rows.size();
    g_fgCounted = false;
    g_fgFocus = to > 0 ? to : -1;
    g_fgFocusUntil = now + 2000;
    sprintf_s(path, "%s.closeMenu", kPlaylistsMenu);
    const bool closed = GxCall(view, path);
    char click[160];
    sprintf_s(click, "%s.findGame_mc.onClick", kPartyMenu);
    const bool opened = GxCall(view, click);   // (its frame script reads the rows in the movie's next Advance)
    Log("netui: Find Game rows changed (%d -> %d rows): menu opened anew (%d%d), focus row %d", had, (int)rows.size(),
        closed, opened, to);
}

// ---- joins: a connection the server doesn't answer is cancelled ----
// ClientTravel to an address leaves the engine's GameEngine.GPendingLevel (a NetPendingLevel) until the server
// answers; with nothing listening at the address it stays there ~60 s (the engine's own connect timeout) with no
// message, the menu just sits. After kJoinWaitMs it gets the "cancel" console command (GameEngine::Exec:
// CancelPending), net.cpp's status says so and Find Game's row that started it reads "no answer".
// net.cpp's joins (Find Game, the VR menu, "mp join") start it.
constexpr DWORD kJoinWaitMs = 25000;
volatile DWORD g_joinWatchUntil = 0;   // set from net.cpp's thread too
int g_offPendingLevel = -2;
DWORD g_joinNext = 0;

void ForceFindGameRedraw() { g_fgVer = NetUiVersion() - 1; }   // its rows compared anew

uintptr_t GameEngineObj()
{
    const uintptr_t e = ReadU32(0x12B10968);   // GEngine (UGameEngine*)
    return e && IsLiveObject(e) ? e : 0;
}

void JoinWatch()
{
    const DWORD now = GetTickCount();
    if ((int)(now - g_joinNext) < 0) return;
    g_joinNext = now + 500;
    if (g_offPendingLevel == -2) {
        g_offPendingLevel = PropOffset("Engine.GameEngine.GPendingLevel");
        Log("netui: GameEngine.GPendingLevel +%X", g_offPendingLevel);
    }
    const uintptr_t eng = GameEngineObj();
    if (g_offPendingLevel < 0 || !eng) { g_joinWatchUntil = 0; return; }
    const uintptr_t pending = ReadU32(eng + g_offPendingLevel);
    if (!pending) {
        if (g_pendSince) {   // answered: the map loads
            g_pendSince = 0;
            g_joinRowSet = false;
            ForceFindGameRedraw();
        }
        if (g_joinFailUntil && (int)(now - g_joinFailUntil) > 0) {
            g_joinFailUntil = 0;
            g_joinRowSet = false;
            ForceFindGameRedraw();
        }
        if (!g_joinFailUntil && (int)(now - g_joinWatchUntil) > 0) g_joinWatchUntil = 0;
        return;
    }
    g_joinWatchUntil = now + 60000;
    if (!g_pendSince) {
        g_pendSince = now;
        Log("netui: connecting (pending level %08X)", (unsigned)pending);
        ForceFindGameRedraw();
        return;
    }
    if (now - g_pendSince < kJoinWaitMs) return;
    Log("netui: no answer from the server in %u s - connection cancelled", (unsigned)(kJoinWaitMs / 1000));
    if (!EngineConsoleCommand((uintptr_t)GamePlayerController(), "cancel"))
        Log("netui: the cancel didn't run: the engine gives up by itself in ~60 s");
    g_pendSince = 0;
    g_joinFailUntil = now + 20000;
    g_joinNext = now + 1000;
    NetJoinFailed();
}

void RunRow(int i)
{
    if (i < 0 || i >= (int)g_rows.size()) { Log("netui: Find Game row %d out of range", i); return; }
    const Row r = g_rows[i];
    Log("netui: Find Game row %d (kind %d)", i, (int)r.kind);
    if ((r.kind == kRowServer && !r.missingMap) || r.kind == kRowDirect) {
        g_joinRowSet = true;
        g_joinKind = r.kind;
        g_joinId = r.id;
        g_joinFailUntil = 0;
    }
    switch (r.kind) {
    case kRowServer: NetUiConnectServer(r.id); break;
    case kRowRefresh: RefreshServers(); break;
    case kRowDirect: NetUiDirectJoin(); break;
    case kRowFilter: NetUiSetServerFilter((NetGetUiState().serverFilter + 1) % 4); break;
    case kRowStatus: case kRowEmpty: RefreshServers(); break;
    case kRowTcp: {
        const bool on = !NetGetUiState().tcpDriver;
        Log("netui: TcpNetDriver %s%s", on ? "on" : "off", NetSetTcpDriver(on) ? "" : " - failed");
        break;
    }
    }
}

// ---- the data store reads of the playlists list ----
bool IsPlaylists(const std::string& m) { return ContainsCI(m, "<TnMenuItems:") && ContainsCI(m, "Playlists>"); }

// a row index parameter moved to a row the game has (0) for the original call, put back after
struct RowSwap {
    int* p = nullptr;
    int saved = 0;
    RowSwap(void* parms, const Parm* rp) {
        if (rp) { p = (int*)((uint8_t*)parms + rp->off); saved = *p; *p = 0; }
    }
    ~RowSwap() { if (p) *p = saved; }
};

bool OnRowCount(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowCount);
    if (!ret || !IsPlaylists(StrArg(kFnRowCount, parms))) return false;
    CallOrigPe(obj, func, parms);
    const bool first = g_rows.empty();
    g_rows = MakeRows();
    *(int*)((uint8_t*)parms + ret->off) = (int)g_rows.size();
    g_fgCounted = true;
    g_fgVer = NetUiVersion();
    if (first) {
        Log("netui: Find Game: our %d rows", (int)g_rows.size());
        RefreshServers();
    }
    return true;
}

bool OnRowEnabled(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowEnabled);
    const Parm* rp = FnParm(kFnRowEnabled, nullptr, "IntProperty");
    if (!ret || !rp || !IsPlaylists(StrArg(kFnRowEnabled, parms))) return false;
    {
        RowSwap sw(parms, rp);
        CallOrigPe(obj, func, parms);
    }
    SetBool((uint8_t*)parms, *ret, true);
    return true;
}

bool OnReadColl(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* rp = FnParm(kFnReadColl, nullptr, "IntProperty");
    const Parm* tp = FnParm(kFnReadColl, nullptr, "NameProperty");
    if (!ret || !rp || !tp || !IsPlaylists(StrArg(kFnReadColl, parms))) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    char tag[64] = "";
    FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), tag, sizeof tag);
    {
        RowSwap sw(parms, rp);
        CallOrigPe(obj, func, parms);
    }
    if (row < 0 || row >= (int)g_rows.size()) return true;
    const Row& r = g_rows[row];
    auto set = [&](const std::wstring& t) { SetRetStr(parms, ret, t); };
    static std::string s_unknown;
    if (!_stricmp(tag, "DisplayName") || !_stricmp(tag, "FriendlyName")) set(r.text);
    else if (!_stricmp(tag, "PlaylistId")) set(std::to_wstring(kRowIdBase + row));
    else if (!_stricmp(tag, "OnlinePlayers")) set(std::to_wstring(r.players));   // (the menu shows parseInt of it)
    else if (!_stricmp(tag, "GameModeTag")) set(W(r.modeTag));
    else if (s_unknown.find(std::string(tag) + ";") == std::string::npos) {
        s_unknown += std::string(tag) + ";";
        Log("netui: Find Game reads column '%s' (left the game's row 0 value)", tag);
    }
    return true;
}

// ---- Custom modes in native Host Game ("Создать сервер") mode list ----
struct CustomHostMode {
    const char* tag;
    const wchar_t* ru;
    const wchar_t* en;
    const wchar_t* descRu;
    const wchar_t* descEn;
};
static const CustomHostMode kCustomHostModes[] = {
    { "DEST",
      L"\x0414\x0435\x0441\x0442\x0440\x043E\x0439\x0435\x0440 (1v4)",
      L"Destroyer (1v4)",
      L"1 \x0431\x043E\x0441\x0441 \x043F\x0440\x043E\x0442\x0438\x0432 4 \x0438\x0433\x0440\x043E\x043A\x043E\x0432 (\x0410\x0432\x0442\x043E\x0431\x043E\x0442\x044B / \x0414\x0435\x0441\x0435\x043F\x0442\x0438\x043A\x043E\x043D\x044B)",
      L"1 Boss vs 4 Players (Autobots / Decepticons)" },
    { "SV",
      L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F",
      L"Escalation",
      L"\x041A\x043E\x043E\x043F\x0435\x0440\x0430\x0442\x0438\x0432\x043D\x043E\x0435 \x0432\x044B\x0436\x0438\x0432\x0430\x043D\x0438\x0435 \x043F\x0440\x043E\x0442\x0438\x0432 \x0432\x043E\x043B\x043D \x0432\x0440\x0430\x0433\x043E\x0432",
      L"Co-op survival against waves of enemies" },
    { "CP",
      L"\x041A\x0430\x043C\x043F\x0430\x043D\x0438\x044F (\x043A\x043E\x043E\x043F)",
      L"Campaign (Co-op)",
      L"\x0421\x043E\x0432\x043C\x0435\x0441\x0442\x043D\x043E\x0435 \x043F\x0440\x043E\x0445\x043E\x0436\x0434\x0435\x043D\x0438\x0435 \x0441\x044E\x0436\x0435\x0442\x043D\x043E\x0439 \x043A\x0430\x043C\x043F\x0430\x043D\x0438\x0438",
      L"Play story campaign chapters together" },
    { "CCP",
      L"\x0421\x043E\x0440\x0435\x0432\x043D\x043E\x0432\x0430\x0442\x0435\x043B\x044C\x043D\x044B\x0439 \x043A\x043E\x043E\x043F",
      L"Competitive Co-op",
      L"\x041A\x0430\x043C\x043F\x0430\x043D\x0438\x044F \x043D\x0430 \x043E\x0447\x043A\x0438 \x0441 \x0434\x0440\x0443\x0437\x044C\x044F\x043C\x0438",
      L"Score-attack campaign with friends" },
};
static const int kCustomHostModeCount = (int)(sizeof(kCustomHostModes) / sizeof(kCustomHostModes[0]));
static int g_gmNativeCount = 0;
static std::wstring g_customHostDesc;

static const CustomHostMode* FindCustomHostMode(const char* tag)
{
    if (!tag) return nullptr;
    for (int i = 0; i < kCustomHostModeCount; ++i)
        if (!_stricmp(kCustomHostModes[i].tag, tag)) return &kCustomHostModes[i];
    return nullptr;
}

bool IsGameModes(const std::string& m)
{
    return ContainsCI(m, "<TnMenuItems:") && ContainsCI(m, "GameMode");
}

bool OnGmRowCount(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowCount);
    const std::string markup = StrArg(kFnRowCount, parms);
    static std::string s_seen;
    if (!markup.empty() && s_seen.find(markup + ";") == std::string::npos) {
        s_seen += markup + ";";
        Log("netui: GetCollectionRowCount(\"%s\")", markup.c_str());
    }
    if (!ret || !IsGameModes(markup)) return false;
    CallOrigPe(obj, func, parms);
    int& cnt = *(int*)((uint8_t*)parms + ret->off);
    g_gmNativeCount = std::max(0, cnt);
    cnt = g_gmNativeCount + kCustomHostModeCount;
    Log("netui: Host Game modes: %d native + %d custom = %d", g_gmNativeCount, kCustomHostModeCount, cnt);
    return true;
}

bool OnGmRowEnabled(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowEnabled);
    const Parm* rp = FnParm(kFnRowEnabled, nullptr, "IntProperty");
    if (!ret || !rp || !IsGameModes(StrArg(kFnRowEnabled, parms))) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    if (row < g_gmNativeCount) return false;
    {
        RowSwap sw(parms, rp);
        CallOrigPe(obj, func, parms);
    }
    SetBool((uint8_t*)parms, *ret, true);
    return true;
}

bool OnGmReadColl(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* rp = FnParm(kFnReadColl, nullptr, "IntProperty");
    const Parm* tp = FnParm(kFnReadColl, nullptr, "NameProperty");
    if (!ret || !rp || !tp || !IsGameModes(StrArg(kFnReadColl, parms))) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    if (row < g_gmNativeCount) return false;
    const int ci = row - g_gmNativeCount;
    if (ci < 0 || ci >= kCustomHostModeCount) return false;
    char tag[64] = "";
    FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), tag, sizeof tag);
    {
        RowSwap sw(parms, rp);
        CallOrigPe(obj, func, parms);
    }
    const CustomHostMode& cm = kCustomHostModes[ci];
    const bool en = NetUiUseEnglish();
    if (!_stricmp(tag, "DisplayName") || !_stricmp(tag, "FriendlyName"))
        SetRetStr(parms, ret, en ? cm.en : cm.ru);
    else if (!_stricmp(tag, "SettingsConfigName") || !_stricmp(tag, "GameModeTag") || !_stricmp(tag, "Name") || !_stricmp(tag, "Tag"))
        SetRetStr(parms, ret, W(cm.tag));
    else if (!_stricmp(tag, "Description") || !_stricmp(tag, "FriendlyRules"))
        SetRetStr(parms, ret, en ? cm.descEn : cm.descRu);
    return true;
}

std::wstring ArgStrW(const void* parms, const Parm* p);

bool OnReadValue(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadValue);
    if (!ret) return false;
    const std::string key = StrArg(kFnReadValue, parms);
    if (!_stricmp(key.c_str(), "<CurrentGame:GameModeFriendlyRules>")) {
        if (g_descRow >= 0) {
            const int row = g_descRow;
            g_descRow = -1;
            CallOrigPe(obj, func, parms);
            if (row < (int)g_rows.size()) SetRetStr(parms, ret, g_rows[row].desc);
            return true;
        }
        if (!g_customHostDesc.empty()) {
            CallOrigPe(obj, func, parms);
            SetRetStr(parms, ret, g_customHostDesc);
            return true;
        }
    }
    if (ContainsCI(key, "<Strings:") || ContainsCI(key, "Private") || ContainsCI(key, "Match") ||
        ContainsCI(key, "Lobby") || ContainsCI(key, "Party") || ContainsCI(key, "$UIText") ||
        ContainsCI(key, "MessageOfTheDay") || ContainsCI(key, "ProgressStatus") ||
        ContainsCI(key, "MOTD") || ContainsCI(key, "Ticker") || ContainsCI(key, "Notice") || ContainsCI(key, "SignIn")) {
        CallOrigPe(obj, func, parms);
        std::wstring cur = ArgStrW(parms, ret);
        if (RewritePrivateMatchStr(cur) || RewriteLobbyBannerStr(cur)) SetRetStr(parms, ret, cur);
        return true;
    }
    return false;
}

// ---- Host Game settings (mc_menuMultiplayerGameModeSettings): its map row lists our maps for the mode ----
// The menu builds a row per GetDataStoreFields('TnGameSettings') field: GetCollectionRowCount / ReadCollectionValue
// (FriendlyName) give the choices, ReadValue the one shown first; Create writes each row's FriendlyName back
// (WriteValue), then PlayPrivateGame(SettingsConfigName). The field with "Map" in its name is ours.
int g_hostMode = -1;   // the mode the Host Game list selected last (EditGameMode)

bool IsMapField(const std::string& m)
{
    return g_hostMode >= 0 && ContainsCI(m, "<TnGameSettings:") && ContainsCI(m, "Map");
}

std::wstring HostMapLabel(int i) { return Dash(NetMapLabel(g_hostMode, i, NetUiUseEnglish())); }

int HostMapShown()
{
    const NetUiState st = NetGetUiState();
    return st.selMode == g_hostMode ? st.selMap : 0;
}

// a value argument: an FString, or an ASValue's S
std::wstring ArgStrW(const void* parms, const Parm* p)
{
    const uint8_t* at = (const uint8_t*)parms + p->off;
    if (!_stricmp(p->cls, "StrProperty")) return ReadFStrW(at);
    if (!AsOffsets(*p)) return std::wstring();
    return (at[g_asTypeOff] == 3) ? ReadFStrW(at + g_asStrOff) : std::wstring();
}

// a string from the menus' ActionScript may come back as our UTF-8 bytes read through the ANSI code page
std::wstring UnAnsi(const std::wstring& w)
{
    char b[1024] = "";
    BOOL lossy = FALSE;
    if (!WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, b, sizeof b, nullptr, &lossy) || lossy) return w;
    wchar_t o[512] = L"";
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b, -1, o, 511)) return w;
    return o;
}

bool OnMapRowCount(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowCount);
    const std::string m = StrArg(kFnRowCount, parms);
    if (!ret || !IsMapField(m)) return false;
    CallOrigPe(obj, func, parms);
    const int had = *(int*)((uint8_t*)parms + ret->off), n = NetUiMapCount(g_hostMode);
    *(int*)((uint8_t*)parms + ret->off) = n;
    Log("netui: host settings %s: our %d maps (the game had %d)", m.c_str(), n, had);
    return true;
}

bool OnMapReadColl(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* rp = FnParm(kFnReadColl, nullptr, "IntProperty");
    if (!ret || !rp || !IsMapField(StrArg(kFnReadColl, parms))) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    {
        RowSwap sw(parms, rp);
        CallOrigPe(obj, func, parms);
    }
    if (row >= 0 && row < NetUiMapCount(g_hostMode)) SetRetStr(parms, ret, HostMapLabel(row));
    return true;
}

bool OnMapReadValue(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadValue);
    if (!ret || !IsMapField(StrArg(kFnReadValue, parms))) return false;
    CallOrigPe(obj, func, parms);
    SetRetStr(parms, ret, HostMapLabel(HostMapShown()));
    return true;
}

// the value parameter: the one after the field's markup string
const Parm* WriteValueArg()
{
    const Parm* field = FnParm(kFnWriteValue, nullptr, "StrProperty");
    if (g_parms[kFnWriteValue].empty()) return nullptr;
    for (const Parm& p : g_parms[kFnWriteValue])
        if (&p != field && !(p.flags & kCpfReturnParm)) return &p;
    return nullptr;
}

// The host settings' rows of ours (listen modes): fields the data store doesn't have (GetDataStoreFields gets them
// added). The game's calls for them run on the map row's field (StrSwap) and their answers are ours; WriteValue on
// Create sets NetHostOptions.
const wchar_t* const kTxtOptMaxRu    = L"\u041C\u0430\u043A\u0441. \u0438\u0433\u0440\u043E\u043A\u043E\u0432";
const wchar_t* const kTxtOptMaxEn    = L"Max players";
const wchar_t* const kTxtOptAccessRu = L"\u0414\u043E\u0441\u0442\u0443\u043F";
const wchar_t* const kTxtOptAccessEn = L"Access";
const wchar_t* const kTxtOptServerRu = L"\u041F\u043E\u0440\u0442\u044B UDP";
const wchar_t* const kTxtOptServerEn = L"UDP ports";
const wchar_t* const kTxtAcc0Ru      = L"Steam, LAN \u0438 IP";
const wchar_t* const kTxtAcc0En      = L"Steam, LAN & IP";
const wchar_t* const kTxtAcc1Ru      = L"\u0422\u043E\u043B\u044C\u043A\u043E LAN \u0438 IP";
const wchar_t* const kTxtAcc1En      = L"LAN & IP only";
const wchar_t* const kTxtAcc2Ru      = L"\u0422\u043E\u043B\u044C\u043A\u043E \u043F\u043E IP";
const wchar_t* const kTxtAcc2En      = L"IP only";
const wchar_t* const kTxtSrvPortsRu  = L"%d \u0438 %d";
const wchar_t* const kTxtSrvPortsEn  = L"%d & %d";
const wchar_t* const kTxtMapRu       = L"\u041A\u0430\u0440\u0442\u0430";
const wchar_t* const kTxtMapEn       = L"Map";
const wchar_t* const kTxtOptBossFacRu = L"\u0421\u0442\u043E\u0440\u043E\u043D\u0430 \x0414\x0435\x0441\x0442\x0440\x043E\x0435\x0440\x0430";
const wchar_t* const kTxtOptBossFacEn = L"Destroyer Side";
const wchar_t* const kTxtOptBossSelRu = L"\u0412\u044B\u0431\u043E\u0440 \u0431\u043E\u0441\u0441\u0430";
const wchar_t* const kTxtOptBossSelEn = L"Boss Selection";
const wchar_t* const kTxtBossFac0Ru   = L"\u0414\u0435\u0441\u0435\u043F\u0442\u0438\u043A\u043E\u043D vs \u0410\u0432\u0442\u043E\u0431\u043E\u0442\u044B";
const wchar_t* const kTxtBossFac0En   = L"Decepticon vs Autobots";
const wchar_t* const kTxtBossFac1Ru   = L"\u0410\u0432\u0442\u043E\u0431\u043E\u0442 vs \u0414\u0435\u0441\u0435\u043F\u0442\u0438\u043A\u043E\u043D\u044B";
const wchar_t* const kTxtBossFac1En   = L"Autobot vs Decepticons";
const wchar_t* const kTxtBossSel0Ru   = L"\u0412\u0441\u0435\u0433\u0434\u0430 \u0445\u043E\u0441\u0442";
const wchar_t* const kTxtBossSel0En   = L"Always Host";
const wchar_t* const kTxtBossSel1Ru   = L"\u0420\u043E\u0442\u0430\u0446\u0438\u044F \u0431\u043E\u0441\u0441\u0430";
const wchar_t* const kTxtBossSel1En   = L"Boss Rotation";

enum HostOpt { kOptNone = -1, kOptMaxPlayers, kOptAccess, kOptBossFaction, kOptBossSelect, kOptServer, kOptCount };
const char* const kOptFields[kOptCount] = { "VrMaxPlayers", "VrAccess", "VrBossFaction", "VrBossSelect", "VrServerInfo" };
const wchar_t* OptHeader(HostOpt o)
{
    switch (o) {
    case kOptMaxPlayers:  return NuTr(kTxtOptMaxRu, kTxtOptMaxEn);
    case kOptAccess:      return NuTr(kTxtOptAccessRu, kTxtOptAccessEn);
    case kOptBossFaction: return NuTr(kTxtOptBossFacRu, kTxtOptBossFacEn);
    case kOptBossSelect:  return NuTr(kTxtOptBossSelRu, kTxtOptBossSelEn);
    case kOptServer:      return NuTr(kTxtOptServerRu, kTxtOptServerEn);
    default:              return L"";
    }
}
const wchar_t* AccLabel(int i, bool en)
{
    static const wchar_t* const ru[3] = { kTxtAcc0Ru, kTxtAcc1Ru, kTxtAcc2Ru };
    static const wchar_t* const enL[3] = { kTxtAcc0En, kTxtAcc1En, kTxtAcc2En };
    const int k = std::max(0, std::min(i, 2));
    return (en ? enL : ru)[k];
}
const wchar_t* BossFacLabel(int i, bool en) { return i ? (en ? kTxtBossFac1En : kTxtBossFac1Ru) : (en ? kTxtBossFac0En : kTxtBossFac0Ru); }
const wchar_t* BossSelLabel(int i, bool en) { return i ? (en ? kTxtBossSel1En : kTxtBossSel1Ru) : (en ? kTxtBossSel0En : kTxtBossSel0Ru); }

HostOpt OptOf(const std::string& m)
{
    if (g_hostMode < 0 || m.size() < 18 || _strnicmp(m.c_str(), "<TnGameSettings:", 16) || m.back() != '>') return kOptNone;
    const std::string f = m.substr(16, m.size() - 17);
    for (int i = 0; i < kOptCount; i++)
        if (!_stricmp(f.c_str(), kOptFields[i])) return (HostOpt)i;
    return kOptNone;
}

int OptCap() { return NetModeMaxPlayers(g_hostMode); }
int OptCount(HostOpt o)
{
    if (o == kOptMaxPlayers) return std::max(1, OptCap() - 1);
    if (o == kOptAccess) return 3;
    if (o == kOptBossFaction || o == kOptBossSelect) return 2;
    return 1;
}

std::wstring OptLabel(HostOpt o, int row)
{
    if (o == kOptMaxPlayers) return std::to_wstring(std::max(0, row) + 2);
    if (o == kOptAccess) return AccLabel(row, NetUiUseEnglish());
    if (o == kOptBossFaction) return BossFacLabel(row != 0, NetUiUseEnglish());
    if (o == kOptBossSelect) return BossSelLabel(row != 0, NetUiUseEnglish());
    const NetHostInfo hi = NetGetHostInfo();
    wchar_t b[96];
    swprintf_s(b, NuTr(kTxtSrvPortsRu, kTxtSrvPortsEn), hi.gamePort, hi.queryPort);
    return b;
}

int OptCurrent(HostOpt o)
{
    const NetHostOptions ho = NetGetHostOptions();
    if (o == kOptMaxPlayers) return std::max(0, (ho.maxPlayers > 0 ? std::min(ho.maxPlayers, OptCap()) : OptCap()) - 2);
    if (o == kOptAccess) return std::max(0, std::min(ho.access, 2));
    if (o == kOptBossFaction) return ho.bossFaction ? 1 : 0;
    if (o == kOptBossSelect) return ho.bossSelection ? 1 : 0;
    return 0;
}

// the field parameter of an original call put on a field the data store has (the map row's), put back after; the
// string is the engine's (a script may reassign it): whatever the call leaves there is freed
struct StrSwap {
    uint8_t* at = nullptr;
    uint8_t saved[12] = {};
    StrSwap(void* parms, const Parm* sp, bool doIt) {
        if (!doIt || !sp || !parms) return;
        at = (uint8_t*)parms + sp->off;
        memcpy(saved, at, 12);
        memset(at, 0, 12);
        if (!WriteFStr(at, L"<TnGameSettings:MapSelectionMethod>")) { memcpy(at, saved, 12); at = nullptr; }
    }
    ~StrSwap() {
        if (!at) return;
        wchar_t* const p = *(wchar_t**)at;
        if (p && AppRealloc()) AppRealloc()(p, 0);
        memcpy(at, saved, 12);
    }
};
const Parm* FieldParm(int fn) { return FnParm(fn, nullptr, "StrProperty"); }

bool OnOptRowCount(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowCount);
    const HostOpt o = OptOf(StrArg(kFnRowCount, parms));
    if (!ret || o == kOptNone) return false;
    {
        StrSwap sw(parms, FieldParm(kFnRowCount), true);
        CallOrigPe(obj, func, parms);
    }
    *(int*)((uint8_t*)parms + ret->off) = OptCount(o);
    return true;
}

bool OnOptRowEnabled(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnRowEnabled);
    const Parm* rp = FnParm(kFnRowEnabled, nullptr, "IntProperty");
    if (!ret || !rp || OptOf(StrArg(kFnRowEnabled, parms)) == kOptNone) return false;
    {
        RowSwap sw(parms, rp);
        StrSwap ss(parms, FieldParm(kFnRowEnabled), true);
        CallOrigPe(obj, func, parms);
    }
    SetBool((uint8_t*)parms, *ret, true);
    return true;
}

bool OnOptReadColl(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* rp = FnParm(kFnReadColl, nullptr, "IntProperty");
    const HostOpt o = OptOf(StrArg(kFnReadColl, parms));
    if (!ret || !rp || o == kOptNone) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    {
        RowSwap sw(parms, rp);
        StrSwap ss(parms, FieldParm(kFnReadColl), true);
        CallOrigPe(obj, func, parms);
    }
    if (row >= 0 && row < OptCount(o)) SetRetStr(parms, ret, OptLabel(o, row));
    return true;
}

bool OnOptReadValue(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadValue);
    const HostOpt o = OptOf(StrArg(kFnReadValue, parms));
    if (!ret || o == kOptNone) return false;
    {
        StrSwap ss(parms, FieldParm(kFnReadValue), true);
        CallOrigPe(obj, func, parms);
    }
    SetRetStr(parms, ret, OptLabel(o, OptCurrent(o)));
    return true;
}

// the rows' titles: ours, and the map row's when the game has none ("Map")
bool OnColHeader(uintptr_t obj, uintptr_t func, void* parms)
{
    const std::string m = StrArg(kFnColHeader, parms);
    const HostOpt o = OptOf(m);
    const Parm* ret = FnRet(kFnColHeader);
    if (!ret || (o == kOptNone && !IsMapField(m))) return false;
    {
        StrSwap ss(parms, FieldParm(kFnColHeader), o != kOptNone);
        CallOrigPe(obj, func, parms);
    }
    if (o != kOptNone) SetRetStr(parms, ret, OptHeader(o));
    else if (ArgStrW(parms, ret).empty()) SetRetStr(parms, ret, NuTr(kTxtMapRu, kTxtMapEn));
    return true;
}

// a column tag of our rows: the map row's (ReadCollectionValue gets it back, ours ignore it)
bool OnColTag(uintptr_t obj, uintptr_t func, void* parms)
{
    if (OptOf(StrArg(kFnColTag, parms)) == kOptNone) return false;
    StrSwap ss(parms, FieldParm(kFnColTag), true);
    CallOrigPe(obj, func, parms);
    return true;
}

// GetDataStoreFields('TnGameSettings'): the server's own rows added for a listen mode
bool OnStoreFields(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnStoreFields);
    if (g_hostMode < 0 || !ret || _stricmp(StrArg(kFnStoreFields, parms).c_str(), "TnGameSettings")) return false;
    CallOrigPe(obj, func, parms);
    const std::wstring was = ArgStrW(parms, ret);
    std::wstring v = was;
    auto add = [&](const wchar_t* f) {
        if (v.find(f) == std::wstring::npos) v += (v.empty() ? L"" : L",") + std::wstring(f);
    };
    if (NetModeIsListen(g_hostMode)) {
        add(L"VrMaxPlayers");
        add(L"VrAccess");
        if (NetModeIsBoss(g_hostMode)) {
            add(L"VrBossFaction");
            add(L"VrBossSelect");
        }
        add(L"VrServerInfo");
    }
    if (v != was) SetRetStr(parms, ret, v);
    Log("netui: host settings fields (mode %d): \"%s\" -> \"%s\"", g_hostMode, U8(was).c_str(), U8(v).c_str());
    return true;
}

// a settings row's choice as a number: "15 minutes" -> 15, "Unlimited" / no digits -> 0
int LeadingNumber(const std::wstring& s)
{
    for (size_t i = 0; i < s.size(); i++)
        if (iswdigit(s[i])) return _wtoi(s.c_str() + i);
    return 0;
}

const char* const kLangDs = "<TWFCVR:ModLanguage>";
void SlSyncLive();

bool OnWriteValue(void* parms)
{
    const std::string m = StrArg(kFnWriteValue, parms);
    if (!_stricmp(m.c_str(), kLangDs)) {
        const Parm* ap = WriteValueArg();
        if (!ap) return true;
        const std::wstring raw = ArgStrW(parms, ap);
        ConfigSetLanguage(!_wcsicmp(raw.c_str(), L"en") ? 1 : 2);
        SlSyncLive();
        Log("netui: native settings language -> %s", g_cfg.english ? "en" : "ru");
        return true;
    }
    if (g_hostMode < 0) return false;
    const Parm* ap = WriteValueArg();
    if (!ap) return false;
    const std::wstring raw = ArgStrW(parms, ap), val = UnAnsi(raw);
    const HostOpt opt = OptOf(m);
    if (opt != kOptNone) {
        // ours (Create): the values the next NetUiHost uses; the data store never sees these fields
        NetHostOptions ho = NetGetHostOptions();
        if (opt == kOptMaxPlayers) {
            const int v = _wtoi(raw.c_str());   // "2".."10": ASCII
            if (v >= 2) ho.maxPlayers = std::min(v, OptCap());
        } else if (opt == kOptAccess) {
            int k = -1;
            for (int i = 0; i < 3 && k < 0; i++)
                for (int l = 0; l < 2 && k < 0; l++) {
                    const wchar_t* lbl = AccLabel(i, l != 0);
                    if (val == lbl || raw == lbl) k = i;
                }
            if (k < 0)   // garbled: by the ASCII part
                k = raw.find(L"Steam, LAN") != std::wstring::npos ? 0 : raw.find(L"LAN") != std::wstring::npos ? 1
                  : raw.find(L"IP") != std::wstring::npos ? 2 : -1;
            if (k >= 0) ho.access = k;
        } else if (opt == kOptBossFaction) {
            int k = (raw.find(L"Autobot") != std::wstring::npos && raw.find(L"vs Decepticons") != std::wstring::npos) ||
                    (val.find(L"\u0410\u0432\u0442\u043E\u0431\u043E\u0442 vs") != std::wstring::npos) ? 1 : 0;
            ho.bossFaction = k;
        } else if (opt == kOptBossSelect) {
            int k = (raw.find(L"Rotation") != std::wstring::npos || val.find(L"\u0420\u043E\u0442\u0430\u0446\u0438\u044F") != std::wstring::npos) ? 1 : 0;
            ho.bossSelection = k;
        } else {
            return true;   // the server row: nothing to set
        }
        NetSetHostOptions(ho);
        Log("netui: host settings: %s \"%s\" -> max players %d, access %d", kOptFields[opt], U8(val).c_str(),
            ho.maxPlayers, ho.access);
        return true;
    }
    const bool timeLimit = ContainsCI(m, "TimeLimit");
    if (timeLimit || ContainsCI(m, "PointsToWin") || ContainsCI(m, "ScoreLimit") || ContainsCI(m, "GoalScore")) {
        // the game's own rows: their number goes into our host URL too (?TimeLimit= / ?PointsToWin=); the game keeps it
        NetHostOptions ho = NetGetHostOptions();
        const int v = std::max(0, LeadingNumber(val));
        (timeLimit ? ho.timeLimit : ho.pointsToWin) = v;
        NetSetHostOptions(ho);
        Log("netui: host settings: %s \"%s\" -> %d", m.c_str(), U8(val).c_str(), v);
        return false;
    }
    if (!IsMapField(m)) {
        Log("netui: host settings: %s \"%s\" (the game's)", m.c_str(), U8(val).c_str());
        return false;
    }
    for (int i = 0, n = NetUiMapCount(g_hostMode); i < n; i++) {
        const std::wstring l = HostMapLabel(i);
        const size_t par = l.rfind(L'(');   // "... (Seed)": the ASCII part survives any code page
        const size_t tl = par == std::wstring::npos ? 0 : l.size() - par;
        const bool tail = tl && raw.size() >= tl && !raw.compare(raw.size() - tl, tl, l, par, std::wstring::npos);
        if (l == val || l == raw || tail) {
            NetUiSelect(g_hostMode, i);
            Log("netui: host map %d %s", i, U8(l).c_str());
            return true;   // the game's own field stays as it was
        }
    }
    Log("netui: host map \"%s\" not one of ours", U8(val).c_str());
    return true;
}

// ---- the pause menu's server control (ESC in a match on a server) ----
// PauseMenu_GFX (made anew at each open) lists _root.pauseShell_mc.mainMenu_mc.buildArray, items {text, ID,
// clickFunction, panelWidth, panelHeight}; that array is the anchor's multiplayerArray itself, and setting buildArray
// (to any array, the same one too) rebuilds the list. Our row goes in before the first separator, in a copy of the
// game's array: "Server control" (the host) / "Server" (a client), clicked with the anchor's swapTeamsClickFunction
// (all it does: HmExternalInterface.Online.SwitchTeam -> TnOnlineActionScriptBinding.SwitchTeam; the menu stays open).
// That call is held here; on the next tick the list's focused row's ID tells which row it was: not ours -> the game's
// SwitchTeam after all; ours -> a submenu shown in the same list (its rows and "Back"), or a command ("srv ..." as from
// the console) run and the menu closed (the anchor's resumeButtonFunction). Rows without either are info rows.
// Our arrays (<game's array>.slice) are kept at _root.vrpm<n>: the movie, made anew at each open, drops them.
const wchar_t* const kTxtSrvHereRu    = L"\u042D\u0442\u043E\u0442 \u041F\u041A: UDP %d, LAN-\u043F\u043E\u0438\u0441\u043A UDP %d";
const wchar_t* const kTxtSrvHereEn    = L"This PC: UDP %d, LAN query UDP %d";
const wchar_t* const kTxtPmServerRu   = L"\u0423\u043F\u0440\u0430\u0432\u043B\u0435\u043D\u0438\u0435 \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u043C";
const wchar_t* const kTxtPmServerEn   = L"Server control";
const wchar_t* const kTxtPmServerClRu = L"\u0421\u0435\u0440\u0432\u0435\u0440";
const wchar_t* const kTxtPmServerClEn = L"Server";
const wchar_t* const kTxtPmPlayersRu  = L"\u0418\u0433\u0440\u043E\u043A\u0438: %d \u0438\u0437 %d";
const wchar_t* const kTxtPmPlayersEn  = L"Players: %d of %d";
const wchar_t* const kTxtPmAccessRu   = L"\u0414\u043E\u0441\u0442\u0443\u043F: ";
const wchar_t* const kTxtPmAccessEn   = L"Access: ";
const wchar_t* const kTxtPmSteamYesRu = L"\u041B\u043E\u0431\u0431\u0438 Steam: \u0435\u0441\u0442\u044C";
const wchar_t* const kTxtPmSteamYesEn = L"Steam lobby: yes";
const wchar_t* const kTxtPmSteamNoRu  = L"\u041B\u043E\u0431\u0431\u0438 Steam: \u043D\u0435\u0442";
const wchar_t* const kTxtPmSteamNoEn  = L"Steam lobby: no";
const wchar_t* const kTxtPmAdminRu    = L"\u0410\u0434\u043C\u0438\u043D\u0438\u0441\u0442\u0440\u0430\u0442\u043E\u0440: \u0432\u044B (\u0445\u043E\u0441\u0442)";
const wchar_t* const kTxtPmAdminEn    = L"Admin: you (host)";
const wchar_t* const kTxtPmKickRu     = L"\u0412\u044B\u0433\u043D\u0430\u0442\u044C \u0438\u0433\u0440\u043E\u043A\u0430";
const wchar_t* const kTxtPmKickEn     = L"Kick player";
const wchar_t* const kTxtPmBanRu      = L"\u0417\u0430\u0431\u043B\u043E\u043A\u0438\u0440\u043E\u0432\u0430\u0442\u044C \u0438\u0433\u0440\u043E\u043A\u0430";
const wchar_t* const kTxtPmBanEn      = L"Ban player";
const wchar_t* const kTxtPmNobodyRu   = L"\u041D\u0435\u0442 \u0434\u0440\u0443\u0433\u0438\u0445 \u0438\u0433\u0440\u043E\u043A\u043E\u0432";
const wchar_t* const kTxtPmNobodyEn   = L"No other players";
const wchar_t* const kTxtPmMaxRu      = L"\u041C\u0430\u043A\u0441. \u0438\u0433\u0440\u043E\u043A\u043E\u0432: %d";
const wchar_t* const kTxtPmMaxEn      = L"Max players: %d";
const wchar_t* const kTxtPmMapRu      = L"\u041A\u0430\u0440\u0442\u0430: ";
const wchar_t* const kTxtPmMapEn      = L"Map: ";
const wchar_t* const kTxtPmModeRu     = L"\u0420\u0435\u0436\u0438\u043C: ";
const wchar_t* const kTxtPmModeEn     = L"Mode: ";
const wchar_t* const kTxtPmUnbanRu    = L"\u0421\u043D\u044F\u0442\u044C \u0431\u043B\u043E\u043A\u0438\u0440\u043E\u0432\u043A\u0438 (%d)";
const wchar_t* const kTxtPmUnbanEn    = L"Unban all (%d)";
const wchar_t* const kTxtPmInviteRu   = L"\u041F\u0440\u0438\u0433\u043B\u0430\u0441\u0438\u0442\u044C \u0434\u0440\u0443\u0433\u0430 Steam";
const wchar_t* const kTxtPmInviteEn   = L"Invite Steam friend";
const wchar_t* const kTxtPmStopRu     = L"\u041E\u0441\u0442\u0430\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440 (\u0432 \u0433\u043B\u0430\u0432\u043D\u043E\u0435 \u043C\u0435\u043D\u044E)";
const wchar_t* const kTxtPmStopEn     = L"Stop server (to main menu)";
const wchar_t* const kTxtPmHandRu     = L"\u041F\u043E\u043A\u0438\u043D\u0443\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440 (\u043E\u043D \u043F\u0435\u0440\u0435\u0439\u0434\u0451\u0442 \u0434\u0440\u0443\u0433\u043E\u043C\u0443 \u0438\u0433\u0440\u043E\u043A\u0443)";
const wchar_t* const kTxtPmHandEn     = L"Leave server (hand over to another player)";
const wchar_t* const kTxtPmStopAllRu  = L"\u041E\u0441\u0442\u0430\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440 \u0434\u043B\u044F \u0432\u0441\u0435\u0445";
const wchar_t* const kTxtPmStopAllEn  = L"Stop server for everyone";
const wchar_t* const kTxtPmLeaveRu    = L"\u041E\u0442\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043E\u0442 \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
const wchar_t* const kTxtPmLeaveEn    = L"Disconnect from server";
const wchar_t* const kTxtPmListRu     = L"\u0418\u0433\u0440\u043E\u043A\u0438 \u043D\u0430 \u0441\u0435\u0440\u0432\u0435\u0440\u0435";
const wchar_t* const kTxtPmListEn     = L"Players on server";
const wchar_t* const kTxtPmYouRu      = L" (\u0432\u044B)";
const wchar_t* const kTxtPmYouEn      = L" (you)";
const wchar_t* const kTxtPmHostTagRu  = L" (\u0445\u043E\u0441\u0442)";
const wchar_t* const kTxtPmHostTagEn  = L" (host)";
const wchar_t* const kTxtPmBotsRu     = L" (\u0431\u043E\u0442)";
const wchar_t* const kTxtPmBotsEn     = L" (bot)";
const wchar_t* const kTxtPmAddrRu     = L"\u0410\u0434\u0440\u0435\u0441 \u0441\u0435\u0440\u0432\u0435\u0440\u0430: ";
const wchar_t* const kTxtPmAddrEn     = L"Server address: ";
const wchar_t* const kTxtPmViaSteamRu = L"\u0447\u0435\u0440\u0435\u0437 Steam";
const wchar_t* const kTxtPmViaSteamEn = L"via Steam";
const wchar_t* const kTxtPmDriverRu   = L"\u0421\u0435\u0442\u0435\u0432\u043E\u0439 \u0434\u0440\u0430\u0439\u0432\u0435\u0440: IpDrv.TcpNetDriver (listen-\u0441\u0435\u0440\u0432\u0435\u0440)";
const wchar_t* const kTxtPmDriverEn   = L"NetDriver: IpDrv.TcpNetDriver (listen server)";
const wchar_t* const kTxtPmRestartRu  = L"\u041F\u0435\u0440\u0435\u0437\u0430\u043F\u0443\u0441\u0442\u0438\u0442\u044C \u043C\u0430\u0442\u0447";
const wchar_t* const kTxtPmRestartEn  = L"Restart match";
const wchar_t* const kTxtPmSettingsRu = L"\u041D\u0430\u0441\u0442\u0440\u043E\u0439\u043A\u0438 \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
const wchar_t* const kTxtPmSettingsEn = L"Server settings";
const wchar_t* const kTxtPmBackRu     = L"\u041D\u0430\u0437\u0430\u0434";
const wchar_t* const kTxtPmBackEn     = L"Back";

const char* const kPmList = "_root.pauseShell_mc.mainMenu_mc";
const char* const kPmArr = "_root.pauseShell_mc.mainMenu_mc.buildArray";
const char* const kPmAnchor = "_root.pauseShell_mc.dynamicMenuAnchor_mc";

std::vector<std::string> g_srvQueue;              // "srv" commands (g_qMu), run on a tick
volatile bool g_srvPending = false;
// the host's bans (this game session) by player name: Steam joins all come from the bridge's 127.0.0.1, so a banned
// name is kicked again as soon as it's in (the server watch, once a second)
std::vector<std::wstring> g_bannedNames;
DWORD g_srvNext = 0;                              // the server watch's next run
uintptr_t g_kickedFn = 0, g_kickedPc = 0;         // a client: its PlayerController's ClientWasKicked
std::vector<std::pair<uintptr_t, DWORD>> g_kickedCtrls;   // the host's kicked controllers {controller, when}
volatile DWORD g_leaveAt = 0;                     // kicked: back to the front end at this time

void SrvQueue(const std::string& cmd)
{
    std::lock_guard<std::mutex> lk(g_qMu);
    g_srvQueue.push_back(cmd);
    g_srvPending = true;
}

struct SrvOffs {
    int wi = -1, game = -1, gri = -1, priArr = -1, name = -1, id = -1, bot = -1, ctrlList = -1, nextCtrl = -1, ctrlPri = -1,
        player = -1, pawn = -1, gameMax = -1, griMax = -1, gameClass = -1;
    uint32_t botMask = 0;
};
const SrvOffs& Offs()
{
    static SrvOffs o;
    static bool done = false;
    if (!done) {
        done = true;
        o.wi = PropOffset("Engine.Actor.WorldInfo");
        o.game = PropOffset("Engine.WorldInfo.Game");
        o.gri = PropOffset("Engine.WorldInfo.GRI");
        o.priArr = PropOffset("Engine.GameReplicationInfo.PRIArray");
        o.name = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
        o.id = PropOffset("Engine.PlayerReplicationInfo.PlayerID");
        o.bot = PropOffset("Engine.PlayerReplicationInfo.bBot", &o.botMask);
        o.ctrlList = PropOffset("Engine.WorldInfo.ControllerList");
        o.nextCtrl = PropOffset("Engine.Controller.NextController");
        o.ctrlPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        o.player = PropOffset("Engine.PlayerController.Player");
        o.pawn = PropOffset("Engine.Controller.Pawn");
        o.gameMax = PropOffset("Engine.GameInfo.MaxPlayers");
        o.griMax = PropOffset("Engine.GameReplicationInfo.MaxPlayers");
        o.gameClass = PropOffset("Engine.GameReplicationInfo.GameClass");
        Log("netui: srv offsets: wi %d game %d gri %d pri array %d name %d id %d bot %d controllers %d/%d max %d/%d "
            "class %d", o.wi, o.game, o.gri, o.priArr, o.name, o.id, o.bot, o.ctrlList, o.nextCtrl, o.gameMax, o.griMax,
            o.gameClass);
    }
    return o;
}

uintptr_t Live(uintptr_t v) { return v && IsLiveObject(v) ? v : 0; }
uintptr_t At(uintptr_t o, int off) { return o && off >= 0 ? Live(ReadU32(o + off)) : 0; }
int NetModeOf(uintptr_t pc)
{
    const int mode = Live(pc) ? EngineWorldNetMode(pc) : 0;
    return mode == 2 && !NetIsHostingServer() ? 0 : mode;
}
uintptr_t ThePc() { return (uintptr_t)GamePlayerController(); }

struct SrvPlayer {
    int id = 0;
    std::wstring name;
    bool bot = false, self = false, remote = false, host = false;
    uintptr_t pri = 0, ctrl = 0;
};

// the match's players (the GRI's PRIArray); ctrl / remote only on the server
std::vector<SrvPlayer> SrvPlayers(uintptr_t pc, int nm)
{
    std::vector<SrvPlayer> v;
    const SrvOffs& o = Offs();
    const uintptr_t gri = At(At(pc, o.wi), o.gri);
    struct { uint32_t data, num, max; } a = {};
    if (!gri || o.priArr < 0 || !ReadMem(gri + o.priArr, &a, sizeof a) || a.data < 0x10000 || a.num > 32) return v;
    static uintptr_t pcCls = 0, ncCls = 0;
    if (!pcCls) pcCls = ClassNamed("PlayerController");
    if (!ncCls) ncCls = ClassNamed("NetConnection");
    const uintptr_t selfPri = At(pc, o.ctrlPri);
    std::vector<std::pair<uintptr_t, uintptr_t>> ctrls;   // {pri, controller}: WorldInfo.ControllerList -> NextController
    for (uintptr_t c = At(At(pc, o.wi), o.ctrlList); c && o.nextCtrl >= 0 && ctrls.size() < 64; c = At(c, o.nextCtrl))
        ctrls.push_back({ At(c, o.ctrlPri), c });
    for (uint32_t i = 0; i < a.num; i++) {
        const uintptr_t pri = Live(ReadU32(a.data + i * 4));
        if (!pri) continue;
        SrvPlayer p;
        p.pri = pri;
        if (o.name >= 0) p.name = ReadFStrW((const uint8_t*)(pri + o.name));
        if (o.id >= 0) p.id = (int)ReadU32(pri + o.id);
        p.bot = o.bot >= 0 && (ReadU32(pri + o.bot) & (o.botMask ? o.botMask : 1u));
        p.self = pri == selfPri;
        for (const auto& c : ctrls)
            if (c.first == pri) p.ctrl = c.second;
        const uintptr_t conn = p.ctrl && pcCls && IsA(p.ctrl, pcCls) ? At(p.ctrl, o.player) : 0;
        p.remote = conn && ncCls && IsA(conn, ncCls);
        v.push_back(p);
    }
    // the host: this game when it hosts, else the first human who joined (the lowest PlayerID)
    int best = -1;
    for (int i = 0; i < (int)v.size(); i++) {
        if (nm == 2) v[i].host = v[i].self;
        else if (!v[i].bot && (best < 0 || v[i].id < v[best].id)) best = i;
    }
    if (nm != 2 && best >= 0) v[best].host = true;
    return v;
}

int Humans(const std::vector<SrvPlayer>& pl)
{
    int n = 0;
    for (const SrvPlayer& p : pl) n += p.bot ? 0 : 1;
    return n;
}

std::wstring Fmt(const wchar_t* f, int a, int b = 0)
{
    wchar_t w[256] = L"";
    swprintf_s(w, f, a, b);
    return w;
}

// a player off the server: ClientWasKicked (a client function, sent to it; our client leaves on it). WFC's script has
// no AccessControl.KickPlayer and no Destroy to call: the server drops the controller when that client's connection
// closes. (Never a LifeSpan: its expiry would call a LifeSpanExpired WFC lacks.)
bool SrvKick(const SrvPlayer& p)
{
    const uintptr_t c = Live(p.ctrl);
    const uintptr_t f = c ? FuncOnClass(ObjClass(c), "ClientWasKicked") : 0;
    if (!c || !f || !p.remote) {
        Log("netui: srv: kick %s (id %d): no remote controller (%08X) / ClientWasKicked (%08X)", U8(p.name).c_str(), p.id,
            (unsigned)p.ctrl, (unsigned)f);
        return false;
    }
    std::vector<uint8_t> buf((size_t)std::max(ParmsSize(f), 8) + 16, 0);
    CallOrigPe(c, f, buf.data());
    g_kickedCtrls.push_back({ c, GetTickCount() });
    Log("netui: srv: kick %s (id %d): ClientWasKicked sent to controller %08X", U8(p.name).c_str(), p.id, (unsigned)c);
    return true;
}

// ---- the menu's tree: node 0 is our row; a submenu's rows are its kids ----
struct PmNode {
    std::wstring label;
    std::string cmd;     // an action ("srv <cmd>"); a node with neither cmd nor sub is an info row
    int parent = -1;
    bool sub = false;
    std::vector<int> kids;
};
std::vector<PmNode> g_pm;

int PmAdd(int parent, const std::wstring& label, const std::string& cmd = std::string(), bool sub = false)
{
    PmNode n;
    n.label = label;
    n.cmd = cmd;
    n.parent = parent;
    n.sub = sub;
    g_pm.push_back(n);
    const int i = (int)g_pm.size() - 1;
    if (parent >= 0) g_pm[parent].kids.push_back(i);
    return i;
}
int PmSub(int parent, const std::wstring& label) { return PmAdd(parent, label, std::string(), true); }
std::wstring Mark(bool cur, const std::wstring& s) { return (cur ? L"* " : L"") + s; }

void PmPlayerList(int m, const std::vector<SrvPlayer>& pl)
{
    const int s = PmSub(m, NuTr(kTxtPmListRu, kTxtPmListEn));
    for (const SrvPlayer& p : pl)
        PmAdd(s, (p.name.empty() ? std::wstring(L"?") : p.name) +
                     (p.self ? NuTr(kTxtPmYouRu, kTxtPmYouEn) : L"") +
                     (p.host ? NuTr(kTxtPmHostTagRu, kTxtPmHostTagEn) : L"") +
                     (p.bot ? NuTr(kTxtPmBotsRu, kTxtPmBotsEn) : L""));
    if (pl.empty()) PmAdd(s, NuTr(kTxtPmNobodyRu, kTxtPmNobodyEn));
}

// the host's "Server control": the server, its players (kick / ban), its settings, invite, stop
void PmHostTree(uintptr_t pc)
{
    const bool en = NetUiUseEnglish();
    const NetHostInfo hi = NetGetHostInfo();
    const int mode = NetUiModeByTag(hi.modeTag.c_str());
    int map = -1;
    for (int i = 0; mode >= 0 && i < NetUiMapCount(mode); i++)
        if (NetMapPackage(mode, i) == hi.mapPkg) map = i;
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 2);
    const int humans = Humans(pl);
    const std::wstring migNote = NetMigrNote(en);   // "the host left: you host the server now"
    if (!migNote.empty()) PmAdd(0, migNote);
    PmAdd(0, Dash(NetFormatServerModeMap(hi.modeTag, hi.mapPkg, "", en)));
    PmAdd(0, Fmt(NuTr(kTxtPmPlayersRu, kTxtPmPlayersEn), humans, std::max(hi.maxPlayers, humans)));
    PmAdd(0, NuTr(kTxtPmAdminRu, kTxtPmAdminEn));
    PmPlayerList(0, pl);
    for (int ban = 0; ban < 2; ban++) {
        const int s = PmSub(0, ban ? NuTr(kTxtPmBanRu, kTxtPmBanEn) : NuTr(kTxtPmKickRu, kTxtPmKickEn));
        int n = 0;
        for (const SrvPlayer& p : pl) {
            if (!p.remote || p.bot) continue;
            PmAdd(s, p.name.empty() ? std::wstring(L"?") : p.name, (ban ? "ban " : "kick ") + std::to_string(p.id));
            n++;
        }
        if (!n) PmAdd(s, NuTr(kTxtPmNobodyRu, kTxtPmNobodyEn));
    }
    const int bans = (int)g_bannedNames.size();
    if (bans) PmAdd(0, Fmt(NuTr(kTxtPmUnbanRu, kTxtPmUnbanEn), bans), "unban");

    const int st = PmSub(0, NuTr(kTxtPmSettingsRu, kTxtPmSettingsEn));
    if (mode >= 0 && NetModeIsPvp(mode)) {   // the versus modes (Escalation and the campaign keep theirs)
        const int s = PmSub(st, NuTr(kTxtPmModeRu, kTxtPmModeEn) + NetModeLabel(mode, en));
        for (int i = 0; i < NetModeCount(); i++)
            if (NetModeIsPvp(i)) PmAdd(s, Mark(i == mode, NetModeLabel(i, en)), "mode " + std::to_string(i));
    }
    if (mode >= 0 && NetUiMapCount(mode) > 1) {
        const int s = PmSub(st, NuTr(kTxtPmMapRu, kTxtPmMapEn) + Dash(map >= 0 ? NetMapLabel(mode, map, en) : W(hi.mapPkg)));
        for (int i = 0; i < NetUiMapCount(mode); i++)
            PmAdd(s, Mark(i == map, Dash(NetMapLabel(mode, i, en))), "map " + std::to_string(i));
    }
    const int cap = mode >= 0 ? NetModeMaxPlayers(mode) : 0;
    if (cap > 2) {
        const int s = PmSub(st, Fmt(NuTr(kTxtPmMaxRu, kTxtPmMaxEn), hi.maxPlayers));
        for (int i = 2; i <= cap; i++) PmAdd(s, Mark(i == hi.maxPlayers, Fmt(L"%d", i)), "max " + std::to_string(i));
    }
    {
        const int acc = std::max(0, std::min(hi.access, 2));
        const int s = PmSub(st, NuTr(kTxtPmAccessRu, kTxtPmAccessEn) + std::wstring(AccLabel(acc, en)));
        for (int i = 0; i < 3; i++) PmAdd(s, Mark(i == acc, AccLabel(i, en)), "access " + std::to_string(i));
    }
    if (mode >= 0 && NetModeIsBoss(mode)) {
        const NetHostOptions ho = NetGetHostOptions();
        const int sf = PmSub(st, std::wstring(NuTr(kTxtOptBossFacRu, kTxtOptBossFacEn)) + L": " + BossFacLabel(ho.bossFaction, en));
        for (int i = 0; i < 2; i++) PmAdd(sf, Mark(i == (ho.bossFaction ? 1 : 0), BossFacLabel(i, en)), "bossfac " + std::to_string(i));
        const int sr = PmSub(st, std::wstring(NuTr(kTxtOptBossSelRu, kTxtOptBossSelEn)) + L": " + BossSelLabel(ho.bossSelection, en));
        for (int i = 0; i < 2; i++) PmAdd(sr, Mark(i == (ho.bossSelection ? 1 : 0), BossSelLabel(i, en)), "bossrot " + std::to_string(i));
    }
    if (mode >= 0) PmAdd(st, NuTr(kTxtPmRestartRu, kTxtPmRestartEn), "restart");
    PmAdd(st, NuTr(kTxtPmDriverRu, kTxtPmDriverEn));
    PmAdd(st, Fmt(NuTr(kTxtSrvHereRu, kTxtSrvHereEn), hi.gamePort, hi.queryPort));
    PmAdd(st, hi.steamLobby ? NuTr(kTxtPmSteamYesRu, kTxtPmSteamYesEn) : NuTr(kTxtPmSteamNoRu, kTxtPmSteamNoEn));

    if (hi.steamLobby) PmAdd(0, NuTr(kTxtPmInviteRu, kTxtPmInviteEn), "invite");
    if (NetMigrSuccessor()) {   // another player's game can take the server over: leave (hand over) or end it for all
        PmAdd(0, NuTr(kTxtPmHandRu, kTxtPmHandEn), "leave");
        PmAdd(0, NuTr(kTxtPmStopAllRu, kTxtPmStopAllEn), "stop");
    } else {
        PmAdd(0, NuTr(kTxtPmStopRu, kTxtPmStopEn), "stop");
    }
}

// a client's "Server": the server, its players, its address, leave
void PmClientTree(uintptr_t pc)
{
    const bool en = NetUiUseEnglish();
    const SrvOffs& o = Offs();
    const uintptr_t gri = At(At(pc, o.wi), o.gri);
    std::string tag, pkg;
    char cn[64] = "";
    const uintptr_t gc = At(gri, o.gameClass);
    if (gc && ObjName(gc, cn, sizeof cn)) {   // (TnVersusGame: any of the team modes)
        if (!_stricmp(cn, "TnSurvivalGame")) tag = "SV";
        else if (!_stricmp(cn, "TnCoopGame")) tag = "CP";
        else if (!_stricmp(cn, "TnFreeForAllGame")) tag = "DM";
    }
    char path[160] = "";
    if (ObjPath(pc, path, sizeof path)) {
        pkg = path;
        pkg.resize(std::min(pkg.find('.'), pkg.size()));
    }
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 3);
    const int humans = Humans(pl);
    const int maxP = gri && o.griMax >= 0 ? (int)ReadU32(gri + o.griMax) : 0;
    const std::wstring migNote = NetMigrNote(en);   // "the server went over to its new host"
    if (!migNote.empty()) PmAdd(0, migNote);
    PmAdd(0, Dash(NetFormatServerModeMap(tag, pkg, "", en)));
    PmAdd(0, Fmt(NuTr(kTxtPmPlayersRu, kTxtPmPlayersEn), humans, std::max(maxP, humans)));
    PmPlayerList(0, pl);
    const std::string ip = NetConnectedServerIp();
    PmAdd(0, NuTr(kTxtPmAddrRu, kTxtPmAddrEn) + (ip.empty() ? std::wstring(NuTr(kTxtPmViaSteamRu, kTxtPmViaSteamEn)) : W(ip)));
    PmAdd(0, NuTr(kTxtPmLeaveRu, kTxtPmLeaveEn), "leave");
}

void PmBuildTree(uintptr_t pc, int nm)
{
    g_pm.clear();
    PmSub(-1, nm == 2 ? NuTr(kTxtPmServerRu, kTxtPmServerEn) : NuTr(kTxtPmServerClRu, kTxtPmServerClEn));
    if (nm == 2) PmHostTree(pc);
    else PmClientTree(pc);
}

// ---- the pause menu's list ----
bool GxIsRef(const GxVal& v)
{
    const unsigned t = v.type & 0xF;
    return t >= 5 && t <= 8 && v.p;
}

bool GxReadNum(void* view, const std::string& path, double* out)
{
    GxVal v;
    if (!GxGet(view, path.c_str(), &v) || (v.type & 0xF) != 3) return false;
    *out = v.n;
    return true;
}

std::string GxReadStr(void* view, const std::string& path)
{
    GxVal v;
    char b[512];
    return GxGet(view, path.c_str(), &v) && GxCopyStr(v, b, sizeof b) ? std::string(b) : std::string();
}

bool GxSetNum(void* view, const std::string& path, double n)
{
    GxVal v = {};
    v.type = 3;
    v.n = n;
    return GxSet(view, path.c_str(), &v);
}

bool GxSetStr(void* view, const std::string& path, const std::string& s)
{
    GxVal v = {};
    v.type = 4;
    v.s = s.c_str();
    return GxSet(view, path.c_str(), &v);
}

// an object / array / function reference copied to another path
bool GxCopyRef(void* view, const std::string& from, const std::string& to)
{
    GxVal v;
    return GxGet(view, from.c_str(), &v) && GxIsRef(v) && GxSet(view, to.c_str(), &v);
}

GxArg GxRefArg(const GxVal& v)
{
    GxArg a;
    memcpy(&a, &v, sizeof a);
    return a;
}

void* g_pmView = nullptr;      // the pause menu with our row
int g_pmShown = -1;            // the node whose rows the list shows (-1: the game's, our row in them)
int g_pmSeq = 0;               // _root.vrpm<n>: our arrays in this movie
bool g_pmClick = false;        // a SwitchTeam held (one of the rows with the swap teams click)
uintptr_t g_pmClickObj = 0, g_pmClickFn = 0;
DWORD g_pmNext = 0, g_pmFailAt = 0;
void* g_pmFailView = nullptr;
bool g_pmLogged = false;
bool g_pmOn = true;            // "vrsrv pm 0|1": our row in the pause menu (tests)
int g_pmTrace = 0;             // the steps of putting it in, logged (tests)
#define PMSTEP(x) do { if (g_pmTrace) Log("netui: pause menu step: %s", x); } while (0)

void* FindSettledMovie(const char* gfxName, void*& seen, DWORD& seenAt, const char* checkNumPath, double minVal)
{
    for (const MovieRef& m : Movies()) {
        if (!m.view || !Live(m.obj)) continue;
        const uintptr_t info = Live(ReadU32(m.obj + 0x30));
        char nm[96] = "";
        if (!info || !ObjName(info, nm, sizeof nm) || _stricmp(nm, gfxName)) continue;
        if (m.view != seen) {
            seen = m.view;
            seenAt = GetTickCount();
        }
        if (GetTickCount() - seenAt < 500) return nullptr;
        double n = 0;
        return (!checkNumPath || (GxReadNum(m.view, checkNumPath, &n) && n >= minVal)) ? m.view : nullptr;
    }
    return nullptr;
}

bool EnsureArrayWatch(void* view, const char* watchName)
{
    GxVal arr;
    if (!GxGet(view, "_global.Array", &arr) || !GxIsRef(arr)) return false;
    GxArg a[2] = {};
    a[0].type = 4;
    a[0].s = watchName;
    a[1] = GxRefArg(arr);
    GxVal r;
    return GxInvoke(view, "_root.watch", &r, a, 2);
}

std::string AllocAsArray(void* view, const char* watchName, const std::string& dstPath)
{
    const std::string wp = std::string("_root.") + watchName;
    double len = 0;
    if (!GxSetNum(view, wp.c_str(), 0) || !GxReadNum(view, wp + ".length", &len) || len < 3)
        return std::string();
    if (!GxCopyRef(view, wp, dstPath) || !GxSetNum(view, dstPath + ".length", 0))
        return std::string();
    return dstPath;
}

// the pause menu: the movie of PauseMenu_GFX (its GFxMovieInfo), with a list at kPmArr. Only that one is asked
// (a GetVariable on another movie, the HUD's while it loads, can break it), and only 0.5 s after it's there (one
// asked before its first frames crashes the game: its root not made yet)
void* PmFindView()
{
    static void* s_seen = nullptr;
    static DWORD s_seenAt = 0;
    void* view = FindSettledMovie("PauseMenu_GFX", s_seen, s_seenAt, (std::string(kPmArr) + ".length").c_str(), 0.0);
    if (view && view != g_pmView) PMSTEP("its list's length");
    return view;
}

// new arrays: an Invoke's result is a temporary (all share one object, gone on return: one kept crashes the game), so
// _root.vrpmNew is watched with Array, and each value set on it is made a new Array (its watch call's arguments)
bool PmSetup(void* view)
{
    if (!EnsureArrayWatch(view, "vrpmNew")) { Log("netui: pause menu: _root.watch failed"); return false; }
    return true;
}

// a new empty array kept at _root.vrpm<n>; its path ("" failed)
std::string PmNewArr(void* view)
{
    const std::string p = AllocAsArray(view, "vrpmNew", "_root.vrpm" + std::to_string(++g_pmSeq));
    if (p.empty()) Log("netui: pause menu: no new array");
    return p;
}

// a row: an array with the row's members (attachMovie-style item data), clicked with the swap teams click
std::string PmRow(void* view, const std::wstring& label, const std::string& id, bool click)
{
    const std::string it = PmNewArr(view);
    if (it.empty()) return it;
    GxSetStr(view, it + ".text", U8(label));
    GxSetStr(view, it + ".ID", id);
    GxSetNum(view, it + ".panelWidth", 413);
    GxSetNum(view, it + ".panelHeight", 29);
    if (click && !GxCopyRef(view, std::string(kPmAnchor) + ".swapTeamsClickFunction", it + ".clickFunction"))
        Log("netui: pause menu: no swapTeamsClickFunction");
    return it;
}

bool PmPush(void* view, const std::string& arr, const std::string& item)
{
    GxVal it;
    if (item.empty() || !GxGet(view, item.c_str(), &it) || !GxIsRef(it)) return false;
    const GxArg a = GxRefArg(it);
    GxVal r;
    if (GxInvoke(view, (arr + ".push").c_str(), &r, &a, 1)) return true;
    double len = 0;
    return GxReadNum(view, arr + ".length", &len) && GxSet(view, (arr + "." + std::to_string((int)len)).c_str(), &it);
}

// the list shows a node's rows (and "Back"), or the game's rows with ours (-1)
bool PmShow(void* view, int n)
{
    std::string arr = "_root.vrpmMain";
    if (n >= 0 && n < (int)g_pm.size()) {
        arr = PmNewArr(view);
        if (arr.empty()) return false;
        for (int k : g_pm[n].kids) {
            const PmNode& c = g_pm[k];
            PmPush(view, arr, PmRow(view, c.sub ? c.label + L" >" : c.label, "vrpm" + std::to_string(k), c.sub || !c.cmd.empty()));
        }
        PmPush(view, arr, PmRow(view, NuTr(kTxtPmBackRu, kTxtPmBackEn), "vrpmb" + std::to_string(n), true));
    } else {
        n = -1;
    }
    GxSetNum(view, arr + ".vrpm", 1);
    GxVal v;
    if (!GxGet(view, arr.c_str(), &v) || !GxIsRef(v) || !GxSet(view, kPmArr, &v)) {
        Log("netui: pause menu: %s not shown", arr.c_str());
        return false;
    }
    g_pmShown = n;
    return true;
}

// a pause menu just opened (its list without our mark): our row in, before the first separator (else before the last row)
bool PmInsert(void* view, int nm)
{
    double len = 0;
    PMSTEP("copy buildArray");
    if (!GxCopyRef(view, kPmArr, "_root.vrpmOrig") || !GxReadNum(view, "_root.vrpmOrig.length", &len) || len < 1) {
        Log("netui: pause menu: its list unreadable");
        return false;
    }
    int at = -1;
    for (int k = 0; k < (int)len && k < 32 && at < 0; k++)
        if (GxReadStr(view, "_root.vrpmOrig." + std::to_string(k) + ".ID") == "Seperator") at = k;
    if (at < 0) at = (int)len - 1;
    g_pmSeq = 0;
    PMSTEP("watch");
    if (!PmSetup(view)) return false;
    PMSTEP("new array");
    const std::string main = PmNewArr(view);
    PMSTEP("row");
    const std::string row = main.empty() ? std::string() : PmRow(view, nm == 2 ? NuTr(kTxtPmServerRu, kTxtPmServerEn) : NuTr(kTxtPmServerClRu, kTxtPmServerClEn), "vrpm0", true);
    if (row.empty()) return false;
    PMSTEP("rows copied");
    for (int k = 0; k < (int)len; k++) {
        if (k == at && !PmPush(view, main, row)) return false;
        if (!PmPush(view, main, "_root.vrpmOrig." + std::to_string(k))) { Log("netui: pause menu: row %d not copied", k); return false; }
    }
    PMSTEP("show");
    if (!GxCopyRef(view, main, "_root.vrpmMain") || !PmShow(view, -1)) return false;
    Log("netui: pause menu (net mode %d): %s row in at %d of %d", nm, nm == 2 ? "server control" : "server", at, (int)len);
    return true;
}

// a held SwitchTeam: the focused row tells whose it was
void PmClick(void* view, uintptr_t pc, int nm)
{
    g_pmClick = false;
    std::string id;
    GxVal r;
    char b[256];
    if (GxInvoke(view, (std::string(kPmList) + ".__get__currentFocus").c_str(), &r, nullptr, 0) && GxCopyStr(r, b, sizeof b)) {
        std::string p = b;
        if (!strncmp(p.c_str(), "_level0.", 8)) p = "_root." + p.substr(8);
        id = GxReadStr(view, p + ".ID");
    }
    if (id.empty()) {
        Log("netui: pause menu: SwitchTeam held, the focused row unknown");
        return;
    }
    if (id.compare(0, 4, "vrpm")) {
        Log("netui: pause menu: row \"%s\": the game's SwitchTeam", id.c_str());
        if (Live(g_pmClickObj) && g_pmClickFn) {
            std::vector<uint8_t> buf((size_t)std::max(ParmsSize(g_pmClickFn), 8) + 16, 0);
            CallOrigPe(g_pmClickObj, g_pmClickFn, buf.data());
        }
        return;
    }
    if (!id.compare(0, 5, "vrpmb")) {
        const int n = atoi(id.c_str() + 5);
        PmShow(view, n >= 0 && n < (int)g_pm.size() ? g_pm[n].parent : -1);
        return;
    }
    const int k = atoi(id.c_str() + 4);
    if (k == 0) {   // our row: the tree made anew (the players and settings as they are now)
        PmBuildTree(pc, nm);
        PmShow(view, 0);
        Log("netui: pause menu: %s (%d rows)", nm == 2 ? "server control" : "server", (int)g_pm.size());
        return;
    }
    if (k < 0 || k >= (int)g_pm.size()) return;
    if (g_pm[k].sub) { PmShow(view, k); return; }
    if (g_pm[k].cmd.empty()) return;
    Log("netui: pause menu: srv %s", g_pm[k].cmd.c_str());
    SrvQueue(g_pm[k].cmd);
    GxVal res;
    GxInvoke(view, (std::string(kPmAnchor) + ".resumeButtonFunction").c_str(), &res, nullptr, 0);
}

// a tick: the pause menu with our row, a held click answered
void PmTick(uintptr_t pc, int nm)
{
    const DWORD now = GetTickCount();
    if (!g_pmClick && (int)(now - g_pmNext) < 0) return;
    g_pmNext = now + 250;
    void* view = g_pmOn && (nm == 2 || nm == 3) ? PmFindView() : nullptr;
    if (view != g_pmView) {
        g_pmView = view;
        g_pmShown = -1;
    }
    if (!view) {
        if (g_pmClick) Log("netui: pause menu: SwitchTeam held, the menu is gone");
        g_pmClick = false;
        return;
    }
    double mark = 0;
    static void* s_markLogged = nullptr;
    if (view != s_markLogged) { s_markLogged = view; PMSTEP("mark"); }
    if (!GxReadNum(view, std::string(kPmArr) + ".vrpm", &mark) && (view != g_pmFailView || (int)(now - g_pmFailAt) > 5000)) {
        g_pmShown = -1;
        if (!PmInsert(view, nm)) {
            g_pmFailView = view;
            g_pmFailAt = now;
        }
    }
    if (g_pmClick) PmClick(view, pc, nm);
}

// ---- native SettingsMenu_GFX Mod Language switcher (Settings -> Audio -> Mod Language) ----
const char* const kSlRoots[] = {
    "_root.rootMenu_mc",
    "_root.settingsMenuLoader_mc.settingsMenu_mc.rootMenu_mc",
    "_root.pauseShell_mc.settingsMenuLoader_mc.settingsMenu_mc.rootMenu_mc",
    "_root.pauseShell_mc.mainMenu_mc.settingsMenuLoader_mc.settingsMenu_mc.rootMenu_mc",
    "_root.mainMenu_mc.settingsMenuLoader_mc.settingsMenu_mc.rootMenu_mc",
    "_root.settingsMenu_mc.rootMenu_mc",
};
void* g_slView = nullptr;
std::string g_slRoot;
void* g_slFailView = nullptr;
DWORD g_slFailAt = 0;
DWORD g_slNext = 0;
int g_slIdx = -1;
std::atomic<int> g_slLang{ -1 };

std::wstring SlTitle() { return NuTr(L"\u042F\u0437\u044B\u043A \u043C\u043E\u0434\u0430", L"Mod Language"); }
std::wstring SlHint()
{
    return NuTr(L"\u042F\u0437\u044B\u043A \u0438\u043D\u0442\u0435\u0440\u0444\u0435\u0439\u0441\u0430 VR-\u043C\u043E\u0434\u0430, \u043F\u043E\u0434\u0441\u043A\u0430\u0437\u043E\u043A \u0438 \u043C\u0435\u043D\u044E \u0441\u0435\u0442\u0438",
                L"Language for VR mod UI, prompts & multiplayer menus");
}

void SlSyncLabels(void* view)
{
    if (!view || g_slRoot.empty() || g_slIdx < 0) return;
    const std::string si = std::to_string(g_slIdx);
    const std::string arr = g_slRoot + ".audioMenuArray";
    const std::string title = U8(SlTitle()), hint = U8(SlHint());
    GxSetStr(view, arr + "." + si + ".text", title);
    GxSetStr(view, arr + "." + si + ".hintText", hint);
    const std::string sub = g_slRoot + ".subMenu_mc";
    if (GxReadStr(view, sub + ".buildArray." + si + ".dataStore") == kLangDs) {
        const std::string item = sub + ".itemArray." + si;
        GxSetStr(view, item + ".text", title);
        GxSetStr(view, item + ".hintText", hint);
        if (GxReadStr(view, sub + ".currentFocus._name") == ("listItem" + si + "_mc"))
            GxSetStr(view, sub + ".subTitle_mc.HintText", hint);
    }
    g_slLang.store(NetUiUseEnglish() ? 1 : 0, std::memory_order_relaxed);
}

void SlSyncLive() { SlSyncLabels(g_slView); }

bool SlInsert(void* view, const std::string& root)
{
    const std::string arr = root + ".audioMenuArray";
    double len = 0;
    if (!GxReadNum(view, arr + ".length", &len) || len < 1) return false;
    if (!EnsureArrayWatch(view, "vrslNew")) {
        Log("netui: settings menu: _root.watch failed (%s)", root.c_str());
        return false;
    }
    const std::string ch = AllocAsArray(view, "vrslNew", "_root.vrslChoices");
    const std::string c0 = ch.empty() ? std::string() : AllocAsArray(view, "vrslNew", "_root.vrslC0");
    const std::string c1 = c0.empty() ? std::string() : AllocAsArray(view, "vrslNew", "_root.vrslC1");
    const std::string it = c1.empty() ? std::string() : AllocAsArray(view, "vrslNew", "_root.vrslItem");
    if (it.empty()) return false;
    GxSetStr(view, c0 + ".FriendlyName", U8(L"\u0420\u0443\u0441\u0441\u043A\u0438\u0439 (RU)"));
    GxSetStr(view, c0 + ".Value", "ru");
    GxSetStr(view, c1 + ".FriendlyName", "English");
    GxSetStr(view, c1 + ".Value", "en");
    if (!PmPush(view, ch, c0) || !PmPush(view, ch, c1)) return false;
    GxSetStr(view, it + ".text", U8(SlTitle()));
    GxSetNum(view, it + ".panelWidth", 413);
    GxSetStr(view, it + ".hintText", U8(SlHint()));
    GxSetStr(view, it + ".dataStore", kLangDs);
    if (!GxCopyRef(view, ch, it + ".choiceArray") || !PmPush(view, arr, it)) return false;
    GxSetNum(view, arr + ".vrsl", 1);
    g_slRoot = root;
    g_slIdx = (int)len;
    g_slLang.store(NetUiUseEnglish() ? 1 : 0, std::memory_order_relaxed);
    Log("netui: settings menu: Mod Language item added at %s (idx %d, en=%d)", root.c_str(), g_slIdx, g_slLang.load());
    return true;
}

void* SlFindView(std::string& rootOut)
{
    rootOut.clear();
    static struct { void* v; DWORD at; } s_seen[8] = {};
    const DWORD now = GetTickCount();
    for (const MovieRef& m : Movies()) {
        if (!m.view || !Live(m.obj)) continue;
        const uintptr_t info = Live(ReadU32(m.obj + 0x30));
        char nm[96] = "";
        if (info) ObjName(info, nm, sizeof nm);
        if (!_stricmp(nm, "Hud_GFX") || !_stricmp(nm, "LoadScreen_GFX") || !_stricmp(nm, "SavingContent_GFX"))
            continue;
        DWORD firstAt = 0;
        int freeSlot = -1;
        for (int i = 0; i < 8; i++) {
            if (s_seen[i].v == m.view) { firstAt = s_seen[i].at; break; }
            if (freeSlot < 0 && !s_seen[i].v) freeSlot = i;
        }
        if (!firstAt) {
            int slot = freeSlot >= 0 ? freeSlot : 0;
            s_seen[slot].v = m.view;
            s_seen[slot].at = now ? now : 1;
            continue;
        }
        if (now - firstAt < 500) continue;
        for (const char* r : kSlRoots) {
            double n = 0;
            if (GxReadNum(m.view, std::string(r) + ".audioMenuArray.length", &n) && n >= 1.0) {
                rootOut = r;
                return m.view;
            }
        }
    }
    return nullptr;
}

void SlTick()
{
    if (GetCurrentThreadId() != g_gameTid) return;
    if (g_cmdPending && GetTickCount() - g_cmdSince > 300) DrainQueue();
    const DWORD now = GetTickCount();
    if ((int)(now - g_slNext) < 0) return;
    g_slNext = now + 250;
    std::string root;
    void* view = SlFindView(root);
    if (view != g_slView || root != g_slRoot) {
        g_slView = view;
        g_slRoot = root;
        g_slIdx = -1;
        g_slLang.store(-1, std::memory_order_relaxed);
    }
    if (!view || root.empty()) return;
    double mark = 0;
    const std::string arr = root + ".audioMenuArray";
    if (!GxReadNum(view, arr + ".vrsl", &mark) && (view != g_slFailView || (int)(now - g_slFailAt) > 5000)) {
        if (!SlInsert(view, root)) {
            g_slFailView = view;
            g_slFailAt = now;
        }
    } else if (g_slIdx >= 0 && g_slLang.load(std::memory_order_relaxed) != (NetUiUseEnglish() ? 1 : 0)) {
        SlSyncLabels(view);
    }
}

bool OnLangReadValue(void* parms)
{
    const Parm* ret = FnRet(kFnReadValue);
    if (!ret || _stricmp(StrArg(kFnReadValue, parms).c_str(), kLangDs)) return false;
    SetRetStr(parms, ret, NetUiUseEnglish() ? L"en" : L"ru");
    return true;
}

// a "srv" command, on the game thread; false: not now (the actor being processed is the one it'd kick)
bool SrvRun(const std::string& cmd, uintptr_t cur)
{
    const std::vector<std::string> tk = Tokens(cmd.c_str());
    if (tk.empty()) return true;
    const char* c = tk[0].c_str();
    const int arg = tk.size() >= 2 ? atoi(tk[1].c_str()) : -1;
    const uintptr_t pc = ThePc();
    const int nm = NetModeOf(pc);
    if (!_stricmp(c, "list")) {
        const std::vector<SrvPlayer> pl = SrvPlayers(pc, nm);
        for (const SrvPlayer& p : pl)
            Log("netui: srv:   id %d %s%s%s%s%s ctrl %08X", p.id, U8(p.name).c_str(), p.self ? " (self)" : "",
                p.host ? " (host)" : "", p.bot ? " (bot)" : "", p.remote ? " (remote)" : "", (unsigned)p.ctrl);
        const NetHostInfo hi = NetGetHostInfo();
        Log("netui: srv: net mode %d, %d players; hosting %d %s %s max %d access %d ports %d/%d Steam lobby %d; "
            "%d names banned; ClientWasKicked %08X", nm, (int)pl.size(), hi.active, hi.modeTag.c_str(), hi.mapPkg.c_str(),
            hi.maxPlayers, hi.access, hi.gamePort, hi.queryPort, hi.steamLobby, (int)g_bannedNames.size(),
            (unsigned)g_kickedFn);
        return true;
    }
    if (!_stricmp(c, "leave")) { Log("netui: srv: leaving the server"); NetUiLeave(); return true; }
    if (!_stricmp(c, "pm")) {   // tests: our pause menu row off / on, its steps logged
        g_pmOn = arg != 0;
        if (tk.size() >= 3) g_pmTrace = atoi(tk[2].c_str());
        Log("netui: srv: pause menu row %s, steps logged %d", g_pmOn ? "on" : "off", g_pmTrace);
        return true;
    }
    if (nm != 2) { Log("netui: srv %s: not the host (net mode %d)", cmd.c_str(), nm); return true; }

    NetHostOptions o = NetGetHostOptions();
    const NetHostInfo hi = NetGetHostInfo();
    const int mode = NetUiModeByTag(hi.modeTag.c_str());
    int map = 0;
    for (int i = 0; mode >= 0 && i < NetUiMapCount(mode); i++)
        if (NetMapPackage(mode, i) == hi.mapPkg) map = i;
    if (!_stricmp(c, "kick") || !_stricmp(c, "ban")) {
        const bool ban = !_stricmp(c, "ban");
        for (const SrvPlayer& p : SrvPlayers(pc, nm)) {
            if (p.id != arg) continue;
            if (p.self || !p.remote || p.bot) {   // a remote player only: never the host, bots have no connection
                Log("netui: srv: %s (id %d) can't be %s", U8(p.name).c_str(), p.id, ban ? "banned" : "kicked");
                return true;
            }
            if (cur && (cur == p.ctrl || cur == At(p.ctrl, Offs().pawn))) return false;
            if (ban && !p.name.empty()) {
                bool had = false;
                for (const std::wstring& b : g_bannedNames) had = had || !_wcsicmp(b.c_str(), p.name.c_str());
                if (!had) g_bannedNames.push_back(p.name);
                Log("netui: srv: banned %s (%d names banned)", U8(p.name).c_str(), (int)g_bannedNames.size());
            }
            SrvKick(p);
            return true;
        }
        Log("netui: srv: no player with id %d", arg);
    } else if (!_stricmp(c, "unban")) {
        Log("netui: srv: bans lifted (%d names)", (int)g_bannedNames.size());
        g_bannedNames.clear();
    } else if (!_stricmp(c, "access") && arg >= 0 && arg <= 2) {
        o.access = arg;
        NetSetHostOptions(o);
        NetApplyLiveHostOptions();
        Log("netui: srv: access %d", arg);
    } else if (!_stricmp(c, "max") && mode >= 0 && arg >= 2 && arg <= NetModeMaxPlayers(mode)) {
        o.maxPlayers = arg;
        NetSetHostOptions(o);
        NetApplyLiveHostOptions();
        const int maxP = NetGetHostInfo().maxPlayers;
        const SrvOffs& so = Offs();
        const uintptr_t wi = At(pc, so.wi), game = At(wi, so.game), gri = At(wi, so.gri);
        if (game && so.gameMax >= 0) *(int*)(game + so.gameMax) = maxP;
        if (gri && so.griMax >= 0) *(int*)(gri + so.griMax) = maxP;
        Log("netui: srv: max players %d (the game's %s)", maxP, game && so.gameMax >= 0 ? "set" : "not found");
    } else if (!_stricmp(c, "map") && mode >= 0 && arg >= 0 && arg < NetUiMapCount(mode)) {
        Log("netui: srv: map %s", NetMapPackage(mode, arg).c_str());
        NetUiSelect(mode, arg);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "mode") && arg >= 0 && arg < NetModeCount() && NetModeIsPvp(arg) && mode >= 0 &&
               NetModeIsPvp(mode)) {
        o.maxPlayers = o.timeLimit = o.pointsToWin = 0;   // the new mode's own (as the host settings' mode row)
        NetSetHostOptions(o);
        int nmap = 0;
        for (int i = 0; i < NetUiMapCount(arg); i++)
            if (NetMapPackage(arg, i) == hi.mapPkg) nmap = i;
        Log("netui: srv: mode %s on %s", NetModeTag(arg).c_str(), NetMapPackage(arg, nmap).c_str());
        NetUiSelect(arg, nmap);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "bossfac") && arg >= 0 && arg <= 1) {
        o.bossFaction = arg;
        NetSetHostOptions(o);
        if (mode >= 0 && NetModeIsBoss(mode)) { NetUiSelect(mode, map); NetUiUpdateServer(); }
    } else if (!_stricmp(c, "bossrot") && arg >= 0 && arg <= 1) {
        o.bossSelection = arg;
        NetSetHostOptions(o);
        if (mode >= 0 && NetModeIsBoss(mode)) { NetUiSelect(mode, map); NetUiUpdateServer(); }
    } else if (!_stricmp(c, "restart") && mode >= 0) {
        Log("netui: srv: restart %s %s", hi.modeTag.c_str(), hi.mapPkg.c_str());
        NetUiSelect(mode, map);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "invite")) {
        NetUiInvite();
    } else if (!_stricmp(c, "stop")) {
        Log("netui: srv: server stopped by its host");
        NetUiStopServer();
    } else {
        Log("netui: srv %s: unknown / out of range (mode %d)", cmd.c_str(), mode);
    }
    return true;
}

void SrvDrain(uintptr_t cur)
{
    std::vector<std::string> q, later;
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        q.swap(g_srvQueue);
        g_srvPending = false;
    }
    for (const std::string& c : q)
        if (!SrvRun(c, cur)) later.push_back(c);
    if (later.empty()) return;
    std::lock_guard<std::mutex> lk(g_qMu);
    g_srvQueue.insert(g_srvQueue.begin(), later.begin(), later.end());
    g_srvPending = true;
}

// once a second: the host's player count (the LAN beacon), banned names back in kicked again; a client's
// ClientWasKicked
void SrvWatch(uintptr_t pc, int nm)
{
    if (nm == 3) {
        if (pc != g_kickedPc) {
            g_kickedFn = FuncOnClass(ObjClass(pc), "ClientWasKicked");
            g_kickedPc = g_kickedFn ? pc : 0;
        }
        return;
    }
    g_kickedPc = 0;
    if (nm != 2) return;
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 2);
    // a kicked controller gone is forgotten; one still in 5 s later is reported (and may be kicked again)
    const DWORD now = GetTickCount();
    for (auto it = g_kickedCtrls.begin(); it != g_kickedCtrls.end();) {
        const SrvPlayer* in = nullptr;
        for (const SrvPlayer& p : pl)
            if (p.ctrl == it->first) in = &p;
        if (in && (int)(now - it->second) >= 5000)
            Log("netui: srv: kicked %s (controller %08X) still in the match after 5 s", U8(in->name).c_str(),
                (unsigned)it->first);
        if (!in || (int)(now - it->second) >= 5000) it = g_kickedCtrls.erase(it);
        else ++it;
    }
    for (const SrvPlayer& p : pl) {
        if (!p.remote || p.bot || p.name.empty()) continue;
        bool pending = false;
        for (const auto& k : g_kickedCtrls) pending = pending || k.first == p.ctrl;
        if (pending) continue;
        for (const std::wstring& b : g_bannedNames)
            if (!_wcsicmp(b.c_str(), p.name.c_str())) {
                Log("netui: srv: banned %s (id %d) is in: kicked", U8(p.name).c_str(), p.id);
                SrvQueue("kick " + std::to_string(p.id));
                break;
            }
    }
    NetSetHostPlayerCount(Humans(pl));
}

// a tick function's call (no ActionScript under it): the server's commands, its watch, the pause menu
void SrvTick(uintptr_t cur)
{
    static DWORD next = 0;
    const DWORD now = GetTickCount();
    if (!g_pmClick && !g_srvPending && !g_leaveAt && (int)(now - next) < 0) return;
    next = now + 100;
    if (g_leaveAt && (int)(now - g_leaveAt) >= 0) {
        g_leaveAt = 0;
        Log("netui: srv: kicked by the server: leaving");
        NetUiLeave();
    }
    if (g_srvPending) SrvDrain(cur);
    const uintptr_t pc = ThePc();
    const int nm = NetModeOf(pc);
    if ((int)(now - g_srvNext) >= 0) {
        g_srvNext = now + 1000;
        SrvWatch(pc, nm);
        NetMigrTick();   // host migration: the host's readiness / Steam tag, a client's plan and seek
    }
    PmTick(pc, nm);
    SlTick();
}

// ---- the game lobby: Host Game's Create for a versus mode opens the game's own game lobby (UI_Lobby_m with
// TnGameLobbyGameTeam / FreeForAll, over listen: standalone it asks to sign in online) with the mode, a map row and
// Start Game. Its GRI's GameTeamStatus stays Unknown there (the movie shows only "connecting"): ReadValue answers it,
// the maps' compatibility tag (the mode's) and the map selection method (the host's pick). The map row lists the
// game's maps whose CompatibleGameTypes has the tag, those not in our mode's table read as none; a pick
// (SetSelectedMapID) is our map. Start Game is the game's countdown (BeginLobbyExitCountdown: the GRI's
// DecrementCountdown a second, its "starting in N"); at 0 the lobby game starts its online match and crashes, so the
// last step is held and NetUiHost travels to our listen server. B is the game's own (QuitToMainMenu). ----
constexpr DWORD kGlHostWaitMs = 20000;   // NetUiHost's travel has left the lobby map by then
int g_glMode = -1;          // our mode (net.cpp kModes) the game lobby is for; -1 not ours
DWORD g_glSince = 0;
DWORD g_glNext = 0;
uintptr_t g_glSeen = 0;     // its GRI seen (the map row put on our map)
DWORD g_glMissSince = 0;    // != 0: no game lobby GRI since
std::string g_glListed;     // the map ids the map row was given / not (logged once each)
int g_glKicks = 0;          // updateGameTeamStatus calls of ours (the movie's lobby panel not attached yet)
DWORD g_glHostAt = 0;       // != 0: NetUiHost called at the countdown's end
uint32_t g_fnMapIdName = 0; // the FName 'MapId' (a map row's id column), 0 not found yet
bool g_fnMapIdTried = false;

uintptr_t GlGri()
{
    if (g_glMode < 0) return 0;
    const SrvOffs& o = Offs();
    const uintptr_t gri = At(At(ThePc(), o.wi), o.gri);
    char cn[64];
    return gri && ObjName(ObjClass(gri), cn, sizeof cn) && !_strnicmp(cn, "TnGameReplicationInfoGameLobby", 30)
        ? gri : 0;
}

int* GlField(const char* field, uint32_t* mask = nullptr)
{
    const uintptr_t g = GlGri();
    char path[128];
    sprintf_s(path, "TransGame.TnGameReplicationInfo.%s", field);
    const int off = g ? PropOffset(path, mask) : -1;
    return off >= 0 ? (int*)(g + off) : nullptr;
}

void GlReset()
{
    if (g_glMode >= 0) Log("netui: game lobby view off");
    g_glMode = -1;
    g_glSeen = 0;
    g_glMissSince = 0;
    g_glKicks = 0;
    g_glHostAt = 0;
    g_glListed.clear();
}

// the game's maps (TnDataProvider_MapInfo, <TnMenuItems:Maps>' rows): id -> package, read once (the objects stay)
const std::map<int, std::string>& NativeMaps()
{
    static std::map<int, std::string> maps;
    if (!maps.empty()) return maps;
    const uintptr_t cls = ClassNamed("TnDataProvider_MapInfo");
    const int offFile = PropOffset("TransGame.TnDataProvider_MapInfo.MapFilename");
    const int offId = PropOffset("TransGame.TnDataProvider_MapInfo.MapId");
    for (uint32_t i = 0, n = cls && offFile >= 0 && offId >= 0 ? ObjCount() : 0; i < n; i++) {
        const uintptr_t x = ObjAt(i);
        char nm[96];
        if (x && ObjClass(x) == cls && ObjName(x, nm, sizeof nm) && strncmp(nm, "Default__", 9))
            maps[(int)ReadU32(x + offId)] = ReadFStr((const uint8_t*)(x + offFile));
    }
    Log("netui: game's maps: %u", (unsigned)maps.size());
    return maps;
}
std::string NativeMapPkg(int id)
{
    const auto& m = NativeMaps();
    const auto it = m.find(id);
    return it != m.end() ? it->second : std::string();
}
int NativeMapId(const std::string& pkg)
{
    for (const auto& kv : NativeMaps())
        if (!_stricmp(kv.second.c_str(), pkg.c_str())) return kv.first;
    return -1;
}

// our map index for a game's map id in the lobby's mode, -1 if we don't host it
int GlOurMap(int id)
{
    const std::string pkg = id > 0 ? NativeMapPkg(id) : std::string();
    for (int i = 0, n = pkg.empty() ? 0 : NetUiMapCount(g_glMode); i < n; i++)
        if (!_stricmp(NetMapPackage(g_glMode, i).c_str(), pkg.c_str())) return i;
    return -1;
}

void GlOpen(int mode)
{
    const std::string tag = NetModeTag(mode);
    const std::string lobbyTag = NetModeIsBoss(mode) ? "TDM" : tag;
    char url[192];
    sprintf_s(url, "UI_Lobby_m?Game=TransContent.%s?GameModeTag=%s?listen",
              tag == "DM" ? "TnGameLobbyGameFreeForAll" : "TnGameLobbyGameTeam", lobbyTag.c_str());
    GlReset();
    g_glMode = mode;
    g_glSince = GetTickCount();
    NetSetTcpDriver(true);
    NetProtectLobbyEntry(20000);
    Log("netui: Host Game -> game lobby \"%s\"", url);
    GfxQueueClientTravel(url);
}

void* GameLobbyView()
{
    for (const MovieRef& r : Movies())
        if (r.view && ContainsCI(MovieSwfName(r.obj), "GameLobby")) return r.view;
    return nullptr;
}

// game thread (an actor timer): the lobby panel attached, the map row on our map, the host wait
void GlTick()
{
    const DWORD now = GetTickCount();
    if ((int)(now - g_glNext) < 0) return;
    g_glNext = now + 500;
    const uintptr_t gri = GlGri();
    if (!gri) {   // loading, or left (our match, the main menu)
        if (!g_glMissSince) g_glMissSince = now | 1;
        if ((g_glSeen && (int)(now - g_glMissSince) > 5000) || (int)(now - g_glSince) > 60000) GlReset();
        return;
    }
    g_glMissSince = 0;
    if (g_glSeen != gri) {
        g_glSeen = gri;
        const NetUiState st = NetGetUiState();
        const std::string pkg = NetMapPackage(g_glMode, st.selMode == g_glMode ? st.selMap : 0);
        const int id = NativeMapId(pkg);
        int* sel = GlField("SelectedMapID");
        if (sel && id > 0) *sel = id;
        Log("netui: game lobby: mode %d, map %s (game's id %d)", g_glMode, pkg.c_str(), id);
    }
    if (g_glHostAt) {
        if ((int)(now - g_glHostAt) < (int)kGlHostWaitMs) return;
        Log("netui: still in the game lobby %lu s after NetUiHost: Start Game is back", kGlHostWaitMs / 1000);
        g_glHostAt = 0;
        uint32_t m = 0;
        if (int* c = GlField("IsCountingDown", &m)) *c &= ~(int)(m ? m : 1u);
        if (int* c = GlField("CurrentCountdown")) *c = 0;
        return;
    }
    void* view = GameLobbyView();
    GxVal v;
    if (!view || (GxGet(view, "_root.lobby_mc._visible", &v) && (v.type & 0xF) == 2) || g_glKicks >= 10) return;
    g_glKicks++;
    Log("netui: game lobby panel not attached: updateGameTeamStatus (%d)", g_glKicks);
    GxCall(view, "_root.updateGameTeamStatus");
}

// ReadValue in our game lobby: the team status, the maps' tag, the map pick
bool OnGlReadValue(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadValue);
    if (g_glMode < 0 || !ret) return false;
    const std::string m = StrArg(kFnReadValue, parms);
    if (!ContainsCI(m, "<CurrentGame:")) return false;
    std::wstring ans;
    const std::string tag = NetModeTag(g_glMode);
    if (ContainsCI(m, ":GameTeamStatus>")) ans = tag == "DM" ? L"GTS_FreeForAllGame" : L"GTS_TeamGame";
    else if (ContainsCI(m, ":MapCompatibilityTag>")) ans = W(NetModeIsBoss(g_glMode) ? "TDM" : tag);
    else if (ContainsCI(m, ":MapSelectionMethod>")) ans = L"1";
    else return false;
    if (!GlGri()) return false;
    CallOrigPe(obj, func, parms);
    SetRetStr(parms, ret, ans);
    return true;
}

// an ASValue / FString return as a number (its S, N or I)
int AsInt(const void* parms, const Parm* p)
{
    const uint8_t* at = (const uint8_t*)parms + p->off;
    if (!_stricmp(p->cls, "StrProperty")) return _wtoi(ReadFStrW(at).c_str());
    static int offN = -2, offI = -2;
    if (offN == -2) {
        offN = offI = -1;
        char nm[32];
        const uintptr_t st = StructOfProp(p->field);
        for (uintptr_t f = st ? ReadU32(st + 0x30) : 0; f; f = ReadU32(f + 0x2C)) {
            if (!ObjName(f, nm, (int)sizeof nm)) continue;
            const int off = (int)(ReadU32(f + 0x30) >> 20);
            if (!_stricmp(nm, "N")) offN = off;
            else if (!_stricmp(nm, "I")) offI = off;
        }
        Log("netui: ASValue N@%d I@%d", offN, offI);
    }
    if (AsOffsets(*p)) {
        const std::wstring t = ReadFStrW(at + g_asStrOff);
        if (!t.empty()) return _wtoi(t.c_str());
    }
    if (offN >= 0) { const float n = *(const float*)(at + offN); if (n != 0.0f) return (int)n; }
    return offI >= 0 ? *(const int*)(at + offI) : 0;
}

// the map row's CompatibleGameTypes: none for a map not in our mode's table
bool OnGlReadColl(uintptr_t obj, uintptr_t func, void* parms)
{
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* tp = FnParm(kFnReadColl, nullptr, "NameProperty");
    if (g_glMode < 0 || !ret || !tp || !ContainsCI(StrArg(kFnReadColl, parms), "TnMenuItems:Maps")) return false;
    uint32_t* col = (uint32_t*)((uint8_t*)parms + tp->off);
    char tag[64] = "";
    FNameStr(*col, tag, sizeof tag);
    if (_stricmp(tag, "CompatibleGameTypes") || !GlGri()) return false;
    if (!g_fnMapIdTried) {   // the FName 'MapId': a name table scan, once
        g_fnMapIdTried = true;
        char nm[64];
        for (uint32_t i = 1; i < 400000 && !g_fnMapIdName; i++)
            if (FNameStr(i << 14, nm, sizeof nm) && !_stricmp(nm, "MapId")) g_fnMapIdName = i << 14;
        Log("netui: game lobby: FName MapId %s", g_fnMapIdName ? "found" : "not found (all maps listed)");
    }
    if (!g_fnMapIdName) return false;
    const uint32_t saved = *col;
    *col = g_fnMapIdName;
    CallOrigPe(obj, func, parms);
    *col = saved;
    const int id = AsInt(parms, ret);
    CallOrigPe(obj, func, parms);
    const bool ours = GlOurMap(id) >= 0;
    if (!ours) SetRetStr(parms, ret, L"");
    else if (NetModeIsBoss(g_glMode)) SetRetStr(parms, ret, L"TDM,DM,DOM,CTF,EXT,KOTH");
    char key[16];
    sprintf_s(key, "%c%d;", ours ? '+' : '-', id);
    if (g_glListed.find(key) == std::string::npos) {
        g_glListed += key;
        Log("netui: game lobby map row: %s", g_glListed.c_str());
    }
    return true;
}

// the map row picked a map (Online.SetSelectedMapID): ours to host; the game's own runs too (the GRI, the picture)
void OnGlSetMap(void* parms)
{
    const int id = IntArg(kFnSetMapId, parms);
    if (!GlGri()) return;
    const int idx = GlOurMap(id);
    if (idx < 0) { Log("netui: game lobby map id %d: not one we host in mode %d", id, g_glMode); return; }
    NetUiSelect(g_glMode, idx);
    Log("netui: game lobby map -> %s (id %d, our map %d)", NetMapPackage(g_glMode, idx).c_str(), id, idx);
}

// the countdown's step (the lobby game's timer): the last one held, our server hosted instead
bool OnGlCountdown(uintptr_t obj)
{
    const uintptr_t gri = GlGri();
    if (!gri || obj != gri) return false;
    int* cur = GlField("CurrentCountdown");
    if (!cur || *cur > 1) return false;
    if (!g_glHostAt) {
        g_glHostAt = GetTickCount() | 1;
        Log("netui: game lobby countdown done -> NetUiHost");
        NetUiHost();
    }
    return true;
}

// a binding call from the movies: true when answered here (the game's function is not run)
bool NativeMenuCall(int fn, uintptr_t func, uintptr_t obj, void* parms)
{
    switch (fn) {
    case kFnCheckCanPlayOnline:
        return SetRetBool(func, parms, true);
    case kFnOpenPartyLobby: {
        const std::string gts = StrArg(kFnOpenPartyLobby, parms);
        PatchLobbyChecks();
        NetSetTcpDriver(true);
        NetProtectLobbyEntry(20000);
        g_rows.clear();
        g_hostMode = -1;
        GlReset();
        Log("netui: OpenPartyLobby(%s): offline party lobby over TcpNetDriver", gts.c_str());
        return false;   // the game's own: the lobby URL and the travel
    }
    case kFnPlayPlaylist: {
        const int id = IntArg(kFnPlayPlaylist, parms);
        Log("netui: PlayPlaylist(%d)", id);
        if (id < kRowIdBase) return false;
        RunRow(id - kRowIdBase);
        return true;
    }
    case kFnPlayPrivateGame: {
        // Host Game: the mode list's SettingsConfigName (TDM DM DOM CTF EXT KOTH) -> our listen server
        const std::string name = StrArg(kFnPlayPrivateGame, parms);
        const int mode = NetUiModeByTag(name.c_str());
        Log("netui: PlayPrivateGame(\"%s\") -> mode %d", name.c_str(), mode);
        if (mode < 0) return false;
        NetUiSelect(mode, -1);
        if (NetModeIsPvp(mode) && g_fn[kFnDecCountdown]) GlOpen(mode);   // the game lobby first
        else NetUiHost();
        return true;
    }
    case kFnEditPlaylist: {
        const int id = IntArg(kFnEditPlaylist, parms);
        g_descRow = id >= kRowIdBase ? id - kRowIdBase : -1;
        return g_descRow >= 0;   // one of ours: not a playlist the game knows
    }
    case kFnEditGameMode: {
        const std::string tag = StrArg(kFnEditGameMode, parms);
        g_hostMode = NetUiModeByTag(tag.c_str());
        const CustomHostMode* cm = FindCustomHostMode(tag.c_str());
        g_customHostDesc = cm ? (NetUiUseEnglish() ? cm->descEn : cm->descRu) : L"";
        Log("netui: EditGameMode(\"%s\") -> mode %d%s", tag.c_str(), g_hostMode, cm ? " (custom)" : "");
        // a new mode's settings: its own player limit, time and points (the access choice stays)
        NetHostOptions ho = NetGetHostOptions();
        ho.maxPlayers = ho.timeLimit = ho.pointsToWin = 0;
        NetSetHostOptions(ho);
        if (cm) {
            // Initialize TnGameSettings using native "TDM" so the native settings panel opens cleanly for custom modes
            const Parm* sp = FnParm(kFnEditGameMode, nullptr, "StrProperty");
            if (sp) SetRetStr(parms, sp, L"TDM");
            CallOrigPe(obj, func, parms);
            return true;
        }
        return false;   // the game's own: the mode's settings and description
    }
    case kFnWriteValue: return OnWriteValue(parms);
    case kFnRowCount:
        return OnOptRowCount(obj, func, parms) || OnMapRowCount(obj, func, parms) ||
               OnGmRowCount(obj, func, parms) || OnRowCount(obj, func, parms);
    case kFnRowEnabled:
        return OnOptRowEnabled(obj, func, parms) || OnGmRowEnabled(obj, func, parms) || OnRowEnabled(obj, func, parms);
    case kFnReadColl:
        return OnGlReadColl(obj, func, parms) || OnOptReadColl(obj, func, parms) || OnMapReadColl(obj, func, parms) ||
               OnGmReadColl(obj, func, parms) || OnReadColl(obj, func, parms);
    case kFnReadValue:
        return OnLangReadValue(parms) || OnGlReadValue(obj, func, parms) || OnOptReadValue(obj, func, parms) ||
               OnMapReadValue(obj, func, parms) || OnReadValue(obj, func, parms);
    case kFnStoreFields: return OnStoreFields(obj, func, parms);
    case kFnColHeader: return OnColHeader(obj, func, parms);
    case kFnColTag: return OnColTag(obj, func, parms);
    case kFnSwitchTeam:   // the pause menu's swap teams click, ours too: held, the focused row tells whose
        if (!g_pmView) return false;
        g_pmClick = true;
        g_pmClickObj = obj;
        g_pmClickFn = func;
        return true;
    case kFnSetMapId:
        OnGlSetMap(parms);
        return false;
    case kFnDecCountdown: return OnGlCountdown(obj);
    }
    return false;
}

// true: the call was handled here (the original is not run by the stub)
bool __cdecl PePre(uintptr_t func, uintptr_t obj, void* parms)
{
    const bool gameThread = GetCurrentThreadId() == g_gameTid;
    if (g_cmdPending && gameThread &&
        (IsTickFn(func) || GetTickCount() - g_cmdSince > 3000))   // paused (no timers): after 3 s from any call
        DrainQueue();
    if (gameThread) {
        if (!g_fnResolved) ResolveFns();
        if (IsTickFn(func)) {
            SyncServerBrowserNative();
            if (!g_rows.empty()) FindGameWatch();
        }
        if (IsTickFn(func)) SrvTick(obj);
        if (g_glMode >= 0 && IsTickFn(func)) GlTick();
        if (g_joinWatchUntil) JoinWatch();
        if (func == g_kickedFn && func && obj == g_kickedPc && !g_leaveAt) {   // kicked by the server
            Log("netui: srv: ClientWasKicked: back to the front end");
            g_leaveAt = GetTickCount() + 300;
            if (!g_leaveAt) g_leaveAt = 1;
        }
        for (int i = 0; i < kFnCount; i++)
            if (func == g_fn[i] && func) {
                if ((parms || i == kFnSwitchTeam || i == kFnDecCountdown) && NativeMenuCall(i, func, obj, parms))
                    return true;
                break;
            }
    }
    if (g_asTraceActive) {
        if (GetTickCount() > g_asTraceUntil) g_asTraceActive = false;
        else if (AsTraceCall(obj, func, parms)) return true;
    }
    return false;
}

// entry: [esp] ret, [esp+4] obj, [esp+8] parms, EAX func
__declspec(naked) void HookProcessEvent()
{
    __asm {
        pushad                      // eax at [esp+28]; obj now at [esp+36], parms at [esp+40]
        mov  ecx, [esp + 40]
        mov  edx, [esp + 36]
        push ecx                    // parms
        push edx                    // obj
        push eax                    // func
        call PePre
        add  esp, 12
        test al, al
        jnz  handled
        popad
        jmp  dword ptr [g_peTramp]
    handled:
        popad
        ret  8
    }
}

bool InstallPeHook()
{
    if (g_peHooked) return true;
    MH_Initialize();
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (ExeTimestamp(base) != kExpectedTimestamp) {
        Log("netui: TWFC.exe build mismatch, ProcessEvent hook skipped");
        return false;
    }
    uint8_t* pe = (uint8_t*)(base + kRvaProcessEvent);
    static const uint8_t kSig[11] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44, 0x53, 0x56, 0x57, 0x8B, 0xF8 };
    uint8_t got[11] = {};
    if (!ReadMem((uintptr_t)pe, got, sizeof got) || memcmp(got, kSig, sizeof kSig)) {
        Log("netui: ProcessEvent signature mismatch at %08X, hook skipped", (unsigned)(uintptr_t)pe);
        return false;
    }
    void* tramp = nullptr;
    MH_STATUS s = MH_CreateHook(pe, (void*)&HookProcessEvent, &tramp);
    if (s == MH_OK) {
        g_peTramp = (uintptr_t)tramp;
        s = MH_EnableHook(pe);
    }
    g_peHooked = s == MH_OK;
    Log("netui: ProcessEvent hook=%s (%08X)", g_peHooked ? "ok" : "fail", (unsigned)(uintptr_t)pe);
    return g_peHooked;
}

} // namespace

void NativeUiRefreshLanguage()
{
    ForceFindGameRedraw();
    g_slLang.store(-1, std::memory_order_relaxed);
}

void NativeUiSettingsTick()
{
    SlTick();
    SyncServerBrowserNative();
}

bool NativeUiIsJoinPending(std::wstring& whoOut, bool& failedOut)
{
    const DWORD now = GetTickCount();
    const bool failed = g_joinFailUntil && (int)(now - g_joinFailUntil) < 0;
    if (!g_pendSince && !failed) return false;
    whoOut = g_joinWhoW;
    failedOut = !g_pendSince && failed;
    return true;
}

void NativeUiBeginJoinWatch(const std::wstring& who)
{
    g_joinWhoW = who;
    g_joinFailUntil = 0;
    NativeUiNoteJoin();
}

void NativeUiNoteJoin()
{
    const DWORD t = GetTickCount() + 60000;
    g_joinWatchUntil = t ? t : 1;
}

void NativeUiStart()
{
    g_gameTid = MainThreadId();
    Log("netui: game thread %lu", g_gameTid);
    PatchAccountNamesPopup();
    InstallPeHook();
}

bool NativeUiCommand(const char* args)
{
    if (!_strnicmp(args, "sb", 2) && (args[2] == 0 || args[2] == ' ')) {
        const char* p = args + 2;
        while (*p == ' ') p++;
        if (!_stricmp(p, "demo") || !_stricmp(p, "on")) {
            ServerBrowserSetDemoMode(true);
            Log("netui: sb demo ON");
        } else if (!_stricmp(p, "off") || !_stricmp(p, "close")) {
            ServerBrowserSetDemoMode(false);
            Log("netui: sb demo OFF");
        } else if (!_strnicmp(p, "tab ", 4)) {
            ServerBrowserSetTab(atoi(p + 4));
            Log("netui: sb tab -> %d", atoi(p + 4));
        } else if (!_strnicmp(p, "sort ", 5)) {
            ServerBrowserSetSort(atoi(p + 5));
            Log("netui: sb sort -> %d", atoi(p + 5));
        } else if (!_strnicmp(p, "page ", 5)) {
            ServerBrowserSetPage(atoi(p + 5));
            Log("netui: sb page -> %d", atoi(p + 5));
        } else if (!_strnicmp(p, "lang ", 5)) {
            g_cfg.english = !_stricmp(p + 5, "en") ? 1 : 0;
            Log("netui: sb lang -> %s", g_cfg.english ? "en" : "ru");
        } else if (!_strnicmp(p, "dump ", 5)) {
            bool ok = ServerBrowserDumpBmp(p + 5);
            Log("netui: sb dump %s -> %s", p + 5, ok ? "ok" : "FAIL");
        } else {
            Log("netui: sb usage: mp sb demo|off|tab <0..3>|sort <0..5>|lang en|ru|dump <path.bmp>");
        }
        return true;
    }
    if (!_strnicmp(args, "vrsrv ", 6)) {   // the pause menu's server commands: list kick ban unban access max map mode ...
        if (!InstallPeHook()) return true;
        SrvQueue(args + 6);
        return true;
    }
    if (!_strnicmp(args, "gfx ", 4) || !_stricmp(args, "gfx") || !_strnicmp(args, "call ", 5) ||
        !_strnicmp(args, "swfdump", 7)) {
        if (!InstallPeHook()) return true;
        QueueCmd(args);
        return true;
    }
    if (!_stricmp(args, "astrace 0")) {
        g_asTraceActive = false;
        Log("astrace: off (%ld logged)", g_asLogged);
        return true;
    }
    if (!_stricmp(args, "astrace") || !_strnicmp(args, "astrace ", 8)) {
        DWORD dur = 120000;
        char filt[64] = "", flag[16] = "";
        int ms = 0;
        if (!_strnicmp(args, "astrace ", 8))
            sscanf_s(args + 8, "%d %63s %15s", &ms, filt, (unsigned)sizeof filt, flag, (unsigned)sizeof flag);
        if (ms > 100) dur = (DWORD)ms;
        if (!InstallPeHook()) return true;
        {
            std::lock_guard<std::mutex> lk(g_traceMu);
            strcpy_s(g_asTraceFilter, *filt ? filt : "ActionScript");
            g_asFuncFilter.clear();
            g_asSeen.clear();
        }
        g_asTraceMode = !_stricmp(flag, "all") ? 1 : !_stricmp(flag, "fn") ? 2 : 0;
        g_asLogged = 0;
        g_asTraceUntil = GetTickCount() + dur;
        g_asTraceActive = true;
        Log("astrace: armed for %lu ms, filter \"%s\", mode %d", dur, g_asTraceFilter, (int)g_asTraceMode);
        return true;
    }
    if (!_strnicmp(args, "asfuncs ", 8)) {
        const char* filt = args + 8;
        uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
        int shown = 0;
        for (uint32_t i = 0, n = ObjCount(); i < n && shown < 400; i++) {
            uintptr_t o = ObjAt(i);
            if (!o) continue;
            char cls[32] = "", path[192] = "";
            if (!ObjName(ObjClass(o), cls, sizeof cls) || _stricmp(cls, "Function")) continue;
            if (!ObjPath(o, path, sizeof path) || !ContainsCI(path, filt)) continue;
            char sig[600] = "", ret[200] = "";
            uintptr_t field = ReadU32(o + 0x30);
            int w = 0;
            for (int g = 0; field && g < 32; g++, field = ReadU32(field + 0x2C)) {
                uint32_t fl = ReadU32(field + 0x38);
                if (!(fl & kCpfParm)) continue;
                char nm[64] = "?", pc[48] = "?";
                ObjName(field, nm, sizeof nm);
                ObjName(ObjClass(field), pc, sizeof pc);
                if (fl & kCpfReturnParm) { _snprintf_s(ret, _TRUNCATE, " : %s", pc); continue; }
                int k = _snprintf_s(sig + w, sizeof sig - w, _TRUNCATE, "%s%s%s %s@%u", w ? ", " : "",
                    (fl & kCpfOutParm) ? "out " : "", pc, nm, ReadU32(field + 0x30) >> 20);
                if (k < 0) break;
                w += k;
            }
            uintptr_t fn = ReadU32(o + 0x68);
            Log("asfuncs: %s(%s)%s flags=%08X func=%s+0x%X", path, sig, ret, ReadU32(o + 0x54),
                (fn >= exe && fn < exe + 0x2400000) ? "exe" : "?", (unsigned)(fn - exe));
            shown++;
        }
        Log("asfuncs: %d shown", shown);
        return true;
    }
    return false;
}
