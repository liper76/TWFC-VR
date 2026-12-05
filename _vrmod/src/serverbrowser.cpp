// CS 1.6-style Cybertronian Server Browser for TWFC-VR native Find Game UI.
// All Cyrillic literals use \u04XX escapes for MSVC code-page safety.
#include "common.h"
#include "net.h"
#include "netui.h"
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

// Defined in netui.cpp: reports JoinWatch's 25s pending/timeout state.
bool NativeUiIsJoinPending(std::wstring& whoOut, bool& failedOut);
void NativeUiBeginJoinWatch(const std::wstring& who);

namespace {

constexpr int W = kServerBrowserW;
constexpr int H = kServerBrowserH;

// Layout geometry on 1120 x 620 canvas
constexpr int kPadX      = 20;
constexpr int kHdrY0     = 0,   kHdrY1     = 54;
constexpr int kTabY0     = 58,  kTabY1     = 94;
constexpr int kColY0     = 98,  kColY1     = 130;
constexpr int kRowY0     = 132, kRowH      = 36, kVisRows = 9;
constexpr int kListY1    = kRowY0 + kRowH * kVisRows; // 456
constexpr int kScrollX0  = 1082, kScrollX1 = 1098;
constexpr int kTableX0   = kPadX, kTableX1 = 1076;
constexpr int kDetY0     = 464, kDetY1     = 522;
constexpr int kFootY0    = 532, kFootY1    = 596;

// Column X boundaries (6 columns inside [kTableX0..kTableX1])
constexpr int kColX[7] = { 20, 96, 432, 622, 848, 948, 1076 };

struct RectI {
    int x0, y0, x1, y1;
    bool Hit(int x, int y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
    int W() const { return x1 - x0; }
    int H() const { return y1 - y0; }
};

enum HitKind {
    kHitNone = 0,
    kHitTcpPill,
    kHitTab0, kHitTab1, kHitTab2, kHitTab3,
    kHitModeFilter,
    kHitCol0, kHitCol1, kHitCol2, kHitCol3, kHitCol4, kHitCol5,
    kHitRow,
    kHitScroll,
    kHitIpBox,
    kHitBtnSaveIp,
    kHitBtnJoinIp,
    kHitBtnRefresh,
    kHitBtnConnect,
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
};

struct PendingAct {
    PendingActKind kind = kActNone;
    std::string arg;
    std::wstring who;
};

struct DisplayRow {
    NetServerEntry srv;
    std::wstring hostW;
    std::wstring modeW;
    std::wstring mapW;
    bool missingMap = false;
    int modeGroup = 0; // 1=Esc, 2=Coop, 3=PvP, 4=Boss
};

std::mutex g_mu;
std::atomic<bool> g_open{ false };
std::atomic<bool> g_demo{ false };
std::atomic<bool> g_closeReq{ false };
std::atomic<bool> g_hoverAny{ false };

// Browser state (guarded by g_mu)
int g_tab = 0;          // 0=All, 1=Steam, 2=LAN, 3=Saved
int g_modeFilter = 0;   // 0=All, 1=Escalation, 2=Co-op, 3=PvP, 4=Destroyer
int g_sortCol = 4;      // 0=Src, 1=Name, 2=Mode, 3=Map, 4=Players, 5=Ping
bool g_sortAsc = false; // default: Players desc (online first)
int g_selIdx = 0;
std::string g_selId;
int g_scroll = 0;
bool g_ipFocused = false;
std::string g_ipText;
bool g_ipInited = false;
DWORD g_lastClickTick = 0;
int g_lastClickRow = -1;
bool g_scrollDragging = false;
int g_scrollDragOff = 0;

// Pointer state
int g_ptrX = -1, g_ptrY = -1;
bool g_ptrActive = false;
bool g_ptrDown = false;
bool g_drawCursor = false;
HitKind g_hoverKind = kHitNone;
int g_hoverRow = -1;

// Auto-refresh & dirty tracking
DWORD g_autoRefreshAt = 0;
uint32_t g_lastNetVer = 0xFFFFFFFFu;
uint64_t g_renderHash = 0;
std::vector<PendingAct> g_acts;

// Gamepad repeat state
WORD g_prevButtons = 0;
int g_prevStickDir = 0;
DWORD g_repNext = 0;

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
    int midx = NetUiModeByTag(modeTag.c_str());
    if (midx >= 0) {
        int mc = NetUiMapCount(midx);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(midx, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(midx, i, en));
        }
    }
    // Search all modes if tag didn't match
    int nModes = NetModeCount();
    for (int m = 0; m < nModes; m++) {
        int mc = NetUiMapCount(m);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(m, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(m, i, en));
        }
    }
    return Utf8ToW(mapPkg);
}

void EnsureIpInitLocked()
{
    if (!g_ipInited) {
        g_ipInited = true;
        g_ipText = g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777";
    }
}

NetUiState GetEffectiveState()
{
    if (!g_demo.load(std::memory_order_relaxed))
        return NetGetUiState();

    NetUiState st;
    st.bridgeOnline = true;
    st.busy = false;
    st.appId = 480;
    st.tcpDriver = true;
    st.steamName = "OptimusVR";
    st.countSteam = 3;
    st.countLan = 2;
    st.countSaved = 1;
    st.version = 9999;

    auto add = [&](NetServerSource src, const char* id, const char* name, const char* mode, const char* map,
                   const char* addr, int pl, int mx, int ping, bool online, bool self) {
        NetServerEntry e;
        e.source = src; e.id = id; e.name = name; e.mode = mode; e.map = map; e.address = addr;
        e.players = pl; e.maxPlayers = mx; e.pingMs = ping; e.online = online; e.isLocalSelf = self;
        st.servers.push_back(e);
    };
    add(kSrvSteam, "steam:1001", "Cybertron Escalation EU", "SV",   "MP_ESC_BrokenHope_Base_m", "", 3, 4, 28, true, false);
    add(kSrvSteam, "steam:1002", "Destroyer Boss Arena #1", "DEST", "MP_TDM_Array_m",           "", 7, 10, 44, true, false);
    add(kSrvLan,   "lan:192.168.1.42:7777", "Local LAN Co-op", "CP", "C01_00_m", "192.168.1.42:7777", 2, 3, 4, true, true);
    add(kSrvSteam, "steam:1003", "Iacon TDM 24/7 [RU/EN]", "TDM",  "MP_TDM_Debris_m",          "", 10, 10, 92, true, false);
    add(kSrvLan,   "lan:192.168.1.55:7777", "Conquest Cybertron", "DOM", "MP_TDM_Molten_m", "192.168.1.55:7777", 4, 10, 12, true, false);
    add(kSrvSaved, "saved:95.216.10.5:7777", "Dedicated EU Mirror", "CTF", "MP_Custom_Missing_m", "95.216.10.5:7777", 0, 10, 165, true, false);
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
        if (demo)
            r.missingMap = (s.map == "MP_Custom_Missing_m");
        else
            r.missingMap = !s.map.empty() && s.map != "?" && !NetHasMapPackage(s.map.c_str());
        out.push_back(std::move(r));
    }

    auto cmp = [&](const DisplayRow& a, const DisplayRow& b) -> bool {
        if (a.srv.online != b.srv.online) return a.srv.online > b.srv.online;
        int d = 0;
        switch (sortCol) {
        case 0: d = (int)a.srv.source - (int)b.srv.source; break;
        case 1: d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str()); break;
        case 2: d = _wcsicmp(a.modeW.c_str(), b.modeW.c_str()); break;
        case 3: d = _wcsicmp(a.mapW.c_str(), b.mapW.c_str()); break;
        case 4: d = a.srv.players - b.srv.players; break;
        case 5: {
            int pa = a.srv.pingMs >= 0 ? a.srv.pingMs : 9999;
            int pb = b.srv.pingMs >= 0 ? b.srv.pingMs : 9999;
            d = pa - pb;
            break;
        }
        }
        if (d == 0) d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str());
        return sortAsc ? (d < 0) : (d > 0);
    };
    std::stable_sort(out.begin(), out.end(), cmp);
    return out;
}

