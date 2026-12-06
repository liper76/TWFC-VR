// 1:1 Cybertronian (WFC) Server Browser, Quick Host & Mod Manager overlay.
// Matches Transformers: War for Cybertron's native Scaleform aesthetic pixel-for-pixel.
#include "common.h"
#include "net.h"
#include "netui.h"
#include "sdk.h"
#include "serverbrowser.h"
#include "vricons.h"
#include "vrprompts.h"
#include <algorithm>
#include <atomic>
#include <ctype.h>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <string>
#include <vector>

bool NativeUiIsJoinPending(std::wstring& whoOut, bool& failedOut);
void NativeUiBeginJoinWatch(const std::wstring& who);

namespace {

constexpr int W = kServerBrowserW; // 1280
constexpr int H = kServerBrowserH; // 720

// Core 1:1 WFC layout frame matching PartyLobby_GFX / GameLobby_GFX
constexpr int kFrameX0   = 186;
constexpr int kFrameX1   = 1158;
constexpr int kHdrRailY0 = 128;
constexpr int kHdrRailY1 = 144;
constexpr int kPageY0    = 156;
constexpr int kPageY1    = 186;
constexpr int kColY0     = 196;
constexpr int kColY1     = 224;
constexpr int kRowY0     = 230;
constexpr int kRowH      = 33;
constexpr int kVisRows   = 8;
constexpr int kListY1    = kRowY0 + kRowH * kVisRows; // 494
constexpr int kTableX0   = kFrameX0;
constexpr int kTableX1   = 1138;
constexpr int kScrollX0  = 1144;
constexpr int kScrollX1  = 1158;
constexpr int kDetY0     = 502;
constexpr int kDetY1     = 582;
constexpr int kFootRailY = 592;
constexpr int kFootBtnY0 = 610;
constexpr int kFootBtnY1 = 644;

// Table column boundaries (6 columns inside [kTableX0..kTableX1])
constexpr int kColX[7] = { 186, 256, 566, 742, 962, 1054, 1138 };

// Quick Host (Page 1) layout matching HostSettings_GFX
constexpr int kHostRowX0 = 208;
constexpr int kHostRowX1 = 656;
constexpr int kHostFullX0 = 186;
constexpr int kHostFullX1 = 678;
constexpr int kHostRowY0 = 210;
constexpr int kHostRowH  = 33;
constexpr int kHostRowStep = 36;
constexpr int kHostRowsCount = 7;

struct RectI {
    int x0, y0, x1, y1;
    bool Hit(int x, int y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
    int W() const { return x1 - x0; }
    int H() const { return y1 - y0; }
};

enum HitKind {
    kHitNone = 0,
    kHitTcpPill,
    kHitPage0, kHitPage1, kHitPage2,
    kHitTab0, kHitTab1, kHitTab2, kHitTab3,
    kHitModeFilter,
    kHitCol0, kHitCol1, kHitCol2, kHitCol3, kHitCol4, kHitCol5,
    kHitRow,
    kHitScroll,
    kHitIpBox,
    kHitBtnSaveIp,
    kHitBtnJoinIp,
    // Page 1: Host Match
    kHitHostRow0, kHitHostRow1, kHitHostRow2, kHitHostRow3, kHitHostRow4, kHitHostRow5, kHitHostRow6,
    kHitHostLaunch,
    kHitHostClassic,
    // Page 2: Mods & SDK
    kHitModRow,
    kHitModCharCycle,
    kHitModUseHost,
    kHitModReload,
    // Footer rail buttons
    kHitBtnRefresh,
    kHitBtnJumpHost,
    kHitBtnJumpMods,
    kHitBtnPrimary,
    kHitBtnBack,
};

enum PendingActKind {
    kActNone = 0,
    kActRefresh,
    kActConnectId,
    kActDirectJoin,
    kActSaveIp,
    kActToggleTcp,
    kActCancelJoin,
    kActHostLaunch,
    kActHostClassic,
    kActSdkReload,
};

struct PendingAct {
    PendingActKind kind = kActNone;
    std::string arg;
    std::wstring who;
    int modeIdx = 0;
    int mapIdx = 0;
    NetHostOptions hostOpts{};
};

struct DisplayRow {
    NetServerEntry srv;
    std::wstring hostW;
    std::wstring modeW;
    std::wstring mapW;
    bool missingMap = false;
    bool isCustomSdk = false;
    int modeGroup = 0; // 1=Esc, 2=Coop, 3=PvP, 4=Boss
};

struct ModListItem {
    enum Kind { kModPack = 0, kMapItem, kModeItem, kCharItem, kXxxItem } kind = kModPack;
    std::string id;
    std::string modId;
    std::string tag;
    std::wstring titleW;
    std::wstring typeW;
    std::wstring metaW;
    std::wstring descW;
    bool valid = true;
};

std::mutex g_mu;
std::atomic<bool> g_open{ false };
std::atomic<bool> g_demo{ false };
std::atomic<bool> g_closeReq{ false };
std::atomic<bool> g_hostMenuReq{ false };
std::atomic<bool> g_hoverAny{ false };

// Post-close guard to stop B / ESC from bleeding into PartyLobby -> TnQuitMessageBox
std::atomic<DWORD> g_postCloseUntil{ 0 };
std::atomic<bool>  g_waitReleaseB{ false };
std::atomic<bool>  g_waitReleaseEsc{ false };

// Shared state under g_mu
int g_page = 0;         // 0=Servers, 1=Host Match, 2=Mods & SDK
int g_tab = 0;          // 0=All, 1=Steam, 2=LAN, 3=Saved
int g_modeFilter = 0;   // 0=All, 1=Esc, 2=Co-op, 3=PvP, 4=Destroyer
int g_sortCol = 4;      // 0=Src, 1=Name, 2=Mode, 3=Map, 4=Players, 5=Ping
bool g_sortAsc = false;
int g_selIdx = 0;
std::string g_selId;
int g_scroll = 0;
bool g_ipFocused = false;
std::string g_ipText;
bool g_ipInited = false;

// Quick Host (Page 1) state
int g_hostSelRow = 0;
int g_hostMode = 0;
int g_hostMap = 0;
int g_hostMaxPlayers = 0; // 0 = mode default
int g_hostTimeIdx = 2;    // 0=Default, 1=5, 2=10, 3=15, 4=20, 5=30
int g_hostPtsIdx = 2;     // 0=Default, 1=25, 2=40, 3=50, 4=75, 5=100
int g_hostAccess = 0;     // 0=All, 1=LAN+IP, 2=IP only
int g_hostBossFaction = 0;
bool g_hostInited = false;

// Mods (Page 2) state
int g_modSelIdx = 0;
int g_modScroll = 0;

// Pointer state
bool g_ptrActive = false;
bool g_drawCursor = false;
int g_ptrX = -1, g_ptrY = -1;
bool g_ptrDown = false;
bool g_scrollDragging = false;
HitKind g_hoverKind = kHitNone;
int g_hoverRow = -1;
int g_hoverHalfDir = 0; // -1 left '<', +1 right '>'
int g_lastClickRow = -1;
DWORD g_lastClickTick = 0;
DWORD g_autoRefreshAt = 0;
uint64_t g_renderHash = 0;
POINT g_lastOsCursor = { -99999, -99999 };

std::atomic<float> g_vpU0{ 0.0f }, g_vpV0{ 0.0f }, g_vpU1{ 1.0f }, g_vpV1{ 1.0f };
std::vector<PendingAct> g_acts;

WORD g_prevButtons = 0;
int g_prevStickY = 0, g_prevStickX = 0;
DWORD g_repNextY = 0, g_repNextX = 0;

std::wstring Utf8ToW(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring ClipW(const std::wstring& s, size_t n)
{
    if (s.size() <= n) return s;
    return n <= 3 ? s.substr(0, n) : s.substr(0, n - 3) + L"...";
}

std::wstring StripParens(const std::wstring& s)
{
    if (s.empty() || s.back() != L')') return s;
    size_t p = s.rfind(L" (");
    return (p == std::wstring::npos || p == 0) ? s : s.substr(0, p);
}

void ArmPostCloseGuard()
{
    DWORD until = GetTickCount() + 450u;
    if (!until) until = 1;
    g_postCloseUntil.store(until, std::memory_order_relaxed);
    g_waitReleaseB.store(true, std::memory_order_relaxed);
    g_waitReleaseEsc.store(true, std::memory_order_relaxed);
}

void RequestCloseBrowser(bool openClassicHost = false)
{
    ArmPostCloseGuard();
    if (openClassicHost) g_hostMenuReq.store(true, std::memory_order_relaxed);
    else if (!g_demo.load(std::memory_order_relaxed)) g_closeReq.store(true, std::memory_order_relaxed);
    g_demo.store(false, std::memory_order_relaxed);
    g_open.store(false, std::memory_order_relaxed);
}

int ClassifyModeGroup(const std::string& tag)
{
    if (!_stricmp(tag.c_str(), "SV") || !_stricmp(tag.c_str(), "ESC")) return 1;
    if (!_stricmp(tag.c_str(), "CP") || !_stricmp(tag.c_str(), "CCP")) return 2;
    if (!_stricmp(tag.c_str(), "DEST") || !_stricmp(tag.c_str(), "BOSS")) return 4;
    if (!tag.empty()) return 3;
    return 0;
}

std::wstring FormatModeShort(const std::string& tag, bool en)
{
    if (tag.empty()) return en ? L"Unknown" : L"\x041D\x0435\x0438\x0437\x0432.";
    const SdkSnapshot sdk = SdkGetSnapshot();
    for (const auto& cm : sdk.modes) {
        if (!_stricmp(cm.tag.c_str(), tag.c_str()) || !_stricmp(cm.id.c_str(), tag.c_str()))
            return Utf8ToW((!en && !cm.nameRu.empty()) ? cm.nameRu : cm.name);
    }
    int idx = NetUiModeByTag(tag.c_str());
    if (idx >= 0) return StripParens(NetModeLabel(idx, en));
    return Utf8ToW(tag);
}

std::wstring FormatMapShort(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en)
{
    if (mapPkg.empty() || mapPkg == "?") {
        if (!fallbackAddr.empty()) return Utf8ToW(fallbackAddr);
        return L"---";
    }
    const SdkSnapshot sdk = SdkGetSnapshot();
    for (const auto& mp : sdk.maps) {
        if (!_stricmp(mp.id.c_str(), mapPkg.c_str()))
            return Utf8ToW((!en && !mp.nameRu.empty()) ? mp.nameRu : mp.name);
    }
    int midx = NetUiModeByTag(modeTag.c_str());
    if (midx >= 0) {
        int mc = NetUiMapCount(midx);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(midx, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(midx, i, en));
        }
    }
    for (int m = 0; m < NetModeCount(); m++) {
        int mc = NetUiMapCount(m);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(m, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(m, i, en));
        }
    }
    return Utf8ToW(mapPkg);
}

bool HasCustomOrNativeMap(const std::string& mapPkg)
{
    if (mapPkg.empty() || mapPkg == "?") return true;
    const SdkSnapshot sdk = SdkGetSnapshot();
    for (const auto& mp : sdk.maps) {
        if (!_stricmp(mp.id.c_str(), mapPkg.c_str())) return mp.valid;
    }
    return NetHasMapPackage(mapPkg.c_str());
}

void EnsureIpInitLocked()
{
    if (g_ipInited) return;
    g_ipInited = true;
    g_ipText = g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777";
}

void EnsureHostInitLocked()
{
    if (g_hostInited) return;
    g_hostInited = true;
    NetUiState st = NetGetUiState();
    NetHostOptions ho = NetGetHostOptions();
    g_hostMode = std::max(0, st.selMode);
    g_hostMap = std::max(0, st.selMap);
    g_hostMaxPlayers = ho.maxPlayers;
    g_hostAccess = ho.access;
    g_hostBossFaction = ho.bossFaction;
}

NetUiState GetEffectiveState()
{
    if (!g_demo.load(std::memory_order_relaxed)) return NetGetUiState();
    NetUiState st = NetGetUiState();
    st.servers.clear();
    st.countSteam = 3;
    st.countLan = 2;
    st.countSaved = 1;
    auto add = [&](int src, const char* id, const char* name, const char* mode, const char* map,
                   const char* addr, int cur, int mx, int ping, bool online, bool self) {
        NetServerEntry e;
        e.source = (NetServerSource)src; e.id = id; e.name = name; e.mode = mode; e.map = map; e.address = addr;
        e.players = cur; e.maxPlayers = mx; e.pingMs = ping; e.online = online; e.isLocalSelf = self;
        st.servers.push_back(std::move(e));
    };
    add(kSrvSteam, "steam:1001", "Cybertron Escalation EU", "SV",   "MP_ESC_BrokenHope_Base_m", "", 3, 4, 28, true, false);
    add(kSrvSteam, "steam:1002", "Destroyer Boss Arena #1", "DEST", "MP_TDM_Array_m",           "", 7, 10, 44, true, false);
    add(kSrvLan,   "lan:192.168.1.42:7777", "Local LAN Co-op", "CP", "C01_00_m", "192.168.1.42:7777", 2, 3, 4, true, true);
    add(kSrvSteam, "steam:1003", "Iacon TDM 24/7 [RU/EN]", "TDM",  "MP_TDM_Debris_m",          "", 10, 10, 92, true, false);
    add(kSrvLan,   "lan:192.168.1.55:7777", "Conquest Cybertron", "DOM", "MP_TDM_Molten_m", "192.168.1.55:7777", 4, 10, 12, true, false);
    add(kSrvSaved, "saved:95.216.10.5:7777", "Dedicated EU Mirror", "CTF", "MP_Custom_Missing_m", "95.216.10.5:7777", 0, 10, 165, true, false);
    if (st.steamName.empty()) st.steamName = "OptimusVR";
    return st;
}

std::vector<DisplayRow> BuildFilteredSortedRows(const NetUiState& st, bool en, int tab, int modeFilter, int sortCol, bool sortAsc, int outCounts[4])
{
    outCounts[0] = outCounts[1] = outCounts[2] = outCounts[3] = 0;
    std::vector<DisplayRow> out;
    const bool demo = g_demo.load(std::memory_order_relaxed);
    for (const NetServerEntry& s : st.servers) {
        int mg = ClassifyModeGroup(s.mode);
        if (modeFilter != 0 && mg != modeFilter) continue;
        outCounts[0]++;
        if (s.source == kSrvSteam) outCounts[1]++;
        else if (s.source == kSrvLan) outCounts[2]++;
        else if (s.source == kSrvSaved) outCounts[3]++;

        if (tab == 1 && s.source != kSrvSteam) continue;
        if (tab == 2 && s.source != kSrvLan) continue;
        if (tab == 3 && s.source != kSrvSaved) continue;

        DisplayRow r;
        r.srv = s;
        r.modeGroup = mg;
        r.hostW = Utf8ToW(s.name.empty() ? s.address : s.name);
        r.modeW = FormatModeShort(s.mode, en);
        r.mapW = FormatMapShort(s.mode, s.map, s.address, en);
        r.missingMap = demo ? (s.map == "MP_Custom_Missing_m") : !HasCustomOrNativeMap(s.map);
        out.push_back(std::move(r));
    }

    auto cmp = [&](const DisplayRow& a, const DisplayRow& b) -> bool {
        int d = 0;
        switch (sortCol) {
        case 0: d = a.srv.source - b.srv.source; break;
        case 1: d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str()); break;
        case 2: d = _wcsicmp(a.modeW.c_str(), b.modeW.c_str()); break;
        case 3: d = _wcsicmp(a.mapW.c_str(), b.mapW.c_str()); break;
        case 4:
            if (a.srv.online != b.srv.online) d = a.srv.online ? 1 : -1;
            else d = a.srv.players - b.srv.players;
            break;
        case 5: {
            int pa = !a.srv.online ? 99999 : (a.srv.pingMs < 0 ? 900 : a.srv.pingMs);
            int pb = !b.srv.online ? 99999 : (b.srv.pingMs < 0 ? 900 : b.srv.pingMs);
            d = pa - pb;
            break;
        }
        }
        if (d == 0) d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str());
        return sortAsc ? (d < 0) : (d > 0);
    };
    std::sort(out.begin(), out.end(), cmp);
    return out;
}

