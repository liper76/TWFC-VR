// The game's Scaleform movies driven from the mod: ActionScript variables read and written by path, e.g.
// "_root.hud_mc.topLeft_mc._visible" in the HUD movie (Hud_GFX). The game advances its movies on the game thread, so
// the requests are queued and run there each frame (GfxTick).
#include "common.h"
#include "net.h"
#include "vrprompts.h"
#include "MinHook.h"
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <math.h>
#include <wctype.h>
#include <stdlib.h>
#include <algorithm>

extern volatile long g_traceFrames;   // d3dtrace.cpp
static std::atomic<bool> g_overlayMenuActive{ false };

namespace {

const uintptr_t kGNames = 0x12B2F0F4;
const uintptr_t kGFxEngine = 0x12B000B4;   // GGFxEngine: +0x40 TArray<FGFxMovie*> (the movies playing)
const int kEngineMovies = 0x40;
const int kMovieView = 0x34;               // FGFxMovie: GFxMovieView*
const int kMovieObject = 0x50;             // FGFxMovie: its UObject (name +4: Hud_GFX, GFxMovie, ...)
const int kVtSetVariable = 0x2C;           // GFxMovieView vtable: SetVariable(path, const GFxValue&, setType) ret 0xC
const int kVtGetVariable = 0x38;           // GetVariable(GFxValue* out, path) ret 8
const int kVtInvoke = 0x60;                // Invoke(method path, GFxValue* result, const GFxValue* args, n) ret 0x10
// Verified TWFC GFxMovieView vtable @ 0x12516EB0 (Scaleform 3.x):
const int kVtHandleEvent = 0xA8;           // 0x1103DAF0 HandleEvent(const GFxEvent*) ret 4
const int kVtNotifyMouseState = 0xB0;      // 0x1103DF10 NotifyMouseState(float x, float y, unsigned buttons, unsigned mouseIdx) ret 0x10
const int kVtHitTest = 0xB4;               // 0x1103E0C0 HitTest(float x, float y, int testType) ret 0xC (3 args!)
const int kVtSetMouseCursorCount = 0xD0;   // 0x1104CF70 SetMouseCursorCount(unsigned count) ret 4
const int kVtGetMouseCursorCount = 0xD4;   // 0x1104CF90 GetMouseCursorCount() ret 0
const uintptr_t kAddrHandleEvent = 0x1103DAF0;
const uintptr_t kAddrNotifyMouseState = 0x1103DF10;
const uintptr_t kAddrHitTest = 0x1103E0C0;
const uintptr_t kAddrSetMouseCursorCount = 0x1104CF70;
const uintptr_t kAddrGetMouseCursorCount = 0x1104CF90;
const int kOffGViewport = 0x7C;            // GFxMovieView::GViewport { BufW, BufH, Left, Top, Width, Height, ... }
const int kOffStageXform = 0xB4;           // GFxMovieView stageXform float[4] { scaleX, scaleY, offX, offY }

struct GFxMouseEvent {
    uint32_t Type;          // 1=MouseMove, 2=MouseDown, 3=MouseUp, 4=MouseWheel
    uint32_t Modifiers;     // key modifier flags (byte at +4)
    float x;                // +0x08
    float y;                // +0x0C
    float ScrollDelta;      // +0x10
    uint32_t Button;        // +0x14
    uint32_t MouseIndex;    // +0x18
};
typedef uint32_t(__thiscall* HandleEventFn)(void* view, const GFxMouseEvent* ev);
typedef void(__thiscall* NotifyMouseStateFn)(void* view, float x, float y, unsigned buttons, unsigned mouseIndex);
typedef bool(__thiscall* HitTestFn)(void* view, float x, float y, int testType);
typedef void(__thiscall* SetMouseCursorCountFn)(void* view, unsigned count);
typedef unsigned(__thiscall* GetMouseCursorCountFn)(void* view);

struct DrawnView {
    void* view = nullptr;
    uint32_t frameSeq = 0;
    uint32_t drawOrder = 0;
    DWORD at = 0;
    bool interactive = false;
    wchar_t name[64] = {};
};
std::vector<DrawnView> g_drawn;
std::atomic<uint32_t> g_gfxFrameSeq{ 1 };
uint32_t g_gfxDrawOrder = 0;
std::atomic<bool> g_gfxMenuHover{ false };

struct MenuPointerSample {
    float u, v;
    bool pressed;
    float wheel;
    bool active;
    DWORD at;
};
std::vector<MenuPointerSample> g_menuPointer;

struct MenuMouseState {
    void* view = nullptr;
    bool cursorEnabledHere = false;
    bool pressed = false;
    bool loggedVp = false;
    bool hasOpenUv = false;
    bool movedSinceOpen = false;
    float openU = -1.0f, openV = -1.0f;
    float pressU = -1.0f, pressV = -1.0f;
    DWORD pressAt = 0;
    float lastU = -1.0f, lastV = -1.0f;
    float lastVpX = -1.0f, lastVpY = -1.0f;
    float lastStageX = -1.0f, lastStageY = -1.0f;
    bool lastHover = false;
};
MenuMouseState g_menuMouse;

// GFxValue: type at +0 (0 undefined, 1 null, 2 bool, 3 number, 4 string, ...), the value at +8
struct GFxValue {
    unsigned type;
    unsigned pad;
    union { double n; bool b; const char* s; const wchar_t* w; void* p; };
    uint8_t rest[0x30];
};
typedef bool(__fastcall* SetVariableFn)(void* view, void* edx, const char* path, const GFxValue* v, int setType);
typedef bool(__fastcall* GetVariableFn)(void* view, void* edx, GFxValue* out, const char* path);
// an Invoke argument: the array stride is 0x20
struct GFxArg {
    unsigned type;
    unsigned pad;
    union { double n; bool b; const char* s; };
    uint8_t rest[0x10];
};
typedef bool(__fastcall* InvokeFn)(void* view, void* edx, const char* method, GFxValue* result, const GFxArg* args, unsigned n);

std::mutex g_lock;
std::vector<std::string> g_queue;

const wchar_t* NameOf(unsigned fname)
{
    uint8_t** names = *(uint8_t***)kGNames;
    int count = *(int*)(kGNames + 4);
    int i = (int)(fname >> 14);
    if (!names || i <= 0 || i >= count || !names[i]) return nullptr;
    return (const wchar_t*)(names[i] + 8);
}

// The view of the movie whose object is named so (no number suffix), or null.
void* FindView(const wchar_t* name)
{
    uint8_t* eng = *(uint8_t**)kGFxEngine;
    if (!eng) return nullptr;
    uint8_t** movies = *(uint8_t***)(eng + kEngineMovies);
    int n = *(int*)(eng + kEngineMovies + 4);
    for (int i = 0; movies && i < n && i < 64; i++) {
        uint8_t* obj = movies[i] ? *(uint8_t**)(movies[i] + kMovieObject) : nullptr;
        const wchar_t* on = obj ? NameOf(*(unsigned*)(obj + 4)) : nullptr;
        if (on && !_wcsicmp(on, name)) return *(void**)(movies[i] + kMovieView);
    }
    return nullptr;
}

// The name of the movie with this view (debug)
const wchar_t* ViewName(void* view)
{
    uint8_t* eng = *(uint8_t**)kGFxEngine;
    if (!eng) return L"?";
    uint8_t** movies = *(uint8_t***)(eng + kEngineMovies);
    int n = *(int*)(eng + kEngineMovies + 4);
    for (int i = 0; movies && i < n && i < 64; i++) {
        if (!movies[i] || *(void**)(movies[i] + kMovieView) != view) continue;
        uint8_t* obj = *(uint8_t**)(movies[i] + kMovieObject);
        const wchar_t* on = obj ? NameOf(*(unsigned*)(obj + 4)) : nullptr;
        return on ? on : L"?";
    }
    return L"(not listed)";
}

bool CallGet(void* view, const char* path, GFxValue* out)
{
    __try {
        auto fn = (GetVariableFn)(*(uintptr_t**)view)[kVtGetVariable / 4];
        return fn(view, nullptr, out, path);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallSet(void* view, const char* path, const GFxValue* v)
{
    __try {
        auto fn = (SetVariableFn)(*(uintptr_t**)view)[kVtSetVariable / 4];
        return fn(view, nullptr, path, v, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallInvoke(void* view, const char* method, GFxValue* result, const GFxArg* args, unsigned n)
{
    __try {
        auto fn = (InvokeFn)(*(uintptr_t**)view)[kVtInvoke / 4];
        return fn(view, nullptr, method, result, args, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// true/false -> bool, a number -> number, else text
void ParseValue(const char* text, unsigned* type, double* n, bool* b, const char** s)
{
    char* end = nullptr;
    double d = strtod(text, &end);
    if (!_stricmp(text, "true") || !_stricmp(text, "false")) { *type = 2; *b = !_stricmp(text, "true"); }
    else if (*text && end && !*end) { *type = 3; *n = d; }
    else { *type = 4; *s = text; }
}

void Describe(const GFxValue& v, char* out, size_t n)
{
    __try {
        switch (v.type & 0xF) {
        case 0: _snprintf_s(out, n, _TRUNCATE, "undefined"); break;
        case 1: _snprintf_s(out, n, _TRUNCATE, "null"); break;
        case 2: _snprintf_s(out, n, _TRUNCATE, "bool %s", v.b ? "true" : "false"); break;
        case 3: _snprintf_s(out, n, _TRUNCATE, "number %g", v.n); break;
        case 4: _snprintf_s(out, n, _TRUNCATE, "string \"%.200s\"", v.s ? v.s : ""); break;
        case 5: _snprintf_s(out, n, _TRUNCATE, "wstring \"%.200ls\"", v.w ? v.w : L""); break;
        default: _snprintf_s(out, n, _TRUNCATE, "type %u (%p)", v.type, v.p); break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        _snprintf_s(out, n, _TRUNCATE, "type %u (unreadable)", v.type);
    }
}

// The clip at this depth of a clip (its path, "_root." for "_level0.") or "".
std::string ClipAtDepth(void* view, const std::string& parent, int depth)
{
    GFxArg a = {};
    a.type = 3;
    a.n = depth;
    GFxValue r = {};
    if (!CallInvoke(view, (parent + ".getInstanceAtDepth").c_str(), &r, &a, 1) || (r.type & 0xF) != 4 || !r.s) return "";
    std::string p = r.s;
    if (!strncmp(p.c_str(), "_level0.", 8)) p = "_root." + p.substr(8);
    return p;
}

// Where a clip puts the clips it attaches: from 0 up to getNextHighestDepth (-1: unknown).
int NextHighestDepth(void* view, const std::string& clip)
{
    GFxValue r = {};
    if (!CallInvoke(view, (clip + ".getNextHighestDepth").c_str(), &r, nullptr, 0) || (r.type & 0xF) != 3) return -1;
    return (int)r.n;
}

// debug "gfxkids [movie:]clip [n]": the clips in a clip - at its timeline's depths 1..n (default 64) and at the ones
// attached at run time - with _visible, _x, _y, _alpha
void LogKids(void* view, const char* path, int timeline)
{
    int next = NextHighestDepth(view, path);
    Log("gfx: clips in %s (next highest depth %d):", path, next);
    auto one = [&](int depth, int shown) {
        std::string p = ClipAtDepth(view, path, depth);
        if (p.empty()) return;
        char vis[64], x[64], y[64], alpha[64];
        GFxValue v = {};
        CallGet(view, (p + "._visible").c_str(), &v); Describe(v, vis, sizeof(vis)); v = {};
        CallGet(view, (p + "._x").c_str(), &v); Describe(v, x, sizeof(x)); v = {};
        CallGet(view, (p + "._y").c_str(), &v); Describe(v, y, sizeof(y)); v = {};
        CallGet(view, (p + "._alpha").c_str(), &v); Describe(v, alpha, sizeof(alpha));
        Log("gfx:   depth %d: %s  visible %s, x %s, y %s, alpha %s", shown, p.c_str(), vis, x, y, alpha);
    };
    for (int d = 1; d <= timeline; d++) one(d - 16384, d);
    for (int d = 0; d < next && d < 2000; d++) one(d, d);
    for (int d = std::max(2000, next - 200); d < next; d++) one(d, d);
}

// "gfxget [movie:]path" / "gfxset [movie:]path value" (value: true/false, a number or text) / "gfxcall [movie:]method
// [args...]" (space separated); the movie defaults to the HUD
void Run(const std::string& line)
{
    if (!strncmp(line.c_str(), "gfxmovies", 9)) { GfxLogMovies(); return; }
    if (!strncmp(line.c_str(), "gfxcursor", 9)) { GfxLogCursorCheck(); return; }
    char cmd[16] = {}, target[256] = {};
    int used = 0;
    if (sscanf_s(line.c_str(), "%15s %255s %n", cmd, (unsigned)sizeof(cmd), target, (unsigned)sizeof(target), &used) < 2) return;
    const char* value = line.c_str() + used;
    wchar_t movie[64] = L"Hud_GFX";
    const char* path = target;
    if (const char* c = strchr(target, ':')) {
        swprintf_s(movie, L"%.*hs", (int)(c - target), target);
        path = c + 1;
    }
    void* view = FindView(movie);
    if (!view) { Log("gfx: no movie %ls", movie); return; }
    GFxValue v = {};
    char desc[300];
    if (!_stricmp(cmd, "gfxget")) {
        bool ok = CallGet(view, path, &v);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %ls %s = %s%s", movie, path, desc, ok ? "" : " (failed)");
    } else if (!_stricmp(cmd, "gfxset")) {
        ParseValue(value, &v.type, &v.n, &v.b, &v.s);
        bool ok = CallSet(view, path, &v);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %ls %s := %s%s", movie, path, desc, ok ? "" : " (failed)");
    } else if (!_stricmp(cmd, "gfxcall")) {
        std::vector<std::string> words;
        char buf[256];
        for (const char* p = value; sscanf_s(p, "%255s %n", buf, (unsigned)sizeof(buf), &used) == 1; p += used)
            words.push_back(buf);
        GFxArg args[8] = {};
        unsigned n = 0;
        for (; n < words.size() && n < 8; n++) ParseValue(words[n].c_str(), &args[n].type, &args[n].n, &args[n].b, &args[n].s);
        bool ok = CallInvoke(view, path, &v, args, n);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %ls %s(%u args) -> %s%s", movie, path, n, desc, ok ? "" : " (failed)");
    } else if (!_stricmp(cmd, "gfxkids")) {
        LogKids(view, path, atoi(value) > 0 ? atoi(value) : 64);
    }
}

// debug "gfxprobe": for 2 s every GFxMovieView method call is counted (per vtable entry: calls, the last view and
// thread), to find which ones the game calls each frame (Advance, Display)
const int kProbeEntries = 48;
volatile long g_probeCount[kProbeEntries];
void* volatile g_probeThis[kProbeEntries];
volatile DWORD g_probeTid[kProbeEntries];
uintptr_t g_probeOrig[kProbeEntries];

DWORD WINAPI ProbeThread(LPVOID)
{
    void* view = FindView(L"Hud_GFX");
    if (!view) { Log("gfx: probe: no HUD movie"); return 0; }
    uintptr_t* vt = *(uintptr_t**)view;
    uint8_t* code = (uint8_t*)VirtualAlloc(nullptr, kProbeEntries * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!code) return 0;
    for (int i = 0; i < kProbeEntries; i++) {
        g_probeOrig[i] = vt[i];
        g_probeCount[i] = 0;
        uint8_t* c = code + i * 32;
        auto put32 = [&](const void* p) { uint32_t v = (uint32_t)(uintptr_t)p; memcpy(c, &v, 4); c += 4; };
        *c++ = 0x50;                                              // push eax
        *c++ = 0x64; *c++ = 0xA1; put32((void*)0x24);              // mov eax, fs:[0x24] (thread id)
        *c++ = 0xA3; put32((void*)&g_probeTid[i]);                // mov [tid], eax
        *c++ = 0x58;                                              // pop eax
        *c++ = 0x89; *c++ = 0x0D; put32((void*)&g_probeThis[i]);  // mov [this], ecx
        *c++ = 0xF0; *c++ = 0xFF; *c++ = 0x05; put32((void*)&g_probeCount[i]);   // lock inc [count]
        *c++ = 0xFF; *c++ = 0x25; put32((void*)&g_probeOrig[i]);  // jmp [orig]
    }
    DWORD old;
    VirtualProtect(vt, kProbeEntries * 4, PAGE_READWRITE, &old);
    for (int i = 0; i < kProbeEntries; i++) vt[i] = (uintptr_t)(code + i * 32);
    Sleep(2000);
    for (int i = 0; i < kProbeEntries; i++) vt[i] = g_probeOrig[i];
    VirtualProtect(vt, kProbeEntries * 4, old, &old);
    Log("gfx: probe of view %p (vtable %p), game thread %lu:", view, vt, GameThreadId());
    for (int i = 0; i < kProbeEntries; i++)
        if (g_probeCount[i])
            Log("gfx:   vt+%02x %08x: %ld calls in 2 s, last view %p thread %lu", i * 4, (unsigned)g_probeOrig[i],
                g_probeCount[i], g_probeThis[i], g_probeTid[i]);
    return 0;   // the thunks stay: a call may still be passing through one
}

// ---- the HUD movie drawn in layers ----
// While the HUD is split off (d3dtrace.cpp) the HUD movie is drawn up to three times, each time with only the parts
// of that layer visible (their _visible set before and given back after; nothing of the game runs in between):
// - kHudEyes: the markers (waypoints, names, lock-on marks) - drawn by the game for each eye's view, so they sit at
//   their place in depth in the eye images;
// - kHudPanel: the rest but the crosshair - the floating panel; Minimal: only the top corners (health, abilities,
//   weapon, ammo, grenades) and, with Prompts, the button hints below the crosshair;
// - kHudReticle: the crosshair and its hit marks - the VR reticle (ReticleStyle=1).
// The parts are found by name or, unnamed (instanceN is numbered at run time), by their depth in the timeline.
// The clips the crosshair's group attaches at run time (hit marks "causeDamageN_mc", the turret's and the range
// finder's reticles) are the crosshair's: hidden from the panel.
// Other movies (the mouse cursor) go on the panel. Off the game thread (threaded rendering) the HUD movie goes on
// the panel whole.
const uintptr_t kDisplay = 0x110432C0;   // GFxMovieView::Display (vtable +0x94), shared by the movies' views
typedef void(__fastcall* DisplayFn)(void* view, void* edx);
DisplayFn g_origDisplay;

enum {
    cMarkers, cIncap, cHud,
    cZoom, cTopLeft, cBottomLeft, cTopRight, cBottomRight, cMidCenter, cTopCenter, cMidLeft, cMidRight, cBottomCenter,
    cCrossGroup, cMidCenter2, cMidCenter3,
    cIncDamage, cHint1, cHint2, cHint3, cFeedback, cAmmoWarn, cLeftOfCross, cCross, cAboveCross,
    kClips
};
const struct { int parent; const char* name; int depth; } kClipDef[kClips] = {
    { -1, nullptr, 1 },                     // the marker manager
    { -1, "incapacitated_mc", 0 },
    { -1, "hud_mc", 0 },
    { cHud, "zoomScopeAttachPoint_mc", 0 },  // the scope overlay of zoomed aiming
    { cHud, "topLeft_mc", 0 },               // health, ability
    { cHud, "bottomLeft_mc", 0 },
    { cHud, "topRight_mc", 0 },              // weapon, ammo, ability, grenades
    { cHud, "bottomRight_mc", 0 },
    { cHud, "midCenter_mc", 0 },
    { cHud, "topCenter_mc", 0 },             // objective time, announcements
    { cHud, "midLeft_mc", 0 },
    { cHud, "midRight_mc", 0 },
    { cHud, "bottomCenter_mc", 0 },          // notifications
    { cMidCenter, nullptr, 1 },              // the crosshair's group: the crosshair and the anchors around it
    { cMidCenter, nullptr, 19 },
    { cMidCenter, nullptr, 21 },
    { cCrossGroup, "increaseDamageAnchor_mc", 0 },
    { cCrossGroup, nullptr, 3 },             // anchors below the crosshair (y 140, 150, 100): button hints
    { cCrossGroup, nullptr, 5 },
    { cCrossGroup, nullptr, 7 },
    { cCrossGroup, "weaponFeedback_mc", 0 }, // hit marks
    { cCrossGroup, nullptr, 11 },            // right of the crosshair: "LOW AMMO", "X RELOAD"
    { cCrossGroup, nullptr, 13 },            // left of it
    { cCrossGroup, "crosshairAnchor_mc", 0 },
    { cCrossGroup, nullptr, 17 },            // above it
};
std::string g_visPath[kClips];   // "<clip>._visible"
std::string g_crossGroup;        // the crosshair's group
void* g_clipsView;               // the HUD view they were found in
DWORD g_clipsFailedAt;

bool FindClips(void* view)
{
    if (view == g_clipsView) return true;
    if (g_clipsFailedAt && GetTickCount() - g_clipsFailedAt < 2000) return false;
    std::string path[kClips];
    for (int i = 0; i < kClips; i++) {
        const std::string parent = kClipDef[i].parent < 0 ? "_root" : path[kClipDef[i].parent];
        if (kClipDef[i].name) {
            path[i] = parent + "." + kClipDef[i].name;
        } else {
            GFxArg a = {};
            a.type = 3;
            a.n = kClipDef[i].depth - 16384;   // (AS2 depth of a timeline object)
            GFxValue r = {};
            if (CallInvoke(view, (parent + ".getInstanceAtDepth").c_str(), &r, &a, 1) && (r.type & 0xF) == 4 && r.s)
                path[i] = r.s;
            if (!strncmp(path[i].c_str(), "_level0.", 8)) path[i] = "_root." + path[i].substr(8);
        }
        GFxValue v = {};
        if (path[i].empty() || !CallGet(view, (path[i] + "._visible").c_str(), &v) || (v.type & 0xF) != 2) {
            if (!g_clipsFailedAt) Log("gfx: HUD part %d (%s) not found: no layers", i, path[i].c_str());
            g_clipsFailedAt = GetTickCount() | 1;
            return false;
        }
    }
    for (int i = 0; i < kClips; i++) g_visPath[i] = path[i] + "._visible";
    g_crossGroup = path[cCrossGroup];
    g_clipsView = view;
    g_clipsFailedAt = 0;
    Log("gfx: HUD layers: markers %s, crosshair %s", path[cMarkers].c_str(), path[cCross].c_str());
    return true;
}

// Track newly attached "causeDamageN_mc" hit-confirmation clips in g_crossGroup to drive VR hit haptics.
void* g_hitView;
std::vector<std::string> g_seenHitClips;

void CheckHitMarks(void* view, const std::vector<std::string>& attachedPaths)
{
    std::vector<std::string> cur;
    for (const auto& p : attachedPaths)
        if (p.find("causeDamage") != std::string::npos) cur.push_back(p);
    if (view != g_hitView) {
        g_hitView = view;
        g_seenHitClips = std::move(cur);
        return;   // suppress on initial scan when entering a level / view
    }
    bool hit = false;
    for (const auto& p : cur) {
        bool known = false;
        for (const auto& old : g_seenHitClips) if (old == p) { known = true; break; }
        if (!known) {
            if (g_cfg.logFps) Log("gfx: hit mark %s", p.c_str());
            hit = true;
        }
    }
    g_seenHitClips = std::move(cur);
    if (hit) VRHapticHit();
}

bool IsReadablePtr(const void* p, size_t sz)
{
    if (!p || (uintptr_t)p < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFF;
    if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
    return (uintptr_t)p + sz <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

bool IsInteractiveMenuName(const wchar_t* name)
{
    if (!name || !*name) return false;
    auto has = [&](const wchar_t* sub) {
        std::wstring a(name), b(sub);
        for (auto& c : a) c = (wchar_t)towlower(c);
        for (auto& c : b) c = (wchar_t)towlower(c);
        return a.find(b) != std::wstring::npos;
    };
    if (!_wcsicmp(name, L"Hud_GFX") || !_wcsicmp(name, L"(not listed)") || !_wcsicmp(name, L"?")) return false;
    if (has(L"cursor") || has(L"loading") || has(L"fade") || has(L"subtitle") || has(L"hud_gfx")) return false;
    return true;
}

bool IsValidMenuMovie(void* view)
{
    if (!view || view == FindView(L"Hud_GFX") || !IsReadablePtr(view, 0x100)) return false;
    __try {
        void** vt = *(void***)view;
        if (!IsReadablePtr(vt, (kVtGetMouseCursorCount / 4 + 1) * sizeof(void*))) return false;
        if ((uintptr_t)vt[kVtNotifyMouseState / 4] != kAddrNotifyMouseState) return false;
        const float* xf = (const float*)((const char*)view + kOffStageXform);
        return xf[0] > 0.0f && xf[1] > 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RecordDrawnView(void* view)
{
    if (!view) return;
    const DWORD now = GetTickCount();
    const uint32_t seq = g_gfxFrameSeq.load(std::memory_order_relaxed);
    const uint32_t ord = ++g_gfxDrawOrder;
    const wchar_t* nm = ViewName(view);
    const bool inter = IsInteractiveMenuName(nm) && IsValidMenuMovie(view);
    for (auto& d : g_drawn) {
        if (d.view == view) {
            d.frameSeq = seq;
            d.drawOrder = ord;
            d.at = now;
            d.interactive = inter;
            wcsncpy_s(d.name, nm ? nm : L"?", _TRUNCATE);
            return;
        }
    }
    if (g_drawn.size() < 32) {
        DrawnView d = {};
        d.view = view;
        d.frameSeq = seq;
        d.drawOrder = ord;
        d.at = now;
        d.interactive = inter;
        wcsncpy_s(d.name, nm ? nm : L"?", _TRUNCATE);
        g_drawn.push_back(d);
    } else {
        auto oldest = std::min_element(g_drawn.begin(), g_drawn.end(),
            [](const DrawnView& a, const DrawnView& b) { return (int)(a.at - b.at) < 0; });
        if (oldest != g_drawn.end()) {
            oldest->view = view;
            oldest->frameSeq = seq;
            oldest->drawOrder = ord;
            oldest->at = now;
            oldest->interactive = inter;
            wcsncpy_s(oldest->name, nm ? nm : L"?", _TRUNCATE);
        }
    }
}

bool IsViewRecentlyDrawn(void* view, DWORD maxAgeMs)
{
    const DWORD now = GetTickCount();
    for (const auto& d : g_drawn)
        if (d.view == view && now - d.at <= maxAgeMs) return true;
    return false;
}

std::vector<void*> FindDrawnMenuViews()
{
    const DWORD now = GetTickCount();
    struct Cand { void* view; uint32_t seq; uint32_t ord; };
    std::vector<Cand> cands;
    for (const auto& d : g_drawn) {
        if (!d.view || !d.interactive || now - d.at > 350) continue;
        if (!IsValidMenuMovie(d.view)) continue;
        cands.push_back({ d.view, d.frameSeq, d.drawOrder });
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.seq != b.seq) return a.seq > b.seq;
        return a.ord > b.ord;
    });
    std::vector<void*> out;
    for (const auto& c : cands) out.push_back(c.view);
    if (!out.empty()) return out;
    // Fallback: scan GGFxEngine active movies array from top to bottom
    uint8_t* eng = *(uint8_t**)kGFxEngine;
    if (!eng) return out;
    uint8_t** movies = *(uint8_t***)(eng + kEngineMovies);
    int n = *(int*)(eng + kEngineMovies + 4);
    for (int i = std::min(n, 64) - 1; movies && i >= 0; --i) {
        if (!movies[i]) continue;
        uint8_t* obj = *(uint8_t**)(movies[i] + kMovieObject);
        const wchar_t* on = obj ? NameOf(*(unsigned*)(obj + 4)) : nullptr;
        if (!IsInteractiveMenuName(on)) continue;
        void* v = *(void**)(movies[i] + kMovieView);
        if (IsValidMenuMovie(v)) out.push_back(v);
    }
    return out;
}

void* FindTargetMenuView()
{
    auto views = FindDrawnMenuViews();
    return views.empty() ? nullptr : views[0];
}

double MovieNumber(void* view, const char* path)
{
    GFxValue v = {};
    if (CallGet(view, path, &v) && (v.type & 0xF) == 3) return v.n;
    return 0.0;
}

bool NotifyMenuMouse(void* view, float u, float v, bool pressed, float wheelDelta, bool resetCursor,
                     float* outStageX = nullptr, float* outStageY = nullptr, bool* outHover = nullptr)
{
    if (outHover) *outHover = false;
    __try {
        void** vt = *(void***)view;
        if ((uintptr_t)vt[kVtNotifyMouseState / 4] != kAddrNotifyMouseState) return false;
        if ((uintptr_t)vt[kVtSetMouseCursorCount / 4] != kAddrSetMouseCursorCount ||
            (uintptr_t)vt[kVtGetMouseCursorCount / 4] != kAddrGetMouseCursorCount)
            return false;
        auto notify = (NotifyMouseStateFn)vt[kVtNotifyMouseState / 4];
        auto setCount = (SetMouseCursorCountFn)vt[kVtSetMouseCursorCount / 4];
        auto getCount = (GetMouseCursorCountFn)vt[kVtGetMouseCursorCount / 4];
        const int* vp = (const int*)((const char*)view + kOffGViewport);
        const float* xf = (const float*)((const char*)view + kOffStageXform);
        if (!(xf[0] > 0.0f && xf[1] > 0.0f)) return false;
        if (!g_menuMouse.loggedVp) {
            g_menuMouse.loggedVp = true;
            Log("gfx: menu view %p (%ls) GViewport buf=%dx%d rect=(%d,%d %dx%d) stageXform=(%.3f,%.3f %.1f,%.1f) HandleEvent=%p Notify=%p HitTest=%p",
                view, ViewName(view), vp[0], vp[1], vp[2], vp[3], vp[4], vp[5], xf[0], xf[1], xf[2], xf[3],
                vt[kVtHandleEvent / 4], vt[kVtNotifyMouseState / 4], vt[kVtHitTest / 4]);
        }
        if (!getCount(view) && !resetCursor) {
            setCount(view, 1);
            g_menuMouse.cursorEnabledHere = true;
        }
        float x = -1.0f, y = -1.0f;
        if (u >= 0.0f && v >= 0.0f) {
            if (vp[0] > 0 && vp[0] <= 16384 && vp[1] > 0 && vp[1] <= 16384) {
                x = u * (float)vp[0] - (float)vp[2];
                y = v * (float)vp[1] - (float)vp[3];
            } else {
                const float w = (float)MovieNumber(view, "Stage.width");
                const float h = (float)MovieNumber(view, "Stage.height");
                if (w <= 0.0f || h <= 0.0f) return false;
                x = (u * w - xf[2]) / xf[0];
                y = (v * h - xf[3]) / xf[1];
            }
        }
        g_menuMouse.lastU = u;
        g_menuMouse.lastV = v;
        g_menuMouse.lastVpX = x;
        g_menuMouse.lastVpY = y;
        g_menuMouse.lastStageX = x >= 0.0f ? (x * xf[0] + xf[2]) : -1.0f;
        g_menuMouse.lastStageY = y >= 0.0f ? (y * xf[1] + xf[3]) : -1.0f;
        if (outStageX) *outStageX = g_menuMouse.lastStageX;
        if (outStageY) *outStageY = g_menuMouse.lastStageY;
        if (getCount(view)) {
            const bool prevPressed = g_menuMouse.pressed;
            const bool haveHandleEv = ((uintptr_t)vt[kVtHandleEvent / 4] == kAddrHandleEvent);
            auto handleEv = haveHandleEv ? (HandleEventFn)vt[kVtHandleEvent / 4] : nullptr;
            notify(view, x, y, pressed ? 1u : 0u, 0u);
            if (x >= 0.0f && y >= 0.0f) {
                if (handleEv) {
                    // Explicit Scaleform 3.x GFxMouseEvent dispatch so CLIK/AS2 onRollOver/onPress/onRelease fire reliably
                    GFxMouseEvent mv = { 1u /* MouseMove */, 0u, x, y, 0.0f, 0u, 0u };
                    handleEv(view, &mv);
                    if (pressed != prevPressed) {
                        GFxMouseEvent bt = { pressed ? 2u /* MouseDown */ : 3u /* MouseUp */, 0u, x, y, 0.0f, 0u, 0u };
                        handleEv(view, &bt);
                    }
                    if (fabsf(wheelDelta) > 0.01f) {
                        GFxMouseEvent wh = { 4u /* MouseWheel */, 0u, x, y, wheelDelta, 0u, 0u };
                        handleEv(view, &wh);
                    }
                }
                if (outHover && (uintptr_t)vt[kVtHitTest / 4] == kAddrHitTest) {
                    auto hitTest = (HitTestFn)vt[kVtHitTest / 4];
                    // testType 2 = HitTest_ButtonEvents (interactive buttons only, avoids triggering on static background)
                    *outHover = hitTest(view, x, y, 2);
                    g_menuMouse.lastHover = *outHover;
                }
            } else if (handleEv && prevPressed && !pressed) {
                GFxMouseEvent up = { 3u /* MouseUp */, 0u, g_menuMouse.lastVpX, g_menuMouse.lastVpY, 0.0f, 0u, 0u };
                handleEv(view, &up);
            }
        }
        if (resetCursor && g_menuMouse.cursorEnabledHere) setCount(view, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void MenuMouseTick(const std::vector<MenuPointerSample>& samples)
{
    if (samples.empty() && !g_menuMouse.view) return;
    bool anyActive = false;
    for (const auto& s : samples) if (s.active) { anyActive = true; break; }
    const bool menuActive = !CameraInGameplay() || anyActive;
    std::vector<void*> views = menuActive ? FindDrawnMenuViews() : std::vector<void*>{};
    void* topView = views.empty() ? nullptr : views[0];
    if (!menuActive || views.empty()) {
        if (g_menuMouse.view && IsViewRecentlyDrawn(g_menuMouse.view, 150) && IsValidMenuMovie(g_menuMouse.view)) {
            if (g_menuMouse.pressed) NotifyMenuMouse(g_menuMouse.view, -1.0f, -1.0f, true, 0.0f, false);
            NotifyMenuMouse(g_menuMouse.view, -1.0f, -1.0f, false, 0.0f, true);
        }
        g_menuMouse = {};
        g_gfxMenuHover = false;
        return;
    }
    if (!g_menuMouse.view) g_menuMouse.view = topView;
    if (samples.empty()) return;

    const DWORD now = GetTickCount();
    for (const auto& sample : samples) {
        if (now - sample.at > 500) continue;
        if (!sample.active) {
            for (void* vw : views) {
                if (g_menuMouse.pressed) NotifyMenuMouse(vw, -1.0f, -1.0f, true, 0.0f, false);
                NotifyMenuMouse(vw, -1.0f, -1.0f, false, 0.0f, false);
            }
            g_menuMouse.pressed = false;
            g_gfxMenuHover = false;
            continue;
        }
        const bool inside = sample.u >= 0.0f && sample.v >= 0.0f;
        float u = inside ? sample.u : -1.0f;
        float v = inside ? sample.v : -1.0f;
        if (!g_menuMouse.hasOpenUv) {
            g_menuMouse.hasOpenUv = true;
            if (!inside) {
                g_menuMouse.movedSinceOpen = true;
            } else {
                g_menuMouse.openU = u;
                g_menuMouse.openV = v;
            }
        }
        if (!g_menuMouse.movedSinceOpen && inside) {
            const float du = u - g_menuMouse.openU;
            const float dv = v - g_menuMouse.openV;
            if (du * du + dv * dv > 0.008f * 0.008f || sample.pressed || fabsf(sample.wheel) > 0.01f)
                g_menuMouse.movedSinceOpen = true;
            else
                continue;
        }
        const bool pressed = inside && sample.pressed;
        if (pressed && !g_menuMouse.pressed) {
            g_menuMouse.pressU = u;
            g_menuMouse.pressV = v;
            g_menuMouse.pressAt = now;
        } else if (pressed && g_menuMouse.pressed && (now - g_menuMouse.pressAt < 90)) {
            float du = u - g_menuMouse.pressU, dv = v - g_menuMouse.pressV;
            if (du * du + dv * dv < 0.018f * 0.018f) {
                u = g_menuMouse.pressU;
                v = g_menuMouse.pressV;
            }
        }
        // Dispatch across stacked menu GFxMovies (topmost first). In WFC an overlay GFxMovie (ord=2)
        // is often drawn over the main interactive menu GFxMovie (ord=1); if a topmost movie hits a real
        // button (HitTest_ButtonEvents), it consumes the click so popups do not click through.
        float hitStageX = -1.0f, hitStageY = -1.0f;
        bool anyHover = false, anyOk = false;
        void* hitView = views[0];
        bool consumed = false;
        const bool modalOnTop = (views.size() >= 3);
        for (void* vw : views) {
            if (consumed) {
                NotifyMenuMouse(vw, -1.0f, -1.0f, false, 0.0f, false);
                continue;
            }
            if (!inside && g_menuMouse.pressed) NotifyMenuMouse(vw, u, v, true, 0.0f, false);
            float sx = -1.0f, sy = -1.0f;
            bool hov = false;
            if (NotifyMenuMouse(vw, u, v, pressed, sample.wheel, false, &sx, &sy, &hov)) {
                anyOk = true;
                if (hov) {
                    anyHover = true;
                    hitView = vw;
                    hitStageX = sx;
                    hitStageY = sy;
                    consumed = true;
                } else if (hitStageX < 0.0f) {
                    hitView = vw;
                    hitStageX = sx;
                    hitStageY = sy;
                }
            }
            if (modalOnTop && vw == views[1]) consumed = true;
        }
        if (anyOk) {
            g_menuMouse.view = hitView;
            g_gfxMenuHover = anyHover;
            if (pressed && !CameraInGameplay()) NetMarkVoluntaryLeave(5000);
            if (g_menuMouse.pressed != pressed)
                Log("gfx: menu ray %s at stage %.1f %.1f (uv %.3f %.3f hover=%d view=%p %ls of %u)",
                    pressed ? "press" : "release", hitStageX, hitStageY, u, v, anyHover ? 1 : 0,
                    hitView, ViewName(hitView), (unsigned)views.size());
            g_menuMouse.pressed = pressed;
        }
    }
}

void __fastcall HookDisplay(void* view, void* edx)
{
    RecordDrawnView(view);
    if (!HudSplitActive()) {
        if (g_cfg.hitHaptics && CameraPlayerView() && GetCurrentThreadId() == GameThreadId()) {
            void* hud = FindView(L"Hud_GFX");
            if (view == hud && FindClips(view)) {
                std::vector<std::string> paths;
                int next = NextHighestDepth(view, g_crossGroup);
                for (int d = std::max(0, next - 32); d < next; d++) {
                    std::string p = ClipAtDepth(view, g_crossGroup, d);
                    if (!p.empty()) paths.push_back(std::move(p));
                }
                CheckHitMarks(view, paths);
            }
        }
        g_origDisplay(view, edx);
        return;
    }
    void* hud = FindView(L"Hud_GFX");
    if (view != hud || GetCurrentThreadId() != GameThreadId() || !FindClips(view)) {
        if (g_traceFrames > 0)
            Log("trace: Display of %ls view %p (HUD %p), thread %lu", ViewName(view), view, hud, GetCurrentThreadId());
        const wchar_t* vn = ViewName(view);
        bool isSubMovie = g_cfg.subtitleLayer && vn && (wcsstr(vn, L"Sub") || wcsstr(vn, L"sub"));
        HudSetLayer(isSubMovie ? kHudSubtitles : kHudPanel, true);
        g_origDisplay(view, edx);
        D3D9Flush();
        HudSetLayer(g_cfg.subtitleLayer ? kHudSubtitles : kHudEyes);
        return;
    }
    bool orig[kClips], cur[kClips];
    for (int i = 0; i < kClips; i++) {
        GFxValue v = {};
        if (!CallGet(view, g_visPath[i].c_str(), &v) || (v.type & 0xF) != 2) {   // (the movie changed)
            g_clipsView = nullptr;
            g_hitView = nullptr;
            g_seenHitClips.clear();
            HudSetLayer(kHudPanel, true);
            g_origDisplay(view, edx);
            D3D9Flush();
            HudSetLayer(kHudEyes);
            return;
        }
        orig[i] = cur[i] = v.b;
    }
    std::vector<std::string> attached;   // "<clip>._visible" of the crosshair group's visible clips attached at run time
    std::vector<std::string> attachedPaths;
    int next = NextHighestDepth(view, g_crossGroup);
    for (int d = std::max(0, next - 32); d < next; d++) {   // (they remove themselves: a few at most)
        std::string p = ClipAtDepth(view, g_crossGroup, d);
        if (!p.empty()) {
            attachedPaths.push_back(p);
            GFxValue v = {};
            if (CallGet(view, (p + "._visible").c_str(), &v) && (v.type & 0xF) == 2 && v.b)
                attached.push_back(p + "._visible");
        }
    }
    if (g_cfg.hitHaptics && CameraPlayerView()) CheckHitMarks(view, attachedPaths);
    auto showAttached = [&](bool on) {
        for (auto& p : attached) {
            GFxValue v = {};
            v.type = 2;
            v.b = on;
            CallSet(view, p.c_str(), &v);
        }
    };
    auto setVisible = [&](int i, bool on) {
        if (cur[i] == on) return;
        GFxValue v = {};
        v.type = 2;
        v.b = on;
        CallSet(view, g_visPath[i].c_str(), &v);
        cur[i] = on;
    };
    // draws the movie into a layer with these parts hidden (the others as the game has them)
    auto pass = [&](int layer, const std::vector<int>& hidden) {
        bool hide[kClips] = {};
        for (int i : hidden) hide[i] = true;
        for (int i = 0; i < kClips; i++) setVisible(i, orig[i] && !hide[i]);
        HudSetLayer(layer, true);
        g_origDisplay(view, edx);
        D3D9Flush();   // (dgVoodoo holds the last draw back until the next one: let it land in this layer)
    };
    const bool player = CameraPlayerView();
    const bool minimal = g_cfg.hudMinimal && player;
    const bool eyes = g_cfg.hudMarkersInEyes && player;
    const bool isMp = EngineIsMultiplayer((uintptr_t)CameraFirstPersonPawn()) ||
                      EngineIsMultiplayer((uintptr_t)GamePlayerController()) || NetIsHostingServer();
    static bool s_loggedMpHud = false;
    static void* s_loggedMpView = nullptr;
    if (view != s_loggedMpView || (isMp && !s_loggedMpHud)) {
        s_loggedMpView = view;
        s_loggedMpHud = isMp;
        Log("gfx: HUD minimal=%d isMp=%d (hidden corner/topCenter=%d)", minimal ? 1 : 0, isMp ? 1 : 0, (minimal && !isMp) ? 1 : 0);
    }
    if (eyes) pass(kHudEyes, { cIncap, cHud });
    std::vector<int> panelHidden = { cZoom, cIncDamage, cFeedback, cCross };
    if (eyes || minimal) panelHidden.push_back(cMarkers);
    if (minimal) {
        for (int i : { cIncap, cMidCenter2, cMidCenter3, cAmmoWarn, cLeftOfCross, cAboveCross })
            panelHidden.push_back(i);
        if (!isMp) {
            for (int i : { cBottomLeft, cBottomRight, cTopCenter, cMidLeft, cMidRight, cBottomCenter })
                panelHidden.push_back(i);
        }
    }
    if (minimal && !g_cfg.hudPrompts)
        for (int i : { cHint1, cHint2, cHint3 }) panelHidden.push_back(i);
    showAttached(false);
    pass(kHudPanel, panelHidden);
    showAttached(true);
    if (g_cfg.reticleStyle == 1)
        pass(kHudReticle, { cMarkers, cIncap, cZoom, cTopLeft, cBottomLeft, cTopRight, cBottomRight, cTopCenter, cMidLeft, cMidRight,
                            cBottomCenter, cMidCenter2, cMidCenter3, cHint1, cHint2, cHint3, cAmmoWarn, cLeftOfCross, cAboveCross });
    for (int i = 0; i < kClips; i++) setVisible(i, orig[i]);
    // Post-HUD Canvas draws (UE3 FSubtitleManager::DisplaySubtitles) land on kHudSubtitles when enabled
    // so subtitles scale cleanly onto the HUD without altering kHudPanel itself.
    HudSetLayer(g_cfg.subtitleLayer ? kHudSubtitles : kHudEyes);
}

}  // namespace

void GfxProbe() { CloseHandle(CreateThread(nullptr, 0, ProbeThread, nullptr, 0, nullptr)); }

void GfxQueue(const char* line)
{
    std::lock_guard<std::mutex> g(g_lock);
    g_queue.push_back(line);
}

void GfxNextFrame()
{
    g_gfxFrameSeq.fetch_add(1, std::memory_order_relaxed);
    g_gfxDrawOrder = 0;
}

bool GfxMenuPointerHover()
{
    return g_gfxMenuHover.load(std::memory_order_relaxed);
}

void GfxMenuPointer(float uFull, float vFull, bool pressed, float wheelDelta, bool active)
{
    static float lastU = -1.0f, lastV = -1.0f;
    static bool wasPressed = false, wasActive = false;
    bool wheelNow = fabsf(wheelDelta) > 0.01f;
    if (active == wasActive && pressed == wasPressed && !wheelNow &&
        fabsf(uFull - lastU) <= 0.0003f && fabsf(vFull - lastV) <= 0.0003f)
        return;
    std::lock_guard<std::mutex> lock(g_lock);
    const MenuPointerSample sample = { uFull, vFull, pressed, wheelDelta, active, GetTickCount() };
    if (pressed == wasPressed && active == wasActive && !wheelNow &&
        !g_menuPointer.empty() && g_menuPointer.back().pressed == pressed &&
        g_menuPointer.back().active == active && fabsf(g_menuPointer.back().wheel) <= 0.01f)
        g_menuPointer.back() = sample;
    else
        g_menuPointer.push_back(sample);
    if (g_menuPointer.size() > 32) g_menuPointer.erase(g_menuPointer.begin(), g_menuPointer.begin() + 16);
    lastU = uFull; lastV = vFull; wasPressed = pressed; wasActive = active;
}

void GfxLogMovies()
{
    uint8_t* eng = *(uint8_t**)kGFxEngine;
    if (!eng) { Log("gfx: GGFxEngine is null"); return; }
    uint8_t** movies = *(uint8_t***)(eng + kEngineMovies);
    int n = *(int*)(eng + kEngineMovies + 4);
    Log("gfx: %d movie(s) in GGFxEngine, %u drawn tracked:", n, (unsigned)g_drawn.size());
    for (int i = 0; movies && i < n && i < 64; i++) {
        if (!movies[i]) continue;
        uint8_t* obj = *(uint8_t**)(movies[i] + kMovieObject);
        const wchar_t* on = obj ? NameOf(*(unsigned*)(obj + 4)) : L"?";
        void* v = *(void**)(movies[i] + kMovieView);
        bool valid = IsValidMenuMovie(v);
        Log("gfx:   [%d] %ls obj=%p view=%p validMenu=%d", i, on ? on : L"?", obj, v, valid ? 1 : 0);
    }
    const DWORD now = GetTickCount();
    for (const auto& d : g_drawn)
        Log("gfx:   drawn %ls view=%p seq=%u ord=%u age=%lums inter=%d",
            d.name, d.view, d.frameSeq, d.drawOrder, now - d.at, d.interactive ? 1 : 0);
}

static bool SafeHitTest(void* view, float x, float y, int testType)
{
    __try {
        void** vt = *(void***)view;
        if ((uintptr_t)vt[kVtHitTest / 4] == kAddrHitTest && x >= 0.0f) {
            auto ht = (HitTestFn)vt[kVtHitTest / 4];
            return ht(view, x, y, testType);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

void GfxLogCursorCheck()
{
    auto views = FindDrawnMenuViews();
    if (views.empty()) {
        Log("gfx: cursorcheck: no active menu view");
        return;
    }
    for (void* view : views) {
        const double xm = MovieNumber(view, "_root._xmouse");
        const double ym = MovieNumber(view, "_root._ymouse");
        const float* xf = (const float*)((const char*)view + kOffStageXform);
        bool hitBtn = SafeHitTest(view, g_menuMouse.lastVpX, g_menuMouse.lastVpY, 2);
        bool hitShape = SafeHitTest(view, g_menuMouse.lastVpX, g_menuMouse.lastVpY, 3);
        Log("gfx: cursorcheck view=%p (%ls) uv=(%.4f,%.4f) vp=(%.1f,%.1f) xform=(%.3f,%.3f,%.1f,%.1f) stage=(%.1f,%.1f) _xmouse=(%.1f,%.1f) hitBtn=%d hitShape=%d",
            view, ViewName(view), g_menuMouse.lastU, g_menuMouse.lastV, g_menuMouse.lastVpX, g_menuMouse.lastVpY,
            xf[0], xf[1], xf[2], xf[3], g_menuMouse.lastStageX, g_menuMouse.lastStageY, xm, ym, hitBtn ? 1 : 0, hitShape ? 1 : 0);
    }
}

void GfxLogCursorCheck();
void GfxLogMovies();

std::string g_pendingClientTravel;
std::string g_pendingServerTravel;
bool g_pendingDestroyerPreload = false;

void DrainTravelQueue()
{
    std::string ct, st;
    bool preDest = false;
    {
        std::lock_guard<std::mutex> g(g_lock);
        ct.swap(g_pendingClientTravel);
        st.swap(g_pendingServerTravel);
        preDest = g_pendingDestroyerPreload;
        g_pendingDestroyerPreload = false;
    }
    if (ct.empty() && st.empty() && !preDest) return;
    if (preDest && EngineReady()) {
        bool decOk = EngineDestroyerLoaded(false) || EnginePreloadDestroyer(false, true);
        bool autOk = EngineDestroyerLoaded(true)  || EnginePreloadDestroyer(true, true);
        Log("gfx: preloaded Destroyer assets before travel (dec=%d aut=%d)", decOk ? 1 : 0, autOk ? 1 : 0);
    }
    if (ct.empty() && st.empty()) return;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    if (!pc) {
        // Fallback: find any live PlayerController instance (e.g. in main menu before first gameplay frame)
        uintptr_t pcCls = FindObject("Engine.PlayerController", FindObject("Class"));
        uint32_t cnt = ObjCount();
        for (uint32_t i = 0; pcCls && i < cnt; ++i) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsA(o, pcCls)) continue;
            char nm[64] = "";
            if (ObjName(o, nm, sizeof nm) && strncmp(nm, "Default__", 9) != 0) { pc = o; break; }
        }
    }
    if (!pc) {
        Log("gfx: travel deferred (no PlayerController yet)");
        std::lock_guard<std::mutex> g(g_lock);
        if (!ct.empty() && g_pendingClientTravel.empty()) g_pendingClientTravel = ct;
        if (!st.empty() && g_pendingServerTravel.empty()) g_pendingServerTravel = st;
        return;
    }
    if (!st.empty()) {
        if (!EngineServerTravel(pc, st.c_str())) EngineClientTravel(pc, st.c_str());
    }
    if (!ct.empty()) {
        if (!EngineClientTravel(pc, ct.c_str())) EngineSwitchLevel(pc, ct.c_str());
    }
}

void GfxQueueClientTravel(const char* url)
{
    if (!url || !*url) return;
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingClientTravel = url;
}

void GfxQueueServerTravel(const char* url)
{
    if (!url || !*url) return;
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingServerTravel = url;
}

void GfxQueueDestroyerPreload()
{
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingDestroyerPreload = true;
}

bool GfxOverlayMenuActive()
{
    return g_overlayMenuActive.load(std::memory_order_relaxed);
}

// ---- Dynamic context-aware VR Texture2D button icon patcher (UI_GFxGamepadButtons_p.*, UI_GFxButtonIcons_p.*) ----
static bool ContainsCstrCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    const size_t nl = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t j = 0;
        while (j < nl && p[j] && tolower((unsigned char)p[j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nl) return true;
    }
    return false;
}

struct CachedVRIconTex {
    uintptr_t tex;
    int w, h;
    VRBtnSlot slot;
    VRIconKind lastKind;
    VRHardwareInput lastHw;
    VRControllerType lastCtrl;
    int lastEn;
    bool patched;
    char path[128];
    std::vector<uint32_t> origRgba;
};
static CachedVRIconTex g_iconCache[96] = {};
static int g_iconCacheN = 0;
static int g_lastIconState = -1;
static int g_lastIconEnglish = -1;
static std::atomic<bool> g_forceIconRefresh{ false };

static int PackIconStateKey(VRIconProfile prof)
{
    return (int)prof | ((g_cfg.gripUse ? 1 : 0) << 4) | ((g_cfg.gripAbilities ? 1 : 0) << 5) |
           ((g_cfg.vrEnabled && g_cfg.vrControllers && g_cfg.buttonHints) ? (1 << 6) : 0) |
           ((int)VRActiveController() << 8);
}

static bool WriteCachedIcon(CachedVRIconTex& c, VRIconProfile prof, bool enableVR, bool en, bool logIt)
{
    if (!c.tex || c.slot == kSlotNone) return false;
    if (!enableVR) {
        if (!c.patched || c.origRgba.empty()) return false;
        bool restored = GameTextureWriteRGBA(c.tex, c.origRgba.data(), c.w, c.h);
        if (restored) {
            c.patched = false;
            c.lastKind = kVRIcoNone;
            c.lastHw = kHwNone;
            c.lastCtrl = kCtrlAuto;
        }
        return restored;
    }
    const VRControllerType ctrl = VRActiveController();
    const VRIconSpec sp = vrprompt::SpecForSlot(c.slot, prof, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0, en, ctrl);
    if (!g_forceIconRefresh.load(std::memory_order_relaxed) && c.patched &&
        c.lastKind == sp.kind && c.lastHw == sp.hw && c.lastCtrl == ctrl && c.lastEn == (en ? 1 : 0))
        return false;
    const KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(sp.hw, ctrl);
    std::vector<uint32_t> badge;
    if (!vricon::RenderKenneyVRIconRGBA(c.w, c.h, gid, sp.kind, sp.handTag, badge)) return false;
    bool wrote = GameTextureWriteRGBA(c.tex, badge.data(), c.w, c.h);
    if (wrote) {
        c.patched = true;
        c.lastKind = sp.kind;
        c.lastHw = sp.hw;
        c.lastCtrl = ctrl;
        c.lastEn = en ? 1 : 0;
    }
    if (logIt)
        Log("gfx: VR icon patched %s (%dx%d, ctrl=%s, hw=%d, gid=%d, prof=%d) -> %s",
            c.path, c.w, c.h, VRControllerTypeName(ctrl), (int)sp.hw, (int)gid, (int)prof, wrote ? "ok" : "FAIL");
    return wrote;
}

static void PatchButtonIconTextures()
{
    const bool enableVR = (g_cfg.vrEnabled && g_cfg.vrControllers && g_cfg.buttonHints);
    static bool s_initialDone = false;
    static bool s_scanning = false;
    static uint32_t s_cursor = 0;
    static DWORD lastScanAt = 0;
    static uint32_t lastObjCount = 0;
    static uintptr_t s_texClass = 0;
    static DWORD s_texTryAt = 0;
    static int s_unmatchedLogs = 0;

    if (!enableVR && g_iconCacheN == 0) return;

    const DWORD now = GetTickCount();
    const uint32_t n = ObjCount();
    if (!n) return;
    if (!s_texClass) {
        if (s_texTryAt && now - s_texTryAt < 5000) return;
        s_texTryAt = now ? now : 1;
        s_texClass = FindObject("Engine.Texture2D");
        if (!s_texClass) return;
    }

    if (g_iconCacheN > 0) {
        bool anyDead = false;
        for (int i = 0; i < g_iconCacheN; i++) {
            if (!IsLiveObject(g_iconCache[i].tex) || ObjClass(g_iconCache[i].tex) != s_texClass) {
                anyDead = true;
                break;
            }
        }
        if (anyDead) {
            g_iconCacheN = 0;
            s_initialDone = false;
            s_scanning = false;
            g_lastIconState = -1;
        }
    }

    if (GameAnyMoviePlaying() || (!CameraInGameplay() && n < 5000)) return;

    const VRIconProfile curProf = vrprompt::ActiveVRIconProfile();
    const int curState = PackIconStateKey(curProf);
    const bool curEn = g_cfg.english != 0;

    if (g_iconCacheN > 0 && (g_forceIconRefresh.load(std::memory_order_relaxed) || curState != g_lastIconState || (curEn ? 1 : 0) != g_lastIconEnglish)) {
        int swapped = 0;
        for (int i = 0; i < g_iconCacheN; i++) {
            if (!IsLiveObject(g_iconCache[i].tex) || ObjClass(g_iconCache[i].tex) != s_texClass) continue;
            if (WriteCachedIcon(g_iconCache[i], curProf, enableVR, curEn, false)) swapped++;
        }
        g_lastIconState = curState;
        g_lastIconEnglish = curEn ? 1 : 0;
        g_forceIconRefresh.store(false, std::memory_order_relaxed);
        if (swapped > 0)
            Log("gfx: VR icons %s %d/%d textures (prof=%d, en=%d)", enableVR ? "updated" : "restored", swapped, g_iconCacheN, (int)curProf, curEn ? 1 : 0);
    }

    if (!enableVR) return;

    if (!s_scanning) {
        if (s_initialDone && g_iconCacheN >= 16 && IsLiveObject(g_iconCache[0].tex) && ObjClass(g_iconCache[0].tex) == s_texClass) return;
        const uint32_t diff = n > lastObjCount ? (n - lastObjCount) : (lastObjCount - n);
        if (s_initialDone) {
            if (diff <= 5000 || (now - lastScanAt < 15000)) return;
        } else {
            if (lastScanAt && (now - lastScanAt < 2500)) return;
        }
        lastScanAt = now;
        lastObjCount = n;
        s_cursor = 0;
        s_scanning = true;
    }

    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const LONGLONG budget = (freq.QuadPart * 8) / 10000;   // <= 0.8 ms per tick

    std::vector<uint32_t> px;
    static uintptr_t objs[512];
    static uint16_t cids[512];
    static uint16_t s_texCid = 0xFFFF;
    if (s_texCid < 0x2000 && ClassById(s_texCid) != s_texClass) s_texCid = 0xFFFF;

    while (s_cursor < n) {
        const uint32_t got = ObjRun(s_cursor, std::min(512u, n - s_cursor), objs, cids);
        if (!got) { s_cursor = n; break; }
        for (uint32_t k = 0; k < got; k++) {
            const uintptr_t o = objs[k];
            if (!o) continue;
            if (s_texCid != 0xFFFF) {
                if (cids[k] != s_texCid) continue;
            } else {
                if (ClassById(cids[k]) != s_texClass) continue;
                s_texCid = cids[k];
            }
            bool already = false;
            for (int j = 0; j < g_iconCacheN; j++) if (g_iconCache[j].tex == o) { already = true; break; }
            if (already) continue;
            char nm[96] = {};
            if (!ObjName(o, nm, sizeof nm)) continue;
            if (!ContainsCstrCI(nm, "Gamepad") && !ContainsCstrCI(nm, "Xbox") && !ContainsCstrCI(nm, "Button") &&
                !ContainsCstrCI(nm, "FaceButton") && !ContainsCstrCI(nm, "DPad"))
                continue;
            char path[256] = {};
            ObjPath(o, path, sizeof path);
            if (!ContainsCstrCI(path, "ButtonIcons") && !ContainsCstrCI(path, "GFxButton") &&
                !ContainsCstrCI(path, "GFxGamepadButtons") &&
                !(ContainsCstrCI(path, "UI_") && (ContainsCstrCI(path, "Gamepad") || ContainsCstrCI(path, "Xbox"))))
                continue;
            VRBtnSlot slot = vrprompt::SlotForTexturePath(path);
            if (slot == kSlotNone) {
                if (s_unmatchedLogs < 24) {
                    s_unmatchedLogs++;
                    Log("gfx: unmatched button texture path: %s", path);
                }
                continue;
            }
            int w = 0, h = 0;
            if (!GameTexturePixels(o, px, w, h)) continue;
            if (g_iconCacheN < (int)(sizeof g_iconCache / sizeof g_iconCache[0])) {
                CachedVRIconTex& c = g_iconCache[g_iconCacheN++];
                c.tex = o;
                c.w = w;
                c.h = h;
                c.slot = slot;
                c.lastKind = kVRIcoNone;
                c.lastEn = -1;
                c.patched = false;
                c.origRgba.swap(px);
                _snprintf_s(c.path, _TRUNCATE, "%s", path);
                WriteCachedIcon(c, curProf, true, curEn, true);
            }
        }
        s_cursor += got;
        QueryPerformanceCounter(&t1);
        if (t1.QuadPart - t0.QuadPart >= budget) return;
    }
    s_scanning = false;
    s_initialDone = true;
    g_lastIconState = curState;
    g_lastIconEnglish = curEn ? 1 : 0;
    Log("gfx: VR button texture scan complete (%d cached icons)", g_iconCacheN);
}

void GfxRefreshIcons()
{
    g_forceIconRefresh.store(true, std::memory_order_relaxed);
}

static bool WriteIconContactSheetBmp(const char* outPath, VRControllerType ctrl, VRIconProfile prof)
{
    const int cols = 6, rows = 3, cell = 72, ico = 64, pad = 4;
    const int W = cols * cell, H = rows * cell;
    std::vector<uint8_t> bgr((size_t)W * H * 3, 0);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            size_t idx = ((size_t)y * W + x) * 3;
            bool border = ((x % cell) == 0 || (y % cell) == 0);
            bgr[idx + 0] = border ? 48 : 26;
            bgr[idx + 1] = border ? 38 : 20;
            bgr[idx + 2] = border ? 32 : 16;
        }
    }
    for (int s = 0; s < 18; s++) {
        VRIconSpec sp = vrprompt::SpecForSlot((VRBtnSlot)s, prof, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0, g_cfg.english != 0, ctrl);
        KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(sp.hw, ctrl);
        std::vector<uint32_t> px;
        if (!vricon::RenderKenneyVRIconRGBA(ico, ico, gid, sp.kind, sp.handTag, px)) continue;
        int ox = (s % cols) * cell + pad;
        int oy = (s / cols) * cell + pad;
        for (int y = 0; y < ico; y++) {
            for (int x = 0; x < ico; x++) {
                uint32_t c = px[(size_t)y * ico + x];
                uint8_t r = (uint8_t)(c & 0xFF);
                uint8_t g = (uint8_t)((c >> 8) & 0xFF);
                uint8_t b = (uint8_t)((c >> 16) & 0xFF);
                uint8_t a = (uint8_t)((c >> 24) & 0xFF);
                if (!a) continue;
                size_t idx = ((size_t)(oy + y) * W + (ox + x)) * 3;
                float fa = a * (1.0f / 255.0f);
                bgr[idx + 0] = (uint8_t)(b * fa + bgr[idx + 0] * (1.0f - fa));
                bgr[idx + 1] = (uint8_t)(g * fa + bgr[idx + 1] * (1.0f - fa));
                bgr[idx + 2] = (uint8_t)(r * fa + bgr[idx + 2] * (1.0f - fa));
            }
        }
    }
    FILE* f = fopen(outPath, "wb");
    if (!f) return false;
    const uint32_t rowStride = (W * 3 + 3) & ~3u;
    const uint32_t imgBytes = rowStride * H;
    BITMAPFILEHEADER bfh = {};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;
    BITMAPINFOHEADER bih = {};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = W;
    bih.biHeight = -H;
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imgBytes;
    fwrite(&bfh, sizeof(bfh), 1, f);
    fwrite(&bih, sizeof(bih), 1, f);
    std::vector<uint8_t> rowBuf(rowStride, 0);
    for (int y = 0; y < H; y++) {
        memcpy(rowBuf.data(), &bgr[(size_t)y * W * 3], (size_t)W * 3);
        fwrite(rowBuf.data(), 1, rowStride, f);
    }
    fclose(f);
    return true;
}

void GfxIconsCommand(const char* arg)
{
    while (arg && *arg == ' ') arg++;
    if (!arg || !*arg) {
        Log("gfx: gfxicons cached=%d prof=%d ctrl=%s (detected=%s) buttonHints=%d en=%d", g_iconCacheN,
            (int)vrprompt::ActiveVRIconProfile(), VRControllerTypeName(VRActiveController()),
            VRControllerTypeName(VRDetectedController()), g_cfg.buttonHints, g_cfg.english);
        return;
    }
    if (!strncmp(arg, "refresh", 7)) {
        GfxRefreshIcons();
        Log("gfx: gfxicons refresh queued");
    } else if (!strncmp(arg, "list", 4)) {
        Log("gfx: gfxicons ctrl=%s cached=%d", VRControllerTypeName(VRActiveController()), g_iconCacheN);
        for (int i = 0; i < g_iconCacheN; i++)
            Log("gfx:  [%d] %s (%dx%d slot=%d patched=%d)", i, g_iconCache[i].path,
                g_iconCache[i].w, g_iconCache[i].h, (int)g_iconCache[i].slot, g_iconCache[i].patched ? 1 : 0);
    } else if (!strncmp(arg, "ctrl", 4)) {
        const char* p = arg + 4;
        while (*p == ' ') p++;
        int c = -1;
        if (!_stricmp(p, "auto")) c = kCtrlAuto;
        else if (!_stricmp(p, "quest") || !_stricmp(p, "touch")) c = kCtrlQuest;
        else if (!_stricmp(p, "index")) c = kCtrlIndex;
        else if (!_stricmp(p, "psvr2") || !_stricmp(p, "ps")) c = kCtrlPSVR2;
        else if (!_stricmp(p, "pico") || !_stricmp(p, "frame")) c = kCtrlPico;
        else if (!_stricmp(p, "wmr") || !_stricmp(p, "vive")) c = kCtrlWMR;
        if (c >= 0) {
            VRSetControllerOverride(c);
            Log("gfx: gfxicons ctrl -> %s (active=%s)", p, VRControllerTypeName(VRActiveController()));
        } else {
            Log("gfx: gfxicons ctrl usage: auto|quest|index|psvr2|pico|wmr");
        }
    } else if (!strncmp(arg, "banner", 6)) {
        const char* p = arg + 6;
        while (*p == ' ') p++;
        if (!_stricmp(p, "off") || !*p) {
            VRForceControlBanner(-1);
            Log("gfx: gfxicons banner -> normal");
        } else {
            int k = atoi(p);
            VRForceControlBanner(k);
            Log("gfx: gfxicons banner -> forced %d", k);
        }
    } else if (!strncmp(arg, "sheet", 5)) {
        const char* p = arg + 5;
        while (*p == ' ') p++;
        std::string path = (*p) ? std::string(p) : std::string("BinariesVR\\vr_icons_sheet.bmp");
        bool ok = WriteIconContactSheetBmp(path.c_str(), VRActiveController(), vrprompt::ActiveVRIconProfile());
        Log("gfx: gfxicons sheet %s (%s) -> %s", path.c_str(), VRControllerTypeName(VRActiveController()), ok ? "ok" : "FAIL");
    }
}

void GfxTick()
{
    {
        const DWORD now = GetTickCount();
        bool hudFresh = false;
        int freshInter = 0;
        for (const auto& d : g_drawn) {
            if (!d.view || now - d.at > 180u) continue;
            if (!_wcsicmp(d.name, L"Hud_GFX")) hudFresh = true;
            else if (d.interactive && IsValidMenuMovie(d.view)) ++freshInter;
        }
        g_overlayMenuActive.store(!hudFresh && freshInter >= 2, std::memory_order_relaxed);
    }
    std::vector<std::string> q;
    std::vector<MenuPointerSample> ptr;
    {
        std::lock_guard<std::mutex> g(g_lock);
        q.swap(g_queue);
        ptr.swap(g_menuPointer);
    }
    for (auto& l : q) Run(l);
    MenuMouseTick(ptr);
    DrainTravelQueue();
    VRUpdateGameIcons();
    NativeUiSettingsTick();
    PatchButtonIconTextures();
}

void GfxInstall()
{
    bool ok = MH_CreateHook((void*)kDisplay, (void*)HookDisplay, (void**)&g_origDisplay) == MH_OK &&
              MH_EnableHook((void*)kDisplay) == MH_OK;
    Log("gfx: HUD movie layers %s", ok ? "installed" : "FAILED");
}