// Button rects
RectI RcTcpPill()    { return { 968, 12, 1098, 42 }; }
RectI RcTab(int i)   { return { 20 + i * 168, kTabY0, 20 + i * 168 + 160, kTabY1 }; }
RectI RcModeFilter() { return { 844, kTabY0 + 2, 1098, kTabY1 - 2 }; }
RectI RcCol(int i)   { return { kColX[i], kColY0, kColX[i + 1], kColY1 }; }
RectI RcScroll()     { return { kScrollX0, kRowY0, kScrollX1, kListY1 }; }
RectI RcIpBox()      { return { 56, kFootY0 + 10, 316, kFootY1 - 10 }; }
RectI RcBtnSaveIp()  { return { 324, kFootY0 + 10, 412, kFootY1 - 10 }; }
RectI RcBtnJoinIp()  { return { 420, kFootY0 + 10, 506, kFootY1 - 10 }; }
RectI RcBtnRefresh() { return { 548, kFootY0 + 8, 720, kFootY1 - 8 }; }
RectI RcBtnConnect() { return { 732, kFootY0 + 8, 938, kFootY1 - 8 }; }
RectI RcBtnBack()    { return { 950, kFootY0 + 8, 1098, kFootY1 - 8 }; }

HitKind HitTest(int x, int y, int rowCount, int scroll, int& outRow)
{
    outRow = -1;
    if (x < 0 || y < 0 || x >= W || y >= H) return kHitNone;
    if (RcTcpPill().Hit(x, y)) return kHitTcpPill;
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
    if (RcBtnRefresh().Hit(x, y)) return kHitBtnRefresh;
    if (RcBtnConnect().Hit(x, y)) return kHitBtnConnect;
    if (RcBtnBack().Hit(x, y)) return kHitBtnBack;
    return kHitNone;
}

void ClampSelectionLocked(const std::vector<DisplayRow>& rows)
{
    if (rows.empty()) {
        g_selIdx = -1;
        g_scroll = 0;
        return;
    }
    if (!g_selId.empty()) {
        for (int i = 0; i < (int)rows.size(); i++) {
            if (rows[i].srv.id == g_selId) { g_selIdx = i; break; }
        }
    }
    if (g_selIdx < 0) g_selIdx = 0;
    if (g_selIdx >= (int)rows.size()) g_selIdx = (int)rows.size() - 1;
    g_selId = rows[g_selIdx].srv.id;
    int maxScroll = std::max(0, (int)rows.size() - kVisRows);
    if (g_scroll < 0) g_scroll = 0;
    if (g_scroll > maxScroll) g_scroll = maxScroll;
}

void EnsureSelVisibleLocked(int totalRows)
{
    if (g_selIdx < 0) return;
    if (g_selIdx < g_scroll) g_scroll = g_selIdx;
    else if (g_selIdx >= g_scroll + kVisRows) g_scroll = g_selIdx - kVisRows + 1;
    int maxScroll = std::max(0, totalRows - kVisRows);
    if (g_scroll < 0) g_scroll = 0;
    if (g_scroll > maxScroll) g_scroll = maxScroll;
}

void QueueConnectSelectedLocked(const std::vector<DisplayRow>& rows)
{
    if (g_selIdx < 0 || g_selIdx >= (int)rows.size()) return;
    const DisplayRow& r = rows[g_selIdx];
    if (r.missingMap) { VRSound(kSndBeep); return; }
    VRSound(kSndTake);
    g_acts.push_back({ kActConnectId, r.srv.id, r.hostW });
}

void HandleClickLocked(int x, int y, bool isDblClick)
{
    const NetUiState st = GetEffectiveState();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);

    int row = -1;
    HitKind hk = HitTest(x, y, (int)rows.size(), g_scroll, row);
    g_ipFocused = (hk == kHitIpBox);

    std::wstring jWho; bool jFail = false;
    const bool joining = NativeUiIsJoinPending(jWho, jFail) && !jFail;

    switch (hk) {
    case kHitTcpPill:
        VRSound(kSndBeep);
        g_acts.push_back({ kActToggleTcp, "", L"" });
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
    case kHitBtnRefresh:
        VRSound(kSndBeep);
        g_acts.push_back({ kActRefresh, "", L"" });
        break;
    case kHitBtnConnect:
        if (joining) {
            VRSound(kSndBeep);
            g_acts.push_back({ kActCancelJoin, "", L"" });
        } else {
            QueueConnectSelectedLocked(rows);
        }
        break;
    case kHitBtnBack:
        VRSound(kSndBeep);
        if (g_demo.load(std::memory_order_relaxed)) {
            g_demo.store(false, std::memory_order_relaxed);
            g_open.store(false, std::memory_order_relaxed);
        } else {
            g_closeReq.store(true, std::memory_order_relaxed);
            g_open.store(false, std::memory_order_relaxed);
        }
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
    uint32_t inv = 255 - sa;
    uint32_t db = dst & 0xFF, dg = (dst >> 8) & 0xFF, dr = (dst >> 16) & 0xFF, da = (dst >> 24) & 0xFF;
    uint32_t pr = ((uint32_t)sr * sa + dr * inv + 127) / 255;
    uint32_t pg = ((uint32_t)sg * sa + dg * inv + 127) / 255;
    uint32_t pb = ((uint32_t)sb * sa + db * inv + 127) / 255;
    uint32_t pa = sa + (da * inv + 127) / 255;
    if (pr > 255) pr = 255; if (pg > 255) pg = 255; if (pb > 255) pb = 255; if (pa > 255) pa = 255;
    dst = pb | (pg << 8) | (pr << 16) | (pa << 24);
}

void FillRectGrad(uint32_t* buf, int x0, int y0, int x1, int y1,
                  uint8_t r0, uint8_t g0, uint8_t b0, uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a, int chamfer = 0)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int h = std::max(1, y1 - y0 - 1);
    for (int y = cy0; y < cy1; y++) {
        float t = (float)(y - y0) / (float)h;
        uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
        uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
        uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
        int cutL = 0, cutR = 0;
        if (chamfer > 0) {
            if (y - y0 < chamfer) { cutL = chamfer - (y - y0); cutR = cutL; }
            else if (y1 - 1 - y < chamfer) { cutL = chamfer - (y1 - 1 - y); cutR = cutL; }
        }
        int rx0 = std::max(cx0, x0 + cutL);
        int rx1 = std::min(cx1, x1 - cutR);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = rx0; x < rx1; x++) BlendPx(row[x], r, g, b, a);
    }
}