std::vector<ModListItem> BuildModItems(const SdkSnapshot& sdk, bool en)
{
    std::vector<ModListItem> out;
    for (const auto& m : sdk.mods) {
        ModListItem it;
        it.kind = ModListItem::kModPack;
        it.id = m.id;
        it.modId = m.id;
        it.titleW = Utf8ToW((!en && !m.nameRu.empty()) ? m.nameRu : m.name);
        it.typeW = en ? L"MOD" : L"\x041C\x041E\x0414";
        wchar_t b[128];
        swprintf_s(b, L"v%S \x00B7 %d/%d/%d", m.version.empty() ? "1.0" : m.version.c_str(), m.mapCount, m.modeCount, m.charCount);
        it.metaW = b;
        it.descW = Utf8ToW(m.description);
        it.valid = m.valid;
        out.push_back(std::move(it));
    }
    for (const auto& mp : sdk.maps) {
        ModListItem it;
        it.kind = ModListItem::kMapItem;
        it.id = mp.id;
        it.modId = mp.modId;
        it.titleW = Utf8ToW((!en && !mp.nameRu.empty()) ? mp.nameRu : mp.name);
        it.typeW = en ? L"MAP" : L"\x041A\x0410\x0420\x0422\x0410";
        wchar_t b[96];
        swprintf_s(b, L"%d mesh / %d col", mp.submeshCount, mp.colliderCount);
        it.metaW = b;
        it.descW = Utf8ToW("Donor: " + mp.donorPkg);
        it.valid = mp.valid;
        out.push_back(std::move(it));
    }
    for (const auto& md : sdk.modes) {
        ModListItem it;
        it.kind = ModListItem::kModeItem;
        it.id = md.id;
        it.modId = md.modId;
        it.tag = md.tag;
        it.titleW = Utf8ToW((!en && !md.nameRu.empty()) ? md.nameRu : md.name);
        it.typeW = en ? L"MODE" : L"\x0420\x0415\x0416\x0418\x041C";
        it.metaW = Utf8ToW(md.tag + " (" + md.baseRule + ")");
        it.descW = Utf8ToW((!en && !md.descRu.empty()) ? md.descRu : md.desc);
        it.valid = md.valid;
        out.push_back(std::move(it));
    }
    for (const auto& ch : sdk.chars) {
        ModListItem it;
        it.kind = ModListItem::kCharItem;
        it.id = ch.id;
        it.modId = ch.modId;
        it.titleW = Utf8ToW((!en && !ch.nameRu.empty()) ? ch.nameRu : ch.name);
        it.typeW = en ? L"CHAR" : L"\x041F\x0415\x0420\x0421.";
        it.metaW = Utf8ToW(ch.baseChassis);
        it.descW = Utf8ToW(ch.primaryWeapon + (ch.attachmentWfcb.empty() ? "" : " + Blender 3D"));
        it.valid = ch.valid;
        out.push_back(std::move(it));
    }
    for (const auto& xx : sdk.xxxMaps) {
        ModListItem it;
        it.kind = ModListItem::kXxxItem;
        it.id = xx;
        it.titleW = Utf8ToW(xx);
        it.typeW = L".XXX";
        it.metaW = en ? L"Cooked Map" : L"\x041F\x0430\x043A\x0435\x0442 .xxx";
        it.descW = en ? L"Custom Unreal cooked map package" : L"\x041F\x043E\x043B\x044C\x0437\x043E\x0432\x0430\x0442\x0435\x043B\x044C\x0441\x043A\x0438\x0439 \x043F\x0430\x043A\x0435\x0442 \x043A\x0430\x0440\x0442\x044B";
        it.valid = true;
        out.push_back(std::move(it));
    }
    return out;
}

// Hitbox Geometry
RectI RcTcpPill()     { return { 1010, 88, 1158, 118 }; }
RectI RcPage(int i)   { static constexpr int xs[4] = { 186, 316, 486, 636 }; return { xs[i], kPageY0, xs[i + 1] - 8, kPageY1 }; }
RectI RcTab(int i)    { static constexpr int xs[5] = { 646, 730, 830, 912, 1006 }; return { xs[i], kPageY0, xs[i + 1] - 4, kPageY1 }; }
RectI RcModeFilter()  { return { 1014, kPageY0, 1158, kPageY1 }; }
RectI RcCol(int c)    { return { kColX[c], kColY0, kColX[c + 1], kColY1 }; }
RectI RcScroll()      { return { kScrollX0 - 4, kRowY0, kScrollX1 + 4, kListY1 }; }
RectI RcIpBox()       { return { 744, 536, 972, 570 }; }
RectI RcBtnSaveIp()   { return { 980, 536, 1064, 570 }; }
RectI RcBtnJoinIp()   { return { 1072, 536, 1156, 570 }; }

RectI RcHostRow(int r)  { return { kHostFullX0, kHostRowY0 + r * kHostRowStep, kHostFullX1, kHostRowY0 + r * kHostRowStep + kHostRowH }; }
RectI RcHostLaunch()    { return { kHostFullX0, 482, kHostFullX1, 518 }; }
RectI RcHostClassic()   { return { kHostFullX0, 528, kHostFullX1, 562 }; }

RectI RcModListArea()   { return { 186, 230, 678, 560 }; }
RectI RcModCharCycle()  { return { 704, 424, 1152, 460 }; }
RectI RcModUseHost()    { return { 704, 474, 924, 512 }; }
RectI RcModReload()     { return { 932, 474, 1152, 512 }; }

RectI RcBtnRefresh()    { return { 186, kFootBtnY0, 356, kFootBtnY1 }; }
RectI RcBtnJumpHost()   { return { 366, kFootBtnY0, 544, kFootBtnY1 }; }
RectI RcBtnJumpMods()   { return { 554, kFootBtnY0, 720, kFootBtnY1 }; }
RectI RcBtnPrimary()    { return { 730, kFootBtnY0, 992, kFootBtnY1 }; }
RectI RcBtnBack()       { return { 1002, kFootBtnY0, 1158, kFootBtnY1 }; }

HitKind HitTest(int x, int y, int page, int rowCount, int scroll, int modCount, int modScroll, int& outRow, int& outHalfDir)
{
    outRow = -1;
    outHalfDir = 0;
    if (x < 0 || y < 0 || x >= W || y >= H) return kHitNone;
    if (RcTcpPill().Hit(x, y)) return kHitTcpPill;
    if (RcPage(0).Hit(x, y)) return kHitPage0;
    if (RcPage(1).Hit(x, y)) return kHitPage1;
    if (RcPage(2).Hit(x, y)) return kHitPage2;

    if (RcBtnRefresh().Hit(x, y)) return kHitBtnRefresh;
    if (RcBtnJumpHost().Hit(x, y)) return kHitBtnJumpHost;
    if (RcBtnJumpMods().Hit(x, y)) return kHitBtnJumpMods;
    if (RcBtnPrimary().Hit(x, y)) return kHitBtnPrimary;
    if (RcBtnBack().Hit(x, y)) return kHitBtnBack;

    if (page == 0) {
        for (int i = 0; i < 4; i++) if (RcTab(i).Hit(x, y)) return (HitKind)(kHitTab0 + i);
        if (RcModeFilter().Hit(x, y)) return kHitModeFilter;
        for (int i = 0; i < 6; i++) if (RcCol(i).Hit(x, y)) return (HitKind)(kHitCol0 + i);
        if (RcScroll().Hit(x, y)) return kHitScroll;
        if (x >= kTableX0 && x < kTableX1 && y >= kRowY0 && y < kListY1) {
            int r = scroll + (y - kRowY0) / kRowH;
            if (r >= 0 && r < rowCount) { outRow = r; return kHitRow; }
            return kHitNone;
        }
        if (RcIpBox().Hit(x, y)) return kHitIpBox;
        if (RcBtnSaveIp().Hit(x, y)) return kHitBtnSaveIp;
        if (RcBtnJoinIp().Hit(x, y)) return kHitBtnJoinIp;
    } else if (page == 1) {
        for (int r = 0; r < kHostRowsCount; r++) {
            RectI rc = RcHostRow(r);
            if (rc.Hit(x, y)) {
                outRow = r;
                outHalfDir = (x < (rc.x0 + rc.x1) / 2) ? -1 : 1;
                return (HitKind)(kHitHostRow0 + r);
            }
        }
        if (RcHostLaunch().Hit(x, y)) return kHitHostLaunch;
        if (RcHostClassic().Hit(x, y)) return kHitHostClassic;
    } else if (page == 2) {
        RectI ml = RcModListArea();
        if (ml.Hit(x, y)) {
            int r = modScroll + (y - ml.y0) / kRowH;
            if (r >= 0 && r < modCount) { outRow = r; return kHitModRow; }
        }
        if (RcModCharCycle().Hit(x, y)) return kHitModCharCycle;
        if (RcModUseHost().Hit(x, y)) return kHitModUseHost;
        if (RcModReload().Hit(x, y)) return kHitModReload;
    }
    return kHitNone;
}

void ClampSelectionLocked(const std::vector<DisplayRow>& rows)
{
    if (rows.empty()) { g_selIdx = -1; g_scroll = 0; return; }
    if (!g_selId.empty()) {
        for (int i = 0; i < (int)rows.size(); i++) {
            if (rows[i].srv.id == g_selId) { g_selIdx = i; break; }
        }
    }
    if (g_selIdx < 0) g_selIdx = 0;
    if (g_selIdx >= (int)rows.size()) g_selIdx = (int)rows.size() - 1;
    g_selId = rows[g_selIdx].srv.id;
    int maxScroll = std::max(0, (int)rows.size() - kVisRows);
    g_scroll = std::max(0, std::min(maxScroll, g_scroll));
}

void EnsureSelVisibleLocked(int totalRows)
{
    if (g_selIdx < 0) return;
    if (g_selIdx < g_scroll) g_scroll = g_selIdx;
    else if (g_selIdx >= g_scroll + kVisRows) g_scroll = g_selIdx - kVisRows + 1;
    int maxScroll = std::max(0, totalRows - kVisRows);
    g_scroll = std::max(0, std::min(maxScroll, g_scroll));
}

void QueueConnectSelectedLocked(const std::vector<DisplayRow>& rows)
{
    if (g_selIdx < 0 || g_selIdx >= (int)rows.size()) return;
    const DisplayRow& r = rows[g_selIdx];
    if (r.missingMap) { VRSound(kSndBeep); return; }
    VRSound(kSndTake);
    g_acts.push_back({ kActConnectId, r.srv.id, r.hostW });
}

static constexpr int kTimeOpts[6] = { 0, 5, 10, 15, 20, 30 };
static constexpr int kPtsOpts[6]  = { 0, 25, 40, 50, 75, 100 };

void StepHostRowLocked(int row, int dir)
{
    EnsureHostInitLocked();
    const int mc = std::max(1, NetModeCount());
    g_hostMode = ((g_hostMode % mc) + mc) % mc;
    const int mapCnt = std::max(1, NetUiMapCount(g_hostMode));
    g_hostMap = ((g_hostMap % mapCnt) + mapCnt) % mapCnt;

    switch (row) {
    case 0: {
        g_hostMode = (g_hostMode + (dir < 0 ? mc - 1 : 1)) % mc;
        int nm = std::max(1, NetUiMapCount(g_hostMode));
        g_hostMap = g_hostMap % nm;
        g_hostMaxPlayers = 0;
        break;
    }
    case 1:
        g_hostMap = (g_hostMap + (dir < 0 ? mapCnt - 1 : 1)) % mapCnt;
        break;
    case 2: {
        int lim = std::max(2, NetModeMaxPlayers(g_hostMode));
        int cur = (g_hostMaxPlayers > 0) ? g_hostMaxPlayers : lim;
        cur += (dir < 0 ? -1 : 1);
        if (cur < 2) cur = lim;
        if (cur > lim) cur = 2;
        g_hostMaxPlayers = (cur == lim) ? 0 : cur;
        break;
    }
    case 3:
        g_hostTimeIdx = (g_hostTimeIdx + (dir < 0 ? 5 : 1)) % 6;
        break;
    case 4:
        g_hostPtsIdx = (g_hostPtsIdx + (dir < 0 ? 5 : 1)) % 6;
        break;
    case 5:
        g_hostAccess = (g_hostAccess + (dir < 0 ? 2 : 1)) % 3;
        break;
    case 6:
        if (NetModeIsBoss(g_hostMode)) {
            g_hostBossFaction = (g_hostBossFaction + 1) % 2;
        } else {
            SdkSnapshot sdk = SdkGetSnapshot();
            if (!sdk.chars.empty()) {
                std::string cur = sdk.activeCharacterId;
                int idx = -1;
                for (int i = 0; i < (int)sdk.chars.size(); ++i)
                    if (sdk.chars[i].id == cur) { idx = i; break; }
                int nxt = (dir < 0)
                    ? ((idx <= -1) ? (int)sdk.chars.size() - 1 : idx - 1)
                    : ((idx + 1 >= (int)sdk.chars.size()) ? -1 : idx + 1);
                SdkSelectCharacter(nxt >= 0 ? sdk.chars[nxt].id : "");
            }
        }
        break;
    }
}

void QueueHostLaunchLocked()
{
    EnsureHostInitLocked();
    NetHostOptions o = NetGetHostOptions();
    o.maxPlayers = g_hostMaxPlayers;
    o.timeLimit = kTimeOpts[g_hostTimeIdx];
    o.pointsToWin = kPtsOpts[g_hostPtsIdx];
    o.access = g_hostAccess;
    o.bossFaction = g_hostBossFaction;
    PendingAct a;
    a.kind = kActHostLaunch;
    a.modeIdx = g_hostMode;
    a.mapIdx = g_hostMap;
    a.hostOpts = o;
    g_acts.push_back(a);
}

void HandleClickLocked(int x, int y, bool isDblClick)
{
    const NetUiState st = GetEffectiveState();
    const SdkSnapshot sdk = SdkGetSnapshot();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);
    auto modItems = BuildModItems(sdk, en);

    int row = -1, halfDir = 0;
    HitKind hk = HitTest(x, y, g_page, (int)rows.size(), g_scroll, (int)modItems.size(), g_modScroll, row, halfDir);
    g_ipFocused = (hk == kHitIpBox && g_page == 0);

    std::wstring jWho; bool jFail = false;
    const bool joining = NativeUiIsJoinPending(jWho, jFail) && !jFail;

    switch (hk) {
    case kHitTcpPill:
        VRSound(kSndBeep);
        g_acts.push_back({ kActToggleTcp, "", L"" });
        break;
    case kHitPage0: case kHitPage1: case kHitPage2:
        g_page = (int)(hk - kHitPage0);
        if (g_page == 1) EnsureHostInitLocked();
        VRSound(kSndBeep);
        break;
    case kHitTab0: case kHitTab1: case kHitTab2: case kHitTab3:
        g_tab = (int)(hk - kHitTab0);
        g_scroll = 0;
        VRSound(kSndBeep);
        break;
    case kHitModeFilter:
        g_modeFilter = (g_modeFilter + 1) % 5;
        g_scroll = 0;
        VRSound(kSndBeep);
        break;
    case kHitCol0: case kHitCol1: case kHitCol2: case kHitCol3: case kHitCol4: case kHitCol5: {
        int col = (int)(hk - kHitCol0);
        if (g_sortCol == col) g_sortAsc = !g_sortAsc;
        else { g_sortCol = col; g_sortAsc = (col != 4); }
        VRSound(kSndBeep);
        break;
    }
    case kHitRow: {
        DWORD now = GetTickCount();
        bool dbl = isDblClick || (row == g_lastClickRow && now - g_lastClickTick <= 420u);
        g_selIdx = row;
        g_selId = rows[row].srv.id;
        g_lastClickRow = row;
        g_lastClickTick = now;
        if (dbl) QueueConnectSelectedLocked(rows);
        else VRSound(kSndHover);
        break;
    }
    case kHitScroll: {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        if (maxScroll > 0) {
            float t = (float)(y - kRowY0) / (float)std::max(1, kListY1 - kRowY0);
            g_scroll = std::max(0, std::min(maxScroll, (int)roundf(t * maxScroll)));
            g_scrollDragging = true;
        }
        break;
    }
    case kHitIpBox:
        VRSound(kSndBeep);
        break;
    case kHitBtnSaveIp:
        EnsureIpInitLocked();
        if (!g_ipText.empty()) {
            VRSound(kSndTake);
            g_acts.push_back({ kActSaveIp, g_ipText, L"" });
        }
        break;
    case kHitBtnJoinIp:
        EnsureIpInitLocked();
        if (!g_ipText.empty()) {
            VRSound(kSndTake);
            g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) });
        }
        break;
    case kHitHostRow0: case kHitHostRow1: case kHitHostRow2: case kHitHostRow3:
    case kHitHostRow4: case kHitHostRow5: case kHitHostRow6:
        g_hostSelRow = (int)(hk - kHitHostRow0);
        StepHostRowLocked(g_hostSelRow, halfDir ? halfDir : 1);
        VRSound(kSndBeep);
        break;
    case kHitHostLaunch:
        VRSound(kSndTake);
        QueueHostLaunchLocked();
        break;
    case kHitHostClassic:
        VRSound(kSndTake);
        g_acts.push_back({ kActHostClassic, "", L"" });
        break;
    case kHitModRow:
        g_modSelIdx = row;
        VRSound(kSndHover);
        break;
    case kHitModCharCycle: {
        std::string cur = sdk.activeCharacterId;
        if (!sdk.chars.empty()) {
            int idx = -1;
            for (int i = 0; i < (int)sdk.chars.size(); ++i)
                if (sdk.chars[i].id == cur) { idx = i; break; }
            int nxt = (idx + 1 >= (int)sdk.chars.size()) ? -1 : idx + 1;
            SdkSelectCharacter(nxt >= 0 ? sdk.chars[nxt].id : "");
        }
        VRSound(kSndBeep);
        break;
    }
    case kHitModUseHost:
        EnsureHostInitLocked();
        if (g_modSelIdx >= 0 && g_modSelIdx < (int)modItems.size()) {
            const ModListItem& it = modItems[g_modSelIdx];
            if (it.kind == ModListItem::kCharItem) SdkSelectCharacter(it.id);
            else if (it.kind == ModListItem::kModeItem) {
                int m = NetUiModeByTag(it.tag.c_str());
                if (m >= 0) { g_hostMode = m; g_hostMap = 0; }
            } else if (it.kind == ModListItem::kMapItem || it.kind == ModListItem::kXxxItem) {
                for (int m = 0; m < NetModeCount(); ++m) {
                    for (int mp = 0; mp < NetUiMapCount(m); ++mp) {
                        if (!_stricmp(NetMapPackage(m, mp).c_str(), it.id.c_str())) {
                            g_hostMode = m; g_hostMap = mp; break;
                        }
                    }
                }
            }
        }
        g_page = 1;
        VRSound(kSndTake);
        break;
    case kHitModReload:
        VRSound(kSndBeep);
        g_acts.push_back({ kActSdkReload, "", L"" });
        break;
    case kHitBtnRefresh:
        VRSound(kSndBeep);
        if (g_page == 2) g_acts.push_back({ kActSdkReload, "", L"" });
        else g_acts.push_back({ kActRefresh, "", L"" });
        break;
    case kHitBtnJumpHost:
        g_page = (g_page == 1) ? 0 : 1;
        if (g_page == 1) EnsureHostInitLocked();
        VRSound(kSndBeep);
        break;
    case kHitBtnJumpMods:
        g_page = (g_page == 2) ? 0 : 2;
        VRSound(kSndBeep);
        break;
    case kHitBtnPrimary:
        if (g_page == 0) {
            if (joining) { VRSound(kSndBeep); g_acts.push_back({ kActCancelJoin, "", L"" }); }
            else QueueConnectSelectedLocked(rows);
        } else if (g_page == 1) {
            VRSound(kSndTake);
            QueueHostLaunchLocked();
        } else {
            EnsureHostInitLocked();
            g_page = 1;
            VRSound(kSndTake);
        }
        break;
    case kHitBtnBack:
        VRSound(kSndBeep);
        RequestCloseBrowser(false);
        break;
    default:
        break;
    }
}

// ---- Software premultiplied BGRA drawing primitives ----
inline uint32_t PackPremulBGRA(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (a == 255) return (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16) | 0xFF000000u;
    if (a == 0) return 0;
    uint32_t pr = ((uint32_t)r * a + 127) / 255;
    uint32_t pg = ((uint32_t)g * a + 127) / 255;
    uint32_t pb = ((uint32_t)b * a + 127) / 255;
    return pb | (pg << 8) | (pr << 16) | ((uint32_t)a << 24);
}

inline void BlendPx(uint32_t& dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa)
{
    if (sa == 0) return;
    if (sa == 255) { dst = PackPremulBGRA(sr, sg, sb, 255); return; }
    uint32_t pr = ((uint32_t)sr * sa + 127) / 255;
    uint32_t pg = ((uint32_t)sg * sa + 127) / 255;
    uint32_t pb = ((uint32_t)sb * sa + 127) / 255;
    uint32_t inv = 255 - sa;
    uint32_t db = dst & 0xFF, dg = (dst >> 8) & 0xFF, dr = (dst >> 16) & 0xFF, da = (dst >> 24) & 0xFF;
    uint32_t ob = std::min<uint32_t>(255, pb + (db * inv + 127) / 255);
    uint32_t og = std::min<uint32_t>(255, pg + (dg * inv + 127) / 255);
    uint32_t or_ = std::min<uint32_t>(255, pr + (dr * inv + 127) / 255);
    uint32_t oa = std::min<uint32_t>(255, sa + (da * inv + 127) / 255);
    dst = ob | (og << 8) | (or_ << 16) | (oa << 24);
}

void FillRectSolid(uint32_t* buf, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    for (int y = cy0; y < cy1; y++) {
        uint32_t* row = buf + (size_t)y * W;
        for (int x = cx0; x < cx1; x++) BlendPx(row[x], r, g, b, a);
    }
}

void FillRectGradV(uint32_t* buf, int x0, int y0, int x1, int y1,
                   uint8_t r0, uint8_t g0, uint8_t b0, uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int h = std::max(1, y1 - y0 - 1);
    for (int y = cy0; y < cy1; y++) {
        float t = (float)(y - y0) / (float)h;
        uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
        uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
        uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = cx0; x < cx1; x++) BlendPx(row[x], r, g, b, a);
    }
}

// Iconic WFC horizontal trapezoid: straight left edge at x0, bottom-right '/' diagonal cut by slant pixels.
void FillWfcTrapezoid(uint32_t* buf, int x0, int y0, int x1, int y1, int slant,
                      uint8_t rL, uint8_t gL, uint8_t bL, uint8_t rR, uint8_t gR, uint8_t bR, uint8_t a,
                      bool withBottomLine, uint8_t lr, uint8_t lg, uint8_t lb, uint8_t la)
{
    int cy0 = std::max(0, y0), cy1 = std::min(H, y1);
    int h = std::max(1, y1 - y0);
    float invW = 1.0f / (float)std::max(1, x1 - x0);
    for (int y = cy0; y < cy1; y++) {
        float yf = (float)(y - y0 + 0.5f) / (float)h;
        float rightF = (float)x1 - slant * yf;
        int rxEnd = std::min(W, (int)ceilf(rightF));
        int lxStart = std::max(0, x0);
        uint32_t* row = buf + (size_t)y * W;
        bool isBot = withBottomLine && (y == y1 - 1);
        for (int x = lxStart; x < rxEnd; x++) {
            float cov = 1.0f;
            if ((float)x + 1.0f > rightF) cov = std::max(0.0f, rightF - (float)x);
            if (cov <= 0.01f) continue;
            uint8_t ca = (uint8_t)std::min(255.0f, (isBot ? (float)la : (float)a) * cov);
            if (isBot) {
                BlendPx(row[x], lr, lg, lb, ca);
            } else {
                float u = (float)(x - x0) * invW;
                uint8_t r = (uint8_t)(rL + (rR - rL) * u);
                uint8_t g = (uint8_t)(gL + (gR - gL) * u);
                uint8_t b = (uint8_t)(bL + (bR - bL) * u);
                BlendPx(row[x], r, g, b, ca);
            }
        }
    }
}

void DrawWfcItemBar(uint32_t* buf, int x0, int y0, int x1, int y1, bool selected, bool hovered)
{
    int h = y1 - y0;
    int slant = std::min(12, std::max(6, h / 3));
    if (selected) {
        // Native WFC bright cream-white vertical left blade + warm amber-gold gradient
        FillRectSolid(buf, x0, y0, x0 + 6, y1, 255, 248, 234, 250);
        FillWfcTrapezoid(buf, x0 + 9, y0, x1, y1, slant,
                         255, 210, 88, 240, 114, 14, 248,
                         true, 255, 198, 96, 255);
    } else if (hovered) {
        FillRectSolid(buf, x0, y0, x0 + 4, y1, 130, 232, 255, 220);
        FillWfcTrapezoid(buf, x0 + 6, y0, x1, y1, slant,
                         24, 84, 108, 14, 54, 72, 224,
                         true, 118, 228, 255, 245);
    } else {
        FillWfcTrapezoid(buf, x0, y0, x1, y1, slant,
                         12, 46, 60, 8, 33, 45, 200,
                         true, 76, 188, 216, 210);
    }
}

void DrawWfcFlatButton(uint32_t* buf, const RectI& rc, bool hovered, bool primary, bool danger, bool disabled)
{
    uint8_t br = 30, bg = 78, bb = 98;
    if (disabled) {
        FillRectSolid(buf, rc.x0, rc.y0, rc.x1, rc.y1, 10, 24, 32, 195);
        br = 22; bg = 48; bb = 60;
    } else if (danger) {
        FillRectGradV(buf, rc.x0, rc.y0, rc.x1, rc.y1, hovered ? 168 : 132, 34, 28, 86, 18, 16, 235);
        br = 240; bg = 98; bb = 88;
    } else if (primary) {
        FillWfcTrapezoid(buf, rc.x0, rc.y0, rc.x1, rc.y1, 0,
                         hovered ? 255 : 248, hovered ? 216 : 196, hovered ? 104 : 78,
                         hovered ? 248 : 232, hovered ? 132 : 112, 16, 246,
                         false, 0, 0, 0, 0);
        br = 255; bg = 212; bb = 112;
    } else {
        FillRectGradV(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                      hovered ? 24 : 13, hovered ? 82 : 44, hovered ? 104 : 58,
                      hovered ? 18 : 9,  hovered ? 62 : 34, hovered ? 80 : 46, 226);
        if (hovered) { br = 110; bg = 226; bb = 252; }
    }
    FillRectSolid(buf, rc.x0, rc.y0, rc.x1, rc.y0 + 1, br, bg, bb, 180);
    FillRectSolid(buf, rc.x0, rc.y1 - 1, rc.x1, rc.y1, br, bg, bb, 180);
    FillRectSolid(buf, rc.x0, rc.y0, rc.x0 + 1, rc.y1, br, bg, bb, 180);
    FillRectSolid(buf, rc.x1 - 1, rc.y0, rc.x1, rc.y1, br, bg, bb, 180);
}

void DrawChevron(uint32_t* buf, int cx, int cy, bool rightDir, bool lit)
{
    uint8_t r = lit ? 150 : 66, g = lit ? 236 : 162, b = lit ? 255 : 190, a = lit ? 245 : 200;
    for (int dy = -8; dy <= 8; ++dy) {
        int span = (8 - abs(dy)) * 3 / 4;
        int x0 = rightDir ? (cx - 2) : (cx + 2 - span);
        int x1 = rightDir ? (cx - 2 + span) : (cx + 2);
        int py = cy + dy;
        if (py < 0 || py >= H) continue;
        for (int px = std::max(0, x0); px <= std::min(W - 1, x1); ++px)
            BlendPx(buf[(size_t)py * W + px], r, g, b, a);
    }
}

void DrawCybertronWatermark(uint32_t* buf, int cx, int cy, int rad)
{
    const float rOuter = (float)rad;
    const float rInner = rOuter * 0.72f;
    const int y0 = std::max(0, cy - rad - 4), y1 = std::min(H, cy + rad + 4);
    const int x0 = std::max(0, cx - rad - 4), x1 = std::min(W, cx + rad + 4);
    for (int y = y0; y < y1; y++) {
        float dy = (float)(y - cy);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = x0; x < x1; x++) {
            float dx = (float)(x - cx);
            float d = sqrtf(dx * dx + dy * dy);
            bool hit = false;
            // Outer split C-ring
            if (d <= rOuter && d >= rInner) {
                float ang = atan2f(dy, dx);
                if (fabsf(ang - 0.65f) > 0.20f && fabsf(ang + 2.45f) > 0.22f) hit = true;
            }
            // Angular High Moon / Cybertron core pillars
            if (!hit && fabsf(dy) < rInner * 0.78f && fabsf(dx) < rInner * 0.62f) {
                if (fabsf(dx) > rInner * 0.14f && fabsf(dx) < rInner * 0.50f) {
                    if (dx < 0 && dy < rInner * 0.28f && dy > -rInner * 0.62f - dx * 0.4f) hit = true;
                    if (dx > 0 && dy > -rInner * 0.35f && dy < rInner * 0.62f) hit = true;
                }
            }
            if (hit) BlendPx(row[x], 26, 76, 98, 52);
        }
    }
}