void DrawRectBorder(uint32_t* buf, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a, int chamfer = 0)
{
    auto px = [&](int x, int y) {
        if (x >= 0 && x < W && y >= 0 && y < H) BlendPx(buf[(size_t)y * W + x], r, g, b, a);
    };
    for (int x = x0 + chamfer; x < x1 - chamfer; x++) { px(x, y0); px(x, y1 - 1); }
    for (int y = y0 + chamfer; y < y1 - chamfer; y++) { px(x0, y); px(x1 - 1, y); }
    for (int i = 0; i <= chamfer; i++) {
        px(x0 + chamfer - i, y0 + i);
        px(x1 - 1 - chamfer + i, y0 + i);
        px(x0 + chamfer - i, y1 - 1 - i);
        px(x1 - 1 - chamfer + i, y1 - 1 - i);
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
    DrawTextW(dc, txt, -1, &rc, fmt | DT_SINGLELINE | DT_NOPREFIX);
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
    else if (pingMs < 0) { bars = 3; r = 64; g = 205; b = 248; } // Steam P2P
    else if (pingMs < 60) { bars = 3; r = 74; g = 224; b = 128; }
    else if (pingMs < 140) { bars = 2; r = 246; g = 196; b = 64; }
    else { bars = 1; r = 244; g = 88; b = 80; }
    const int hs[3] = { 6, 10, 14 };
    for (int i = 0; i < 3; i++) {
        int bx = x + i * 5;
        int by0 = y + (14 - hs[i]);
        bool on = i < bars;
        FillRectGrad(buf, bx, by0, bx + 3, y + 14, on ? r : 46, on ? g : 62, on ? b : 78,
                     on ? r : 46, on ? g : 62, on ? b : 78, on ? 245 : 170);
    }
}

void DrawFlatCursor(uint32_t* buf, int cx, int cy)
{
    if (cx < 0 || cy < 0 || cx >= W || cy >= H) return;
    static const char* kCur[16] = {
        "X...............",
        "XX..............",
        "X.X.............",
        "X..X............",
        "X...X...........",
        "X....X..........",
        "X.....X.........",
        "X......X........",
        "X.......X.......",
        "X........X......",
        "X.....XXXXX.....",
        "X..X..X.........",
        "X.X.X..X........",
        "XX..X..X........",
        "X....X..X.......",
        ".....XXXX.......",
    };
    for (int y = 0; y < 16; y++) {
        int py = cy + y; if (py < 0 || py >= H) continue;
        bool inside = false;
        for (int x = 0; x < 16; x++) {
            int px = cx + x; if (px < 0 || px >= W) continue;
            char c = kCur[y][x];
            if (c == 'X') {
                BlendPx(buf[(size_t)py * W + px], 8, 16, 26, 255);
                inside = !inside;
            } else if (inside && y < 11) {
                BlendPx(buf[(size_t)py * W + px], 92, 232, 255, 255);
            }
        }
    }
}

// Render full 1120x620 premultiplied BGRA canvas
void RenderCanvas(std::vector<uint32_t>& out)
{
    out.assign((size_t)W * H, 0);
    uint32_t* buf = out.data();

    NetUiState st;
    int tab, modeFilter, sortCol, selIdx, scroll, ptrX, ptrY, hoverRow;
    bool sortAsc, ipFocused, drawCursor;
    HitKind hoverKind;
    std::string ipText;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        tab = g_tab; modeFilter = g_modeFilter; sortCol = g_sortCol; sortAsc = g_sortAsc;
        selIdx = g_selIdx; scroll = g_scroll; ipFocused = g_ipFocused; ipText = g_ipText;
        ptrX = g_ptrX; ptrY = g_ptrY; hoverKind = g_hoverKind; hoverRow = g_hoverRow;
        drawCursor = g_drawCursor && g_ptrActive;
    }
    st = GetEffectiveState();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, tab, modeFilter, sortCol, sortAsc, counts);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ClampSelectionLocked(rows);
        selIdx = g_selIdx;
        scroll = g_scroll;
    }

    std::wstring joinWho; bool joinFailed = false;
    const bool joinActive = NativeUiIsJoinPending(joinWho, joinFailed);
    const bool joiningNow = joinActive && !joinFailed;

    // 1. Main WFC chamfered gunmetal chassis
    FillRectGrad(buf, 0, 0, W, H, 10, 17, 26, 7, 13, 20, 240, 16);
    // Subtle Cybertron horizontal scanlines
    for (int y = 2; y < H - 2; y += 3) {
        uint32_t* row = buf + (size_t)y * W;
        for (int x = 16; x < W - 16; x++) {
            uint32_t p = row[x];
            if (!(p >> 24)) continue;
            uint32_t b = ((p & 0xFF) * 242) >> 8;
            uint32_t g = (((p >> 8) & 0xFF) * 242) >> 8;
            uint32_t r = (((p >> 16) & 0xFF) * 242) >> 8;
            row[x] = b | (g << 8) | (r << 16) | (p & 0xFF000000u);
        }
    }
    DrawRectBorder(buf, 0, 0, W, H, 38, 66, 92, 255, 16);
    DrawRectBorder(buf, 2, 2, W - 2, H - 2, 58, 196, 242, 160, 15);

    // Prepare GDI text mask DIB
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return; }
    HGDIOBJ ob = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    uint32_t* mask = (uint32_t*)bits;

    HFONT fTitle = CreateFontW(-26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fTab   = CreateFontW(-18, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fCol   = CreateFontW(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fRow   = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fSmall = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fBtn   = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");

    // 2. Header Bar
    FillRectGrad(buf, 4, 4, W - 4, kHdrY1, 18, 32, 48, 12, 22, 34, 245, 12);
    FillRectGrad(buf, 20, 13, 25, 43, 58, 208, 252, 32, 150, 210, 255);
    FillRectGrad(buf, 20, kHdrY1 - 2, W - 20, kHdrY1, 52, 185, 236, 52, 185, 236, 170);
    DrawTextMasked(dc, mask, buf, fTitle,
                   en ? L"SERVER BROWSER" : L"\u0411\u0420\u0410\u0423\u0417\u0415\u0420 \u0421\u0415\u0420\u0412\u0415\u0420\u041E\u0412",
                   36, 10, 360, 46, DT_LEFT | DT_VCENTER, 232, 246, 255);

    // Header right: Steam status + counts + TCP toggle pill
    int totalPlayers = 0;
    for (const auto& r : rows) totalPlayers += r.srv.players;
    wchar_t hdrStat[192] = L"";
    if (st.busy) {
        swprintf_s(hdrStat, en ? L"%s  \x00B7  SCANNING..." : L"%s  \x00B7  \u041F\u041E\u0418\u0421\u041A...",
                   st.bridgeOnline ? (L"STEAM: " + ClipW(Utf8ToW(st.steamName), 14)).c_str() : L"LAN / IP");
    } else {
        swprintf_s(hdrStat, en ? L"%s  \x00B7  SERVERS: %d  \x00B7  PLAYERS: %d"
                               : L"%s  \x00B7  \u0421\u0415\u0420\u0412\u0415\u0420\u041E\u0412: %d  \x00B7  \u0418\u0413\u0420\u041E\u041A\u041E\u0412: %d",
                   st.bridgeOnline ? (L"STEAM: " + ClipW(Utf8ToW(st.steamName), 14)).c_str() : L"LAN / IP",
                   (int)rows.size(), totalPlayers);
    }
    DrawTextMasked(dc, mask, buf, fSmall, hdrStat, 360, 12, 956, 42, DT_RIGHT | DT_VCENTER,
                   st.bridgeOnline ? 148 : 244, st.bridgeOnline ? 236 : 194, st.bridgeOnline ? 196 : 96);

    RectI rcTcp = RcTcpPill();
    bool tcpHov = (hoverKind == kHitTcpPill);
    FillRectGrad(buf, rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1,
                 st.tcpDriver ? (tcpHov ? 26 : 18) : (tcpHov ? 66 : 48),
                 st.tcpDriver ? (tcpHov ? 66 : 48) : (tcpHov ? 30 : 22),
                 st.tcpDriver ? (tcpHov ? 88 : 66) : (tcpHov ? 30 : 22),
                 st.tcpDriver ? 14 : 34, st.tcpDriver ? 36 : 16, st.tcpDriver ? 52 : 16, 235, 5);
    DrawRectBorder(buf, rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1,
                   st.tcpDriver ? 72 : 224, st.tcpDriver ? 204 : 88, st.tcpDriver ? 242 : 82, 220, 5);
    DrawTextMasked(dc, mask, buf, fCol,
                   st.tcpDriver ? (en ? L"TCP: ON" : L"TCP: \u0412\u041A\u041B")
                                : (en ? L"TCP: OFF" : L"TCP: \u0412\u042B\u041A\u041B"),
                   rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1, DT_CENTER | DT_VCENTER,
                   st.tcpDriver ? 198 : 255, st.tcpDriver ? 244 : 180, st.tcpDriver ? 255 : 175);

    // 3. CS 1.6 Source Tabs + Mode Filter
    const wchar_t* kTabNamesRu[4] = { L"\u0412\u0421\u0415", L"STEAM", L"LAN", L"\u0418\u0417\u0411\u0420\u0410\u041D\u041D\u041E\u0415" };
    const wchar_t* kTabNamesEn[4] = { L"ALL", L"STEAM", L"LAN", L"FAVORITES" };
    for (int i = 0; i < 4; i++) {
        RectI rc = RcTab(i);
        bool act = (tab == i);
        bool hov = (hoverKind == (HitKind)(kHitTab0 + i));
        FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                     act ? 28 : (hov ? 22 : 13), act ? 54 : (hov ? 40 : 23), act ? 76 : (hov ? 58 : 35),
                     act ? 18 : 10, act ? 36 : 18, act ? 54 : 28, 240, 6);
        DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                       act ? 72 : (hov ? 64 : 34), act ? 214 : (hov ? 150 : 58), act ? 252 : (hov ? 190 : 80), 230, 6);
        if (act) FillRectGrad(buf, rc.x0 + 6, rc.y0, rc.x1 - 6, rc.y0 + 3, 76, 224, 255, 76, 224, 255, 255);
        wchar_t lbl[64];
        swprintf_s(lbl, L"%s (%d)", en ? kTabNamesEn[i] : kTabNamesRu[i], counts[i]);
        DrawTextMasked(dc, mask, buf, fTab, lbl, rc.x0, rc.y0 + 2, rc.x1, rc.y1, DT_CENTER | DT_VCENTER,
                       act ? 250 : (hov ? 215 : 150), act ? 253 : (hov ? 235 : 178), act ? 255 : (hov ? 248 : 200));
    }

    const wchar_t* kModeFiltRu[5] = {
        L"\u0420\u0415\u0416\u0418\u041C: \u0412\u0421\u0415",
        L"\u0420\u0415\u0416\u0418\u041C: \u042D\u0421\u041A\u0410\u041B\u0410\u0426\u0418\u042F",
        L"\u0420\u0415\u0416\u0418\u041C: \u041A\u041E\u041E\u041F",
        L"\u0420\u0415\u0416\u0418\u041C: PvP",
        L"\u0420\u0415\u0416\u0418\u041C: \u0414\u0415\u0421\u0422\u0420\u041E\u0415\u0420"
    };
    const wchar_t* kModeFiltEn[5] = { L"MODE: ALL", L"MODE: ESCALATION", L"MODE: CO-OP", L"MODE: PVP", L"MODE: DESTROYER" };
    RectI rcMf = RcModeFilter();
    bool mfHov = (hoverKind == kHitModeFilter);
    FillRectGrad(buf, rcMf.x0, rcMf.y0, rcMf.x1, rcMf.y1, mfHov ? 26 : 16, mfHov ? 46 : 28, mfHov ? 66 : 42, 12, 22, 34, 240, 5);
    DrawRectBorder(buf, rcMf.x0, rcMf.y0, rcMf.x1, rcMf.y1,
                   modeFilter ? 255 : 58, modeFilter ? 168 : 164, modeFilter ? 56 : 210, 220, 5);
    DrawTextMasked(dc, mask, buf, fCol, en ? kModeFiltEn[modeFilter] : kModeFiltRu[modeFilter],
                   rcMf.x0 + 8, rcMf.y0, rcMf.x1 - 8, rcMf.y1, DT_CENTER | DT_VCENTER,
                   modeFilter ? 255 : 196, modeFilter ? 216 : 230, modeFilter ? 132 : 246);

    // 4. Sortable Column Headers
    FillRectGrad(buf, kTableX0, kColY0, kScrollX1, kColY1, 20, 36, 52, 14, 26, 40, 245);
    DrawRectBorder(buf, kTableX0, kColY0, kScrollX1, kColY1, 48, 86, 118, 220);
    const wchar_t* kColsRu[6] = {
        L"\u0418\u0421\u0422.",
        L"\u0421\u0415\u0420\u0412\u0415\u0420 / \u0425\u041E\u0421\u0422",
        L"\u0420\u0415\u0416\u0418\u041C",
        L"\u041A\u0410\u0420\u0422\u0410",
        L"\u0418\u0413\u0420\u041E\u041A\u0418",
        L"\u041F\u0418\u041D\u0413"
    };
    const wchar_t* kColsEn[6] = { L"SRC", L"SERVER / HOST", L"MODE", L"MAP", L"PLAYERS", L"PING" };
    for (int i = 0; i < 6; i++) {
        RectI rc = RcCol(i);
        bool act = (sortCol == i);
        bool hov = (hoverKind == (HitKind)(kHitCol0 + i));
        if (act || hov) FillRectGrad(buf, rc.x0 + 1, rc.y0 + 1, rc.x1 - 1, rc.y1 - 1, 28, 52, 74, 18, 36, 54, 210);
        if (i > 0) FillRectGrad(buf, rc.x0, rc.y0 + 5, rc.x0 + 1, rc.y1 - 5, 52, 86, 116, 52, 86, 116, 180);
        std::wstring hdr = en ? kColsEn[i] : kColsRu[i];
        if (act) hdr += sortAsc ? L" \x25B2" : L" \x25BC";
        UINT align = (i == 0 || i == 4) ? DT_CENTER : (i == 5 ? DT_RIGHT : DT_LEFT);
        DrawTextMasked(dc, mask, buf, fCol, hdr.c_str(), rc.x0 + 8, rc.y0, rc.x1 - 8, rc.y1, align | DT_VCENTER,
                       act ? 94 : 170, act ? 228 : 204, act ? 255 : 228);
    }

    // 5. Scrollable Server List Viewport
    FillRectGrad(buf, kTableX0, kRowY0, kTableX1, kListY1, 7, 12, 19, 6, 10, 16, 245);
    DrawRectBorder(buf, kTableX0, kRowY0, kTableX1, kListY1, 34, 58, 80, 220);

    if (rows.empty()) {
        const wchar_t* emptyMsg = st.busy
            ? (en ? L"Scanning Steam, LAN and saved servers..."
                  : L"\u041F\u043E\u0438\u0441\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432 Steam, LAN \u0438 \u0438\u0437\u0431\u0440\u0430\u043D\u043D\u044B\u0445...")
            : (en ? L"No servers found  \x00B7  Press Refresh (F5 / X) or connect via Direct IP below"
                  : L"\u0421\u0435\u0440\u0432\u0435\u0440\u044B \u043D\u0435 \u043D\u0430\u0439\u0434\u0435\u043D\u044B  \x00B7  \u041D\u0430\u0436\u043C\u0438\u0442\u0435 \u00AB\u041E\u0431\u043D\u043E\u0432\u0438\u0442\u044C\u00BB (F5 / X) \u0438\u043B\u0438 \u0432\u0432\u0435\u0434\u0438\u0442\u0435 IP \u043D\u0438\u0436\u0435");
        DrawTextMasked(dc, mask, buf, fRow, emptyMsg, kTableX0 + 24, kRowY0, kTableX1 - 24, kListY1,
                       DT_CENTER | DT_VCENTER, 148, 178, 204);
    } else {
        for (int vi = 0; vi < kVisRows; vi++) {
            int ri = scroll + vi;
            if (ri >= (int)rows.size()) break;
            const DisplayRow& r = rows[ri];
            int y0 = kRowY0 + vi * kRowH;
            int y1 = y0 + kRowH;
            bool isSel = (ri == selIdx);
            bool isHov = (hoverKind == kHitRow && hoverRow == ri);

            if (isSel) {
                // WFC signature glowing amber-orange selection bar
                FillRectGrad(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 204, 102, 20, 134, 58, 10, 240);
                FillRectGrad(buf, kTableX0 + 1, y0 + 1, kTableX0 + 5, y1 - 1, 255, 196, 84, 255, 148, 36, 255);
                DrawRectBorder(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 255, 174, 62, 235);
            } else if (isHov) {
                FillRectGrad(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 22, 46, 68, 16, 34, 52, 230);
                FillRectGrad(buf, kTableX0 + 1, y0 + 2, kTableX0 + 4, y1 - 2, 68, 212, 255, 68, 212, 255, 220);
            } else if (vi & 1) {
                FillRectGrad(buf, kTableX0 + 1, y0, kTableX1 - 1, y1, 13, 22, 34, 13, 22, 34, 210);
            }
            if (!isSel) FillRectGrad(buf, kTableX0 + 2, y1 - 1, kTableX1 - 2, y1, 24, 40, 56, 24, 40, 56, 160);

            // Col 0: Source pill (STM / LAN / IP)
            const wchar_t* srcLbl = (r.srv.source == kSrvSteam) ? L"STM" : (r.srv.source == kSrvLan ? L"LAN" : L"IP");
            uint8_t sr = (r.srv.source == kSrvSteam) ? 42 : (r.srv.source == kSrvLan ? 38 : 196);
            uint8_t sg = (r.srv.source == kSrvSteam) ? 148 : (r.srv.source == kSrvLan ? 168 : 126);
            uint8_t sb = (r.srv.source == kSrvSteam) ? 202 : (r.srv.source == kSrvLan ? 96 : 36);
            FillRectGrad(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, sr / 3, sg / 3, sb / 3, sr / 4, sg / 4, sb / 4, 230, 3);
            DrawRectBorder(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, sr, sg, sb, 220, 3);
            DrawTextMasked(dc, mask, buf, fSmall, srcLbl, kColX[0] + 12, y0 + 6, kColX[1] - 12, y1 - 6, DT_CENTER | DT_VCENTER,
                           isSel ? 255 : (uint8_t)std::min(255, sr + 80), isSel ? 255 : (uint8_t)std::min(255, sg + 70),
                           isSel ? 255 : (uint8_t)std::min(255, sb + 70));

            // Col 1: Server / Host name + tags
            std::wstring nm = r.hostW;
            if (r.srv.isLocalSelf) nm += en ? L" (you)" : L" (\u0432\u044B)";
            if (r.missingMap) nm += en ? L" [NO MAP]" : L" [\u041D\u0415\u0422 \u041A\u0410\u0420\u0422\u042B]";
            uint8_t nr = isSel ? 255 : (r.missingMap ? 244 : 226);
            uint8_t ng = isSel ? 255 : (r.missingMap ? 124 : 238);
            uint8_t nb = isSel ? 255 : (r.missingMap ? 116 : 250);
            DrawTextMasked(dc, mask, buf, fRow, nm.c_str(), kColX[1] + 8, y0, kColX[2] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, nr, ng, nb);

            // Col 2: Mode
            DrawTextMasked(dc, mask, buf, fRow, r.modeW.c_str(), kColX[2] + 8, y0, kColX[3] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                           isSel ? 255 : 176, isSel ? 242 : 212, isSel ? 222 : 236);

            // Col 3: Map
            DrawTextMasked(dc, mask, buf, fRow, r.mapW.c_str(), kColX[3] + 8, y0, kColX[4] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                           isSel ? 255 : (r.missingMap ? 240 : 196), isSel ? 246 : (r.missingMap ? 116 : 216),
                           isSel ? 234 : (r.missingMap ? 110 : 234));

            // Col 4: Players
            wchar_t plBuf[32] = L"---";
            if (r.srv.maxPlayers > 0) swprintf_s(plBuf, L"%d / %d", r.srv.players, r.srv.maxPlayers);
            bool full = (r.srv.maxPlayers > 0 && r.srv.players >= r.srv.maxPlayers);
            uint8_t pr = isSel ? 255 : (full ? 246 : (r.srv.players > 0 ? 116 : 150));
            uint8_t pg = isSel ? 255 : (full ? 114 : (r.srv.players > 0 ? 234 : 172));
            uint8_t pb = isSel ? 255 : (full ? 104 : (r.srv.players > 0 ? 156 : 192));
            DrawTextMasked(dc, mask, buf, fRow, plBuf, kColX[4] + 4, y0, kColX[5] - 4, y1, DT_CENTER | DT_VCENTER, pr, pg, pb);

            // Col 5: Ping bars + ms
            DrawPingBars(buf, kColX[5] + 10, y0 + 11, r.srv.pingMs, r.srv.online);
            wchar_t pngBuf[32];
            uint8_t qr = 152, qg = 176, qb = 196;
            if (!r.srv.online) { wcscpy_s(pngBuf, L"---"); }
            else if (r.srv.pingMs < 0) { wcscpy_s(pngBuf, L"P2P"); qr = 94; qg = 224; qb = 255; }
            else {
                swprintf_s(pngBuf, en ? L"%d ms" : L"%d \u043C\u0441", r.srv.pingMs);
                if (r.srv.pingMs < 60) { qr = 96; qg = 234; qb = 142; }
                else if (r.srv.pingMs < 140) { qr = 250; qg = 204; qb = 82; }
                else { qr = 248; qg = 104; qb = 96; }
            }
            if (isSel) { qr = 255; qg = 250; qb = 240; }
            DrawTextMasked(dc, mask, buf, fRow, pngBuf, kColX[5] + 30, y0, kColX[6] - 10, y1, DT_RIGHT | DT_VCENTER, qr, qg, qb);
        }
    }

    // Vertical Scrollbar
    FillRectGrad(buf, kScrollX0, kRowY0, kScrollX1, kListY1, 10, 18, 28, 10, 18, 28, 235);
    DrawRectBorder(buf, kScrollX0, kRowY0, kScrollX1, kListY1, 34, 58, 80, 200);
    {
        int total = std::max(1, (int)rows.size());
        int trackH = kListY1 - kRowY0 - 4;
        int thumbH = total <= kVisRows ? trackH : std::max(28, (trackH * kVisRows) / total);
        int maxScr = std::max(1, total - kVisRows);
        int thumbY = kRowY0 + 2 + (total <= kVisRows ? 0 : ((trackH - thumbH) * scroll) / maxScr);
        bool scHov = (hoverKind == kHitScroll) || g_scrollDragging;
        FillRectGrad(buf, kScrollX0 + 2, thumbY, kScrollX1 - 2, thumbY + thumbH,
                     scHov ? 76 : 46, scHov ? 206 : 124, scHov ? 248 : 168,
                     scHov ? 46 : 32, scHov ? 156 : 86, scHov ? 202 : 122, 240, 2);
    }

    // 6. Selected Server Detail & Connection Status Strip
    FillRectGrad(buf, kTableX0, kDetY0, kScrollX1, kDetY1, 12, 22, 34, 9, 16, 26, 240, 6);
    DrawRectBorder(buf, kTableX0, kDetY0, kScrollX1, kDetY1,
                   joiningNow ? 255 : (joinFailed ? 236 : 44),
                   joiningNow ? 174 : (joinFailed ? 78 : 82),
                   joiningNow ? 52 : (joinFailed ? 72 : 112), 220, 6);
    if (joiningNow) {
        std::wstring msg = (en ? L"CONNECTING TO: " : L"\u041F\u041E\u0414\u041A\u041B\u042E\u0427\u0415\u041D\u0418\u0415 \u041A: ") + joinWho + L"...";
        DrawTextMasked(dc, mask, buf, fTab, msg.c_str(), kTableX0 + 16, kDetY0 + 6, kScrollX1 - 16, kDetY0 + 32,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 255, 206, 98);
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Waiting for server response (timeout 25s). Click CANCEL to abort."
                          : L"\u041E\u0436\u0438\u0434\u0430\u043D\u0438\u0435 \u043E\u0442\u0432\u0435\u0442\u0430 \u0441\u0435\u0440\u0432\u0435\u0440\u0430 (\u0442\u0430\u0439\u043C\u0430\u0443\u0442 25 \u0441). \u041D\u0430\u0436\u043C\u0438\u0442\u0435 \u00AB\u041E\u0422\u041C\u0415\u041D\u0410\u00BB \u0434\u043B\u044F \u0441\u0431\u0440\u043E\u0441\u0430.",
                       kTableX0 + 16, kDetY0 + 30, kScrollX1 - 16, kDetY1 - 4, DT_LEFT | DT_VCENTER, 210, 224, 238);
    } else if (joinFailed) {
        std::wstring msg = (en ? L"NO ANSWER: " : L"\u041D\u0415\u0422 \u041E\u0422\u0412\u0415\u0422\u0410: ") + joinWho;
        DrawTextMasked(dc, mask, buf, fTab, msg.c_str(), kTableX0 + 16, kDetY0 + 6, kScrollX1 - 16, kDetY0 + 32,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 255, 118, 108);
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Server did not reply within 25s; connection cancelled."
                          : L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043D\u0435 \u043E\u0442\u0432\u0435\u0442\u0438\u043B \u0437\u0430 25 \u0441; \u043F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u043E\u0442\u043C\u0435\u043D\u0435\u043D\u043E.",
                       kTableX0 + 16, kDetY0 + 30, kScrollX1 - 16, kDetY1 - 4, DT_LEFT | DT_VCENTER, 232, 180, 176);
    } else if (selIdx >= 0 && selIdx < (int)rows.size()) {
        const DisplayRow& r = rows[selIdx];
        std::wstring line1 = (en ? L"HOST: " : L"\u0425\u041E\u0421\u0422: ") + r.hostW + L"   \x00B7   " + r.modeW + L" \x2014 " + r.mapW;
        std::wstring line2 = r.srv.address.empty()
            ? std::wstring(en ? L"Connection: Steam P2P Lobby" : L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435: Steam P2P")
            : std::wstring(en ? L"Address: " : L"\u0410\u0434\u0440\u0435\u0441: ") + Utf8ToW(r.srv.address);
        if (r.missingMap) {
            line2 += (en ? L"   \x00B7   MISSING MAP: " : L"   \x00B7   \u041D\u0415\u0422 \u0424\u0410\u0419\u041B\u0410 \u041A\u0410\u0420\u0422\u042B: ") + Utf8ToW(r.srv.map) + L".xxx";
        }
        DrawTextMasked(dc, mask, buf, fRow, line1.c_str(), kTableX0 + 14, kDetY0 + 5, kScrollX1 - 14, kDetY0 + 30,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 224, 240, 255);
        DrawTextMasked(dc, mask, buf, fSmall, line2.c_str(), kTableX0 + 14, kDetY0 + 29, kScrollX1 - 14, kDetY1 - 4,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                       r.missingMap ? 250 : 148, r.missingMap ? 124 : 184, r.missingMap ? 116 : 210);
    } else {
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Select a server to view details or double-click to connect. Use LB/RB to switch tabs."
                          : L"\u0412\u044B\u0431\u0435\u0440\u0438\u0442\u0435 \u0441\u0435\u0440\u0432\u0435\u0440 \u0434\u043B\u044F \u043F\u043E\u0434\u0440\u043E\u0431\u043D\u043E\u0441\u0442\u0435\u0439 \u0438\u043B\u0438 \u0434\u0432\u0430\u0436\u0434\u044B \u043A\u043B\u0438\u043A\u043D\u0438\u0442\u0435 \u0434\u043B\u044F \u0432\u0445\u043E\u0434\u0430. LB/RB \u2014 \u0432\u043A\u043B\u0430\u0434\u043A\u0438.",
                       kTableX0 + 14, kDetY0, kScrollX1 - 14, kDetY1, DT_LEFT | DT_VCENTER, 140, 172, 198);
    }

    // 7. Bottom Footer: Direct IP + CS 1.6 Action Buttons
    FillRectGrad(buf, 4, kFootY0, W - 4, H - 4, 13, 23, 35, 9, 16, 25, 240, 12);
    FillRectGrad(buf, 20, kFootY0, W - 20, kFootY0 + 1, 46, 86, 118, 46, 86, 118, 200);

    // Direct IP label + input box
    DrawTextMasked(dc, mask, buf, fCol, L"IP:", 22, kFootY0 + 10, 54, kFootY1 - 10, DT_LEFT | DT_VCENTER, 142, 186, 218);
    RectI rcIp = RcIpBox();
    FillRectGrad(buf, rcIp.x0, rcIp.y0, rcIp.x1, rcIp.y1, 7, 13, 20, 6, 10, 16, 245, 4);
    DrawRectBorder(buf, rcIp.x0, rcIp.y0, rcIp.x1, rcIp.y1,
                   ipFocused ? 76 : (hoverKind == kHitIpBox ? 64 : 42),
                   ipFocused ? 220 : (hoverKind == kHitIpBox ? 168 : 74),
                   ipFocused ? 255 : (hoverKind == kHitIpBox ? 212 : 100), 235, 4);
    std::wstring ipDisp = Utf8ToW(ipText);
    if (ipFocused && ((GetTickCount() / 450u) & 1u)) ipDisp += L"|";
    DrawTextMasked(dc, mask, buf, fRow, ipDisp.c_str(), rcIp.x0 + 10, rcIp.y0, rcIp.x1 - 8, rcIp.y1,
                   DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 224, 242, 255);

    auto drawSmallBtn = [&](RectI rc, const wchar_t* lbl, bool hov, bool accent) {
        FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                     accent ? (hov ? 34 : 22) : (hov ? 26 : 16),
                     accent ? (hov ? 78 : 54) : (hov ? 48 : 30),
                     accent ? (hov ? 104 : 76) : (hov ? 68 : 44),
                     12, 24, 36, 240, 5);
        DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                       accent ? 68 : 58, accent ? 202 : 112, accent ? 244 : 148, 220, 5);
        DrawTextMasked(dc, mask, buf, fCol, lbl, rc.x0, rc.y0, rc.x1, rc.y1, DT_CENTER | DT_VCENTER, 224, 244, 255);
    };
    drawSmallBtn(RcBtnSaveIp(), en ? L"+ SAVE" : L"+ \u0418\u0417\u0411\u0420.", hoverKind == kHitBtnSaveIp, false);
    drawSmallBtn(RcBtnJoinIp(), en ? L"JOIN IP" : L"\u041F\u041E IP", hoverKind == kHitBtnJoinIp, true);

    // Main action buttons with Kenney icons (VR) or key hints (flat)
    const bool showVrGlyphs = g_cfg.vrEnabled && g_cfg.vrControllers;
    const VRControllerType ctrl = VRActiveController();

    auto drawMainBtn = [&](RectI rc, const wchar_t* lbl, const wchar_t* keyHint, VRHardwareInput hw,
                           bool hov, bool primary, bool danger, bool disabled) {
        uint8_t r0, g0, b0, r1, g1, b1, br, bg, bb;
        if (disabled) {
            r0 = 16; g0 = 22; b0 = 30; r1 = 12; g1 = 16; b1 = 22; br = 42; bg = 54; bb = 68;
        } else if (danger) {
            r0 = hov ? 176 : 138; g0 = hov ? 44 : 32; b0 = hov ? 40 : 30;
            r1 = 88; g1 = 20; b1 = 20; br = 250; bg = 104; bb = 96;
        } else if (primary) {
            r0 = hov ? 236 : 198; g0 = hov ? 124 : 98; b0 = hov ? 28 : 18;
            r1 = 132; g1 = 56; b1 = 10; br = 255; bg = 186; bb = 72;
        } else {
            r0 = hov ? 28 : 18; g0 = hov ? 56 : 36; b0 = hov ? 80 : 54;
            r1 = 12; g1 = 24; b1 = 38; br = hov ? 84 : 58; bg = hov ? 220 : 176; bb = hov ? 255 : 220;
        }
        FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1, r0, g0, b0, r1, g1, b1, 242, 7);
        DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1, br, bg, bb, disabled ? 140 : 235, 7);

        int textLeft = rc.x0 + 10;
        if (showVrGlyphs && hw != kHwNone) {
            KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(hw, ctrl);
            char htag = vrprompt::HandTagForHardwareInput(hw, ctrl);
            vricon::BlitKenneyGlyphToPremul(buf, W, H, rc.x0 + 10, rc.y0 + (rc.H() - 28) / 2, 28, gid, htag, false);
            textLeft = rc.x0 + 42;
        } else if (keyHint && *keyHint) {
            FillRectGrad(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, 10, 18, 28, 8, 14, 22, 210, 3);
            DrawRectBorder(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, br, bg, bb, 150, 3);
            DrawTextMasked(dc, mask, buf, fSmall, keyHint, rc.x0 + 8, rc.y0 + 10, rc.x0 + 46, rc.y1 - 10,
                           DT_CENTER | DT_VCENTER, disabled ? 110 : 210, disabled ? 124 : 236, disabled ? 138 : 255);
            textLeft = rc.x0 + 50;
        }
        DrawTextMasked(dc, mask, buf, fBtn, lbl, textLeft, rc.y0, rc.x1 - 8, rc.y1, DT_CENTER | DT_VCENTER,
                       disabled ? 112 : 246, disabled ? 126 : 250, disabled ? 142 : 255);
    };

    const bool canConnect = !joiningNow && selIdx >= 0 && selIdx < (int)rows.size() && !rows[selIdx].missingMap;
    drawMainBtn(RcBtnRefresh(), en ? L"REFRESH" : L"\u041E\u0411\u041D\u041E\u0412\u0418\u0422\u042C", L"F5", kHwBtnX,
                hoverKind == kHitBtnRefresh, false, false, false);
    drawMainBtn(RcBtnConnect(),
                joiningNow ? (en ? L"CANCEL" : L"\u041E\u0422\u041C\u0415\u041D\u0410")
                           : (en ? L"CONNECT" : L"\u041F\u041E\u0414\u041A\u041B\u042E\u0427\u0418\u0422\u042C\u0421\u042F"),
                L"ENT", kHwBtnA, hoverKind == kHitBtnConnect, !joiningNow, joiningNow, !joiningNow && !canConnect);
    drawMainBtn(RcBtnBack(), en ? L"BACK" : L"\u041D\u0410\u0417\u0410\u0414", L"ESC", kHwBtnB,
                hoverKind == kHitBtnBack, false, false, false);

    if (drawCursor) DrawFlatCursor(buf, ptrX, ptrY);

    DeleteObject(fTitle); DeleteObject(fTab); DeleteObject(fCol);
    DeleteObject(fRow); DeleteObject(fSmall); DeleteObject(fBtn);
    SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
}