void DrawTextMasked(HDC dc, uint32_t* maskBits, uint32_t* dst, HFONT font, const wchar_t* txt,
                    int x0, int y0, int x1, int y1, UINT fmt, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
{
    if (!txt || !*txt || x1 <= x0 || y1 <= y0) return;
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    for (int y = cy0; y < cy1; y++)
        memset(maskBits + (size_t)y * W + cx0, 0, (size_t)(cx1 - cx0) * 4);
    HGDIOBJ of = SelectObject(dc, font);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rc = { x0, y0, x1, y1 };
    const UINT extra = (fmt & DT_WORDBREAK) ? DT_NOPREFIX : (DT_SINGLELINE | DT_NOPREFIX);
    DrawTextW(dc, txt, -1, &rc, fmt | extra);
    SelectObject(dc, of);
    GdiFlush();
    for (int y = cy0; y < cy1; y++) {
        const uint32_t* m = maskBits + (size_t)y * W;
        uint32_t* d = dst + (size_t)y * W;
        for (int x = cx0; x < cx1; x++) {
            uint32_t v = m[x];
            if (!(v & 0x00FFFFFF)) continue;
            uint32_t lum = (v & 0xFF);
            uint8_t ea = (uint8_t)((lum * a + 127) / 255);
            if (ea > 2) BlendPx(d[x], r, g, b, ea);
        }
    }
}

void DrawPingBars(uint32_t* buf, int x, int y, int pingMs, bool online)
{
    int bars = 0;
    uint8_t r = 110, g = 135, b = 155;
    if (!online) { bars = 0; }
    else if (pingMs < 0) { bars = 3; r = 64; g = 205; b = 248; }
    else if (pingMs < 60) { bars = 3; r = 74; g = 224; b = 128; }
    else if (pingMs < 140) { bars = 2; r = 246; g = 196; b = 64; }
    else { bars = 1; r = 244; g = 88; b = 80; }
    const int hs[3] = { 6, 10, 14 };
    for (int i = 0; i < 3; i++) {
        int bx = x + i * 5;
        int by0 = y + (14 - hs[i]);
        bool lit = i < bars;
        FillRectSolid(buf, bx, by0, bx + 3, y + 14, lit ? r : 24, lit ? g : 52, lit ? b : 66, lit ? 235 : 165);
    }
}

void DrawFlatCursor(uint32_t* buf, int cx, int cy, bool down, bool hover)
{
    if (cx < 0 || cy < 0 || cx >= W || cy >= H) return;
    static const char* kCur[20] = {
        "X...................",
        "XX..................",
        "X.X.................",
        "X..X................",
        "X...X...............",
        "X....X..............",
        "X.....X.............",
        "X......X............",
        "X.......X...........",
        "X........X..........",
        "X.........X.........",
        "X..........X........",
        "X......XXXXXX.......",
        "X...X..X............",
        "X..X.X..X...........",
        "X.X..X..X...........",
        "XX....X..X..........",
        "X.....X..X..........",
        ".......XXX..........",
        "....................",
    };
    const uint8_t cr = down ? 255 : (hover ? 255 : 232);
    const uint8_t cg = down ? 168 : (hover ? 222 : 248);
    const uint8_t cb = down ? 56  : (hover ? 120 : 255);
    for (int y = 0; y < 20; y++) {
        int py = cy + y; if (py < 0 || py >= H) continue;
        bool inside = false;
        for (int x = 0; x < 20; x++) {
            int px = cx + x; if (px < 0 || px >= W) continue;
            char c = kCur[y][x];
            if (c == 'X') {
                BlendPx(buf[(size_t)py * W + px], 4, 12, 20, 255);
                inside = !inside;
            } else if (inside && y < 14) {
                BlendPx(buf[(size_t)py * W + px], cr, cg, cb, 255);
            }
        }
    }
}

void RenderCanvas(std::vector<uint32_t>& out)
{
    out.assign((size_t)W * H, 0);
    uint32_t* buf = out.data();

    NetUiState st;
    SdkSnapshot sdk = SdkGetSnapshot();
    int page, tab, modeFilter, sortCol, selIdx, scroll, ptrX, ptrY, hoverRow, hoverHalf;
    int hostSelRow, hostMode, hostMap, hostMaxPlayers, hostTimeIdx, hostPtsIdx, hostAccess, hostBossFaction;
    int modSelIdx, modScroll;
    bool sortAsc, ipFocused, drawCursor, ptrDown;
    HitKind hoverKind;
    std::string ipText;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        EnsureHostInitLocked();
        page = g_page; tab = g_tab; modeFilter = g_modeFilter; sortCol = g_sortCol; sortAsc = g_sortAsc;
        selIdx = g_selIdx; scroll = g_scroll; ipFocused = g_ipFocused; ipText = g_ipText;
        hostSelRow = g_hostSelRow; hostMode = g_hostMode; hostMap = g_hostMap;
        hostMaxPlayers = g_hostMaxPlayers; hostTimeIdx = g_hostTimeIdx; hostPtsIdx = g_hostPtsIdx;
        hostAccess = g_hostAccess; hostBossFaction = g_hostBossFaction;
        modSelIdx = g_modSelIdx; modScroll = g_modScroll;
        ptrX = g_ptrX; ptrY = g_ptrY; hoverKind = g_hoverKind; hoverRow = g_hoverRow; hoverHalf = g_hoverHalfDir;
        drawCursor = g_drawCursor && g_ptrActive; ptrDown = g_ptrDown;
    }
    st = GetEffectiveState();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, tab, modeFilter, sortCol, sortAsc, counts);
    auto modItems = BuildModItems(sdk, en);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ClampSelectionLocked(rows);
        selIdx = g_selIdx;
        scroll = g_scroll;
        if (!modItems.empty()) {
            g_modSelIdx = std::max(0, std::min((int)modItems.size() - 1, g_modSelIdx));
            modSelIdx = g_modSelIdx;
        }
    }

    std::wstring joinWho; bool joinFailed = false;
    const bool joinActive = NativeUiIsJoinPending(joinWho, joinFailed);
    const bool joiningNow = joinActive && !joinFailed;

    // 1. Full-bleed WFC translucent cosmic-slate background + Cybertronian watermark
    FillRectGradV(buf, 0, 0, W, H, 5, 19, 27, 2, 10, 16, 234);
    FillRectGradV(buf, 0, kHdrRailY1, W, kFootRailY, 8, 30, 42, 4, 16, 24, 110);
    // Faint left menu panel vignette matching 02_party.png / 06_creategame_modes.png
    FillRectGradV(buf, 174, 0, 622, 128, 12, 34, 46, 16, 44, 58, 195);
    FillRectGradV(buf, 174, kHdrRailY1, 622, kFootRailY, 8, 28, 38, 6, 20, 28, 130);
    DrawCybertronWatermark(buf, 868, 392, 182);

    // 2. Authentic WFC top & bottom full-width metallic chrome rails + notches
    FillRectGradV(buf, 0, kHdrRailY0, W, kHdrRailY1, 28, 68, 86, 17, 45, 58, 240);
    FillRectSolid(buf, 0, kHdrRailY0, W, kHdrRailY0 + 1, 68, 152, 184, 180);
    // WFC notch step under header
    FillRectSolid(buf, 174, kHdrRailY1, 616, kHdrRailY1 + 5, 14, 38, 50, 235);
    FillRectSolid(buf, 174, kHdrRailY1 + 5, 616, kHdrRailY1 + 6, 76, 198, 228, 220);
    FillRectSolid(buf, 616, kHdrRailY1, W, kHdrRailY1 + 1, 48, 128, 154, 180);

    // Bottom chrome rail
    FillRectGradV(buf, 0, kFootRailY, W, kFootRailY + 14, 24, 62, 78, 14, 38, 50, 235);
    FillRectSolid(buf, 0, kFootRailY, W, kFootRailY + 1, 68, 152, 184, 180);
    FillRectSolid(buf, 174, kFootRailY - 4, 616, kFootRailY, 12, 34, 44, 220);
    FillRectSolid(buf, 0, kFootBtnY1 + 6, W, kFootBtnY1 + 18, 12, 34, 44, 210);

    // Prepare GDI text mask DIB
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    uint32_t* mask = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&mask, nullptr, 0);
    HGDIOBJ ob = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);

    HFONT fTitle = CreateFontW(-40, 0, 0, 0, FW_LIGHT, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI Light");
    HFONT fSub   = CreateFontW(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fTab   = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fCol   = CreateFontW(-13, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fRow   = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fSmall = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fBtn   = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");

    // 3. Header Title + Amber Subtitle + Network Ticker
    const wchar_t* mainTitle =
        (page == 1) ? (en ? L"CREATE MATCH" : L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x041C\x0410\x0422\x0427") :
        (page == 2) ? (en ? L"MODS"         : L"\x041C\x041E\x0414\x042B") :
                      (en ? L"SERVER BROWSER" : L"\x0411\x0420\x0410\x0423\x0417\x0415\x0420 \x0421\x0415\x0420\x0412\x0415\x0420\x041E\x0412");
    const wchar_t* subTitle =
        (page == 1) ? (en ? L"HOST MATCH \x00B7 STANDARD & CUSTOM MODS" : L"\x041F\x0410\x0420\x0410\x041C\x0415\x0422\x0420\x042B \x0418\x0413\x0420\x042B \x0418 \x041F\x041E\x041B\x042C\x0417\x041E\x0412\x0410\x0422\x0415\x041B\x042C\x0421\x041A\x0418\x0425 \x041C\x041E\x0414\x041E\x0412") :
        (page == 2) ? (en ? L"CUSTOM MAPS, MODES & CHARACTERS" : L"\x041F\x041E\x041B\x042C\x0417\x041E\x0412\x0410\x0422\x0415\x041B\x042C\x0421\x041A\x0418\x0415 \x041A\x0410\x0420\x0422\x042B, \x0420\x0415\x0416\x0418\x041C\x042B \x0418 \x041F\x0415\x0420\x0421\x041E\x041D\x0410\x0416\x0418") :
                      (en ? L"MULTIPLAYER MATCHMAKING · STEAM P2P / LAN / IP" : L"\x041F\x041E\x0418\x0421\x041A \x041C\x0410\x0422\x0427\x0415\x0419 \x00B7 STEAM P2P / LAN / \x041F\x0420\x042F\x041C\x041E\x0419 IP");

    DrawTextMasked(dc, mask, buf, fTitle, mainTitle, 188, 56, 780, 102, DT_LEFT | DT_VCENTER, 238, 248, 255);
    DrawTextMasked(dc, mask, buf, fSub,   subTitle,  190, 102, 780, 124, DT_LEFT | DT_VCENTER, 255, 146, 36);

    int totalOnline = 0;
    for (const auto& s : st.servers) if (s.online) totalOnline += s.players;
    const std::wstring steamNameW = st.steamName.empty()
        ? (en ? L"Offline" : L"\x041E\x0444\x0444\x043B\x0430\x0439\x043D")
        : Utf8ToW(st.steamName);
    wchar_t statW[192];
    if (en) {
        swprintf_s(statW, L"STEAM: %s   \x00B7   SERVERS: %d   \x00B7   PLAYERS: %d   \x00B7   MODS: %d",
                   steamNameW.c_str(), (int)st.servers.size(), totalOnline, (int)sdk.mods.size());
    } else {
        swprintf_s(statW, L"STEAM: %s   \x00B7   \x0421\x0415\x0420\x0412\x0415\x0420\x041E\x0412: %d   \x00B7   \x0418\x0413\x0420\x041E\x041A\x041E\x0412: %d   \x00B7   \x041C\x041E\x0414\x041E\x0412: %d",
                   steamNameW.c_str(), (int)st.servers.size(), totalOnline, (int)sdk.mods.size());
    }
    DrawTextMasked(dc, mask, buf, fSmall, statW, 624, kHdrRailY0, 1154, kHdrRailY1, DT_RIGHT | DT_VCENTER, 232, 244, 255);

    // TCP toggle pill above rail
    {
        RectI tp = RcTcpPill();
        bool hov = (hoverKind == kHitTcpPill);
        DrawWfcItemBar(buf, tp.x0, tp.y0, tp.x1, tp.y1, st.tcpDriver, hov);
        const wchar_t* tcpTxt = st.tcpDriver ? (en ? L"TCP: ON" : L"TCP: \x0412\x041A\x041B")
                                             : (en ? L"TCP: OFF" : L"TCP: \x0412\x042B\x041A\x041B");
        DrawTextMasked(dc, mask, buf, fSmall, tcpTxt, tp.x0 + 12, tp.y0, tp.x1 - 10, tp.y1, DT_CENTER | DT_VCENTER,
                       st.tcpDriver ? 20 : 120, st.tcpDriver ? 14 : 218, st.tcpDriver ? 6 : 244);
    }

    // 4. Page Navigation Tabs (WFC trapezoids)
    const wchar_t* pageLabels[3] = {
        en ? L"SERVERS"     : L"\x0421\x0415\x0420\x0412\x0415\x0420\x042B",
        en ? L"CREATE MATCH": L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x041C\x0410\x0422\x0427",
        en ? L"MODS"        : L"\x041C\x041E\x0414\x042B"
    };
    for (int i = 0; i < 3; i++) {
        RectI rc = RcPage(i);
        bool sel = (page == i);
        bool hov = (hoverKind == (HitKind)(kHitPage0 + i));
        DrawWfcItemBar(buf, rc.x0, rc.y0, rc.x1, rc.y1, sel, hov);
        DrawTextMasked(dc, mask, buf, fTab, pageLabels[i], rc.x0 + (sel ? 14 : 8), rc.y0, rc.x1 - 12, rc.y1,
                       DT_CENTER | DT_VCENTER, sel ? 18 : 116, sel ? 12 : 220, sel ? 5 : 248);
    }

    // 5. Page Body
    if (page == 0) {
        // Source tabs (All / Steam / LAN / Fav) + Mode Filter
        wchar_t tLbl[4][48];
        if (en) {
            swprintf_s(tLbl[0], L"ALL (%d)", counts[0]);
            swprintf_s(tLbl[1], L"STEAM (%d)", counts[1]);
            swprintf_s(tLbl[2], L"LAN (%d)", counts[2]);
            swprintf_s(tLbl[3], L"FAV (%d)", counts[3]);
        } else {
            swprintf_s(tLbl[0], L"\x0412\x0421\x0415 (%d)", counts[0]);
            swprintf_s(tLbl[1], L"STEAM (%d)", counts[1]);
            swprintf_s(tLbl[2], L"LAN (%d)", counts[2]);
            swprintf_s(tLbl[3], L"\x0418\x0417\x0411\x0420 (%d)", counts[3]);
        }
        for (int i = 0; i < 4; i++) {
            RectI rc = RcTab(i);
            bool sel = (tab == i);
            bool hov = (hoverKind == (HitKind)(kHitTab0 + i));
            DrawWfcItemBar(buf, rc.x0, rc.y0, rc.x1, rc.y1, sel, hov);
            DrawTextMasked(dc, mask, buf, fSmall, tLbl[i], rc.x0 + 6, rc.y0, rc.x1 - 10, rc.y1,
                           DT_CENTER | DT_VCENTER, sel ? 18 : 110, sel ? 12 : 210, sel ? 5 : 238);
        }
        {
            RectI mf = RcModeFilter();
            bool hov = (hoverKind == kHitModeFilter);
            DrawWfcItemBar(buf, mf.x0, mf.y0, mf.x1, mf.y1, modeFilter != 0, hov);
            const wchar_t* mfRu[5] = { L"\x0420\x0415\x0416\x0418\x041C: \x0412\x0421\x0415", L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F", L"\x041A\x043E\x043E\x043F", L"PvP", L"\x0414\x0435\x0441\x0442\x0440\x043E\x0439\x0435\x0440" };
            const wchar_t* mfEn[5] = { L"MODE: ALL", L"Escalation", L"Co-op", L"PvP", L"Destroyer" };
            DrawTextMasked(dc, mask, buf, fSmall, en ? mfEn[modeFilter] : mfRu[modeFilter],
                           mf.x0 + 10, mf.y0, mf.x1 - 12, mf.y1, DT_CENTER | DT_VCENTER,
                           modeFilter ? 18 : 120, modeFilter ? 12 : 220, modeFilter ? 5 : 246);
        }

        // Column headers
        FillRectSolid(buf, kTableX0, kColY0, kTableX1, kColY1, 10, 32, 44, 210);
        FillRectSolid(buf, kTableX0, kColY1 - 1, kTableX1, kColY1, 72, 184, 214, 215);
        const wchar_t* cNamesRu[6] = { L"\x0418\x0421\x0422.", L"\x0421\x0415\x0420\x0412\x0415\x0420 / \x0425\x041E\x0421\x0422", L"\x0420\x0415\x0416\x0418\x041C", L"\x041A\x0410\x0420\x0422\x0410", L"\x0418\x0413\x0420\x041E\x041A\x0418", L"\x041F\x0418\x041D\x0413" };
        const wchar_t* cNamesEn[6] = { L"SRC", L"SERVER / HOST", L"MODE", L"MAP", L"PLAYERS", L"PING" };
        for (int c = 0; c < 6; c++) {
            RectI rc = RcCol(c);
            bool hov = (hoverKind == (HitKind)(kHitCol0 + c));
            bool act = (sortCol == c);
            if (hov) FillRectSolid(buf, rc.x0, rc.y0, rc.x1, rc.y1 - 1, 20, 62, 80, 210);
            wchar_t hdr[48];
            swprintf_s(hdr, L"%s%s", en ? cNamesEn[c] : cNamesRu[c], act ? (sortAsc ? L" \x25B2" : L" \x25BC") : L"");
            UINT align = (c == 0) ? DT_CENTER : (c >= 4 ? DT_RIGHT : DT_LEFT);
            int padL = (c == 0) ? 0 : 8, padR = (c >= 4) ? 10 : 6;
            DrawTextMasked(dc, mask, buf, fCol, hdr, rc.x0 + padL, rc.y0, rc.x1 - padR, rc.y1, align | DT_VCENTER,
                           act ? 255 : 136, act ? 174 : 212, act ? 66 : 234);
        }

        // Rows
        for (int vis = 0; vis < kVisRows; vis++) {
            int idx = scroll + vis;
            if (idx >= (int)rows.size()) break;
            int ry0 = kRowY0 + vis * kRowH + 1;
            int ry1 = ry0 + kRowH - 3;
            const DisplayRow& r = rows[idx];
            bool sel = (idx == selIdx);
            bool hov = (hoverKind == kHitRow && hoverRow == idx);

            DrawWfcItemBar(buf, kTableX0, ry0, kTableX1, ry1, sel, hov);

            // Source badge
            const wchar_t* srcTag = r.srv.source == kSrvSteam ? L"STM" : (r.srv.source == kSrvLan ? L"LAN" : L"IP");
            uint8_t br = 12, bg = 42, bb = 56, btr = 110, btg = 224, btb = 250;
            if (r.srv.source == kSrvLan)   { br = 16; bg = 54; bb = 42; btr = 114; btg = 236; btb = 160; }
            if (r.srv.source == kSrvSaved) { br = 44; bg = 34; bb = 18; btr = 255; btg = 182; btb = 78; }
            if (sel) { br = 24; bg = 18; bb = 10; }
            int bx0 = kColX[0] + (sel ? 14 : 10), bx1 = kColX[1] - 10;
            FillRectSolid(buf, bx0, ry0 + 5, bx1, ry1 - 5, br, bg, bb, 225);
            DrawTextMasked(dc, mask, buf, fCol, srcTag, bx0, ry0 + 4, bx1, ry1 - 4, DT_CENTER | DT_VCENTER, btr, btg, btb);

            uint8_t nr = sel ? 18 : (r.missingMap ? 245 : 236);
            uint8_t ng = sel ? 12 : (r.missingMap ? 122 : 246);
            uint8_t nb = sel ? 6  : (r.missingMap ? 122 : 254);

            std::wstring hostShown = ClipW(r.hostW, 28);
            if (r.srv.isLocalSelf) hostShown += en ? L" [YOU]" : L" [\x0412\x042B]";
            if (r.missingMap) hostShown += en ? L" [NO MAP]" : L" [\x041D\x0415\x0422 \x041A\x0410\x0420\x0422\x042B]";
            DrawTextMasked(dc, mask, buf, fRow, hostShown.c_str(), kColX[1] + 8, ry0, kColX[2] - 6, ry1, DT_LEFT | DT_VCENTER, nr, ng, nb);

            uint8_t tr = sel ? 22 : 128, tg = sel ? 14 : 216, tb = sel ? 6 : 240;
            DrawTextMasked(dc, mask, buf, fRow, ClipW(r.modeW, 18).c_str(), kColX[2] + 8, ry0, kColX[3] - 6, ry1, DT_LEFT | DT_VCENTER, tr, tg, tb);

            uint8_t mr = sel ? 22 : (r.missingMap ? 255 : 218);
            uint8_t mg = sel ? 14 : (r.missingMap ? 102 : 232);
            uint8_t mb = sel ? 6  : (r.missingMap ? 102 : 240);
            DrawTextMasked(dc, mask, buf, fRow, ClipW(r.mapW, 21).c_str(), kColX[3] + 8, ry0, kColX[4] - 6, ry1, DT_LEFT | DT_VCENTER, mr, mg, mb);

            wchar_t pl[24];
            if (r.srv.online && r.srv.maxPlayers > 0) swprintf_s(pl, L"%d / %d", r.srv.players, r.srv.maxPlayers);
            else if (r.srv.online) swprintf_s(pl, L"%d", r.srv.players);
            else wcscpy_s(pl, L"--");
            DrawTextMasked(dc, mask, buf, fRow, pl, kColX[4] + 4, ry0, kColX[5] - 10, ry1, DT_RIGHT | DT_VCENTER, nr, ng, nb);

            DrawPingBars(buf, kColX[5] + 8, ry0 + 7, r.srv.pingMs, r.srv.online);
            wchar_t pingW[24];
            if (!r.srv.online) wcscpy_s(pingW, en ? L"OFF" : L"\x041E\x0424\x0424");
            else if (r.srv.pingMs < 0) wcscpy_s(pingW, L"P2P");
            else swprintf_s(pingW, en ? L"%d ms" : L"%d \x043C\x0441", r.srv.pingMs);
            uint8_t pr = sel ? 20 : (!r.srv.online ? 130 : (r.srv.pingMs < 0 ? 100 : (r.srv.pingMs < 60 ? 96 : (r.srv.pingMs < 140 ? 248 : 248))));
            uint8_t pg = sel ? 14 : (!r.srv.online ? 148 : (r.srv.pingMs < 0 ? 226 : (r.srv.pingMs < 60 ? 236 : (r.srv.pingMs < 140 ? 200 : 104))));
            uint8_t pb = sel ? 6  : (!r.srv.online ? 168 : (r.srv.pingMs < 0 ? 255 : (r.srv.pingMs < 60 ? 136 : (r.srv.pingMs < 140 ? 78 : 96))));
            DrawTextMasked(dc, mask, buf, fSmall, pingW, kColX[5] + 24, ry0, kColX[6] - 18, ry1, DT_RIGHT | DT_VCENTER, pr, pg, pb);
        }

        if (rows.empty()) {
            const wchar_t* msg = st.busy
                ? (en ? L"Scanning Steam & LAN servers..." : L"\x041F\x043E\x0438\x0441\x043A \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432 Steam \x0438 \x043B\x043E\x043A\x0430\x043B\x044C\x043D\x043E\x0439 \x0441\x0435\x0442\x0438...")
                : (en ? L"No servers found. Press [F5] Refresh, enter IP below, or open [CREATE MATCH]."
                      : L"\x0421\x0435\x0440\x0432\x0435\x0440\x044B \x043D\x0435 \x043D\x0430\x0439\x0434\x0435\x043D\x044B. \x041D\x0430\x0436\x043C\x0438\x0442\x0435 [F5] \x041E\x0431\x043D\x043E\x0432\x0438\x0442\x044C, \x0432\x0432\x0435\x0434\x0438\x0442\x0435 IP \x043D\x0438\x0436\x0435 \x0438\x043B\x0438 \x043E\x0442\x043A\x0440\x043E\x0439\x0442\x0435 \x00AB\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x041C\x0410\x0422\x0427\x00BB.");
            DrawTextMasked(dc, mask, buf, fRow, msg, kTableX0 + 20, kRowY0 + 80, kTableX1 - 20, kRowY0 + 130, DT_CENTER | DT_VCENTER, 130, 198, 224);
        }

        // Scrollbar
        FillRectSolid(buf, kScrollX0, kRowY0, kScrollX1, kListY1 - 4, 8, 24, 34, 210);
        int totalR = (int)rows.size();
        if (totalR > kVisRows) {
            int trackH = (kListY1 - 4) - kRowY0;
            int thumbH = std::max(28, trackH * kVisRows / totalR);
            int maxScroll = totalR - kVisRows;
            int ty = kRowY0 + (trackH - thumbH) * scroll / std::max(1, maxScroll);
            bool sh = (hoverKind == kHitScroll) || g_scrollDragging;
            FillRectSolid(buf, kScrollX0 + 2, ty + 2, kScrollX1 - 2, ty + thumbH - 2,
                          sh ? 255 : 68, sh ? 174 : 184, sh ? 54 : 216, 235);
        }

        // Details & IP Strip
        FillRectGradV(buf, kFrameX0, kDetY0, kFrameX1, kDetY1, 10, 32, 44, 6, 20, 28, 215);
        FillRectSolid(buf, kFrameX0, kDetY0, kFrameX1, kDetY0 + 1, 48, 134, 162, 190);
        if (selIdx >= 0 && selIdx < (int)rows.size()) {
            const DisplayRow& r = rows[selIdx];
            wchar_t det1[256];
            swprintf_s(det1, L"%s: %s \x00B7 %s \x2014 %s",
                       en ? L"HOST" : L"\x0425\x041E\x0421\x0422", ClipW(r.hostW, 20).c_str(),
                       ClipW(r.modeW, 15).c_str(), ClipW(r.mapW, 26).c_str());
            DrawTextMasked(dc, mask, buf, fRow, det1, kFrameX0 + 12, kDetY0 + 6, 738, kDetY0 + 34, DT_LEFT | DT_VCENTER, 236, 246, 255);
            std::wstring sub = en ? L"Route: Steam P2P" : L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: Steam P2P";
            if (!r.srv.address.empty()) {
                sub = (en ? L"Address: " : L"\x0410\x0434\x0440\x0435\x0441 UDP: ") + Utf8ToW(r.srv.address);
            }
            if (joinActive) {
                sub = joinFailed
                    ? (en ? L"Connection timed out - check IP / UDP port or enable TCP" : L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043D\x0435 \x043E\x0442\x0432\x0435\x0442\x0438\x043B \x00B7 \x043F\x0440\x043E\x0432\x0435\x0440\x044C\x0442\x0435 \x043F\x043E\x0440\x0442\x044B \x0438\x043B\x0438 TCP")
                    : ((en ? L"Connecting to " : L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043A ") + joinWho + L"...");
            }
            DrawTextMasked(dc, mask, buf, fSmall, sub.c_str(), kFrameX0 + 12, kDetY0 + 38, 730, kDetY1 - 6, DT_LEFT | DT_VCENTER,
                           (joinActive && joinFailed) ? 255 : (joinActive ? 255 : 108),
                           (joinActive && joinFailed) ? 108 : (joinActive ? 182 : 210),
                           (joinActive && joinFailed) ? 104 : (joinActive ? 68 : 236));
        }
        DrawTextMasked(dc, mask, buf, fSmall, en ? L"DIRECT IP:" : L"\x041F\x0420\x042F\x041C\x041E\x0419 IP:", 744, 508, 972, 532, DT_LEFT | DT_VCENTER, 255, 146, 36);
        {
            RectI ib = RcIpBox();
            bool ipHov = (hoverKind == kHitIpBox);
            FillRectSolid(buf, ib.x0, ib.y0, ib.x1, ib.y1, 5, 16, 22, 240);
            uint8_t br = ipFocused ? 255 : (ipHov ? 110 : 48), bg = ipFocused ? 174 : (ipHov ? 226 : 148), bb = ipFocused ? 54 : (ipHov ? 252 : 178);
            FillRectSolid(buf, ib.x0, ib.y0, ib.x1, ib.y0 + 1, br, bg, bb, 220);
            FillRectSolid(buf, ib.x0, ib.y1 - 1, ib.x1, ib.y1, br, bg, bb, 220);
            FillRectSolid(buf, ib.x0, ib.y0, ib.x0 + 1, ib.y1, br, bg, bb, 220);
            FillRectSolid(buf, ib.x1 - 1, ib.y0, ib.x1, ib.y1, br, bg, bb, 220);
            std::wstring shownIp = Utf8ToW(ipText);
            if (ipFocused && ((GetTickCount() / 450u) & 1)) shownIp.push_back(L'|');
            DrawTextMasked(dc, mask, buf, fRow, shownIp.c_str(), ib.x0 + 10, ib.y0, ib.x1 - 10, ib.y1, DT_LEFT | DT_VCENTER, 238, 248, 255);
        }
        {
            RectI sv = RcBtnSaveIp();
            DrawWfcFlatButton(buf, sv, hoverKind == kHitBtnSaveIp, false, false, false);
            DrawTextMasked(dc, mask, buf, fSmall, en ? L"+ FAV" : L"+ \x0418\x0417\x0411\x0420.", sv.x0 + 4, sv.y0, sv.x1 - 4, sv.y1, DT_CENTER | DT_VCENTER, 128, 224, 248);
            RectI jn = RcBtnJoinIp();
            DrawWfcFlatButton(buf, jn, hoverKind == kHitBtnJoinIp, false, false, false);
            DrawTextMasked(dc, mask, buf, fSmall, en ? L"JOIN IP" : L"\x041F\x041E IP", jn.x0 + 4, jn.y0, jn.x1 - 4, jn.y1, DT_CENTER | DT_VCENTER, 255, 198, 96);
        }
    } else if (page == 1) {
        // ---- Page 1: CREATE MATCH (1:1 Host Settings design from 07_hostsettings.png) ----
        const int mc = std::max(1, NetModeCount());
        const int gm = ((hostMode % mc) + mc) % mc;
        const int mapCnt = std::max(1, NetUiMapCount(gm));
        const int gmp = ((hostMap % mapCnt) + mapCnt) % mapCnt;
        const std::string tag = NetModeTag(gm);

        const wchar_t* labelsRu[kHostRowsCount] = {
            L"\x0420\x0435\x0436\x0438\x043C \x0438\x0433\x0440\x044B",
            L"\x0412\x044B\x0431\x043E\x0440 \x043A\x0430\x0440\x0442\x044B",
            L"\x041C\x0430\x043A\x0441. \x0438\x0433\x0440\x043E\x043A\x043E\x0432",
            L"\x041B\x0438\x043C\x0438\x0442 \x0432\x0440\x0435\x043C\x0435\x043D\x0438",
            L"\x041E\x0447\x043A\x043E\x0432 \x0434\x043B\x044F \x043F\x043E\x0431\x0435\x0434\x044B",
            L"\x0414\x043E\x0441\x0442\x0443\x043F",
            NetModeIsBoss(gm) ? L"\x0424\x0440\x0430\x043A\x0446\x0438\x044F \x0431\x043E\x0441\x0441\x0430" : L"\x041C\x043E\x0434-\x043F\x0435\x0440\x0441\x043E\x043D\x0430\x0436",
        };
        const wchar_t* labelsEn[kHostRowsCount] = {
            L"Game Mode", L"Map", L"Max Players", L"Time Limit", L"Score Limit", L"Access",
            NetModeIsBoss(gm) ? L"Boss Faction" : L"Custom Character"
        };
        std::wstring vals[kHostRowsCount];
        vals[0] = ClipW(NetModeLabel(gm, en), 24);
        vals[1] = ClipW(NetMapLabel(gm, gmp, en), 24);
        {
            int lim = NetModeMaxPlayers(gm);
            int cur = (hostMaxPlayers > 0) ? hostMaxPlayers : lim;
            wchar_t b[32]; swprintf_s(b, L"%d / %d", cur, lim);
            vals[2] = b;
        }
        if (hostTimeIdx == 0) vals[3] = en ? L"Default" : L"\x041F\x043E \x0443\x043C\x043E\x043B\x0447.";
        else { wchar_t b[32]; swprintf_s(b, en ? L"%d min" : L"%d \x043C\x0438\x043D.", kTimeOpts[hostTimeIdx]); vals[3] = b; }

        if (hostPtsIdx == 0) vals[4] = en ? L"Default" : L"\x041F\x043E \x0443\x043C\x043E\x043B\x0447.";
        else { wchar_t b[32]; swprintf_s(b, L"%d", kPtsOpts[hostPtsIdx]); vals[4] = b; }

        const wchar_t* accRu[3] = { L"Steam, LAN \x0438 IP", L"LAN \x0438 IP", L"\x0422\x043E\x043B\x044C\x043A\x043E IP" };
        const wchar_t* accEn[3] = { L"Steam, LAN & IP", L"LAN & IP", L"IP Only" };
        vals[5] = en ? accEn[hostAccess] : accRu[hostAccess];

        if (NetModeIsBoss(gm)) {
            vals[6] = hostBossFaction
                ? (en ? L"Autobot Boss" : L"\x0411\x043E\x0441\x0441 \x0410\x0432\x0442\x043E\x0431\x043E\x0442")
                : (en ? L"Decepticon Boss" : L"\x0411\x043E\x0441\x0441 \x0414\x0435\x0441\x0435\x043F\x0442.");
        } else {
            vals[6] = en ? L"Default (Vanilla)" : L"\x0421\x0442\x0430\x043D\x0434\x0430\x0440\x0442";
            for (const auto& ch : sdk.chars)
                if (ch.id == sdk.activeCharacterId) { vals[6] = ClipW(Utf8ToW((!en && !ch.nameRu.empty()) ? ch.nameRu : ch.name), 22); break; }
        }

        for (int r = 0; r < kHostRowsCount; r++) {
            RectI rc = RcHostRow(r);
            bool sel = (hostSelRow == r);
            bool hov = (hoverKind == (HitKind)(kHitHostRow0 + r));
            DrawChevron(buf, rc.x0 + 10, (rc.y0 + rc.y1) / 2, false, (hov && hoverHalf < 0) || sel);
            DrawChevron(buf, rc.x1 - 10, (rc.y0 + rc.y1) / 2, true,  (hov && hoverHalf > 0) || sel);
            DrawWfcItemBar(buf, kHostRowX0, rc.y0, kHostRowX1, rc.y1, sel, hov);
            DrawTextMasked(dc, mask, buf, fRow, en ? labelsEn[r] : labelsRu[r],
                           kHostRowX0 + (sel ? 16 : 12), rc.y0, 424, rc.y1, DT_LEFT | DT_VCENTER,
                           sel ? 16 : 112, sel ? 12 : 216, sel ? 6 : 244);
            DrawTextMasked(dc, mask, buf, fRow, vals[r].c_str(),
                           428, rc.y0, kHostRowX1 - 18, rc.y1, DT_LEFT | DT_VCENTER,
                           sel ? 16 : 255, sel ? 12 : 162, sel ? 6 : 58);
        }

        {
            RectI hl = RcHostLaunch();
            bool hov = (hoverKind == kHitHostLaunch);
            DrawWfcItemBar(buf, hl.x0 + 22, hl.y0, hl.x1 - 22, hl.y1, true, hov);
            DrawTextMasked(dc, mask, buf, fTab, en ? L"LAUNCH SERVER" : L"\x0417\x0410\x041F\x0423\x0421\x0422\x0418\x0422\x042C \x0421\x0415\x0420\x0412\x0415\x0420",
                           hl.x0 + 36, hl.y0, hl.x1 - 36, hl.y1, DT_LEFT | DT_VCENTER, 18, 12, 5);
        }
        {
            RectI hc = RcHostClassic();
            bool hov = (hoverKind == kHitHostClassic);
            DrawWfcItemBar(buf, hc.x0 + 22, hc.y0, hc.x1 - 22, hc.y1, false, hov);
            DrawTextMasked(dc, mask, buf, fRow, en ? L"Open Native Create Game Lobby" : L"\x041E\x0442\x043A\x0440\x044B\x0442\x044C \x043A\x043B\x0430\x0441\x0441\x0438\x0447\x0435\x0441\x043A\x043E\x0435 \x043B\x043E\x0431\x0431\x0438",
                           hc.x0 + 36, hc.y0, hc.x1 - 36, hc.y1, DT_LEFT | DT_VCENTER, 118, 222, 248);
        }

        // Right card: Match Overview & SDK Diagnostics
        FillRectGradV(buf, 704, 210, 1152, 562, 10, 32, 44, 6, 20, 28, 210);
        FillRectSolid(buf, 704, 210, 1152, 211, 76, 188, 216, 200);
        DrawTextMasked(dc, mask, buf, fTab, NetModeLabel(gm, en).c_str(), 722, 222, 1134, 252, DT_LEFT | DT_VCENTER, 242, 250, 255);
        std::wstring mapPkgLine = (en ? L"MAP PACKAGE: " : L"\x041F\x0410\x041A\x0415\x0422 \x041A\x0410\x0420\x0422\x042B: ") + Utf8ToW(NetMapPackage(gm, gmp));
        DrawTextMasked(dc, mask, buf, fSmall, mapPkgLine.c_str(),
                       722, 256, 1134, 280, DT_LEFT | DT_VCENTER, 255, 148, 38);
        FillRectSolid(buf, 722, 286, 1134, 287, 46, 134, 162, 150);

        wchar_t infoBuf[512];
        swprintf_s(infoBuf,
                   en ? L"Mode Tag: %S  |  Players: %d  |  Ports: 7777 / 27789\nSteam P2P + LAN Beacon + Direct IP Sync Active"
                      : L"\x0422\x0435\x0433 \x0440\x0435\x0436\x0438\x043C\x0430: %S  |  \x0418\x0433\x0440\x043E\x043A\x0438: %d  |  \x041F\x043E\x0440\x0442\x044B: 7777 / 27789",
                   tag.c_str(), (hostMaxPlayers > 0 ? hostMaxPlayers : NetModeMaxPlayers(gm)));
        DrawTextMasked(dc, mask, buf, fSmall, infoBuf, 722, 300, 1134, 344, DT_LEFT | DT_WORDBREAK, 152, 216, 238);
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Tip: Installed custom maps, modes, and characters sync automatically with friends."
                          : L"\x0421\x043E\x0432\x0435\x0442: \x0423\x0441\x0442\x0430\x043D\x043E\x0432\x043B\x0435\x043D\x043D\x044B\x0435 \x043C\x043E\x0434\x044B \x043A\x0430\x0440\x0442, \x0440\x0435\x0436\x0438\x043C\x043E\x0432 \x0438 \x043F\x0435\x0440\x0441\x043E\x043D\x0430\x0436\x0435\x0439 \x0430\x0432\x0442\x043E\x043C\x0430\x0442\x0438\x0447\x0435\x0441\x043A\x0438 \x0441\x0438\x043D\x0445\x0440\x043E\x043D\x0438\x0437\x0438\x0440\x0443\x044E\x0442\x0441\x044F \x0441 \x0434\x0440\x0443\x0437\x044C\x044F\x043C\x0438.",
                       722, 488, 1134, 548, DT_LEFT | DT_WORDBREAK, 128, 198, 224);
    } else {
        // ---- Page 2: MODS & SDK ----
        wchar_t sumW[160];
        swprintf_s(sumW,
                   en ? L"MODS: %d   \x00B7   MAPS: %d   \x00B7   MODES: %d   \x00B7   CHARACTERS: %d   \x00B7   .XXX PACKS: %d"
                      : L"\x041C\x041E\x0414\x041E\x0412: %d   \x00B7   \x041A\x0410\x0420\x0422: %d   \x00B7   \x0420\x0415\x0416\x0418\x041C\x041E\x0412: %d   \x00B7   \x041F\x0415\x0420\x0421\x041E\x041D\x0410\x0416\x0415\x0419: %d   \x00B7   .XXX: %d",
                   (int)sdk.mods.size(), (int)sdk.maps.size(), (int)sdk.modes.size(), (int)sdk.chars.size(), (int)sdk.xxxMaps.size());
        FillRectSolid(buf, kFrameX0, kColY0, kFrameX1, kColY1, 10, 32, 44, 210);
        FillRectSolid(buf, kFrameX0, kColY1 - 1, kFrameX1, kColY1, 72, 184, 214, 215);
        DrawTextMasked(dc, mask, buf, fCol, sumW, kFrameX0 + 12, kColY0, kFrameX1 - 12, kColY1, DT_LEFT | DT_VCENTER, 255, 168, 62);

        RectI ml = RcModListArea();
        const int maxVisMods = 9;
        for (int vis = 0; vis < maxVisMods; vis++) {
            int idx = modScroll + vis;
            if (idx >= (int)modItems.size()) break;
            int ry0 = ml.y0 + vis * kRowH + 1;
            int ry1 = ry0 + kRowH - 3;
            const ModListItem& it = modItems[idx];
            bool sel = (idx == modSelIdx);
            bool hov = (hoverKind == kHitModRow && hoverRow == idx);
            DrawWfcItemBar(buf, ml.x0, ry0, ml.x1, ry1, sel, hov);
            DrawTextMasked(dc, mask, buf, fCol, it.typeW.c_str(), ml.x0 + (sel ? 14 : 10), ry0, ml.x0 + 76, ry1, DT_CENTER | DT_VCENTER,
                           sel ? 20 : 255, sel ? 14 : 158, sel ? 6 : 56);
            DrawTextMasked(dc, mask, buf, fRow, ClipW(it.titleW, 24).c_str(), ml.x0 + 84, ry0, ml.x1 - 118, ry1, DT_LEFT | DT_VCENTER,
                           sel ? 16 : 238, sel ? 12 : 246, sel ? 6 : 255);
            DrawTextMasked(dc, mask, buf, fSmall, ClipW(it.metaW, 14).c_str(), ml.x1 - 116, ry0, ml.x1 - 16, ry1, DT_RIGHT | DT_VCENTER,
                           sel ? 24 : 122, sel ? 16 : 212, sel ? 6 : 238);
        }
        if (modItems.empty()) {
            const wchar_t* emptyM = en
                ? L"No mods found in Mods\\ yet. Place mods in Mods\\<id>\\ and click Reload.\nGuide: github.com/liper76/TWFC-VR/blob/main/SDK.md"
                : L"\x0412 \x043F\x0430\x043F\x043A\x0435 Mods\\ \x043F\x043E\x043A\x0430 \x043D\x0435\x0442 \x043C\x043E\x0434\x043E\x0432. \x041F\x043E\x043C\x0435\x0441\x0442\x0438\x0442\x0435 \x0438\x0445 \x0432 Mods\\<id>\\ \x0438 \x043D\x0430\x0436\x043C\x0438\x0442\x0435 \x041E\x0431\x043D\x043E\x0432\x0438\x0442\x044C.\n\x0413\x0430\x0439\x0434: github.com/liper76/TWFC-VR/blob/main/SDK.md";
            DrawTextMasked(dc, mask, buf, fRow, emptyM, ml.x0 + 16, ml.y0 + 70, ml.x1 - 16, ml.y0 + 140, DT_CENTER | DT_WORDBREAK, 132, 200, 224);
        }

        // Right SDK Inspector
        FillRectGradV(buf, 704, 230, 1152, 560, 10, 32, 44, 6, 20, 28, 210);
        FillRectSolid(buf, 704, 230, 1152, 231, 76, 188, 216, 200);
        if (modSelIdx >= 0 && modSelIdx < (int)modItems.size()) {
            const ModListItem& it = modItems[modSelIdx];
            DrawTextMasked(dc, mask, buf, fTab, it.titleW.c_str(), 720, 244, 1136, 276, DT_LEFT | DT_VCENTER, 240, 248, 255);
            DrawTextMasked(dc, mask, buf, fSmall, (it.typeW + L" \x00B7 " + it.metaW).c_str(), 720, 280, 1136, 304, DT_LEFT | DT_VCENTER, 255, 152, 46);
            DrawTextMasked(dc, mask, buf, fSmall, it.descW.c_str(), 720, 314, 1136, 404, DT_LEFT | DT_WORDBREAK, 176, 224, 242);
        }
        {
            std::wstring chLbl = en ? L"ACTIVE CHARACTER: Default" : L"\x041F\x0415\x0420\x0421\x041E\x041D\x0410\x0416: \x0421\x0442\x0430\x043D\x0434\x0430\x0440\x0442";
            for (const auto& ch : sdk.chars) {
                if (ch.id == sdk.activeCharacterId) {
                    chLbl = (en ? L"ACTIVE CHARACTER: " : L"\x041F\x0415\x0420\x0421\x041E\x041D\x0410\x0416: ") + Utf8ToW((!en && !ch.nameRu.empty()) ? ch.nameRu : ch.name);
                    break;
                }
            }
            RectI cc = RcModCharCycle();
            DrawWfcFlatButton(buf, cc, hoverKind == kHitModCharCycle, false, false, false);
            DrawTextMasked(dc, mask, buf, fBtn, chLbl.c_str(), cc.x0 + 10, cc.y0, cc.x1 - 10, cc.y1, DT_CENTER | DT_VCENTER, 116, 224, 250);
        }
        {
            RectI uh = RcModUseHost();
            DrawWfcFlatButton(buf, uh, hoverKind == kHitModUseHost, false, false, false);
            DrawTextMasked(dc, mask, buf, fBtn, en ? L"USE IN HOST" : L"\x0412 \x0425\x041E\x0421\x0422", uh.x0 + 8, uh.y0, uh.x1 - 8, uh.y1, DT_CENTER | DT_VCENTER, 255, 198, 96);
            RectI rl = RcModReload();
            DrawWfcFlatButton(buf, rl, hoverKind == kHitModReload, false, false, false);
            DrawTextMasked(dc, mask, buf, fBtn, en ? L"RELOAD MODS" : L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C MODS", rl.x0 + 8, rl.y0, rl.x1 - 8, rl.y1, DT_CENTER | DT_VCENTER, 116, 224, 250);
        }
    }

    // 6. Bottom WFC Footer Chrome Buttons
    const bool showVrGlyphs = g_cfg.vrEnabled && g_cfg.vrControllers;
    const VRControllerType ctrl = VRActiveController();
    auto drawFootBtn = [&](const RectI& rc, const wchar_t* lbl, const wchar_t* keyHint, VRHardwareInput hw,
                           bool hov, bool primary, bool danger, bool disabled) {
        DrawWfcFlatButton(buf, rc, hov, primary, danger, disabled);
        int textLeft = rc.x0 + 8;
        if (showVrGlyphs && hw != kHwNone) {
            KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(hw, ctrl);
            char htag = vrprompt::HandTagForHardwareInput(hw, ctrl);
            vricon::BlitKenneyGlyphToPremul(buf, W, H, rc.x0 + 8, rc.y0 + (rc.H() - 24) / 2, 24, gid, htag, false);
            textLeft = rc.x0 + 36;
        } else if (keyHint && *keyHint) {
            DrawTextMasked(dc, mask, buf, fCol, keyHint, rc.x0 + 6, rc.y0, rc.x0 + 44, rc.y1, DT_LEFT | DT_VCENTER,
                           primary ? 44 : 186, primary ? 26 : 126, primary ? 10 : 48);
            textLeft = rc.x0 + 44;
        }
        DrawTextMasked(dc, mask, buf, fBtn, lbl, textLeft, rc.y0, rc.x1 - 8, rc.y1, DT_CENTER | DT_VCENTER,
                       disabled ? 96 : (primary ? 18 : 112), disabled ? 124 : (primary ? 12 : 220), disabled ? 140 : (primary ? 5 : 246));
    };

    const bool canConnect = !joiningNow && selIdx >= 0 && selIdx < (int)rows.size() && !rows[selIdx].missingMap;
    drawFootBtn(RcBtnRefresh(),
                page == 2 ? (en ? L"RELOAD" : L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C") : (en ? L"REFRESH" : L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C"),
                L"[F5]", kHwBtnX, hoverKind == kHitBtnRefresh, false, false, false);
    drawFootBtn(RcBtnJumpHost(),
                page == 1 ? (en ? L"SERVERS" : L"\x0421\x0415\x0420\x0412\x0415\x0420\x042B") : (en ? L"CREATE MATCH" : L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x041C\x0410\x0422\x0427"),
                L"", kHwNone, hoverKind == kHitBtnJumpHost, false, false, false);
    drawFootBtn(RcBtnJumpMods(),
                page == 2 ? (en ? L"SERVERS" : L"\x0421\x0415\x0420\x0412\x0415\x0420\x042B") : (en ? L"MODS" : L"\x041C\x041E\x0414\x042B"),
                L"", kHwNone, hoverKind == kHitBtnJumpMods, false, false, false);

    if (page == 0) {
        drawFootBtn(RcBtnPrimary(),
                    joiningNow ? (en ? L"CANCEL" : L"\x041E\x0422\x041C\x0415\x041D\x0410") : (en ? L"CONNECT" : L"\x041F\x041E\x0414\x041A\x041B\x042E\x0427\x0418\x0422\x042C\x0421\x042F"),
                    L"[ENT]", kHwBtnA, hoverKind == kHitBtnPrimary, !joiningNow, joiningNow, !joiningNow && !canConnect);
    } else if (page == 1) {
        drawFootBtn(RcBtnPrimary(),
                    en ? L"LAUNCH SERVER" : L"\x0417\x0410\x041F\x0423\x0421\x0422\x0418\x0422\x042C \x0421\x0415\x0420\x0412\x0415\x0420",
                    L"[ENT]", kHwBtnA, hoverKind == kHitBtnPrimary, true, false, false);
    } else {
        drawFootBtn(RcBtnPrimary(),
                    en ? L"APPLY & HOST" : L"\x041F\x0420\x0418\x041C\x0415\x041D\x0418\x0422\x042C \x0412 \x0425\x041E\x0421\x0422",
                    L"[ENT]", kHwBtnA, hoverKind == kHitBtnPrimary, true, false, false);
    }
    drawFootBtn(RcBtnBack(), en ? L"BACK" : L"\x041D\x0410\x0417\x0410\x0414", L"[ESC]", kHwBtnB, hoverKind == kHitBtnBack, false, false, false);

    // 7. Flatscreen full-canvas Cybertronian pointer drawn topmost over everything
    if (drawCursor) DrawFlatCursor(buf, ptrX, ptrY, ptrDown, hoverKind != kHitNone);

    DeleteObject(fTitle); DeleteObject(fSub); DeleteObject(fTab);
    DeleteObject(fCol); DeleteObject(fRow); DeleteObject(fSmall); DeleteObject(fBtn);
    SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
}

uint64_t ComputeRenderHash()
{
    NetUiState st = GetEffectiveState();
    uint32_t sdkVer = SdkVersion();
    std::wstring jw; bool jf = false;
    bool ja = NativeUiIsJoinPending(jw, jf);
    std::lock_guard<std::mutex> lk(g_mu);
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(st.version); mix(sdkVer); mix(st.busy ? 1 : 0); mix(st.tcpDriver ? 1 : 0);
    mix((uint64_t)g_page); mix((uint64_t)g_tab); mix((uint64_t)g_modeFilter); mix((uint64_t)g_sortCol); mix(g_sortAsc ? 1 : 0);
    mix((uint64_t)(g_selIdx + 2)); mix((uint64_t)g_scroll); mix(g_ipFocused ? 1 : 0);
    mix((uint64_t)g_hostSelRow); mix((uint64_t)g_hostMode); mix((uint64_t)g_hostMap);
    mix((uint64_t)g_hostMaxPlayers); mix((uint64_t)g_hostTimeIdx); mix((uint64_t)g_hostPtsIdx);
    mix((uint64_t)g_hostAccess); mix((uint64_t)g_hostBossFaction);
    mix((uint64_t)g_modSelIdx); mix((uint64_t)g_modScroll);
    mix((uint64_t)g_hoverKind); mix((uint64_t)(g_hoverRow + 2)); mix((uint64_t)(g_hoverHalfDir + 3));
    mix(g_cfg.english ? 1 : 0); mix((uint64_t)VRActiveController());
    mix(ja ? 1 : 0); mix(jf ? 1 : 0);
    if (g_ipFocused) mix(GetTickCount() / 450u);
    if (g_drawCursor && g_ptrActive) { mix((uint64_t)(g_ptrX + 10)); mix((uint64_t)(g_ptrY + 10)); mix(g_ptrDown ? 1 : 0); }
    for (char c : g_ipText) mix((uint8_t)c);
    return h;
}

} // namespace

bool ServerBrowserIsOpen() { return g_open.load(std::memory_order_relaxed); }
bool ServerBrowserIsDemoMode() { return g_demo.load(std::memory_order_relaxed); }

void ServerBrowserSetOpen(bool open)
{
    bool prev = g_open.exchange(open, std::memory_order_relaxed);
    if (open && !prev) {
        ClipCursor(nullptr);
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        EnsureHostInitLocked();
        g_closeReq.store(false, std::memory_order_relaxed);
        g_hostMenuReq.store(false, std::memory_order_relaxed);
        g_ipFocused = false;
        g_scrollDragging = false;
        g_ptrDown = false;
        g_lastOsCursor = { -99999, -99999 };
        if (!VRIsRunningOrFake()) {
            g_drawCursor = true;
            if (!g_ptrActive || g_ptrX < 0 || g_ptrY < 0) {
                g_ptrActive = true;
                g_ptrX = W / 2;
                g_ptrY = H / 2;
            }
        }
        g_renderHash = 0;
        g_autoRefreshAt = GetTickCount() + 15000u;
        if (!g_demo.load(std::memory_order_relaxed))
            g_acts.push_back({ kActRefresh, "", L"" });
        Log("netui: 1:1 WFC Server Browser opened");
    } else if (!open && prev) {
        ArmPostCloseGuard();
        std::lock_guard<std::mutex> lk(g_mu);
        g_ipFocused = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        Log("netui: 1:1 WFC Server Browser closed");
    }
}

void ServerBrowserSetDemoMode(bool on)
{
    g_demo.store(on, std::memory_order_relaxed);
    ServerBrowserSetOpen(on);
    std::lock_guard<std::mutex> lk(g_mu);
    g_renderHash = 0;
}

bool ServerBrowserConsumeCloseRequest()
{
    return g_closeReq.exchange(false, std::memory_order_relaxed);
}

bool ServerBrowserConsumeHostMenuRequest()
{
    return g_hostMenuReq.exchange(false, std::memory_order_relaxed);
}

void ServerBrowserGameTick()
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::vector<PendingAct> todo;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        todo.swap(g_acts);
        DWORD now = GetTickCount();
        if (!g_demo.load(std::memory_order_relaxed) && g_autoRefreshAt && (int)(now - g_autoRefreshAt) >= 0) {
            g_autoRefreshAt = now + 15000u;
            if (!NetGetUiState().busy) todo.push_back({ kActRefresh, "", L"" });
        }
    }
    for (const PendingAct& a : todo) {
        switch (a.kind) {
        case kActRefresh:
            NetUiRefreshServers();
            break;
        case kActConnectId:
            NativeUiBeginJoinWatch(a.who);
            NetUiConnectServer(a.arg);
            break;
        case kActDirectJoin:
            strncpy_s(g_cfg.netDirectAddr, sizeof(g_cfg.netDirectAddr), a.arg.c_str(), _TRUNCATE);
            NativeUiBeginJoinWatch(a.who);
            NetUiDirectJoin();
            break;
        case kActSaveIp:
            NetUiAddSavedServer(a.arg, a.arg);
            break;
        case kActToggleTcp:
            NetSetTcpDriver(!NetGetUiState().tcpDriver);
            break;
        case kActCancelJoin:
            EngineConsoleCommand((uintptr_t)GamePlayerController(), "cancel");
            break;
        case kActHostLaunch:
            NetSetHostOptions(a.hostOpts);
            NetUiSelect(a.modeIdx, a.mapIdx);
            RequestCloseBrowser(false);
            NetUiHost();
            break;
        case kActHostClassic:
            RequestCloseBrowser(true);
            break;
        case kActSdkReload:
            SdkReload();
            break;
        default: break;
        }
    }
}

static void MapClientUVToCanvas(float u, float v, int& outX, int& outY)
{
    const float u0 = g_vpU0.load(std::memory_order_relaxed);
    const float v0 = g_vpV0.load(std::memory_order_relaxed);
    const float u1 = g_vpU1.load(std::memory_order_relaxed);
    const float v1 = g_vpV1.load(std::memory_order_relaxed);
    outX = (int)((u - u0) / std::max(0.001f, u1 - u0) * (float)W);
    outY = (int)((v - v0) / std::max(0.001f, v1 - v0) * (float)H);
}

void ServerBrowserViewportUV(int bbW, int bbH, float& u0, float& v0, float& u1, float& v1)
{
    if (bbW <= 0 || bbH <= 0) {
        u0 = kServerBrowserU0; v0 = kServerBrowserV0;
        u1 = kServerBrowserU1; v1 = kServerBrowserV1;
        return;
    }
    const float fw = (float)bbW, fh = (float)bbH;
    const float menuW = std::min(fw, fh * (16.0f / 9.0f));
    const float menuH = std::min(fh, fw * (9.0f / 16.0f));
    const float cx = fw * 0.50f, cy = fh * 0.50f;
    u0 = (cx - menuW * 0.5f) / fw;
    u1 = (cx + menuW * 0.5f) / fw;
    v0 = (cy - menuH * 0.5f) / fh;
    v1 = (cy + menuH * 0.5f) / fh;
    g_vpU0.store(u0, std::memory_order_relaxed);
    g_vpV0.store(v0, std::memory_order_relaxed);
    g_vpU1.store(u1, std::memory_order_relaxed);
    g_vpV1.store(v1, std::memory_order_relaxed);
}

void ServerBrowserPointer(float u, float v, bool pressed, float wheelDelta, bool active, bool drawCursor)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_ptrActive = active;
    g_drawCursor = drawCursor;
    if (!active || u < 0.0f || v < 0.0f) {
        g_hoverKind = kHitNone;
        g_hoverRow = -1;
        g_hoverHalfDir = 0;
        g_ptrDown = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        return;
    }
    int cx = 0, cy = 0;
    MapClientUVToCanvas(u, v, cx, cy);
    g_ptrX = cx; g_ptrY = cy;

    NetUiState st = GetEffectiveState();
    SdkSnapshot sdk = SdkGetSnapshot();
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    auto modItems = BuildModItems(sdk, g_cfg.english != 0);
    ClampSelectionLocked(rows);

    if (fabsf(wheelDelta) > 0.01f) {
        if (g_page == 0) {
            int maxScroll = std::max(0, (int)rows.size() - kVisRows);
            g_scroll = std::max(0, std::min(maxScroll, g_scroll + (wheelDelta > 0.0f ? -1 : 1)));
        } else if (g_page == 2) {
            int maxScroll = std::max(0, (int)modItems.size() - 9);
            g_modScroll = std::max(0, std::min(maxScroll, g_modScroll + (wheelDelta > 0.0f ? -1 : 1)));
        }
    }

    int hr = -1, hh = 0;
    HitKind hk = HitTest(cx, cy, g_page, (int)rows.size(), g_scroll, (int)modItems.size(), g_modScroll, hr, hh);
    g_hoverKind = hk;
    g_hoverRow = hr;
    g_hoverHalfDir = hh;
    g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);

    if (pressed && !g_ptrDown) {
        HandleClickLocked(cx, cy, false);
    } else if (pressed && g_scrollDragging && g_page == 0) {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        if (maxScroll > 0) {
            float t = (float)(cy - kRowY0) / (float)std::max(1, kListY1 - kRowY0);
            g_scroll = std::max(0, std::min(maxScroll, (int)roundf(t * maxScroll)));
        }
    } else if (!pressed) {
        g_scrollDragging = false;
    }
    g_ptrDown = pressed;
}

bool ServerBrowserPointerHover()
{
    return g_open.load(std::memory_order_relaxed) && g_hoverAny.load(std::memory_order_relaxed);
}

static std::atomic<bool> g_wndBtnSeen{ false };

void ServerBrowserFlatPoll(HWND hwnd)
{
    if (!g_open.load(std::memory_order_relaxed) || VRIsRunningOrFake() || !hwnd || !FocusIsRealForeground()) return;
    RECT clip = {};
    if (GetClipCursor(&clip) && (clip.right - clip.left <= 64 || clip.bottom - clip.top <= 64))
        ClipCursor(nullptr);
    POINT pt = {};
    RECT cr = {};
    if (!GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt) || !GetClientRect(hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0)
        return;
    bool movedPhysically = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_lastOsCursor.x != pt.x || g_lastOsCursor.y != pt.y) {
            g_lastOsCursor = pt;
            movedPhysically = true;
        }
        g_drawCursor = true;
    }
    if (!movedPhysically && !g_scrollDragging) return;
    const bool inClient = (pt.x >= 0 && pt.y >= 0 && pt.x < cr.right && pt.y < cr.bottom);
    if (!inClient) return;
    const float u = (float)pt.x / (float)cr.right;
    const float v = (float)pt.y / (float)cr.bottom;
    const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (!down) g_wndBtnSeen.store(false, std::memory_order_relaxed);
    const bool effDown = g_wndBtnSeen.load(std::memory_order_relaxed) ? g_ptrDown : down;
    ServerBrowserPointer(u, v, effDown, 0.0f, true, true);
}

bool ServerBrowserHandleWndMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_open.load(std::memory_order_relaxed)) return false;
    auto clientToUV = [&](int& outX, int& outY) -> bool {
        RECT cr = {};
        if (!GetClientRect(hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0) return false;
        float u = (float)(short)LOWORD(lParam) / (float)cr.right;
        float v = (float)(short)HIWORD(lParam) / (float)cr.bottom;
        MapClientUVToCanvas(u, v, outX, outY);
        return true;
    };

    switch (msg) {
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(VRIsRunningOrFake() ? LoadCursorW(nullptr, IDC_ARROW) : nullptr);
            return true;
        }
        return false;
    case WM_MOUSEMOVE: {
        ClipCursor(nullptr);
        RECT cr = {};
        if (GetClientRect(hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
            float u = (float)(short)LOWORD(lParam) / (float)cr.right;
            float v = (float)(short)HIWORD(lParam) / (float)cr.bottom;
            ServerBrowserPointer(u, v, (wParam & MK_LBUTTON) != 0, 0.0f, true, !VRIsRunningOrFake());
        }
        return true;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        g_wndBtnSeen.store(true, std::memory_order_relaxed);
        int cx = 0, cy = 0;
        if (clientToUV(cx, cy)) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ptrActive = true; g_drawCursor = !VRIsRunningOrFake(); g_ptrX = cx; g_ptrY = cy; g_ptrDown = true;
            NetUiState st = GetEffectiveState();
            SdkSnapshot sdk = SdkGetSnapshot();
            int counts[4] = {};
            auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
            auto modItems = BuildModItems(sdk, g_cfg.english != 0);
            ClampSelectionLocked(rows);
            int hr = -1, hh = 0;
            HitKind hk = HitTest(cx, cy, g_page, (int)rows.size(), g_scroll, (int)modItems.size(), g_modScroll, hr, hh);
            g_hoverKind = hk; g_hoverRow = hr; g_hoverHalfDir = hh;
            g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);
            HandleClickLocked(cx, cy, msg == WM_LBUTTONDBLCLK);
        }
        return true;
    }
    case WM_LBUTTONUP: {
        g_wndBtnSeen.store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_mu);
        g_ptrDown = false;
        g_scrollDragging = false;
        return true;
    }
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_KEYUP:
        return true;
    case WM_MOUSEWHEEL: {
        short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_page == 0) {
            NetUiState st = GetEffectiveState(); int counts[4] = {};
            auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
            int maxScroll = std::max(0, (int)rows.size() - kVisRows);
            g_scroll = std::max(0, std::min(maxScroll, g_scroll + (delta > 0 ? -1 : 1)));
        } else if (g_page == 2) {
            auto modItems = BuildModItems(SdkGetSnapshot(), g_cfg.english != 0);
            int maxScroll = std::max(0, (int)modItems.size() - 9);
            g_modScroll = std::max(0, std::min(maxScroll, g_modScroll + (delta > 0 ? -1 : 1)));
        }
        return true;
    }
    case WM_KEYDOWN: {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        EnsureHostInitLocked();
        NetUiState st = GetEffectiveState();
        SdkSnapshot sdk = SdkGetSnapshot();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        auto modItems = BuildModItems(sdk, g_cfg.english != 0);
        ClampSelectionLocked(rows);

        if (wParam == VK_ESCAPE) {
            if (g_ipFocused) { g_ipFocused = false; return true; }
            RequestCloseBrowser(false);
            return true;
        }
        if (g_ipFocused && g_page == 0) {
            if (wParam == VK_BACK && !g_ipText.empty()) { g_ipText.pop_back(); return true; }
            if (wParam == VK_RETURN && !g_ipText.empty()) { g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) }); return true; }
            if (wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                if (OpenClipboard(hwnd)) {
                    HANDLE hData = GetClipboardData(CF_TEXT);
                    if (const char* s = hData ? (const char*)GlobalLock(hData) : nullptr) {
                        for (; *s && g_ipText.size() < 48; s++)
                            if ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '.' || *s == ':' || *s == '-')
                                g_ipText.push_back(*s);
                        GlobalUnlock(hData);
                    }
                    CloseClipboard();
                }
                return true;
            }
            return true;
        }
        if (wParam == VK_F5) {
            if (g_page == 2) g_acts.push_back({ kActSdkReload, "", L"" });
            else g_acts.push_back({ kActRefresh, "", L"" });
            return true;
        }
        if (wParam == VK_TAB) {
            if (GetKeyState(VK_CONTROL) & 0x8000) g_page = (g_page + 1) % 3;
            else if (g_page == 0) { g_tab = (g_tab + 1) % 4; g_scroll = 0; }
            else g_page = (g_page + 1) % 3;
            return true;
        }
        if (g_page == 0) {
            if (wParam == VK_UP && !rows.empty()) { g_selIdx = std::max(0, g_selIdx - 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true; }
            if (wParam == VK_DOWN && !rows.empty()) { g_selIdx = std::min((int)rows.size() - 1, g_selIdx + 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true; }
            if (wParam == VK_PRIOR && !rows.empty()) { g_selIdx = std::max(0, g_selIdx - kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true; }
            if (wParam == VK_NEXT && !rows.empty()) { g_selIdx = std::min((int)rows.size() - 1, g_selIdx + kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true; }
            if (wParam == VK_RETURN) { QueueConnectSelectedLocked(rows); return true; }
        } else if (g_page == 1) {
            if (wParam == VK_UP)   { g_hostSelRow = (g_hostSelRow + kHostRowsCount - 1) % kHostRowsCount; return true; }
            if (wParam == VK_DOWN) { g_hostSelRow = (g_hostSelRow + 1) % kHostRowsCount; return true; }
            if (wParam == VK_LEFT) { StepHostRowLocked(g_hostSelRow, -1); return true; }
            if (wParam == VK_RIGHT){ StepHostRowLocked(g_hostSelRow, 1); return true; }
            if (wParam == VK_RETURN) { QueueHostLaunchLocked(); return true; }
        } else if (g_page == 2) {
            if (wParam == VK_UP && !modItems.empty()) { g_modSelIdx = std::max(0, g_modSelIdx - 1); return true; }
            if (wParam == VK_DOWN && !modItems.empty()) { g_modSelIdx = std::min((int)modItems.size() - 1, g_modSelIdx + 1); return true; }
        }
        return true;
    }
    case WM_CHAR: {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_ipFocused || g_page != 0) return true;
        wchar_t ch = (wchar_t)wParam;
        if (ch >= 32 && ch < 127 && g_ipText.size() < 48) {
            char c = (char)ch;
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == ':' || c == '-')
                g_ipText.push_back(c);
        }
        return true;
    }
    default:
        return false;
    }
}

bool ServerBrowserHandleGamepad(XINPUT_GAMEPAD& pad)
{
    if (!g_open.load(std::memory_order_relaxed)) return false;
    const WORD btn = pad.wButtons;
    const WORD pressed = btn & ~g_prevButtons;
    g_prevButtons = btn;

    int stickY = (pad.sThumbLY > 16000) ? -1 : (pad.sThumbLY < -16000 ? 1 : 0);
    if (btn & XINPUT_GAMEPAD_DPAD_UP) stickY = -1;
    else if (btn & XINPUT_GAMEPAD_DPAD_DOWN) stickY = 1;

    int stickX = (pad.sThumbLX < -16000) ? -1 : (pad.sThumbLX > 16000 ? 1 : 0);
    if (btn & XINPUT_GAMEPAD_DPAD_LEFT) stickX = -1;
    else if (btn & XINPUT_GAMEPAD_DPAD_RIGHT) stickX = 1;

    DWORD now = GetTickCount();
    int moveY = 0, moveX = 0;
    if (stickY != 0) {
        if (stickY != g_prevStickY) { moveY = stickY; g_repNextY = now + 320u; }
        else if ((int)(now - g_repNextY) >= 0) { moveY = stickY; g_repNextY = now + 95u; }
    }
    g_prevStickY = stickY;
    if (stickX != 0) {
        if (stickX != g_prevStickX) { moveX = stickX; g_repNextX = now + 320u; }
        else if ((int)(now - g_repNextX) >= 0) { moveX = stickX; g_repNextX = now + 110u; }
    }
    g_prevStickX = stickX;

    if (moveY != 0 || moveX != 0 || pressed != 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureHostInitLocked();
        NetUiState st = GetEffectiveState();
        SdkSnapshot sdk = SdkGetSnapshot();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        auto modItems = BuildModItems(sdk, g_cfg.english != 0);
        ClampSelectionLocked(rows);

        if (pressed & XINPUT_GAMEPAD_START) { g_page = (g_page + 1) % 3; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) {
            if (g_page == 0) { g_tab = (g_tab + 3) % 4; g_scroll = 0; }
            else g_page = (g_page + 2) % 3;
            VRSound(kSndBeep);
        }
        if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) {
            if (g_page == 0) { g_tab = (g_tab + 1) % 4; g_scroll = 0; }
            else g_page = (g_page + 1) % 3;
            VRSound(kSndBeep);
        }
        if (pressed & XINPUT_GAMEPAD_X) {
            if (g_page == 2) g_acts.push_back({ kActSdkReload, "", L"" });
            else g_acts.push_back({ kActRefresh, "", L"" });
            VRSound(kSndBeep);
        }

        if (g_page == 0) {
            if (moveY != 0 && !rows.empty()) {
                g_selIdx = std::max(0, std::min((int)rows.size() - 1, g_selIdx + moveY));
                g_selId = rows[g_selIdx].srv.id;
                EnsureSelVisibleLocked((int)rows.size());
                VRSound(kSndHover);
            }
            if (pressed & XINPUT_GAMEPAD_Y) { g_modeFilter = (g_modeFilter + 1) % 5; g_scroll = 0; VRSound(kSndBeep); }
            if (pressed & XINPUT_GAMEPAD_A) QueueConnectSelectedLocked(rows);
        } else if (g_page == 1) {
            if (moveY != 0) { g_hostSelRow = (g_hostSelRow + kHostRowsCount + moveY) % kHostRowsCount; VRSound(kSndHover); }
            if (moveX != 0) { StepHostRowLocked(g_hostSelRow, moveX); VRSound(kSndBeep); }
            if (pressed & XINPUT_GAMEPAD_A) { QueueHostLaunchLocked(); VRSound(kSndTake); }
        } else if (g_page == 2) {
            if (moveY != 0 && !modItems.empty()) {
                g_modSelIdx = std::max(0, std::min((int)modItems.size() - 1, g_modSelIdx + moveY));
                VRSound(kSndHover);
            }
            if (pressed & XINPUT_GAMEPAD_A) { g_page = 1; VRSound(kSndTake); }
        }

        if (pressed & XINPUT_GAMEPAD_B) {
            VRSound(kSndBeep);
            RequestCloseBrowser(false);
        }
    }

    pad.wButtons = 0;
    pad.bLeftTrigger = pad.bRightTrigger = 0;
    pad.sThumbLX = pad.sThumbLY = pad.sThumbRX = pad.sThumbRY = 0;
    return true;
}