uint64_t ComputeRenderHash()
{
    NetUiState st = GetEffectiveState();
    std::wstring jw; bool jf = false;
    bool ja = NativeUiIsJoinPending(jw, jf);
    std::lock_guard<std::mutex> lk(g_mu);
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(st.version); mix(st.busy ? 1 : 0); mix(st.tcpDriver ? 1 : 0);
    mix((uint64_t)g_tab); mix((uint64_t)g_modeFilter); mix((uint64_t)g_sortCol); mix(g_sortAsc ? 1 : 0);
    mix((uint64_t)(g_selIdx + 2)); mix((uint64_t)g_scroll); mix(g_ipFocused ? 1 : 0);
    mix((uint64_t)g_hoverKind); mix((uint64_t)(g_hoverRow + 2));
    mix(g_cfg.english ? 1 : 0); mix((uint64_t)VRActiveController());
    mix(ja ? 1 : 0); mix(jf ? 1 : 0);
    if (g_ipFocused) mix(GetTickCount() / 450u);
    if (g_drawCursor && g_ptrActive) { mix((uint64_t)(g_ptrX + 10)); mix((uint64_t)(g_ptrY + 10)); }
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
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        g_closeReq.store(false, std::memory_order_relaxed);
        g_ipFocused = false;
        g_scrollDragging = false;
        g_renderHash = 0;
        g_autoRefreshAt = GetTickCount() + 15000u;
        if (!g_demo.load(std::memory_order_relaxed))
            g_acts.push_back({ kActRefresh, "", L"" });
        Log("netui: CS-style Server Browser opened");
    } else if (!open && prev) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ipFocused = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        Log("netui: CS-style Server Browser closed");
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
        default: break;
        }
    }
}