bool ServerBrowserConsumePostCloseGamepad(XINPUT_GAMEPAD& pad)
{
    if (!g_waitReleaseB.load(std::memory_order_relaxed)) return false;
    const DWORD until = g_postCloseUntil.load(std::memory_order_relaxed);
    const bool timeActive = (int)(GetTickCount() - until) < 0;
    const bool bHeld = (pad.wButtons & XINPUT_GAMEPAD_B) != 0;
    if (!timeActive && !bHeld) {
        g_waitReleaseB.store(false, std::memory_order_relaxed);
        return false;
    }
    pad.wButtons &= ~(XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_A);
    g_prevButtons = pad.wButtons;
    return true;
}

bool ServerBrowserConsumePostCloseKey(HWND, UINT msg, WPARAM wParam)
{
    if (!g_waitReleaseEsc.load(std::memory_order_relaxed)) return false;
    const DWORD until = g_postCloseUntil.load(std::memory_order_relaxed);
    if ((int)(GetTickCount() - until) >= 0) {
        g_waitReleaseEsc.store(false, std::memory_order_relaxed);
        return false;
    }
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR) && (wParam == VK_ESCAPE || wParam == VK_BACK))
        return true;
    return false;
}

bool ServerBrowserRenderPixels(std::vector<uint32_t>& outBgra, int& outW, int& outH, bool& outChanged)
{
    outW = W; outH = H; outChanged = false;
    if (!g_open.load(std::memory_order_relaxed)) return false;
    uint64_t h = ComputeRenderHash();
    if (h == g_renderHash && outBgra.size() == (size_t)W * H) return true;
    RenderCanvas(outBgra);
    g_renderHash = h;
    outChanged = true;
    return true;
}

void ServerBrowserSetTab(int tab)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_page = 0;
    g_tab = std::max(0, std::min(3, tab));
    g_scroll = 0;
    g_renderHash = 0;
}

void ServerBrowserSetSort(int col)
{
    std::lock_guard<std::mutex> lk(g_mu);
    col = std::max(0, std::min(5, col));
    if (g_sortCol == col) g_sortAsc = !g_sortAsc;
    else { g_sortCol = col; g_sortAsc = (col != 4); }
    g_renderHash = 0;
}

void ServerBrowserSetPage(int page)
{
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureHostInitLocked();
    g_page = std::max(0, std::min(2, page));
    g_renderHash = 0;
}

bool ServerBrowserDumpBmp(const char* path)
{
    if (!path || !*path) return false;
    std::vector<uint32_t> px;
    RenderCanvas(px);
    FILE* f = fopen(path, "wb");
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
    std::vector<uint8_t> row(rowStride, 0);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint32_t c = px[(size_t)y * W + x];
            uint32_t a = (c >> 24) & 0xFF;
            uint32_t inv = 255 - a;
            row[x * 3 + 0] = (uint8_t)std::min<uint32_t>(255, (c & 0xFF) + (18 * inv) / 255);
            row[x * 3 + 1] = (uint8_t)std::min<uint32_t>(255, ((c >> 8) & 0xFF) + (12 * inv) / 255);
            row[x * 3 + 2] = (uint8_t)std::min<uint32_t>(255, ((c >> 16) & 0xFF) + (4 * inv) / 255);
        }
        fwrite(row.data(), 1, rowStride, f);
    }
    fclose(f);
    return true;
}