static std::atomic<float> g_vpU0{ kServerBrowserU0 };
static std::atomic<float> g_vpV0{ kServerBrowserV0 };
static std::atomic<float> g_vpU1{ kServerBrowserU1 };
static std::atomic<float> g_vpV1{ kServerBrowserV1 };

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
    // WFC's 16:9 menu frame inside the backbuffer (letterboxed vertically on square VR backbuffers)
    const float menuW = std::min(fw, fh * (16.0f / 9.0f));
    const float menuH = std::min(fh, fw * (9.0f / 16.0f));
    const float maxW  = menuW * 0.76f;
    const float maxH  = menuH * 0.70f;
    const float panelAspect = (float)kServerBrowserW / (float)kServerBrowserH;
    float pw = maxW;
    float ph = pw / panelAspect;
    if (ph > maxH) {
        ph = maxH;
        pw = ph * panelAspect;
    }
    const float cx = fw * 0.50f;
    const float cy = fh * 0.50f + menuH * 0.02f; // slightly below center to clear native top header
    u0 = (cx - pw * 0.5f) / fw;
    u1 = (cx + pw * 0.5f) / fw;
    v0 = (cy - ph * 0.5f) / fh;
    v1 = (cy + ph * 0.5f) / fh;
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
        g_ptrX = g_ptrY = -1;
        g_hoverKind = kHitNone;
        g_hoverRow = -1;
        g_ptrDown = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        return;
    }
    int cx = 0, cy = 0;
    MapClientUVToCanvas(u, v, cx, cy);
    g_ptrX = cx; g_ptrY = cy;

    NetUiState st = GetEffectiveState();
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);

    if (fabsf(wheelDelta) > 0.01f) {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        g_scroll = std::max(0, std::min(maxScroll, g_scroll + (wheelDelta > 0.0f ? -1 : 1)));
    }

    int hr = -1;
    HitKind hk = HitTest(cx, cy, (int)rows.size(), g_scroll, hr);
    g_hoverKind = hk;
    g_hoverRow = hr;
    g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);

    if (pressed && !g_ptrDown) {
        HandleClickLocked(cx, cy, false);
    } else if (pressed && g_scrollDragging) {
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
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return true;
        }
        return false;
    }
    case WM_MOUSEMOVE: {
        RECT clip = {};
        if (GetClipCursor(&clip) && (clip.right - clip.left <= 4 || clip.bottom - clip.top <= 4))
            ClipCursor(nullptr);
        RECT cr = {};
        if (GetClientRect(hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
            float u = (float)(short)LOWORD(lParam) / (float)cr.right;
            float v = (float)(short)HIWORD(lParam) / (float)cr.bottom;
            CURSORINFO ci = { sizeof(ci) };
            bool osCurVis = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
            ServerBrowserPointer(u, v, (wParam & MK_LBUTTON) != 0, 0.0f, true, !osCurVis);
        }
        return true;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        int cx = 0, cy = 0;
        if (clientToUV(cx, cy)) {
            CURSORINFO ci = { sizeof(ci) };
            bool osCurVis = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
            std::lock_guard<std::mutex> lk(g_mu);
            g_ptrActive = true; g_drawCursor = !osCurVis; g_ptrX = cx; g_ptrY = cy; g_ptrDown = true;
            NetUiState st = GetEffectiveState();
            int counts[4] = {};
            auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
            ClampSelectionLocked(rows);
            int hr = -1;
            HitKind hk = HitTest(cx, cy, (int)rows.size(), g_scroll, hr);
            g_hoverKind = hk;
            g_hoverRow = hr;
            g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);
            HandleClickLocked(cx, cy, msg == WM_LBUTTONDBLCLK);
        }
        return true;
    }
    case WM_LBUTTONUP: {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ptrDown = false;
        g_scrollDragging = false;
        return true;
    }
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_KEYUP:
        return true;
    case WM_MOUSEWHEEL: {
        short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        std::lock_guard<std::mutex> lk(g_mu);
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        g_scroll = std::max(0, std::min(maxScroll, g_scroll + (delta > 0 ? -1 : 1)));
        return true;
    }
    case WM_KEYDOWN: {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        ClampSelectionLocked(rows);

        if (wParam == VK_ESCAPE) {
            if (g_ipFocused) { g_ipFocused = false; return true; }
            if (g_demo.load(std::memory_order_relaxed)) { g_demo.store(false); g_open.store(false); }
            else { g_closeReq.store(true); g_open.store(false); }
            return true;
        }
        if (g_ipFocused) {
            if (wParam == VK_BACK && !g_ipText.empty()) { g_ipText.pop_back(); return true; }
            if (wParam == VK_RETURN && !g_ipText.empty()) {
                g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) });
                return true;
            }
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
        if (wParam == VK_UP && !rows.empty()) {
            g_selIdx = std::max(0, g_selIdx - 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
        }
        if (wParam == VK_DOWN && !rows.empty()) {
            g_selIdx = std::min((int)rows.size() - 1, g_selIdx + 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
        }
        if (wParam == VK_PRIOR && !rows.empty()) {
            g_selIdx = std::max(0, g_selIdx - kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
        }
        if (wParam == VK_NEXT && !rows.empty()) {
            g_selIdx = std::min((int)rows.size() - 1, g_selIdx + kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
        }
        if (wParam == VK_F5) { g_acts.push_back({ kActRefresh, "", L"" }); return true; }
        if (wParam == VK_RETURN) { QueueConnectSelectedLocked(rows); return true; }
        if (wParam == VK_TAB) { g_tab = (g_tab + 1) % 4; g_scroll = 0; return true; }
        return true;
    }
    case WM_CHAR: {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_ipFocused) return true;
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

    int stickDir = (pad.sThumbLY > 16000) ? -1 : (pad.sThumbLY < -16000 ? 1 : 0);
    if (btn & XINPUT_GAMEPAD_DPAD_UP) stickDir = -1;
    else if (btn & XINPUT_GAMEPAD_DPAD_DOWN) stickDir = 1;

    DWORD now = GetTickCount();
    int move = 0;
    if (stickDir != 0) {
        if (stickDir != g_prevStickDir) { move = stickDir; g_repNext = now + 320u; }
        else if ((int)(now - g_repNext) >= 0) { move = stickDir; g_repNext = now + 95u; }
    }
    g_prevStickDir = stickDir;

    if (move != 0 || pressed != 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        ClampSelectionLocked(rows);

        if (move != 0 && !rows.empty()) {
            g_selIdx = std::max(0, std::min((int)rows.size() - 1, g_selIdx + move));
            g_selId = rows[g_selIdx].srv.id;
            EnsureSelVisibleLocked((int)rows.size());
            VRSound(kSndHover);
        }
        if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) { g_tab = (g_tab + 3) % 4; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) { g_tab = (g_tab + 1) % 4; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_Y) { g_modeFilter = (g_modeFilter + 1) % 5; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_X) { g_acts.push_back({ kActRefresh, "", L"" }); VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_A) { QueueConnectSelectedLocked(rows); }
        if (pressed & XINPUT_GAMEPAD_B) {
            VRSound(kSndBeep);
            if (g_demo.load(std::memory_order_relaxed)) { g_demo.store(false); g_open.store(false); }
            else { g_closeReq.store(true); g_open.store(false); }
        }
    }

    // Swallow all gamepad inputs so hidden Scaleform playlists never react
    pad.wButtons = 0;
    pad.bLeftTrigger = pad.bRightTrigger = 0;
    pad.sThumbLX = pad.sThumbLY = pad.sThumbRX = pad.sThumbRY = 0;
    return true;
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
            // Composite over dark Cybertron backdrop (12, 18, 26)
            row[x * 3 + 0] = (uint8_t)std::min<uint32_t>(255, (c & 0xFF) + (26 * inv) / 255);
            row[x * 3 + 1] = (uint8_t)std::min<uint32_t>(255, ((c >> 8) & 0xFF) + (18 * inv) / 255);
            row[x * 3 + 2] = (uint8_t)std::min<uint32_t>(255, ((c >> 16) & 0xFF) + (12 * inv) / 255);
        }
        fwrite(row.data(), 1, rowStride, f);
    }
    fclose(f);
    return true;
}
