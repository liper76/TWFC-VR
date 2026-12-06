// TWFC-VR Multiplayer, Co-op Campaign & Escalation runtime networking:
// 1) Runtime toggleable switch of UE3 NetworkDevice -> IpDrv.TcpNetDriver (UDP 7777, zero Coalesced edits).
// 2) Offline Demonware character-load dialog bypass + voluntary/unexpected disconnect hooks.
// 3) Async UDP control client talking to BinariesVR\steam_bridge\twfcvr_steam_bridge.exe (Steam Spacewar 480
//    Lobby browser & P2P/Relay UDP tunnel), LAN broadcast beacon (TWFCVR_Q/TWFCVR_A), saved IP list
//    (twfcvr_servers.txt), and remote VR pose sync (UDP + Steam P2P ch2).
#include "common.h"
#include "net.h"
#include "netui.h"
#include "sdk.h"
#include "MinHook.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <intrin.h>
#include <mutex>
#include <deque>
#include <queue>
#include <unordered_map>
#include <algorithm>

#pragma intrinsic(_ReturnAddress)
#pragma comment(lib, "ws2_32.lib")

namespace {

std::wstring Utf8ToW(const char* s);

// Verified in TWFC.exe (PE TimeDateStamp 1274231782, preferred ImageBase 0x10900000):
// - VA 0x12939698 (RVA 0x2039698): UTF-16LE L"engine-ini:Engine.Engine.NetworkDevice"
// - Push operand at RVA 0xC920A3 (0x115920A3, UWorld::Listen, opcode 0x68 at -1)
// - Push operand at RVA 0xD40E03 (0x11640E03, UPendingNetGame::InitNetDriver, opcode 0x68 at -1)
// - Push operand at RVA 0xD8D01C (0x1168D01C, UGameEngine::CreateNamedNetDriver, opcode 0x68 at -1)
// - CheckCustomCharacterDataLoaded at RVA 0x2EBF47 (0x10BEBF47: 75 05 -> EB 05 skips offline TnLoadCustomCharactersStatusMessageBox)
// - DisconnectLocalToFrontEnd at RVA 0x198B40 (0x10A98B40: "disconnect local" + UI_FrontEnd_m)
// - OfflineLoginKick at RVA 0x21E6E0 (0x10B1E6E0: LTCG EDI=self+0x10; executes "disconnect local", pops "must be signed in", calls DisconnectFront)
// - OfflineClientKick at RVA 0x21E880 (0x10B1E880: LTCG EAX=self+0x10; client-side/GRI "disconnect local" + 0x10A98AA0)
// - OfflineSessionKick at RVA 0x21EA30 (0x10B1EA30: __thiscall ECX=self+0x10; ATnPlayerController offline "disconnect local" + 0x10A98AA0)
// - Demonware bdNet port load at RVA 0xE36605 (0x11736605: mov ax,[esp+1Ch] reads URL.Port=7777 before TcpNetDriver listens)
constexpr uint32_t kExpectedTimestamp      = 1274231782u;
constexpr uint32_t kRvaGWorld              = 0x2210A9Cu;
constexpr uint32_t kRvaGEngine             = 0x2210968u;
constexpr uint32_t kRvaOrigNetDevStr       = 0x2039698u;
constexpr uint32_t kRvaPushListen          = 0x0C920A3u;
constexpr uint32_t kRvaPushPending         = 0x0D40E03u;
constexpr uint32_t kRvaPushNamed           = 0x0D8D01Cu;
constexpr uint32_t kRvaCharLoadJne         = 0x02EBF47u;
constexpr uint32_t kRvaDisconnectFront     = 0x0198B40u;
constexpr uint32_t kRvaOfflineLoginKick    = 0x021E6E0u;
constexpr uint32_t kRvaOfflineClientKick   = 0x021E880u;
constexpr uint32_t kRvaOfflineSessionKick  = 0x021EA30u;
constexpr uint32_t kRvaOfflineLoginPopup1  = 0x021D880u;
constexpr uint32_t kRvaOfflineLoginPopup2  = 0x021DC10u;
constexpr uint32_t kRvaOfflineLoginPopup3  = 0x021DE10u;
constexpr uint32_t kRvaValidateSessionUid  = 0x021DDA0u;
constexpr uint32_t kRvaMsgBoxPc            = 0x0E87C10u;
constexpr uint32_t kRvaMsgBoxUi            = 0x00DBB90u;
constexpr uint32_t kRvaQuitMsgBoxTick      = 0x023AD90u;
constexpr uint32_t kRvaDwPortLoad          = 0x0E36605u;

static const wchar_t kTcpNetDriverW[] = L"IpDrv.TcpNetDriver";

enum MapGroup { kMapEsc = 0, kMapCoop = 1, kMapPvp = 2, kMapBoss = 3 };

struct ModeDef {
    const char* shortKey;
    const char* tag;
    const char* gameClass;
    int teamStatus;
    int maxPlayers;
    MapGroup group;
    bool listen;
    const wchar_t* ru;
    const wchar_t* en;
    bool isCustom;
    const char* baseRuleTag;
};

// All original WFC multiplayer & co-op modes (verified against Coalesced.txt TnOnlineGameSettings*):
static const ModeDef kBaseModes[] = {
    { "esc",   "SV",   "TransContent.TnSurvivalGame",    2, 4,  kMapEsc,  true,  L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x041A\x043E\x043E\x043F)", L"Escalation (Co-op)", false, "SV" },
    { "solo",  "SV",   "TransContent.TnSurvivalGame",    2, 1,  kMapEsc,  false, L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x0421\x043E\x043B\x043E)", L"Escalation (Solo)", false, "SV" },
    { "coop",  "CP",   "TransContent.TnCoopGame",        2, 3,  kMapCoop, true,  L"\x041A\x043E\x043E\x043F-\x043A\x0430\x043C\x043F\x0430\x043D\x0438\x044F (\x0434\x043E 3)", L"Campaign Co-op (3P)", false, "CP" },
    { "ccoop", "CCP",  "TransContent.TnCoopGame",        2, 3,  kMapCoop, true,  L"\x0421\x043E\x0440\x0435\x0432\x043D\x043E\x0432\x0430\x0442. \x043A\x043E\x043E\x043F (CCP)", L"Competitive Co-op (CCP)", false, "CCP" },
    { "tdm",   "TDM",  "TransContent.TnVersusGame",      3, 10, kMapPvp,  true,  L"\x041A\x043E\x043C\x0430\x043D\x0434\x043D\x044B\x0439 \x0431\x043E\x0439 (TDM)", L"Team Deathmatch (TDM)", false, "TDM" },
    { "dm",    "DM",   "TransContent.TnFreeForAllGame",  3, 10, kMapPvp,  true,  L"\x0411\x043E\x0439 \x043D\x0430\x0441\x043C\x0435\x0440\x0442\x044C (DM)", L"Deathmatch (FFA)", false, "DM" },
    { "dom",   "DOM",  "TransContent.TnVersusGame",      3, 10, kMapPvp,  true,  L"\x0417\x0430\x0445\x0432\x0430\x0442 (Conquest)", L"Conquest (DOM)", false, "DOM" },
    { "ctf",   "CTF",  "TransContent.TnVersusGame",      3, 10, kMapPvp,  true,  L"\x041A\x043E\x0434 \x0432\x043B\x0430\x0441\x0442\x0438 (CTF)", L"Code of Power (CTF)", false, "CTF" },
    { "ext",   "EXT",  "TransContent.TnVersusGame",      3, 10, kMapPvp,  true,  L"\x041E\x0431\x0440\x0430\x0442\x043D\x044B\x0439 \x043E\x0442\x0441\x0447\x0451\x0442 (EXT)", L"Countdown to Extinction", false, "EXT" },
    { "koth",  "KOTH", "TransContent.TnVersusGame",      3, 10, kMapPvp,  true,  L"\x0411\x043E\x0440\x044C\x0431\x0430 \x0437\x0430 \x0432\x043B\x0430\x0441\x0442\x044C (KOTH)", L"Power Struggle (KOTH)", false, "KOTH" },
    { "dest",  "DEST", "TransContent.TnVersusGame",      3, 5,  kMapBoss, true,  L"\x0414\x0435\x0441\x0442\x0440\x043E\x0435\x0440 1v4 (\x0411\x043E\x0441\x0441)", L"Destroyer 1v4 (Boss)", false, "TDM" },
};
static const int kBaseModeCount = sizeof(kBaseModes) / sizeof(kBaseModes[0]);

struct ModeOwned {
    std::string shortKey, tag, baseRuleTag;
    std::wstring ru, en;
};
static std::vector<std::unique_ptr<ModeOwned>> g_customModeStorage;
static std::vector<ModeDef> g_modes;
static bool g_modesInitialized = false;
static std::mutex g_listMu;

void EnsureModeList()
{
    SdkSnapshot sdk = SdkGetSnapshot();
    std::lock_guard<std::mutex> lk(g_listMu);
    if (g_modesInitialized) return;
    g_modesInitialized = true;
    g_modes.clear();
    g_customModeStorage.clear();
    for (int i = 0; i < kBaseModeCount; ++i) g_modes.push_back(kBaseModes[i]);

    for (const SdkCustomMode& cm : sdk.modes) {
        const ModeDef* tmpl = &kBaseModes[4]; // default TDM
        for (int i = 0; i < kBaseModeCount; ++i) {
            if (kBaseModes[i].listen && !_stricmp(kBaseModes[i].tag, cm.baseRule.c_str())) {
                tmpl = &kBaseModes[i];
                break;
            }
        }
        auto own = std::make_unique<ModeOwned>();
        own->shortKey = cm.id;
        own->tag = cm.tag;
        own->baseRuleTag = tmpl->tag;
        own->en = Utf8ToW((std::string("[SDK] ") + cm.name).c_str());
        own->ru = Utf8ToW((std::string("[SDK] ") + (cm.nameRu.empty() ? cm.name : cm.nameRu)).c_str());
        ModeDef md = *tmpl;
        md.shortKey = own->shortKey.c_str();
        md.tag = own->tag.c_str();
        md.maxPlayers = std::max(1, std::min(10, cm.maxPlayers));
        md.ru = own->ru.c_str();
        md.en = own->en.c_str();
        md.isCustom = true;
        md.baseRuleTag = own->baseRuleTag.c_str();
        g_customModeStorage.push_back(std::move(own));
        g_modes.push_back(md);
    }
}

int ModeCount()
{
    EnsureModeList();
    return (int)g_modes.size();
}

const ModeDef& ModeAt(int modeIdx)
{
    EnsureModeList();
    return g_modes[std::max(0, std::min(modeIdx, (int)g_modes.size() - 1))];
}

struct MapDef {
    const char* shortKey;
    const char* pkg;
    const wchar_t* ru;
    const wchar_t* en;
};

static const MapDef kEscMapsAll[] = {
    { "brokenhope",  "MP_ESC_BrokenHope_Base_m",   L"\x0421\x043B\x043E\x043C\x0430\x043D\x043D\x0430\x044F \x043D\x0430\x0434\x0435\x0436\x0434\x0430 (\x0410\x0432\x0442\x043E\x0431\x043E\x0442\x044B)", L"Broken Hope (Autobots)" },
    { "remnant",     "MP_ESC_Remnant_BASE_m",      L"\x041E\x0441\x0442\x0430\x0442\x043E\x043A (\x0414\x0435\x0441\x0435\x043F\x0442\x0438\x043A\x043E\x043D\x044B)", L"Remnant (Decepticons)" },
    { "tranquility", "MP_ESC_Tranquillity_BASE_m", L"\x0411\x0435\x0437\x043C\x044F\x0442\x0435\x0436\x043D\x043E\x0441\x0442\x044C (DLC)", L"District (Tranquillity DLC)" },
};

static const MapDef kCoopMapsAll[] = {
    { "d1",  "D1_ORB_Base_m",  L"I. \x0422\x0451\x043C\x043D\x044B\x0439 \x042D\x043D\x0435\x0440\x0433\x043E\x043D (D1)",   L"I. Dark Energon (D1)" },
    { "d2",  "D2_COR_Base_m",  L"II. \x0422\x043E\x043F\x043B\x0438\x0432\x043E \x0432\x043E\x0439\x043D\x044B (D2)",         L"II. Fuel of War (D2)" },
    { "d3a", "D3A_IAC_Base_m", L"III. \x0418\x0430\x043A\x043E\x043D \x0440\x0430\x0437\x0440\x0443\x0448\x0435\x043D (D3A)", L"III. Iacon Destroyed (D3A)" },
    { "d3b", "D3B_IAC_Base_m", L"IV. \x0413\x0438\x0431\x0435\x043B\x044C \x043D\x0430\x0434\x0435\x0436\x0434\x044B (D3B)",   L"IV. Death of Hope (D3B)" },
    { "d5",  "D5_OME_BASE_m",  L"V. \x041F\x043E\x0441\x043B\x0435\x0434\x043D\x0438\x0439 \x0421\x0442\x0440\x0430\x0436 (D5)", L"V. The Final Guardian (D5)" },
    { "a1",  "A1_IAC_Base_m",  L"VI. \x041E\x0431\x043E\x0440\x043E\x043D\x0430 \x0418\x0430\x043A\x043E\x043D\x0430 (A1)",   L"VI. Defend Iacon (A1)" },
    { "a2",  "A2_KON_BASE_m",  L"VII. \x041F\x043E\x0431\x0435\x0433 \x0438\x0437 \x041A\x0430\x043E\x043D\x0430 (A2)",       L"VII. Kaon Prison Break (A2)" },
    { "a3",  "A3_COR_Base_m",  L"VIII. \x041A \x042F\x0434\x0440\x0443 (A3)",                                                 L"VIII. To the Core (A3)" },
    { "a4",  "A4_ORB_Base_m",  L"IX. \x0412\x043E\x0437\x0434\x0443\x0448\x043D\x044B\x0439 \x0448\x0442\x0443\x0440\x043C (A4)", L"IX. Aerial Assault (A4)" },
    { "a5",  "A5_TRY_BASE_m",  L"X. \x0412\x044B\x0441\x0442\x043E\x0438\x0442 \x043E\x0434\x0438\x043D (A5)",                 L"X. One Shall Stand (A5)" },
};

static const MapDef kPvpMapsAll[] = {
    { "seed",     "MP_IAC_Seed_BASE_m",     L"\x0421\x0435\x043C\x044F (Seed)",          L"Seed of Corruption" },
    { "berth",    "MP_IAC_Berth_BASE_m",    L"\x041F\x0440\x0438\x0447\x0430\x043B (Berth)", L"Berth (Array)" },
    { "complex",  "MP_UND_Complex_BASE_m",  L"\x041A\x043E\x043C\x043F\x043B\x0435\x043A\x0441 (Complex)", L"Complex" },
    { "rust",     "MP_IAC_Rust_BASE_m",     L"\x0420\x0436\x0430\x0432\x0447\x0438\x043D\x0430 (Rust)", L"Rust" },
    { "debris",   "MP_ORB_Debris_BASE_m",   L"\x041E\x0431\x043B\x043E\x043C\x043A\x0438 (Debris)", L"Debris (Orbital)" },
    { "streets",  "MP_IAC_Streets_BASE_m",  L"\x0423\x043B\x0438\x0446\x044B (Streets)", L"Streets" },
    { "molten",   "MP_KON_Molten_BASE_m",   L"\x0420\x0430\x0441\x043F\x043B\x0430\x0432 (Molten)", L"Molten" },
    { "gorge",    "MP_UND_Gorge_BASE_m",    L"\x0423\x0449\x0435\x043B\x044C\x0435 (Gorge)", L"Gorge" },
    { "fortress", "MP_KON_Fortress_BASE_m", L"\x041A\x0440\x0435\x043F\x043E\x0441\x0442\x044C (DLC)", L"Fortress (DLC)" },
    { "havoc",    "MP_ORB_Havoc_BASE_m",    L"\x0425\x0430\x043E\x0441 (DLC)", L"Havoc (DLC)" },
};

// Spacious arenas only for Destroyer 1v4 (excludes tight indoor Complex + includes Escalation maps)
static const MapDef kBossMapsAll[] = {
    { "seed",        "MP_IAC_Seed_BASE_m",         L"\x0421\x0435\x043C\x044F (Seed)",          L"Seed of Corruption" },
    { "berth",       "MP_IAC_Berth_BASE_m",        L"\x041F\x0440\x0438\x0447\x0430\x043B (Berth)", L"Berth (Array)" },
    { "rust",        "MP_IAC_Rust_BASE_m",         L"\x0420\x0436\x0430\x0432\x0447\x0438\x043D\x0430 (Rust)", L"Rust" },
    { "debris",      "MP_ORB_Debris_BASE_m",       L"\x041E\x0431\x043B\x043E\x043C\x043A\x0438 (Debris)", L"Debris (Orbital)" },
    { "streets",     "MP_IAC_Streets_BASE_m",      L"\x0423\x043B\x0438\x0446\x044B (Streets)", L"Streets" },
    { "molten",      "MP_KON_Molten_BASE_m",       L"\x0420\x0430\x0441\x043F\x043B\x0430\x0432 (Molten)", L"Molten" },
    { "gorge",       "MP_UND_Gorge_BASE_m",        L"\x0423\x0449\x0435\x043B\x044C\x0435 (Gorge)", L"Gorge" },
    { "brokenhope",  "MP_ESC_BrokenHope_Base_m",   L"\x0421\x043B\x043E\x043C\x0430\x043D\x043D\x0430\x044F \x043D\x0430\x0434\x0435\x0436\x0434\x0430 (Esc)", L"Broken Hope (Esc)" },
    { "remnant",     "MP_ESC_Remnant_BASE_m",      L"\x041E\x0441\x0442\x0430\x0442\x043E\x043A (Esc)", L"Remnant (Esc)" },
    { "fortress",    "MP_KON_Fortress_BASE_m",     L"\x041A\x0440\x0435\x043F\x043E\x0441\x0442\x044C (DLC)", L"Fortress (DLC)" },
    { "havoc",       "MP_ORB_Havoc_BASE_m",        L"\x0425\x0430\x043E\x0441 (DLC)", L"Havoc (DLC)" },
    { "tranquility", "MP_ESC_Tranquillity_BASE_m", L"\x0411\x0435\x0437\x043C\x044F\x0442\x0435\x0436\x043D\x043E\x0441\x0442\x044C (DLC)", L"District (Esc DLC)" },
};

std::vector<MapDef> g_escMaps, g_coopMaps, g_pvpMaps, g_bossMaps;
bool g_mapsInitialized = false;

bool MapPackageExistsRaw(const char* pkg)
{
    if (!pkg || !*pkg) return false;
    std::wstring wpkg(pkg, pkg + strlen(pkg));
    std::wstring p1 = ModDir() + L"..\\TransGame\\CookedPC\\" + wpkg + L".xxx";
    if (GetFileAttributesW(p1.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    std::wstring p2 = ModDir() + L"..\\TransGame\\CookedPC\\CustomMaps\\" + wpkg + L".xxx";
    return GetFileAttributesW(p2.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool MapPackageExists(const char* pkg)
{
    if (MapPackageExistsRaw(pkg)) return true;
    SdkCustomMap sm;
    if (pkg && *pkg && SdkFindMap(pkg, sm)) return MapPackageExistsRaw(sm.donorPkg.c_str());
    return false;
}

void EnsureMapLists()
{
    SdkSnapshot sdk = SdkGetSnapshot();
    std::lock_guard<std::mutex> lk(g_listMu);
    if (g_mapsInitialized) return;
    g_mapsInitialized = true;
    auto fill = [](const MapDef* src, size_t n, std::vector<MapDef>& dst) -> unsigned {
        dst.clear();
        for (size_t i = 0; i < n; ++i)
            if (MapPackageExistsRaw(src[i].pkg)) dst.push_back(src[i]);
        const unsigned realCount = (unsigned)dst.size();
        if (dst.empty() && n > 0) dst.push_back(src[0]);
        return realCount;
    };
    const unsigned foundEsc  = fill(kEscMapsAll, sizeof(kEscMapsAll) / sizeof(kEscMapsAll[0]), g_escMaps);
    const unsigned foundCoop = fill(kCoopMapsAll, sizeof(kCoopMapsAll) / sizeof(kCoopMapsAll[0]), g_coopMaps);
    const unsigned foundPvp  = fill(kPvpMapsAll, sizeof(kPvpMapsAll) / sizeof(kPvpMapsAll[0]), g_pvpMaps);
    const unsigned foundBoss = fill(kBossMapsAll, sizeof(kBossMapsAll) / sizeof(kBossMapsAll[0]), g_bossMaps);

    // Auto-discover custom multiplayer maps (*.xxx in TransGame\CookedPC) & SDK .wfcmap definitions.
    struct CustomMapOwned { std::string pkg; std::wstring label; std::wstring labelEn; };
    static std::vector<std::unique_ptr<CustomMapOwned>> s_customMaps;
    s_customMaps.clear();
    auto hasPkg = [](const std::vector<MapDef>& v, const std::string& p) {
        for (const auto& m : v) if (m.pkg && !_stricmp(m.pkg, p.c_str())) return true;
        return false;
    };
    auto isKnownBuiltIn = [&](const std::string& p) {
        for (const auto& m : kEscMapsAll)  if (!_stricmp(m.pkg, p.c_str())) return true;
        for (const auto& m : kCoopMapsAll) if (!_stricmp(m.pkg, p.c_str())) return true;
        for (const auto& m : kPvpMapsAll)  if (!_stricmp(m.pkg, p.c_str())) return true;
        for (const auto& m : kBossMapsAll) if (!_stricmp(m.pkg, p.c_str())) return true;
        return false;
    };
    auto isCustomPlayableMap = [](const std::string& stem, bool fromCustomDir) -> bool {
        if (stem.size() < 4) return false;
        std::string lo = stem;
        for (char& c : lo) c = (char)tolower((unsigned char)c);
        // Exclude UI, localization, streaming sublevels, lightmaps, and engine packages
        static const char* const kSkipPrefix[] = { "ui_", "entry", "startup", "engine", "core", "transgame", "ch0", "ch1", "d0", "a0" };
        for (const char* p : kSkipPrefix) if (lo.rfind(p, 0) == 0) return false;
        static const char* const kSkipSub[] = { "_loc_", "_lm", "_sf", "_audio", "_light", "_art", "_geo", "_col", "_anim", "_p_", "_env", "_mat", "_tex", "_snd", "_cin", "_fx", "_streaming" };
        for (const char* s : kSkipSub) if (lo.find(s) != std::string::npos) return false;
        if (fromCustomDir) return true;
        // Strict WFC playable map conventions in CookedPC: MP_*_BASE_m, ESC_*_BASE_m, or Custom_*
        const bool isBaseM = lo.size() >= 7 && lo.compare(lo.size() - 7, 7, "_base_m") == 0;
        const bool isMpOrEsc = lo.rfind("mp_", 0) == 0 || lo.rfind("esc_", 0) == 0;
        const bool isCustomPrefix = lo.rfind("custom_", 0) == 0;
        return (isMpOrEsc && isBaseM) || isCustomPrefix;
    };
    unsigned foundCustom = 0;
    auto scanDir = [&](const std::wstring& dir, bool fromCustomDir) {
        WIN32_FIND_DATAW fd = {};
        std::wstring pattern = dir + L"*.xxx";
        HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
        if (hf == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring fn = fd.cFileName;
            if (fn.size() <= 4) continue;
            fn.resize(fn.size() - 4); // strip .xxx
            std::string stem;
            stem.reserve(fn.size());
            for (wchar_t wc : fn) stem.push_back((wc < 128) ? (char)wc : '_');
            if (isKnownBuiltIn(stem) || !isCustomPlayableMap(stem, fromCustomDir)) continue;
            auto owned = std::make_unique<CustomMapOwned>();
            owned->pkg = stem;
            // Format readable display name (strip MP_/Custom_ prefix and _BASE_m/_m suffix, replace _ with space)
            std::string disp = stem;
            if (disp.size() > 3 && !_strnicmp(disp.c_str(), "MP_", 3)) disp.erase(0, 3);
            else if (disp.size() > 7 && !_strnicmp(disp.c_str(), "Custom_", 7)) disp.erase(0, 7);
            if (disp.size() > 7 && !_stricmp(disp.c_str() + disp.size() - 7, "_BASE_m")) disp.resize(disp.size() - 7);
            else if (disp.size() > 2 && !_stricmp(disp.c_str() + disp.size() - 2, "_m")) disp.resize(disp.size() - 2);
            for (char& c : disp) if (c == '_') c = ' ';
            owned->label = L"[Custom] " + std::wstring(disp.begin(), disp.end());
            MapDef def = { owned->pkg.c_str(), owned->pkg.c_str(), owned->label.c_str(), owned->label.c_str() };
            s_customMaps.push_back(std::move(owned));
            if (!hasPkg(g_pvpMaps, def.pkg))  g_pvpMaps.push_back(def);
            if (!hasPkg(g_escMaps, def.pkg))  g_escMaps.push_back(def);
            if (!hasPkg(g_bossMaps, def.pkg)) g_bossMaps.push_back(def);
            foundCustom++;
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    };
    scanDir(ModDir() + L"..\\TransGame\\CookedPC\\", false);
    scanDir(ModDir() + L"..\\TransGame\\CookedPC\\CustomMaps\\", true);

    unsigned foundSdk = 0;
    for (const SdkCustomMap& sm : sdk.maps) {
        if (!sm.valid || !MapPackageExistsRaw(sm.donorPkg.c_str())) continue;
        auto owned = std::make_unique<CustomMapOwned>();
        owned->pkg = sm.id;
        owned->label = Utf8ToW((std::string("[SDK] ") + (sm.nameRu.empty() ? sm.name : sm.nameRu)).c_str());
        owned->labelEn = Utf8ToW((std::string("[SDK] ") + sm.name).c_str());
        MapDef def = { owned->pkg.c_str(), owned->pkg.c_str(), owned->label.c_str(), owned->labelEn.c_str() };
        s_customMaps.push_back(std::move(owned));
        if ((sm.compatibleTdm || sm.compatibleDm) && !hasPkg(g_pvpMaps, def.pkg)) g_pvpMaps.push_back(def);
        if (sm.compatibleBoss && !hasPkg(g_bossMaps, def.pkg)) g_bossMaps.push_back(def);
        foundSdk++;
    }
    Log("net: maps discovered on disk: esc=%u coop=%u pvp=%u boss=%u custom=%u sdk=%u",
        foundEsc, foundCoop, foundPvp, foundBoss, foundCustom, foundSdk);
    if (foundEsc == 0 || foundPvp == 0) {
        Log("net: WARNING - missing MP_*.xxx map files in TransGame\\CookedPC (esc=%u, pvp=%u); Versus/Escalation servers cannot be joined until MP maps are installed",
            foundEsc, foundPvp);
    }
}

const MapDef* MapListForMode(int modeIdx, int& count)
{
    EnsureMapLists();
    const ModeDef& md = ModeAt(modeIdx);
    const auto& vec = (md.group == kMapEsc)  ? g_escMaps :
                      (md.group == kMapCoop) ? g_coopMaps :
                      (md.group == kMapBoss) ? g_bossMaps : g_pvpMaps;
    count = (int)vec.size();
    return vec.data();
}

std::mutex g_mu;
NetUiState g_ui;
std::queue<std::string> g_reqQ;
HANDLE g_wakeEv = nullptr;
HANDLE g_thread = nullptr;
HANDLE g_bridgeProc = nullptr;
DWORD g_bridgeLastTry = 0;   // the last bridge start (one try per 15 s; 0 = start now)
volatile bool g_stop = false;
volatile bool g_tcpPatched = false;
std::string g_bridgeToken;

bool g_hostBeaconActive = false;
std::string g_hostModeTag = "SV";
std::string g_hostMapPkg = "MP_ESC_BrokenHope_Base_m";
std::string g_hostTravelUrl;
int g_hostMaxPlayers = 4;
uint32_t g_hostInstanceId = 0;
SOCKET g_beaconSock = INVALID_SOCKET;

// The host's settings (netui's host settings rows / server control). Their own lock: BuildTravelUrl runs under g_mu
// (lock order g_mu -> g_optMu, never the other way).
std::mutex g_optMu;
NetHostOptions g_hostOpt;
int g_hostAccess = 0;            // the running server's (under g_mu)
volatile int g_hostPlayers = 0;  // the match's players as netui counted them (0: not known)

NetHostOptions HostOptions()
{
    std::lock_guard<std::mutex> lk(g_optMu);
    return g_hostOpt;
}

// the game lobby's "Switch team" (?Team=N on our host / join URL): 0 Autobots, 1 Decepticons, -1 the game's choice
volatile int g_teamPref = -1;
std::string g_joinModeTag;   // the Steam lobby being joined: its mode (the bridge's JOIN answer does the travel)

bool IsTeamModeTag(const std::string& tag)
{
    EnsureModeList();
    for (const ModeDef& md : g_modes)
        if (!_stricmp(md.tag, tag.c_str())) return md.group == kMapPvp && !strstr(md.gameClass, "FreeForAll");
    return false;
}

std::string TeamUrlOption(const std::string& modeTag)
{
    const int t = g_teamPref;
    return (t == 0 || t == 1) && IsTeamModeTag(modeTag) ? "?Team=" + std::to_string(t) : std::string();
}

int EffectiveMaxPlayers(int m, const NetHostOptions& o)
{
    const int cap = ModeAt(m).maxPlayers;
    if (o.maxPlayers <= 0) return cap;
    return std::min(cap, std::max(2, o.maxPlayers));
}

std::mutex g_poseMu;
std::string g_connectedServerIp;
uint64_t g_myPoseSenderId = 0;
VrNetPosePkt g_localPose = {};
DWORD g_localPoseTick = 0;
bool g_localPoseFresh = false;
std::unordered_map<uint64_t, NetRemotePose> g_remotePoses;
volatile long g_remotePoseCount = 0;
volatile long g_ikSimMode = 0;
volatile DWORD g_allowLoopbackUntil = 0;
uint64_t g_poseTxCount = 0, g_poseRxCount = 0;
HANDLE g_poseThread = nullptr;

std::mutex g_propMu;
struct LocalPropOut {
    VrNetPropPkt pkt = {};
    DWORD lastSendTick = 0;
    int urgentRepeats = 0;
    bool dirty = false;
};
std::unordered_map<uint32_t, LocalPropOut> g_localProps;
std::vector<NetRemoteProp> g_remoteProps;
volatile long g_remotePropCount = 0;
uint64_t g_propTxCount = 0, g_propRxCount = 0;

std::mutex g_bossMu;
VrNetBossPkt g_localBossPkt = {};
DWORD g_localBossTick = 0;
bool g_localBossFresh = false;
bool g_localBossDirty = false;
VrNetBossPkt g_remoteBossPkt = {};
DWORD g_remoteBossTick = 0;
bool g_remoteBossFresh = false;
uint64_t g_bossTxCount = 0, g_bossRxCount = 0;
std::vector<VrNetBossShotPkt> g_localBossShots;
std::vector<VrNetBossShotPkt> g_remoteBossShots;
uint64_t g_bossShotTxCount = 0, g_bossShotRxCount = 0;
uint32_t g_localBossQteVictim = 0;
int      g_localBossQteSendRem = 0;
uint32_t g_remoteBossQteVictim = 0;
bool     g_remoteBossQtePending = false;
volatile LONG g_clientJoinedBoss = 0;
volatile DWORD g_joiningUntil = 0;

// Host migration (net.h): the host's plan to its clients each second (the successor it picked at random among the
// players whose game sends heartbeats, mode, map, options, the server's token); a client keeps the last plan and acts
// on it when the host leaves (the plan's kMigrNow) or goes silent: the successor hosts the server, the others seek it.
enum MigrPhase { kMigrIdle = 0, kMigrSeek = 1, kMigrJoining = 2 };
enum MigrNoteKind { kMnNone = 0, kMnSucc, kMnSeek, kMnJoin, kMnFail, kMnDone, kMnClosed, kMnBad };
struct MigrState {
    bool planValid = false;      // a client's: the host's last plan
    VrNetMigrPkt plan = {};
    DWORD planTick = 0;
    std::string planSrvIp;       // the server it came from ("" a Steam P2P join)
    int phase = kMigrIdle;       // seeking / joining the successor's server
    uint32_t token = 0;
    DWORD deadline = 0, joinAt = 0, nextSeek = 0;
    bool seekQueued = false;
    std::vector<std::string> probeIps;
    int note = kMnNone;
    DWORD noteUntil = 0;
    uint64_t succId = 0;         // the host's current pick
    DWORD ignoreUntil = 0;       // a client that left its server itself ignores that server's plans till then
};
std::mutex g_migMu;              // after g_mu / g_poseMu, never the other way
MigrState g_mig;
volatile DWORD g_migInMatchTick = 0;   // a client's last tick in a match (game thread)
// the host's (under g_mu): the server's token, kept by a successor (NetUiHost adopts it)
uint32_t g_migToken = 0, g_migAdoptToken = 0;
bool g_migReady = false;               // its map is up: the beacon and the Steam lobby show the token
uint64_t g_migTaggedLobby = 0;
volatile long g_migLeaveFlag = 0;      // kMigrNow / kMigrClosed: the host leaves, the pose thread sends the plan 3 times
volatile long g_migLeaveSent = 0;

void QueueBridgeReq(const std::string& req);

uint32_t MigrRandom()
{
    LARGE_INTEGER qp = {};
    QueryPerformanceCounter(&qp);
    uint64_t x = (uint64_t)qp.QuadPart ^ ((uint64_t)GetCurrentThreadId() << 32) ^ ((uint64_t)GetTickCount() << 13);
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)(x ^ (x >> 31));
}

uint32_t MigrNewToken()
{
    uint32_t t = 0;
    while (!t) t = MigrRandom() ^ (g_hostInstanceId * 2654435761u);
    return t;
}

void MigrSetNote(int kind, DWORD ms)   // under g_migMu
{
    g_mig.note = kind;
    g_mig.noteUntil = GetTickCount() + ms;
}

// A client forgets the host's plan (it joins or hosts something else, it left the match itself)
void MigrForget(bool keepNote = true)
{
    std::lock_guard<std::mutex> lk(g_migMu);
    g_mig.planValid = false;
    g_mig.phase = kMigrIdle;
    g_mig.seekQueued = false;
    g_mig.ignoreUntil = GetTickCount() + 15000;   // the old server's plans still on the way
    if (!keepNote) g_mig.note = kMnNone;
}

// The host leaves: its clients get the plan with kMigrNow (the successor takes over) or kMigrClosed (the server ends)
// at once, before the pose socket closes. Game thread (never under g_mu); waits for the pose thread's 3 sends (~100 ms).
void MigrHostLeaving(uint8_t flag)
{
    bool hosting = false, steamLobby = false;
    uint32_t tok = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosting = g_hostBeaconActive;
        tok = g_migToken;
        steamLobby = (g_ui.role == "HOST" && g_ui.lobbyId != 0 && g_migTaggedLobby == g_ui.lobbyId);
    }
    if (!hosting || !tok) return;
    uint64_t succ = 0;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        succ = g_mig.succId;
    }
    // the old lobby (Steam hands it to a member) must not look like the successor's to the seeking clients
    if (steamLobby) QueueBridgeReq("MIGR 0");
    InterlockedExchange(&g_migLeaveSent, 0);
    InterlockedExchange(&g_migLeaveFlag, (long)flag);
    const DWORD t0 = GetTickCount();
    while (g_migLeaveSent < 3 && GetTickCount() - t0 < 400) Sleep(10);
    const long sent = g_migLeaveSent;
    InterlockedExchange(&g_migLeaveFlag, 0);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_migToken = 0;
        g_migReady = false;
        g_migTaggedLobby = 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.succId = 0;
    }
    Log("net: migration: the host leaves (%s, successor %016llx, %ld sends)",
        flag == kMigrClosed ? "server stopped for all" : "hand-over", (unsigned long long)succ, sent);
}

typedef void(__cdecl* DisconnectFrontFn_t)(void);
DisconnectFrontFn_t g_origDisconnectFront = nullptr;
uintptr_t g_origOfflineLoginKick = 0;
uintptr_t g_origOfflineClientKick = 0;
typedef void(__fastcall* OfflineSessionKickFn_t)(void* selfPlus10, void* edx);
OfflineSessionKickFn_t g_origOfflineSessionKick = nullptr;
typedef void(__fastcall* OfflineLoginPopupFn_t)(void* selfPlus10, void* edx, uint32_t arg1);
OfflineLoginPopupFn_t g_origOfflineLoginPopup1 = nullptr;
OfflineLoginPopupFn_t g_origOfflineLoginPopup2 = nullptr;
OfflineLoginPopupFn_t g_origOfflineLoginPopup3 = nullptr;
uintptr_t g_origValidateSessionUid = 0;
uintptr_t g_origMsgBoxPc = 0;
uintptr_t g_origMsgBoxUi = 0;
typedef void(__fastcall* QuitMsgBoxTickFn_t)(void* self, void* edx, uint32_t arg1);
QuitMsgBoxTickFn_t g_origQuitMsgBoxTick = nullptr;
bool g_disconnectHookInstalled = false;
volatile DWORD g_voluntaryLeaveUntil = 0;
volatile DWORD g_lobbyEntryUntil = 0;   // menu A presses must not count as leaving while the party lobby loads

void QueueBridgeReq(const std::string& req);
void SetConnectedServerAddr(const char* rawAddr);

// `selfPlus10` in TWFC's Demonware helpers (0x10B1E6E0 / 0x10B1E880 / 0x10B1EA30) is Actor+0x10,
// so WorldInfo is at +0x88 (Actor+0x98 = 152) and WorldInfo->NetMode is at +0x39C.
static int ReadNetModeFromSelfPlus10(const void* selfPlus10)
{
    if ((uintptr_t)selfPlus10 < 0x10000u) return -1;
    __try {
        const uintptr_t wi = *(const uintptr_t*)((const uint8_t*)selfPlus10 + 0x88u);
        if (wi < 0x10000u) return -1;
        const uint8_t nm = *(const uint8_t*)(wi + 0x39Cu);
        return (nm <= 3u) ? (int)nm : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static bool ReadGWorldNetState(int* outNetMode, bool* outHasNetDriver)
{
    if (outNetMode) *outNetMode = -1;
    if (outHasNetDriver) *outHasNetDriver = false;
    __try {
        const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (!base) return false;
        const uintptr_t gw = *(const uintptr_t*)(base + kRvaGWorld);
        if (gw < 0x10000u) return false;
        const uintptr_t netDrv = *(const uintptr_t*)(gw + 0xBCu);
        if (outHasNetDriver) *outHasNetDriver = (netDrv >= 0x10000u);
        const uintptr_t level = *(const uintptr_t*)(gw + 0x40u);
        if (level >= 0x10000u) {
            const uintptr_t actorsData = *(const uintptr_t*)(level + 0x28u);
            const int actorsNum = *(const int*)(level + 0x2Cu);
            if (actorsData >= 0x10000u && actorsNum > 0) {
                const uintptr_t wi = *(const uintptr_t*)actorsData;
                if (wi >= 0x10000u) {
                    const uint8_t nm = *(const uint8_t*)(wi + 0x39Cu);
                    if (outNetMode && nm <= 3u) *outNetMode = (int)nm;
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static int LiveGameNetMode()
{
    int gwNm = -1;
    if (ReadGWorldNetState(&gwNm, nullptr) && gwNm >= 0) return gwNm;
    uintptr_t a = (uintptr_t)IKPawn();
    if (!a) a = (uintptr_t)GamePlayerController();
    return EngineWorldNetMode(a);
}

static bool LiveGWorldHasNetDriver()
{
    bool hasDrv = false;
    ReadGWorldNetState(nullptr, &hasDrv);
    return hasDrv;
}

static bool InListenMpMap()
{
    if (LiveGameNetMode() != 2) return false;
    uintptr_t pc = (uintptr_t)GamePlayerController();
    char path[256] = "";
    if (!pc || !ObjPath(pc, path, sizeof path)) return false;
    // Allow ServerTravel on live MP / Escalation / Co-op maps, NOT UI_* lobby maps
    return _strnicmp(path, "UI_", 3) != 0;
}

void __cdecl HookDisconnectFront()
{
    DWORD now = GetTickCount();
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t ret = (uintptr_t)_ReturnAddress();
    uint32_t retOff = (ret >= base) ? (uint32_t)(ret - base) : (uint32_t)ret;
    const bool entering = (g_lobbyEntryUntil != 0 && (int)(g_lobbyEntryUntil - now) > 0);
    const bool voluntary = !entering && (g_voluntaryLeaveUntil != 0 && (int)(g_voluntaryLeaveUntil - now) > 0);
    const int nm = LiveGameNetMode();
    const bool hasNetDrv = LiveGWorldHasNetDriver();
    if (g_tcpPatched && !voluntary && (nm >= 2 || hasNetDrv || entering)) {
        static DWORD lastLog = 0;
        if (now - lastLog > 2000) {
            lastLog = now;
            Log("net: suppressed offline Demonware DisconnectFront (ret=+0x%X, netMode=%d, netDrv=%d, entering=%d)",
                retOff, nm, hasNetDrv ? 1 : 0, entering ? 1 : 0);
        }
        return;
    }
    Log("net: DisconnectFront pass-through (ret=+0x%X, voluntary=%d, netMode=%d, netDrv=%d)",
        retOff, voluntary ? 1 : 0, nm, hasNetDrv ? 1 : 0);
    g_origDisconnectFront();
}

void __fastcall HookQuitMsgBoxTick(void* self, void* edx, uint32_t arg1)
{
    if (self) {
        uint32_t* flags = (uint32_t*)((uint8_t*)self + 0x108);
        if ((*flags & 1u) != 0) {
            NetMarkVoluntaryLeave(6000);
            int nm = LiveGameNetMode();
            if (nm >= 2) {
                if ((*flags & 2u) == 0) {
                    *flags |= 2u;
                    Log("net: TnQuitMessageBox confirmed in MP (netMode=%d, tcp=%d) -> NetUiLeave() to UI_FrontEnd_m",
                        nm, g_tcpPatched ? 1 : 0);
                    NetUiLeave();
                }
                return;
            }
        }
    }
    g_origQuitMsgBoxTick(self, edx, arg1);
}

// ValidateUniqueIdInSession (0x10B1DDA0, LTCG: ESI = Actor+0x10, stack arg = const FUniqueNetId*, ret 4):
// Host calls this inside ServerSetUniquePlayerId -> ValidateUniqueId (+0x21DD40) right before checking banned/mute lists.
// When offline over TcpNetDriver, no Demonware session exists so it returns 0 and the host kicks the client + closes
// ControlChannel (leaving State=USOCK_Closed). Returning 1 when ShouldSuppressOfflineKick allows lets BanList (+0xE890C0) still enforce bans.

static bool ShouldSuppressOfflineKick(const char* kind, uint32_t rva, const void* selfPlus10, bool suppressOfflineMenu = false)
{
    const DWORD now = GetTickCount();
    const bool entering = (g_lobbyEntryUntil != 0 && (int)(g_lobbyEntryUntil - now) > 0);
    const bool voluntary = !entering && (g_voluntaryLeaveUntil != 0 && (int)(g_voluntaryLeaveUntil - now) > 0);
    const int nmSelf = ReadNetModeFromSelfPlus10(selfPlus10);
    int nmWorld = -1;
    bool hasNetDriver = false;
    ReadGWorldNetState(&nmWorld, &hasNetDriver);
    const int nm = (nmSelf >= 0) ? nmSelf : (nmWorld >= 0 ? nmWorld : LiveGameNetMode());
    if (g_tcpPatched && !voluntary && (suppressOfflineMenu || nm >= 2 || hasNetDriver || entering)) {
        static DWORD lastLog = 0;
        static uint32_t lastRva = 0;
        if (now - lastLog > 1500 || lastRva != rva) {
            lastLog = now;
            lastRva = rva;
            Log("net: suppressed offline Demonware %s (RVA +0x%X, netMode=%d, netDrv=%d, entering=%d)",
                kind, rva, nm, hasNetDriver ? 1 : 0, entering ? 1 : 0);
        }
        return true;
    }
    Log("net: offline Demonware %s pass-through (RVA +0x%X, voluntary=%d, netMode=%d, netDrv=%d)",
        kind, rva, voluntary ? 1 : 0, nm, hasNetDriver ? 1 : 0);
    return false;
}

static uint32_t __stdcall HookOfflineValidateUidImpl(const void* selfPlus10, uint32_t origRet)
{
    if (origRet) return origRet;
    return ShouldSuppressOfflineKick("uid session check", kRvaValidateSessionUid, selfPlus10) ? 1u : 0u;
}

__declspec(naked) void HookOfflineValidateUidStub()
{
    __asm {
        push esi
        push dword ptr [esp + 8]
        call g_origValidateSessionUid
        mov edx, [esp]
        push eax
        push edx
        call HookOfflineValidateUidImpl
        pop esi
        ret 4
    }
}

static bool __cdecl CheckOfflineLoginKick(const void* selfPlus10)
{
    return ShouldSuppressOfflineKick("login-kick", kRvaOfflineLoginKick, selfPlus10);
}

static bool __cdecl CheckOfflineClientKick(const void* selfPlus10)
{
    return ShouldSuppressOfflineKick("client-kick", kRvaOfflineClientKick, selfPlus10);
}

void __declspec(naked) HookOfflineLoginKickStub()
{
    __asm {
        pushad
        pushfd
        push edi
        call CheckOfflineLoginKick
        add esp, 4
        test al, al
        jz pass_through
        popfd
        popad
        ret
    pass_through:
        popfd
        popad
        jmp dword ptr [g_origOfflineLoginKick]
    }
}

void __declspec(naked) HookOfflineClientKickStub()
{
    __asm {
        pushad
        pushfd
        push eax
        call CheckOfflineClientKick
        add esp, 4
        test al, al
        jz pass_through
        popfd
        popad
        ret
    pass_through:
        popfd
        popad
        jmp dword ptr [g_origOfflineClientKick]
    }
}

void __fastcall HookOfflineSessionKick(void* selfPlus10, void* edx)
{
    if (ShouldSuppressOfflineKick("session-kick", kRvaOfflineSessionKick, selfPlus10)) return;
    g_origOfflineSessionKick(selfPlus10, edx);
}

void __fastcall HookOfflineLoginPopup1(void* selfPlus10, void* edx, uint32_t arg1)
{
    if (ShouldSuppressOfflineKick("login-popup1", kRvaOfflineLoginPopup1, selfPlus10, true)) return;
    g_origOfflineLoginPopup1(selfPlus10, edx, arg1);
}

void __fastcall HookOfflineLoginPopup2(void* selfPlus10, void* edx, uint32_t arg1)
{
    if (ShouldSuppressOfflineKick("login-popup2", kRvaOfflineLoginPopup2, selfPlus10, true)) return;
    g_origOfflineLoginPopup2(selfPlus10, edx, arg1);
}

void __fastcall HookOfflineLoginPopup3(void* selfPlus10, void* edx, uint32_t arg1)
{
    if (ShouldSuppressOfflineKick("login-popup3", kRvaOfflineLoginPopup3, selfPlus10, true)) return;
    g_origOfflineLoginPopup3(selfPlus10, edx, arg1);
}

static bool ReadLowerFStringSafe(const void* fstrPtr, wchar_t* out, size_t cap)
{
    if (!out || cap < 2) return false;
    out[0] = 0;
    if ((uintptr_t)fstrPtr < 0x10000u) return false;
    __try {
        struct FStrRaw { const wchar_t* data; int32_t num; int32_t max; };
        const FStrRaw* fs = (const FStrRaw*)fstrPtr;
        if ((uintptr_t)fs->data < 0x10000u || fs->num <= 1 || fs->num >= 2048 || fs->max < fs->num) return false;
        size_t len = (size_t)(fs->num - 1);
        if (len >= cap) len = cap - 1;
        for (size_t i = 0; i < len; ++i) {
            wchar_t ch = fs->data[i];
            if (!ch) { len = i; break; }
            out[i] = (wchar_t)towlower(ch);
        }
        out[len] = 0;
        return len > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

static bool __cdecl ShouldSuppressOfflineMsgBox(uint32_t rva, const void* s0Ptr, const void* s1Ptr)
{
    if (!g_tcpPatched) return false;
    const DWORD now = GetTickCount();
    const bool entering = (g_lobbyEntryUntil != 0 && (int)(g_lobbyEntryUntil - now) > 0);
    const bool voluntary = !entering && (g_voluntaryLeaveUntil != 0 && (int)(g_voluntaryLeaveUntil - now) > 0);
    if (voluntary) return false;

    wchar_t b0[512] = {}, b1[512] = {};
    const bool has0 = ReadLowerFStringSafe(s0Ptr, b0, sizeof(b0) / sizeof(b0[0]));
    const bool has1 = ReadLowerFStringSafe(s1Ptr, b1, sizeof(b1) / sizeof(b1[0]));
    if (!has0 && !has1) return false;

    auto containsAny = [](const wchar_t* s, const wchar_t* const* terms, size_t count) -> bool {
        if (!s || !s[0]) return false;
        for (size_t i = 0; i < count; ++i) {
            if (wcsstr(s, terms[i])) return true;
        }
        return false;
    };

    static const wchar_t* const kOfflineTerms[] = {
        L"\x0432\x043E\x0439\x0442\x0438 \x0432 \x0441\x0438\x0441\x0442\x0435\x043C\x0443",       // войти в систему
        L"\x0434\x043B\x044F \x0438\x0433\x0440\x044B \x0432 \x0441\x0435\x0442\x0438",           // для игры в сети
        L"\x0441\x0435\x0442\x0435\x0432\x043E\x0435 \x0441\x043E\x0435\x0434\x0438\x043D\x0435\x043D\x0438\x0435", // сетевое соединение
        L"\x0443\x0447\x0435\x0442\x043D",                                                       // учетн
        L"\x0443\x0447\x0451\x0442\x043D",                                                       // учётн
        L"signed in", L"sign in", L"log in", L"play online", L"online service",
        L"network cable", L"connection to the server", L"demonware"
    };
    static const wchar_t* const kConnTitles[] = {
        L"\x043E\x0448\x0438\x0431\x043A\x0430 \x0441\x043E\x0435\x0434\x0438\x043D\x0435\x043D\x0438\x044F", // ошибка соединения
        L"connection failed", L"connection error"
    };
    static const wchar_t* const kKeepReasons[] = {
        L"host", L"\x0445\x043E\x0441\x0442",       // хост
        L"kick", L"\x0438\x0441\x043A\x043B\x044E\x0447", // исключ
        L"full", L"\x0437\x0430\x043F\x043E\x043B\x043D", // заполн
        L"version", L"\x0432\x0435\x0440\x0441"     // верс
    };

    bool suppress = containsAny(b0, kOfflineTerms, sizeof(kOfflineTerms) / sizeof(kOfflineTerms[0])) ||
                    containsAny(b1, kOfflineTerms, sizeof(kOfflineTerms) / sizeof(kOfflineTerms[0]));
    if (!suppress && has0 && has1) {
        const bool isConnTitle = containsAny(b0, kConnTitles, sizeof(kConnTitles) / sizeof(kConnTitles[0])) ||
                                 containsAny(b1, kConnTitles, sizeof(kConnTitles) / sizeof(kConnTitles[0]));
        const bool keepReal = containsAny(b0, kKeepReasons, sizeof(kKeepReasons) / sizeof(kKeepReasons[0])) ||
                              containsAny(b1, kKeepReasons, sizeof(kKeepReasons) / sizeof(kKeepReasons[0]));
        if (isConnTitle && !keepReal) suppress = true;
    }

    if (suppress) {
        static DWORD lastLog = 0;
        if (now - lastLog > 1200) {
            lastLog = now;
            Log("net: suppressed offline login popup (RVA +0x%X) title='%ls' body='%ls'", rva, b0, b1);
        }
    }
    return suppress;
}

__declspec(naked) void HookMsgBoxPcStub()
{
    __asm {
        pushad
        pushfd
        mov eax, [esp + 0x28]
        push eax
        push edx
        push 0x0E87C10
        call ShouldSuppressOfflineMsgBox
        add esp, 12
        test al, al
        jz pass_through
        popfd
        popad
        ret 4
    pass_through:
        popfd
        popad
        jmp dword ptr [g_origMsgBoxPc]
    }
}

__declspec(naked) void HookMsgBoxUiStub()
{
    __asm {
        pushad
        pushfd
        mov ecx, [esp + 0x2C]
        mov eax, [esp + 0x28]
        push ecx
        push eax
        push 0x00DBB90
        call ShouldSuppressOfflineMsgBox
        add esp, 12
        test al, al
        jz pass_through
        popfd
        popad
        mov eax, 0x10
        ret 0xC
    pass_through:
        popfd
        popad
        jmp dword ptr [g_origMsgBoxUi]
    }
}

void InstallDisconnectHook()
{
    if (g_disconnectHookInstalled) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return;
    g_disconnectHookInstalled = true;
    MH_STATUS s = MH_CreateHook(base + kRvaDisconnectFront, (void*)HookDisconnectFront, (void**)&g_origDisconnectFront);
    if (s == MH_OK) s = MH_EnableHook(base + kRvaDisconnectFront);
    Log("net: DisconnectFront hook=%s (RVA +0x%X)", s == MH_OK ? "ok" : "fail", kRvaDisconnectFront);

    uint8_t* qp = base + kRvaQuitMsgBoxTick;
    if (qp[0] == 0x57 && qp[1] == 0x8B && qp[2] == 0xF9 && qp[3] == 0xF6 && qp[4] == 0x87) {
        MH_STATUS qs = MH_CreateHook(qp, (void*)HookQuitMsgBoxTick, (void**)&g_origQuitMsgBoxTick);
        if (qs == MH_OK) qs = MH_EnableHook(qp);
        Log("net: QuitMsgBoxTick hook=%s (RVA +0x%X)", qs == MH_OK ? "ok" : "fail", kRvaQuitMsgBoxTick);
    } else {
        Log("net: QuitMsgBoxTick hook skipped (unexpected bytes %02X %02X %02X %02X %02X at RVA +0x%X)",
            qp[0], qp[1], qp[2], qp[3], qp[4], kRvaQuitMsgBoxTick);
    }

    uint8_t* kp = base + kRvaOfflineLoginKick;
    static const uint8_t kWantKick[6] = { 0x8B, 0x87, 0x88, 0x00, 0x00, 0x00 };
    if (!memcmp(kp, kWantKick, sizeof kWantKick)) {
        MH_STATUS ks = MH_CreateHook(kp, (void*)HookOfflineLoginKickStub, (void**)&g_origOfflineLoginKick);
        if (ks == MH_OK) ks = MH_EnableHook(kp);
        Log("net: OfflineLoginKick hook=%s (RVA +0x%X)", ks == MH_OK ? "ok" : "fail", kRvaOfflineLoginKick);
    } else {
        Log("net: OfflineLoginKick hook skipped (unexpected bytes %02X %02X %02X %02X %02X %02X at RVA +0x%X)",
            kp[0], kp[1], kp[2], kp[3], kp[4], kp[5], kRvaOfflineLoginKick);
    }

    uint8_t* vp = base + kRvaValidateSessionUid;
    static const uint8_t kWantVal[6] = { 0x8B, 0x86, 0x88, 0x00, 0x00, 0x00 };
    if (!memcmp(vp, kWantVal, sizeof kWantVal)) {
        MH_STATUS vs = MH_CreateHook(vp, (void*)HookOfflineValidateUidStub, (void**)&g_origValidateSessionUid);
        if (vs == MH_OK) vs = MH_EnableHook(vp);
        Log("net: ValidateSessionUid hook=%s (RVA +0x%X)", vs == MH_OK ? "ok" : "fail", kRvaValidateSessionUid);
    } else {
        Log("net: ValidateSessionUid hook skipped (unexpected bytes %02X %02X %02X %02X %02X %02X at RVA +0x%X)",
            vp[0], vp[1], vp[2], vp[3], vp[4], vp[5], kRvaValidateSessionUid);
    }

    uint8_t* cp = base + kRvaOfflineClientKick;
    static const uint8_t kWantClientKick[15] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x3C, 0x53, 0x56, 0x57, 0x8B, 0xF8, 0x8B
    };
    if (!memcmp(cp, kWantClientKick, sizeof kWantClientKick)) {
        MH_STATUS cs = MH_CreateHook(cp, (void*)HookOfflineClientKickStub, (void**)&g_origOfflineClientKick);
        if (cs == MH_OK) cs = MH_EnableHook(cp);
        Log("net: OfflineClientKick hook=%s (RVA +0x%X)", cs == MH_OK ? "ok" : "fail", kRvaOfflineClientKick);
    } else {
        Log("net: OfflineClientKick hook skipped (unexpected bytes at RVA +0x%X)", kRvaOfflineClientKick);
    }

    uint8_t* sp = base + kRvaOfflineSessionKick;
    static const uint8_t kWantSessionKick[15] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x3C, 0x53, 0x56, 0x8B, 0xF1, 0x8B, 0x86
    };
    if (!memcmp(sp, kWantSessionKick, sizeof kWantSessionKick)) {
        MH_STATUS ss = MH_CreateHook(sp, (void*)HookOfflineSessionKick, (void**)&g_origOfflineSessionKick);
        if (ss == MH_OK) ss = MH_EnableHook(sp);
        Log("net: OfflineSessionKick hook=%s (RVA +0x%X)", ss == MH_OK ? "ok" : "fail", kRvaOfflineSessionKick);
    } else {
        Log("net: OfflineSessionKick hook skipped (unexpected bytes at RVA +0x%X)", kRvaOfflineSessionKick);
    }

    auto installPopupHook = [&](const char* name, uint32_t rva, const uint8_t want[16],
                                OfflineLoginPopupFn_t hookFn, OfflineLoginPopupFn_t* origOut) {
        uint8_t* p = base + rva;
        if (!memcmp(p, want, 16)) {
            MH_STATUS hs = MH_CreateHook(p, (void*)hookFn, (void**)origOut);
            if (hs == MH_OK) hs = MH_EnableHook(p);
            Log("net: %s hook=%s (RVA +0x%X)", name, hs == MH_OK ? "ok" : "fail", rva);
        } else {
            Log("net: %s hook skipped (unexpected bytes at RVA +0x%X)", name, rva);
        }
    };
    static const uint8_t kWantPop1[16] = { 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00, 0x53, 0x55, 0x8B, 0xE9, 0x8B, 0x85, 0x88, 0x00, 0x00, 0x00 };
    static const uint8_t kWantPop2[16] = { 0x83, 0xEC, 0x60, 0x53, 0x8B, 0xD9, 0x8B, 0x83, 0x88, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x17 };
    static const uint8_t kWantPop3[16] = { 0x83, 0xEC, 0x74, 0x53, 0x55, 0x8B, 0xE9, 0x8B, 0x85, 0x88, 0x00, 0x00, 0x00, 0x33, 0xDB, 0x56 };
    installPopupHook("OfflineLoginPopup1", kRvaOfflineLoginPopup1, kWantPop1, HookOfflineLoginPopup1, &g_origOfflineLoginPopup1);
    installPopupHook("OfflineLoginPopup2", kRvaOfflineLoginPopup2, kWantPop2, HookOfflineLoginPopup2, &g_origOfflineLoginPopup2);
    installPopupHook("OfflineLoginPopup3", kRvaOfflineLoginPopup3, kWantPop3, HookOfflineLoginPopup3, &g_origOfflineLoginPopup3);

    uint8_t* mp = base + kRvaMsgBoxPc;
    static const uint8_t kWantMsgPc[16] = { 0x51, 0x57, 0x8B, 0xF8, 0x8B, 0x87, 0x88, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x0F, 0x80, 0xB8 };
    if (!memcmp(mp, kWantMsgPc, 16)) {
        MH_STATUS mps = MH_CreateHook(mp, (void*)HookMsgBoxPcStub, (void**)&g_origMsgBoxPc);
        if (mps == MH_OK) mps = MH_EnableHook(mp);
        Log("net: MsgBoxPc hook=%s (RVA +0x%X)", mps == MH_OK ? "ok" : "fail", kRvaMsgBoxPc);
    } else {
        Log("net: MsgBoxPc hook skipped (unexpected bytes at RVA +0x%X)", kRvaMsgBoxPc);
    }

    uint8_t* mu = base + kRvaMsgBoxUi;
    static const uint8_t kWantMsgUi[16] = { 0x51, 0x57, 0x6A, 0x00, 0x68, 0xF8, 0x66, 0x65, 0x12, 0x68, 0x9C, 0xF6, 0xB6, 0x12, 0xE8, 0xFD };
    if (!memcmp(mu, kWantMsgUi, 16)) {
        MH_STATUS mus = MH_CreateHook(mu, (void*)HookMsgBoxUiStub, (void**)&g_origMsgBoxUi);
        if (mus == MH_OK) mus = MH_EnableHook(mu);
        Log("net: MsgBoxUi hook=%s (RVA +0x%X)", mus == MH_OK ? "ok" : "fail", kRvaMsgBoxUi);
    } else {
        Log("net: MsgBoxUi hook skipped (unexpected bytes at RVA +0x%X)", kRvaMsgBoxUi);
    }
}

std::wstring Utf8ToW(const char* s)
{
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w((size_t)(n - 1), 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

uint64_t ProcCreateTime(HANDLE h)
{
    FILETIME c = {}, e = {}, k = {}, u = {};
    if (!h || !GetProcessTimes(h, &c, &e, &k, &u)) return 0;
    return ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
}

// Bridges left over by a game that is gone (killed / crashed before NetShutdown sent QUIT; old bridges don't watch
// their game): such a bridge holds the control port, so ours quits at start ("Ctrl: failed to bind") and Steam shows
// Spacewar only for a moment or not at all. A bridge is an orphan when its parent process is gone, isn't TWFC.exe, or
// is a newer process with a reused id; a live TWFC.exe's bridge (another game on this PC) is left alone.
int KillOrphanBridges(DWORD keepPid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    std::vector<PROCESSENTRY32W> all;
    PROCESSENTRY32W pe = { sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) all.push_back(pe);
    CloseHandle(snap);
    int killed = 0;
    for (const PROCESSENTRY32W& b : all) {
        if (_wcsicmp(b.szExeFile, L"twfcvr_steam_bridge.exe") || b.th32ProcessID == keepPid) continue;
        HANDLE hb = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, b.th32ProcessID);
        if (!hb) continue;
        const uint64_t bornB = ProcCreateTime(hb);
        bool parentOk = false;
        for (const PROCESSENTRY32W& p : all) {
            if (p.th32ProcessID != b.th32ParentProcessID || _wcsicmp(p.szExeFile, L"TWFC.exe")) continue;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.th32ProcessID);
            DWORD code = 0;
            parentOk = hp && GetExitCodeProcess(hp, &code) && code == STILL_ACTIVE && ProcCreateTime(hp) <= bornB;
            if (hp) CloseHandle(hp);
        }
        if (!parentOk) {
            const BOOL t = TerminateProcess(hb, 0);
            if (t) WaitForSingleObject(hb, 1000);
            Log("net: steam bridge pid %lu has no game (parent pid %lu gone): %s", b.th32ProcessID,
                b.th32ParentProcessID, t ? "ended" : "could not end it");
            killed += t ? 1 : 0;
        }
        CloseHandle(hb);
    }
    return killed;
}

// The bridge dies with this game even when the game is killed or crashes: a kill-on-close job holds it (its handle
// closes with the game), and the bridge watches its --parent too
HANDLE BridgeJob()
{
    static HANDLE job = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
            CloseHandle(job);
            job = nullptr;
        }
        if (!job) Log("net: no job object for the steam bridge (err %lu)", GetLastError());
    }
    return job;
}

bool EnsureBridgeStarted()
{
    if (g_bridgeProc) {
        DWORD code = 0;
        if (GetExitCodeProcess(g_bridgeProc, &code) && code == STILL_ACTIVE) return true;
        CloseHandle(g_bridgeProc);
        g_bridgeProc = nullptr;
        // exit 1: the control port is held - by an orphaned bridge most likely: end it and start ours again now
        if (code == 1 && KillOrphanBridges(0)) {
            Log("net: steam bridge: an orphaned bridge held port %d", g_cfg.netControlPort);
            g_bridgeLastTry = 0;
        }
    }
    DWORD nowMs = GetTickCount();
    if (g_bridgeLastTry && (nowMs - g_bridgeLastTry) < 15000) return false;
    g_bridgeLastTry = nowMs;

    std::wstring dir = ModDir() + L"steam_bridge\\";
    std::wstring exe = dir + L"twfcvr_steam_bridge.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        static bool loggedMissing = false;
        if (!loggedMissing) {
            loggedMissing = true;
            Log("net: steam bridge binary not found at %ls (LAN & direct IP still active)", exe.c_str());
        }
        return false;
    }
    std::wstring dllA = dir + L"Steam_api.dll";
    std::wstring dllB = dir + L"steam_api.dll";
    if (GetFileAttributesW(dllA.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(dllB.c_str()) == INVALID_FILE_ATTRIBUTES) {
        static bool loggedNoSteamDll = false;
        if (!loggedNoSteamDll) {
            loggedNoSteamDll = true;
            Log("net: Steam_api.dll not present in %ls (bridge will try direct steamclient.dll)", dir.c_str());
        }
    }
    wchar_t cmd[512];
    swprintf_s(cmd, L"\"%ls\" --appid %d --ctrl-port %d --game-port %d --tunnel-port %d --pose-port %d --parent %lu --token %S",
               exe.c_str(), g_cfg.netSteamAppId, g_cfg.netControlPort, g_cfg.netGamePort,
               g_cfg.netTunnelPort, g_cfg.netBridgePosePort, GetCurrentProcessId(), g_bridgeToken.c_str());
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        dir.c_str(), &si, &pi)) {
        Log("net: failed to start steam bridge (err %lu)", GetLastError());
        return false;
    }
    HANDLE job = BridgeJob();
    if (job && !AssignProcessToJobObject(job, pi.hProcess))
        Log("net: steam bridge not put in the job (err %lu): its --parent watch ends it with the game", GetLastError());
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_bridgeProc = pi.hProcess;
    Log("net: started twfcvr_steam_bridge.exe (pid %lu, appId %d, ctrl %d, game %d, tunnel %d)",
        pi.dwProcessId, g_cfg.netSteamAppId, g_cfg.netControlPort, g_cfg.netGamePort, g_cfg.netTunnelPort);
    return true;
}

bool SendBridgeCmd(const std::string& cmd, std::string& outResp, int timeoutMs = 400, bool withAuth = true)
{
    if (!g_bridgeProc) return false;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)g_cfg.netControlPort);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    std::string payload = (withAuth && !g_bridgeToken.empty()) ? ("AUTH " + g_bridgeToken + " " + cmd) : cmd;
    sendto(s, payload.c_str(), (int)payload.size(), 0, (const sockaddr*)&dst, sizeof(dst));
    char buf[16384];
    int got = recvfrom(s, buf, sizeof(buf) - 1, 0, nullptr, nullptr);
    closesocket(s);
    if (got <= 0) return false;
    buf[got] = 0;
    outResp.assign(buf, got);
    return true;
}

std::string ExtractField(const std::string& line, const char* key)
{
    std::string pat = std::string(key) + "=";
    size_t pos = line.find(pat);
    while (pos != std::string::npos) {
        if (pos == 0 || line[pos - 1] == ' ' || line[pos - 1] == '\t' || line[pos - 1] == '|') break;
        pos = line.find(pat, pos + 1);
    }
    if (pos == std::string::npos) return "";
    size_t vs = pos + pat.size();
    if (vs < line.size() && line[vs] == '"') {
        size_t ve = line.find('"', vs + 1);
        return ve == std::string::npos ? line.substr(vs + 1) : line.substr(vs + 1, ve - vs - 1);
    }
    size_t ve = line.find_first_of(" \r\n\t|", vs);
    return ve == std::string::npos ? line.substr(vs) : line.substr(vs, ve - vs);
}

void ApplyStatusResponse(const std::string& resp)
{
    std::lock_guard<std::mutex> lk(g_mu);
    std::string firstLine = resp.substr(0, resp.find('\n'));
    std::string okv = ExtractField(firstLine, "online");
    g_ui.bridgeOnline = (okv == "1");
    std::string app = ExtractField(firstLine, "appid");
    if (!app.empty()) g_ui.appId = (uint32_t)atoi(app.c_str());
    std::string name = ExtractField(firstLine, "name");
    if (!name.empty()) g_ui.steamName = name;
    std::string sid = ExtractField(firstLine, "steamid");
    if (!sid.empty()) g_ui.steamId = _strtoui64(sid.c_str(), nullptr, 10);
    std::string role = ExtractField(firstLine, "role");
    if (!role.empty()) g_ui.role = role;
    std::string lid = ExtractField(firstLine, "lobby");
    if (!lid.empty()) g_ui.lobbyId = _strtoui64(lid.c_str(), nullptr, 10);
    std::string mem = ExtractField(firstLine, "members");
    if (!mem.empty()) sscanf_s(mem.c_str(), "%d/%d", &g_ui.members, &g_ui.maxMembers);
    std::string peers = ExtractField(firstLine, "peers");
    if (!peers.empty()) g_ui.peers = atoi(peers.c_str());
    std::string tx = ExtractField(firstLine, "tx");
    if (!tx.empty()) g_ui.txPkts = _strtoui64(tx.c_str(), nullptr, 10);
    std::string rx = ExtractField(firstLine, "rx");
    if (!rx.empty()) g_ui.rxPkts = _strtoui64(rx.c_str(), nullptr, 10);

    if (resp.find("\nLOBBIES ") != std::string::npos || resp.rfind("LOBBIES ", 0) == 0) {
        g_ui.lobbies.clear();
        size_t pos = 0;
        while (pos < resp.size()) {
            size_t eol = resp.find('\n', pos);
            std::string ln = resp.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            pos = (eol == std::string::npos) ? resp.size() : eol + 1;
            if (ln.rfind("L ", 0) == 0) {
                NetLobbyInfo info;
                info.lobbyId = _strtoui64(ExtractField(ln, "id").c_str(), nullptr, 10);
                sscanf_s(ExtractField(ln, "members").c_str(), "%d/%d", &info.members, &info.maxMembers);
                info.mode = ExtractField(ln, "mode");
                info.map = ExtractField(ln, "map");
                info.migr = (uint32_t)strtoul(ExtractField(ln, "migr").c_str(), nullptr, 10);
                info.host = ExtractField(ln, "host");
                if (info.lobbyId) g_ui.lobbies.push_back(info);
            }
        }
        if (g_ui.selLobby >= (int)g_ui.lobbies.size()) g_ui.selLobby = std::max(0, (int)g_ui.lobbies.size() - 1);
    }
    g_ui.version++;
}

void QueueBridgeReq(const std::string& req)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_reqQ.push(req);
    }
    if (g_wakeEv) SetEvent(g_wakeEv);
}

static const char* GameRulesForModeTag(const char* tag)
{
    if (!tag) return "";
    // Exact GameRules arrays from TransGame.xxx Default__TnOnlineGameSettings*
    if (!_stricmp(tag, "TDM") || !_stricmp(tag, "DEST"))
        return "TransGame.TnGameRules_ScoreKillsTDM,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressKills";
    if (!_stricmp(tag, "DM"))
        return "TransGame.TnGameRules_ScoreKillsDM,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressKills";
    if (!_stricmp(tag, "DOM"))
        return "TransGame.TnGameRules_ScoreKillsMP,TransGame.TnGameRules_ScoreDomination,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressPoints";
    if (!_stricmp(tag, "CTF"))
        return "TransGame.TnGameRules_ScoreKillsMP,TransGame.TnGameRules_SingleFlagCTF,TransGame.TnGameRules_ScoreFlags,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTimeCTF";
    if (!_stricmp(tag, "EXT"))
        return "TransGame.TnGameRules_ScoreKillsMP,TransGame.TnGameRules_ScoreBombingRun,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime";
    if (!_stricmp(tag, "KOTH"))
        return "TransGame.TnGameRules_ScoreKillsMP,TransGame.TnGameRules_ScoreKingOfTheHill,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressPoints";
    if (!_stricmp(tag, "SV"))
        return "TransGame.TnGameRules_CompetitiveScoring,TransGame.TnGameRules_TrackKills";
    if (!_stricmp(tag, "CP"))
        return "TransGame.TnGameRules_ScoreKills,TransGame.TnGameRules_TrackKills";
    if (!_stricmp(tag, "CCP"))
        return "TransGame.TnGameRules_TrackKills,TransGame.TnGameRules_CompetitiveScoring";
    return "";
}

std::string BuildTravelUrl(int modeIdx, int mapIdx)
{
    const ModeDef& md = ModeAt(modeIdx);
    int m = std::max(0, std::min(modeIdx, ModeCount() - 1));
    int cnt = 0;
    const MapDef* maps = MapListForMode(m, cnt);
    int mi = std::max(0, std::min(mapIdx, cnt - 1));
    const NetHostOptions o = HostOptions();
    const char* baseTag = (md.isCustom && md.baseRuleTag) ? md.baseRuleTag : md.tag;
    // Stock BuildURL passes GameRules + TimeLimit in seconds (GRI.RemainingTime ticks 1/s); InitGame parses ?TimeLimit / ?PointsToWin / ?GameRules.
    std::string rules;
    const char* gameRules = GameRulesForModeTag(baseTag);
    if (gameRules[0]) {
        rules += "?GameRules=";
        rules += gameRules;
    }
    SdkCustomMode sdkMode;
    const bool hasCustomMode = md.isCustom && SdkFindMode(md.tag, sdkMode);
    if (md.group == kMapPvp) {
        int tl = (o.timeLimit > 0) ? o.timeLimit : (hasCustomMode ? sdkMode.defaultTimeLimit : 0);
        int pt = (o.pointsToWin > 0) ? o.pointsToWin : (hasCustomMode ? sdkMode.defaultPointsToWin : 0);
        if (tl > 0) rules += "?TimeLimit=" + std::to_string(tl * 60);
        if (pt > 0) rules += "?PointsToWin=" + std::to_string(pt);
    } else if (md.group == kMapBoss) {
        const int bossSec = (o.timeLimit > 0) ? (o.timeLimit * 60) : 360;
        rules += "?TimeLimit=" + std::to_string(bossSec) + "?BossMode=1";
        rules += "?BossFaction=" + std::to_string(o.bossFaction ? 1 : 0);
        rules += "?BossRot=" + std::to_string(o.bossSelection ? 1 : 0);
    }

    SdkCustomMap sdkMap;
    const std::string chosenPkg = (hasCustomMode && !sdkMode.forcedMapId.empty()) ? sdkMode.forcedMapId : maps[mi].pkg;
    const bool hasSdkMap = SdkFindMap(chosenPkg, sdkMap);
    const std::string ue3Pkg = hasSdkMap ? sdkMap.donorPkg : chosenPkg;
    if (hasSdkMap) rules += "?SdkMap=" + sdkMap.id;
    if (hasCustomMode) rules += "?SdkMode=" + sdkMode.tag;

    const char* urlModeTag = (md.group == kMapBoss) ? "TDM" : baseTag;
    char buf[1024];
    _snprintf_s(buf, _TRUNCATE, "%s?Game=%s?GameModeTag=%s?GameTeamStatus=%d?MaxPlayers=%d%s%s%s",
                ue3Pkg.c_str(), md.gameClass, urlModeTag, md.teamStatus,
                EffectiveMaxPlayers(m, o), rules.c_str(), TeamUrlOption(baseTag).c_str(),
                md.listen ? "?listen" : "");
    return buf;
}

std::string TrimStr(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string SanitizeQuotes(const std::string& s, size_t maxLen = 48)
{
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    for (unsigned char c : s) {
        if (out.size() >= maxLen) break;
        if (c < 0x20 || c == '"' || c == '|') out.push_back(' ');
        else out.push_back((char)c);
    }
    return TrimStr(out);
}

std::wstring SavedServersPath() { return ModDir() + L"twfcvr_servers.txt"; }

struct SavedSrvDef {
    std::string name;
    std::string host;
    std::string addr;
    int port = 7777;
};

std::string SanitizeTokenField(const std::string& s, size_t maxLen, bool allowUnderscore = true)
{
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    for (unsigned char c : s) {
        if (out.size() >= maxLen) break;
        if (isalnum(c) || (allowUnderscore && c == '_')) out.push_back((char)c);
    }
    return out;
}

bool NormalizeServerAddr(const std::string& rawIn, int defaultPort, std::string& outHost, int& outPort, std::string& outAddr)
{
    std::string s = TrimStr(rawIn);
    if (s.empty() || s.size() > 80) return false;
    int port = (defaultPort >= 1024 && defaultPort <= 65535) ? defaultPort : 7777;
    std::string host = s;
    size_t colon = s.rfind(':');
    if (colon != std::string::npos) {
        if (s.find(':') != colon) return false;
        std::string pStr = s.substr(colon + 1);
        if (pStr.empty() || pStr.size() > 5) return false;
        for (unsigned char c : pStr) if (!isdigit(c)) return false;
        int p = atoi(pStr.c_str());
        if (p < 1024 || p > 65535 || colon == 0) return false;
        host = s.substr(0, colon);
        port = p;
    }
    host = TrimStr(host);
    if (host.empty() || host.size() > 63) return false;
    if (host.front() == '.' || host.back() == '.' || host.front() == '-' || host.back() == '-') return false;
    if (host.find("..") != std::string::npos) return false;
    for (unsigned char c : host) {
        if (!isalnum(c) && c != '.' && c != '-') return false;
    }
    char abuf[160];
    _snprintf_s(abuf, _TRUNCATE, "%s:%d", host.c_str(), port);
    outHost = host;
    outPort = port;
    outAddr = abuf;
    return true;
}

void EnsureSavedServersFile()
{
    std::wstring p = SavedServersPath();
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) return;
    static const char kTemplate[] =
        "# Transformers: War for Cybertron VR - Server List (Saved / Favorites)\r\n"
        "# Format: Server Name | IP:Port   (or just IP:Port; default UDP port is 7777)\r\n"
        "# Remove leading '#' to enable an entry:\r\n"
        "# Friend Radmin VPN | 26.123.45.67:7777\r\n"
        "# Local LAN Server | 192.168.1.10:7777\r\n";
    fwrite(kTemplate, 1, sizeof(kTemplate) - 1, f);
    fclose(f);
}

std::vector<SavedSrvDef> LoadSavedServers()
{
    std::vector<SavedSrvDef> out;
    FILE* f = _wfopen(SavedServersPath().c_str(), L"rb");
    if (!f) return out;
    char line[512];
    bool firstLine = true;
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        if (firstLine) {
            firstLine = false;
            if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
                s.erase(0, 3);
        }
        s = TrimStr(s);
        if (s.empty() || s[0] == '#' || s[0] == ';') continue;
        std::string label, rawAddr;
        size_t sep = s.find('|');
        if (sep != std::string::npos) {
            label = TrimStr(s.substr(0, sep));
            rawAddr = TrimStr(s.substr(sep + 1));
        } else {
            rawAddr = s;
        }
        SavedSrvDef d;
        if (!NormalizeServerAddr(rawAddr, g_cfg.netGamePort, d.host, d.port, d.addr)) continue;
        d.name = label.empty() ? d.addr : label;
        out.push_back(d);
        if (out.size() >= 64) break;
    }
    fclose(f);
    return out;
}

void EnsureHostBeaconSocket(bool wantActive)
{
    if (!wantActive) {
        if (g_beaconSock != INVALID_SOCKET) {
            closesocket(g_beaconSock);
            g_beaconSock = INVALID_SOCKET;
            Log("net: host LAN query beacon stopped");
        }
        return;
    }
    if (g_beaconSock != INVALID_SOCKET) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)g_cfg.netQueryPort);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (const sockaddr*)&addr, sizeof(addr)) != 0) {
        Log("net: host LAN beacon bind UDP %d failed (err %d)", g_cfg.netQueryPort, WSAGetLastError());
        closesocket(s);
        return;
    }
    g_beaconSock = s;
    Log("net: host LAN query beacon listening on UDP 0.0.0.0:%d", g_cfg.netQueryPort);
}

void PumpHostBeacon()
{
    bool active = false;
    std::string modeTag, mapPkg, steamName;
    int maxPlayers = 4, members = 0, peers = 0, access = 0;
    uint32_t migTok = 0;
    bool migReady = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        active = g_hostBeaconActive;
        access = g_hostAccess;
        migTok = g_migToken;
        migReady = g_migReady;
        modeTag = g_hostModeTag;
        mapPkg = g_hostMapPkg;
        maxPlayers = g_hostMaxPlayers;
        steamName = g_ui.steamName;
        members = g_ui.members;
        peers = g_ui.peers;
    }
    EnsureHostBeaconSocket(active);
    if (!active || g_beaconSock == INVALID_SOCKET) return;

    std::string hostName = SanitizeQuotes(steamName, 40);
    if (hostName.empty()) {
        char comp[64] = {};
        DWORD clen = sizeof(comp);
        if (GetComputerNameA(comp, &clen) && comp[0]) hostName = SanitizeQuotes(comp, 40);
    }
    if (hostName.empty()) hostName = "CybertronHost";
    int players = std::max(1, std::max(members, 1 + peers));

    static DWORD s_rlSec = 0;
    static int s_rlCnt = 0;
    DWORD nowSec = GetTickCount() / 1000u;
    if (nowSec != s_rlSec) { s_rlSec = nowSec; s_rlCnt = 0; }

    for (int i = 0; i < 16; ++i) {
        char buf[512];
        sockaddr_in from = {};
        int flen = sizeof(from);
        int got = recvfrom(g_beaconSock, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &flen);
        if (got <= 0) break;
        if (ntohs(from.sin_port) < 1024 || from.sin_addr.s_addr == INADDR_BROADCAST) continue;
        if (++s_rlCnt > 10) continue;
        buf[got] = 0;
        if (strncmp(buf, "TWFCVR_Q", 8) != 0) continue;
        std::string tok;
        const char* p = buf + 8;
        while (*p == ' ' || *p == '\t') ++p;
        while (*p && tok.size() < 32 && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) tok.push_back(*p++);
        if (tok.empty()) tok = "0";
        while (*p == ' ' || *p == '\t') ++p;
        const uint32_t askTok = (uint32_t)strtoul(p, nullptr, 10);   // a migrating client's: the server's token
        // "IP only": the server isn't listed on the LAN, but a migrating client's query with its token is answered
        if (access >= 2 && !(migTok && migReady && askTok == migTok)) continue;
        char migField[24] = "";
        if (migTok && migReady) _snprintf_s(migField, _TRUNCATE, " migr=%u", migTok);
        char reply[512];
        int rlen = _snprintf_s(reply, _TRUNCATE,
            "TWFCVR_A tok=%s sid=%u%s name=\"%s\" mode=%s map=%s players=%d max=%d port=%d",
            tok.c_str(), g_hostInstanceId, migField, hostName.c_str(),
            modeTag.empty() ? "SV" : modeTag.c_str(),
            mapPkg.empty() ? "MP_ESC_BrokenHope_Base_m" : mapPkg.c_str(),
            g_hostPlayers > 0 ? (int)g_hostPlayers : players, std::max(1, maxPlayers), g_cfg.netGamePort);
        if (rlen > 0) sendto(g_beaconSock, reply, rlen, 0, (const sockaddr*)&from, flen);
    }
}

// the subnet broadcast address of each IPv4 adapter that is up (loopback and point-to-point /32 left out)
std::vector<in_addr> SubnetBroadcasts(SOCKET s)
{
    std::vector<in_addr> v;
    INTERFACE_INFO ii[32] = {};
    DWORD got = 0;
    if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, ii, sizeof(ii), &got, nullptr, nullptr) != 0) return v;
    for (DWORD i = 0; i < got / sizeof(INTERFACE_INFO) && i < 32; i++) {
        const u_long f = ii[i].iiFlags;
        if (!(f & IFF_UP) || (f & IFF_LOOPBACK)) continue;
        const uint32_t a = ii[i].iiAddress.AddressIn.sin_addr.s_addr, m = ii[i].iiNetmask.AddressIn.sin_addr.s_addr;
        if (!a || !m || m == 0xFFFFFFFFu) continue;
        in_addr b = {};
        b.s_addr = a | ~m;
        bool dup = false;
        for (const in_addr& x : v) dup = dup || x.s_addr == b.s_addr;
        if (!dup) v.push_back(b);
    }
    return v;
}

struct LanReply {
    std::string ip;
    int gamePort = 7777;
    std::string addr;
    uint32_t sid = 0;
    std::string name;
    std::string mode;
    std::string map;
    int players = 1;
    int maxPlayers = 4;
    int pingMs = 0;
    uint32_t migr = 0;
};

// extraIps: a migrating client's probes (the successor's address); migrTok: the server's token in the query, so a
// successor serving "IP only" answers it too
void RunUnifiedRefresh(const std::vector<std::string>* extraIps = nullptr, uint32_t migrTok = 0)
{
    EnsureBridgeStarted();
    std::string bridgeResp;
    bool bridgeOk = SendBridgeCmd("LIST", bridgeResp, 3500);
    if (bridgeOk) {
        ApplyStatusResponse(bridgeResp);
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.bridgeOnline = false;
        g_ui.lobbies.clear();
    }

    EnsureSavedServersFile();
    std::vector<SavedSrvDef> saved = LoadSavedServers();
    std::vector<std::string> savedResolvedIp(saved.size());

    SOCKET ps = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    std::vector<LanReply> lanDedup;
    std::unordered_map<std::string, LanReply> replyByIpPort;
    std::unordered_map<std::string, LanReply> replyByIp;

    if (ps != INVALID_SOCKET) {
        BOOL bcast = TRUE;
        setsockopt(ps, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
        u_long nb = 1;
        ioctlsocket(ps, FIONBIO, &nb);
        sockaddr_in bindAddr = {};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = INADDR_ANY;
        bindAddr.sin_port = 0;
        bind(ps, (const sockaddr*)&bindAddr, sizeof(bindAddr));

        uint32_t tokNum = GetTickCount() ^ 0x5A3C19u;
        char qbuf[64];
        int qlen = migrTok ? _snprintf_s(qbuf, _TRUNCATE, "TWFCVR_Q %u %u", tokNum, migrTok)
                           : _snprintf_s(qbuf, _TRUNCATE, "TWFCVR_Q %u", tokNum);
        char tokStr[32];
        _snprintf_s(tokStr, _TRUNCATE, "%u", tokNum);

        auto sendProbe = [&](const in_addr& ipAddr) {
            sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_port = htons((uint16_t)g_cfg.netQueryPort);
            dst.sin_addr = ipAddr;
            sendto(ps, qbuf, qlen, 0, (const sockaddr*)&dst, sizeof(dst));
        };

        DWORD tSent = GetTickCount();
        in_addr aBcast = {}, aLoop = {};
        inet_pton(AF_INET, "255.255.255.255", &aBcast);
        inet_pton(AF_INET, "127.0.0.1", &aLoop);
        sendProbe(aBcast);
        sendProbe(aLoop);
        if (extraIps) {
            for (const auto& ip : *extraIps) {
                in_addr a = {};
                if (inet_pton(AF_INET, ip.c_str(), &a) == 1 && a.s_addr != aLoop.s_addr) sendProbe(a);
            }
        }
        // 255.255.255.255 leaves by one network adapter only: each adapter's own subnet broadcast as well (a VPN LAN
        // such as Radmin / Hamachi / ZeroTier, a second network card)
        {
            static std::string s_lastNets;
            std::string nets;
            for (const in_addr& b : SubnetBroadcasts(ps)) {
                sendProbe(b);
                char ipStr[32] = "";
                inet_ntop(AF_INET, &b, ipStr, sizeof(ipStr));
                nets += nets.empty() ? ipStr : std::string(", ") + ipStr;
            }
            if (nets != s_lastNets) {
                s_lastNets = nets;
                Log("net: LAN query to 255.255.255.255 and the adapters' broadcasts: %s",
                    nets.empty() ? "(none found)" : nets.c_str());
            }
        }

        for (size_t i = 0; i < saved.size(); ++i) {
            in_addr direct = {};
            if (inet_pton(AF_INET, saved[i].host.c_str(), &direct) == 1) {
                char ipStr[32] = "";
                inet_ntop(AF_INET, &direct, ipStr, sizeof(ipStr));
                savedResolvedIp[i] = ipStr;
                sendProbe(direct);
            } else {
                addrinfo hints = {}, *res = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                if (getaddrinfo(saved[i].host.c_str(), nullptr, &hints, &res) == 0 && res) {
                    const sockaddr_in* sin = (const sockaddr_in*)res->ai_addr;
                    char ipStr[32] = "";
                    inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));
                    savedResolvedIp[i] = ipStr;
                    sendProbe(sin->sin_addr);
                    freeaddrinfo(res);
                }
            }
        }

        while (GetTickCount() - tSent < 600) {   // (a VPN LAN or Wi-Fi answers in 100-300 ms)
            PumpHostBeacon();
            for (int k = 0; k < 32; ++k) {
                char rbuf[1024];
                sockaddr_in from = {};
                int flen = sizeof(from);
                int got = recvfrom(ps, rbuf, sizeof(rbuf) - 1, 0, (sockaddr*)&from, &flen);
                if (got <= 0) break;
                rbuf[got] = 0;
                if (strncmp(rbuf, "TWFCVR_A ", 9) != 0) continue;
                std::string ln(rbuf, got);
                if (ExtractField(ln, "tok") != tokStr) continue;

                LanReply rep;
                char ipStr[32] = "";
                inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
                rep.ip = ipStr;
                rep.gamePort = atoi(ExtractField(ln, "port").c_str());
                if (rep.gamePort < 1024 || rep.gamePort > 65535) rep.gamePort = g_cfg.netGamePort;
                char abuf[64];
                _snprintf_s(abuf, _TRUNCATE, "%s:%d", rep.ip.c_str(), rep.gamePort);
                rep.addr = abuf;
                rep.sid = (uint32_t)strtoul(ExtractField(ln, "sid").c_str(), nullptr, 10);
                rep.name = SanitizeQuotes(ExtractField(ln, "name"), 48);
                if (rep.name.empty()) rep.name = rep.addr;
                rep.mode = SanitizeTokenField(ExtractField(ln, "mode"), 16, false);
                rep.map = SanitizeTokenField(ExtractField(ln, "map"), 48, true);
                rep.players = std::max(1, atoi(ExtractField(ln, "players").c_str()));
                rep.maxPlayers = std::max(rep.players, atoi(ExtractField(ln, "max").c_str()));
                rep.pingMs = std::max(0, (int)(GetTickCount() - tSent));
                rep.migr = (uint32_t)strtoul(ExtractField(ln, "migr").c_str(), nullptr, 10);

                replyByIpPort[rep.addr] = rep;
                replyByIp[rep.ip] = rep;

                bool replaced = false;
                for (auto& ex : lanDedup) {
                    if ((rep.sid != 0 && ex.sid == rep.sid) || ex.addr == rep.addr) {
                        if (ex.ip == "127.0.0.1" && rep.ip != "127.0.0.1") ex = rep;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced && lanDedup.size() < 64) lanDedup.push_back(rep);
            }
            Sleep(10);
        }
        closesocket(ps);
    }

    std::vector<NetServerEntry> merged;
    int cSteam = 0, cLan = 0, cSaved = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& lb : g_ui.lobbies) {
            NetServerEntry e;
            e.source = kSrvSteam;
            e.id = "steam:" + std::to_string((unsigned long long)lb.lobbyId);
            e.name = lb.host.empty() ? "Steam Host" : lb.host;
            e.mode = lb.mode;
            e.map = lb.map;
            e.lobbyId = lb.lobbyId;
            e.players = lb.members;
            e.maxPlayers = lb.maxMembers;
            e.pingMs = -1;
            e.online = true;
            e.isLocalSelf = (g_ui.role == "HOST" && g_ui.lobbyId != 0 && lb.lobbyId == g_ui.lobbyId);
            e.migr = lb.migr;
            merged.push_back(std::move(e));
            ++cSteam;
        }
        for (const auto& r : lanDedup) {
            NetServerEntry e;
            e.source = kSrvLan;
            e.id = "lan:" + r.addr;
            e.name = r.name;
            e.mode = r.mode;
            e.map = r.map;
            e.address = r.addr;
            e.players = r.players;
            e.maxPlayers = r.maxPlayers;
            e.pingMs = r.pingMs;
            e.online = true;
            e.isLocalSelf = (r.sid != 0 && r.sid == g_hostInstanceId);
            e.migr = r.migr;
            merged.push_back(std::move(e));
            ++cLan;
        }
        for (size_t i = 0; i < saved.size(); ++i) {
            const auto& sv = saved[i];
            NetServerEntry e;
            e.source = kSrvSaved;
            e.id = "saved:" + sv.addr;
            e.address = sv.addr;
            e.name = sv.name;
            const LanReply* matched = nullptr;
            if (!savedResolvedIp[i].empty()) {
                char key[64];
                _snprintf_s(key, _TRUNCATE, "%s:%d", savedResolvedIp[i].c_str(), sv.port);
                auto it = replyByIpPort.find(key);
                if (it != replyByIpPort.end()) matched = &it->second;
                else {
                    auto it2 = replyByIp.find(savedResolvedIp[i]);
                    if (it2 != replyByIp.end() && it2->second.gamePort == sv.port) matched = &it2->second;
                }
            }
            if (matched) {
                if (sv.name == sv.addr && !matched->name.empty()) e.name = matched->name;
                e.mode = matched->mode;
                e.map = matched->map;
                e.players = matched->players;
                e.maxPlayers = matched->maxPlayers;
                e.pingMs = matched->pingMs;
                e.online = true;
                e.isLocalSelf = (matched->sid != 0 && matched->sid == g_hostInstanceId);
                e.migr = matched->migr;
            } else {
                e.players = 0;
                e.maxPlayers = 0;
                e.pingMs = -1;
                e.online = false;
            }
            merged.push_back(std::move(e));
            ++cSaved;
        }

        g_ui.servers = std::move(merged);
        g_ui.countSteam = cSteam;
        g_ui.countLan = cLan;
        g_ui.countSaved = cSaved;
        g_ui.busy = false;
        wchar_t noteBuf[128];
        swprintf_s(noteBuf, L"\x041D\x0430\x0439\x0434\x0435\x043D\x043E \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432: %d (Steam: %d \x00B7 LAN: %d \x00B7 IP: %d)",
                   (int)g_ui.servers.size(), cSteam, cLan, cSaved);
        g_ui.noteRu = noteBuf;
        swprintf_s(noteBuf, L"Found servers: %d (Steam: %d \x00B7 LAN: %d \x00B7 IP: %d)",
                   (int)g_ui.servers.size(), cSteam, cLan, cSaved);
        g_ui.noteEn = noteBuf;
        g_ui.version++;
        Log("net: refresh complete total=%d (steam=%d lan=%d saved=%d)",
            (int)g_ui.servers.size(), cSteam, cLan, cSaved);
    }
}

void RunMigrSeek();   // below: a migrating client looks for its successor's server (NetThread)

DWORD WINAPI NetThread(LPVOID)
{
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    DWORD lastPing = 0;
    // Steam (Spacewar) from the game's start, not from the first multiplayer request: an orphaned bridge ended first
    KillOrphanBridges(0);
    bool ensureTried = g_cfg.netSteamAppId > 0 && EnsureBridgeStarted();
    bool bridgeBlocked = false;
    while (!g_stop) {
        PumpHostBeacon();
        std::string req;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!g_reqQ.empty()) { req = g_reqQ.front(); g_reqQ.pop(); }
        }
        DWORD now = GetTickCount();
        if (req.empty() && now - lastPing < 1500) {
            bool activeHost = false;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                activeHost = g_hostBeaconActive;
            }
            WaitForSingleObject(g_wakeEv, activeHost ? 25 : 200);
            continue;
        }
        if (req == "MIGR_SEEK") {
            ensureTried = true;
            RunMigrSeek();
            lastPing = GetTickCount();
            continue;
        }
        if (req == "REFRESH_ALL") {
            if (!ensureTried) { ensureTried = true; if (EnsureBridgeStarted()) Sleep(250); }
            RunUnifiedRefresh();
            lastPing = GetTickCount();
            continue;
        }
        bool bridgeUp = false;
        if (bridgeBlocked) {
            // another live game's bridge holds the control port: Steam stays off here (LAN and IP work)
        } else if (!req.empty()) {
            if (!ensureTried) { ensureTried = true; bridgeUp = EnsureBridgeStarted(); if (bridgeUp) Sleep(250); }
            else bridgeUp = EnsureBridgeStarted();
        } else if (ensureTried && g_bridgeProc != nullptr) {
            bridgeUp = EnsureBridgeStarted();
        }
        if (!bridgeUp) {
            if (req.empty()) {
                lastPing = GetTickCount();
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_ui.bridgeOnline) { g_ui.bridgeOnline = false; g_ui.version++; }
            } else {
                std::lock_guard<std::mutex> lk(g_mu);
                g_ui.busy = false;
                g_ui.bridgeOnline = false;
                if (req.rfind("HOST ", 0) == 0 || req.rfind("UPDATE ", 0) == 0) {
                    g_ui.noteRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x0437\x0430\x043F\x0443\x0449\x0435\x043D (LAN UDP 7777)";
                    g_ui.noteEn = L"Server started (LAN UDP 7777)";
                }
                g_ui.version++;
            }
            continue;
        }
        const std::string sendStr = req.empty() ? "PING" : req;
        std::string resp;
        // JoinLobby waits up to 7 s inside the bridge.
        bool ok = SendBridgeCmd(sendStr, resp, req.empty() ? 200 : req == "SELFTEST" ? 15000 :
                                req.rfind("JOIN ", 0) == 0 ? 8500 : 3500);
        if (req.empty()) {
            lastPing = GetTickCount();
            if (ok) ApplyStatusResponse(resp);
            else {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_ui.bridgeOnline) { g_ui.bridgeOnline = false; g_ui.version++; }
            }
            continue;
        }
        if (resp.find("ERR reason=unauthorized") == 0) {
            // Another bridge (not ours: another token) holds the UDP control port. An orphan is ended and ours
            // started again; a live game's bridge (another TWFC on this PC) blocks ours: stop respawning duplicates
            const int ended = KillOrphanBridges(0);
            if (g_bridgeProc) { CloseHandle(g_bridgeProc); g_bridgeProc = nullptr; }
            ensureTried = true;
            bridgeBlocked = !ended;
            if (ended) { g_bridgeLastTry = 0; EnsureBridgeStarted(); }
            Log("net: the control port %d answers with another token: %s", g_cfg.netControlPort,
                ended ? "an orphaned bridge ended, ours started" : "another game's bridge, Steam off here");
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.bridgeOnline = false;
            g_ui.noteRu = L"Steam Bridge \x043D\x0435 \x043E\x0442\x0432\x0435\x0447\x0430\x0435\x0442 (LAN \x0432\x0441\x0451 \x0440\x0430\x0432\x043D\x043E \x0434\x043E\x0441\x0442\x0443\x043F\x0435\x043D)";
            g_ui.noteEn = L"Steam Bridge offline (Direct LAN still works)";
            g_ui.version++;
            Log("net: bridge cmd \"%s\" timed out", req.c_str());
            continue;
        }
        Log("net: bridge \"%s\" -> %.256s", req.c_str(), resp.c_str());
        ApplyStatusResponse(resp);
        if (req.rfind("JOIN ", 0) == 0) {
            std::string addr = ExtractField(resp, "addr");
            char expectedTunnel[64];
            _snprintf_s(expectedTunnel, _TRUNCATE, "127.0.0.1:%d", g_cfg.netTunnelPort);
            if (resp.rfind("OK ", 0) == 0 && addr == expectedTunnel) {
                NetSetTcpDriver(true);
                NetProtectLobbyEntry(25000);
                NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
                std::string joinMode;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    joinMode = g_joinModeTag;
                }
                const bool isDest = !_stricmp(joinMode.c_str(), "DEST");
                InterlockedExchange(&g_clientJoinedBoss, isDest ? 1 : 0);
                if (isDest) GfxQueueDestroyerPreload();
                GfxQueueClientTravel((addr + TeamUrlOption(joinMode) + (isDest ? "?BossMode=1" : "")).c_str());
                Log("net: Steam tunnel ready, queued client travel to %s", addr.c_str());
                std::lock_guard<std::mutex> lk(g_mu);
                g_ui.busy = false;
                g_ui.noteRu = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043A Steam-\x043B\x043E\x0431\x0431\x0438...";
                g_ui.noteEn = L"Connecting to Steam lobby...";
                g_ui.version++;
            } else {
                std::lock_guard<std::mutex> lk(g_mu);
                g_ui.busy = false;
                g_ui.noteRu = L"\x041D\x0435 \x0443\x0434\x0430\x043B\x043E\x0441\x044C \x0432\x043E\x0439\x0442\x0438 \x0432 \x043B\x043E\x0431\x0431\x0438";
                g_ui.noteEn = L"Failed to join Steam lobby";
                g_ui.version++;
            }
        } else if (req.rfind("HOST ", 0) == 0) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            std::string lid = ExtractField(resp, "lobby");
            if (!lid.empty() && lid != "0") {
                g_ui.noteRu = L"Steam-\x043B\x043E\x0431\x0431\x0438 Spacewar \x0441\x043E\x0437\x0434\x0430\x043D\x043E: " + Utf8ToW(lid.c_str());
                g_ui.noteEn = L"Spacewar Steam lobby live: " + Utf8ToW(lid.c_str());
            } else {
                g_ui.noteRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x0437\x0430\x043F\x0443\x0449\x0435\x043D (LAN UDP 7777)";
                g_ui.noteEn = L"Server started (LAN UDP 7777)";
            }
            g_ui.version++;
        } else {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.version++;
        }
    }
    if (g_beaconSock != INVALID_SOCKET) {
        closesocket(g_beaconSock);
        g_beaconSock = INVALID_SOCKET;
    }
    WSACleanup();
    return 0;
}

void SetConnectedServerAddr(const char* rawAddr)
{
    std::string resolved;
    if (rawAddr && *rawAddr) {
        std::string s = TrimStr(rawAddr);
        size_t colon = s.rfind(':');
        std::string host = (colon != std::string::npos) ? s.substr(0, colon) : s;
        in_addr direct = {};
        if (inet_pton(AF_INET, host.c_str(), &direct) == 1) {
            resolved = host;
        } else {
            addrinfo hints = {}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
                char ipStr[32] = "";
                inet_ntop(AF_INET, &((const sockaddr_in*)res->ai_addr)->sin_addr, ipStr, sizeof(ipStr));
                resolved = ipStr;
                freeaddrinfo(res);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_connectedServerIp = resolved;
    }
    if (!resolved.empty()) {
        DWORD until = GetTickCount() + 15000u;
        g_joiningUntil = until ? until : 1u;
    } else {
        g_joiningUntil = 0;
    }
}

struct LanPosePeer {
    sockaddr_in addr = {};
    DWORD lastTick = 0;
    uint64_t boundSenderId = 0;
};

bool ValidateAndSanitizePosePkt(VrNetPosePkt& p)
{
    if (p.magic != kVrPoseMagic || (p.version != 1 && p.version != 2)) return false;
    for (int i = 0; i < 3; ++i) if (!isfinite(p.pawnLoc[i])) return false;
    if (!isfinite(p.bodyYawRad) || !isfinite(p.standEyeM) || !isfinite(p.crouchFrac)) return false;
    auto fixQuat = [](float q[4]) -> bool {
        for (int i = 0; i < 4; ++i) if (!isfinite(q[i])) return false;
        float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        if (n2 < 0.01f || n2 > 4.0f) return false;
        float inv = 1.0f / sqrtf(n2);
        for (int i = 0; i < 4; ++i) q[i] *= inv;
        return true;
    };
    if (!fixQuat(p.headQ) || !fixQuat(p.handQ[0]) || !fixQuat(p.handQ[1])) return false;
    for (int s = 0; s < 2; ++s) {
        for (int i = 0; i < 3; ++i) {
            if (!isfinite(p.handFromHeadM[s][i])) return false;
            p.handFromHeadM[s][i] = std::min(std::max(p.handFromHeadM[s][i], -1.35f), 1.35f);
        }
    }
    p.standEyeM = std::min(std::max(p.standEyeM, 1.35f), 2.00f);
    p.crouchFrac = std::min(std::max(p.crouchFrac, 0.0f), 0.58f);
    p.bodyYawRad = remainderf(p.bodyYawRad, 6.2831853f);
    if (p.version == 1) {
        p.pelvisYawRad = p.bodyYawRad;
        p.chestYawRad = p.bodyYawRad;
        p.version = 2;
    } else {
        if (!isfinite(p.pelvisYawRad) || !isfinite(p.chestYawRad)) return false;
        p.pelvisYawRad = remainderf(p.pelvisYawRad, 6.2831853f);
        p.chestYawRad = remainderf(p.chestYawRad, 6.2831853f);
    }
    p.flags &= 0xFFu;
    return true;
}

bool ValidateAndSanitizePropPkt(VrNetPropPkt& p)
{
    if (p.magic != kVrPropMagic || p.version != 1) return false;
    if (p.state < kVrPropFly || p.state > kVrPropReset || !p.propId) return false;
    for (int i = 0; i < 3; ++i) {
        if (!isfinite(p.home[i]) || !isfinite(p.pos[i]) || !isfinite(p.vel[i])) return false;
        if (fabsf(p.home[i]) > 500000.0f || fabsf(p.pos[i]) > 500000.0f) return false;
        p.vel[i] = std::min(std::max(p.vel[i], -5000.0f), 5000.0f);
    }
    p.flags &= 0x07u;
    return true;
}

bool ValidateAndSanitizeBossPkt(VrNetBossPkt& p)
{
    if (p.magic != kVrBossMagic || p.version != 1) return false;
    if (p.phase > 10) return false;
    auto okF = [](float v) { return isfinite(v) && fabsf(v) <= 1000000.0f; };
    if (!okF(p.bossHp) || !okF(p.bossMaxHp) || !okF(p.bossShield) || !okF(p.bossMaxShield) ||
        !okF(p.fuelCellHp) || !okF(p.fuelCellMaxHp) || !okF(p.timeRemSec) || !okF(p.tankLockRemSec) ||
        !okF(p.turretYawRad) || !okF(p.turretPitchRad) || !okF(p.aimYawRad) || !okF(p.aimPitchRad) ||
        !okF(p.cdLaser) || !okF(p.cdEmPulse) || !okF(p.cdShockwave) || !okF(p.cdTransform) || !okF(p.cdGrab))
        return false;
    for (int i = 0; i < 3; ++i) if (!okF(p.grabPos[i])) return false;
    p.bossName[sizeof(p.bossName) - 1] = 0;
    return true;
}

bool ValidateAndSanitizeBossShotPkt(VrNetBossShotPkt& p)
{
    if (p.magic != kVrBossShotMagic || p.version != 1 || p.kind > 2) return false;
    auto okF = [](float v) { return isfinite(v) && fabsf(v) < 500000.0f; };
    for (int i = 0; i < 3; ++i) {
        if (!okF(p.origin[i]) || !okF(p.target[i])) return false;
    }
    if (!okF(p.speed) || p.speed < 0.0f) return false;
    return true;
}

DWORD WINAPI NetPoseThread(LPVOID)
{
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ps = INVALID_SOCKET;
    bool sockIsHost = false;
    std::unordered_map<uint64_t, LanPosePeer> lanPeers;
    DWORD lastSendTick = 0, lastPruneTick = 0, lastBossSendTick = 0;
    uint16_t txSeq = 0, propTxSeq = 0, bossTxSeq = 0, bossShotTxSeq = 0;
    // host migration: the host's candidates (the players whose game sends the heartbeat), by sender id
    struct MigrPeer { sockaddr_in addr; DWORD lastTick; bool steam; };
    std::unordered_map<uint64_t, MigrPeer> migPeers;
    DWORD lastPlanTick = 0, lastBeatTick = 0;
    uint16_t migSeq = 0;
    bool loggedPoseTx = false, loggedPoseRx = false, loggedPropTx = false, loggedPropRx = false;
    bool loggedBossTx = false, loggedBossRx = false, loggedBossShotTx = false, loggedBossShotRx = false, loggedBeatTx = false, loggedBeatRx = false;

    auto reopenSocket = [&](bool asHost) {
        if (ps != INVALID_SOCKET) { closesocket(ps); ps = INVALID_SOCKET; }
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        a.sin_port = asHost ? htons((uint16_t)g_cfg.netPosePort) : 0;
        if (bind(s, (const sockaddr*)&a, sizeof(a)) != 0) {
            if (asHost) Log("net: pose UDP %d bind failed (err %d), using ephemeral", g_cfg.netPosePort, WSAGetLastError());
            a.sin_port = 0;
            bind(s, (const sockaddr*)&a, sizeof(a));
        } else if (asHost) {
            Log("net: host VR pose sync listening on UDP 0.0.0.0:%d", g_cfg.netPosePort);
        }
        ps = s;
        sockIsHost = asHost;
        migPeers.clear();
        lanPeers.clear();
        lastBeatTick = 0;
    };

    while (!g_stop) {
        bool hostActive = false, bridgeOnline = false;
        std::string role;
        uint64_t steamId = 0;
        uint32_t migToken = 0;
        int migAccess = 0;
        std::string migMode, migMap;
        bool migSteamLobby = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            hostActive = g_hostBeaconActive;
            bridgeOnline = g_ui.bridgeOnline;
            role = g_ui.role;
            steamId = g_ui.steamId;
            migToken = g_migToken;
            migAccess = g_hostAccess;
            migMode = g_hostModeTag;
            migMap = g_hostMapPkg;
            migSteamLobby = (role == "HOST" && g_ui.lobbyId != 0);
        }
        if (ps == INVALID_SOCKET || sockIsHost != hostActive) reopenSocket(hostActive);

        uint64_t myId = steamId;
        {
            static int s_multiClient = -1;
            if (s_multiClient < 0) {
                wchar_t mv[8] = {};
                s_multiClient = (GetEnvironmentVariableW(L"TWFCVR_MULTI", mv, 8) > 0 && mv[0] && mv[0] != L'0') ? 1 : 0;
            }
            if (s_multiClient == 1 && !hostActive) {
                myId ^= ((uint64_t)GetCurrentProcessId() * 0x9E3779B97F4A7C15ULL);
                if (!myId) myId = (uint64_t)GetCurrentProcessId() | 1ULL;
            }
        }
        std::string curSrvIp;
        {
            std::lock_guard<std::mutex> lk(g_poseMu);
            if (!myId) myId = g_myPoseSenderId;
            else g_myPoseSenderId = myId;
            curSrvIp = g_connectedServerIp;
        }
        DWORD now = GetTickCount();

        // Send a channel-2 packet to all known LAN/Direct-IP peers (both pose-sending VR clients and beat-only -flat clients).
        auto sendToLanPeers = [&](const void* data, int len, bool hasSkip, uint64_t skipKey) -> bool {
            bool any = false;
            for (const auto& kv : lanPeers) {
                if (hasSkip && kv.first == skipKey) continue;
                sendto(ps, (const char*)data, len, 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                any = true;
            }
            for (const auto& kv : migPeers) {
                if (kv.second.steam || now - kv.second.lastTick > 10000) continue;
                const uint64_t mk = ((uint64_t)kv.second.addr.sin_addr.s_addr << 16) | (uint64_t)kv.second.addr.sin_port;
                if ((hasSkip && mk == skipKey) || lanPeers.find(mk) != lanPeers.end()) continue;
                sendto(ps, (const char*)data, len, 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                any = true;
            }
            return any;
        };

        auto sendToBridgePose = [&](const void* data, int len) -> bool {
            if (!bridgeOnline || role.empty() || role == "IDLE") return false;
            sockaddr_in bdst = {};
            bdst.sin_family = AF_INET;
            bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
            inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
            sendto(ps, (const char*)data, len, 0, (const sockaddr*)&bdst, sizeof(bdst));
            return true;
        };

        auto dispatchLocalCh2 = [&](const void* data, int len) -> bool {
            bool any = sendToBridgePose(data, len);
            if (hostActive) {
                if (sendToLanPeers(data, len, false, 0)) any = true;
            } else if (!curSrvIp.empty()) {
                in_addr ip = {};
                if (inet_pton(AF_INET, curSrvIp.c_str(), &ip) == 1) {
                    sockaddr_in dst = {};
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
                    dst.sin_addr = ip;
                    sendto(ps, (const char*)data, len, 0, (const sockaddr*)&dst, sizeof(dst));
                    any = true;
                }
            }
            return any;
        };

        auto acceptClientSrc = [&](const sockaddr_in& from, bool fromBridge) -> bool {
            if (hostActive || fromBridge) return true;
            in_addr srvIn = {};
            return !curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) == 1 &&
                   from.sin_addr.s_addr == srvIn.s_addr && ntohs(from.sin_port) == (uint16_t)g_cfg.netPosePort;
        };

        auto registerLanPeer = [&](uint64_t pKey, const sockaddr_in& from, uint64_t senderId, bool checkRate) -> bool {
            auto pit = lanPeers.find(pKey);
            if (pit == lanPeers.end()) {
                if (lanPeers.size() >= 16) return false;
                for (const auto& kv : lanPeers) if (kv.second.boundSenderId == senderId) return false;
                lanPeers.emplace(pKey, LanPosePeer{ from, now, senderId });
                return true;
            }
            if (checkRate && now - pit->second.lastTick < 15) return false;
            if (pit->second.boundSenderId != senderId) return false;
            pit->second.lastTick = now;
            return true;
        };

        if (ps != INVALID_SOCKET) {
            for (int r = 0; r < 48; ++r) {
                char rbuf[512];
                sockaddr_in from = {}; int flen = sizeof(from);
                int got = recvfrom(ps, rbuf, sizeof(rbuf), 0, (sockaddr*)&from, &flen);
                if (got <= 0) break;
                const bool fromBridge = (ntohl(from.sin_addr.s_addr) == INADDR_LOOPBACK &&
                                         ntohs(from.sin_port) == (uint16_t)g_cfg.netBridgePosePort);

                if (got == (int)sizeof(VrNetMigrPkt) && *(const uint32_t*)rbuf == kVrMigrMagic) {
                    VrNetMigrPkt mp = {};
                    memcpy(&mp, rbuf, sizeof(mp));
                    if (mp.version != 1) continue;
                    mp.mode[sizeof(mp.mode) - 1] = 0;
                    mp.map[sizeof(mp.map) - 1] = 0;
                    if (mp.kind == kMigrBeat && hostActive) {
                        // a client's heartbeat: it can take the server over (its game has the hand-over code)
                        if (!mp.senderId || mp.senderId == myId) continue;
                        if (fromBridge && role != "HOST") continue;
                        auto mit = migPeers.find(mp.senderId);
                        if (mit != migPeers.end()) {
                            MigrPeer& pr = mit->second;
                            const bool fresh = now - pr.lastTick < 4000;
                            if (fresh && pr.steam != fromBridge) continue;   // the same id on the other path
                            if (fresh && !fromBridge && (pr.addr.sin_addr.s_addr != from.sin_addr.s_addr ||
                                                         pr.addr.sin_port != from.sin_port)) continue;   // anti-spoof
                            if (now - pr.lastTick < 300) continue;   // rate limit
                            pr.addr = fromBridge ? sockaddr_in{} : from;
                            pr.steam = fromBridge;
                            pr.lastTick = now;
                        } else {
                            if (migPeers.size() >= 32) continue;
                            if (!fromBridge) {
                                bool dupAddr = false;
                                for (const auto& kv : migPeers) {
                                    if (!kv.second.steam && now - kv.second.lastTick < 4000 &&
                                        kv.second.addr.sin_addr.s_addr == from.sin_addr.s_addr &&
                                        kv.second.addr.sin_port == from.sin_port) { dupAddr = true; break; }
                                }
                                if (dupAddr) continue;   // one address, one player
                            }
                            migPeers.emplace(mp.senderId, MigrPeer{ fromBridge ? sockaddr_in{} : from, now, fromBridge });
                            if (!loggedBeatRx) {
                                loggedBeatRx = true;
                                Log("net: migr beat RX (id=%llu, steam=%d, port=%u)",
                                    (unsigned long long)mp.senderId, fromBridge ? 1 : 0, (unsigned)ntohs(from.sin_port));
                            }
                        }
                        if (!fromBridge) {
                            const uint64_t bKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                            registerLanPeer(bKey, from, mp.senderId, false);
                        }
                    } else if (mp.kind == kMigrPlan && !hostActive) {
                        // the host's plan: only from our server (its pose port) or our Steam host via the bridge
                        bool okSrc = false;
                        if (fromBridge) okSrc = (role == "CLIENT");
                        else {
                            in_addr srvIn = {};
                            okSrc = !curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) == 1 &&
                                    from.sin_addr.s_addr == srvIn.s_addr && ntohs(from.sin_port) == (uint16_t)g_cfg.netPosePort;
                        }
                        if (!okSrc || !mp.token) continue;
                        std::lock_guard<std::mutex> lk(g_migMu);
                        if (g_mig.phase == kMigrJoining && mp.token == g_mig.token) {
                            g_mig.phase = kMigrIdle;   // the successor's server sends its plan: we are in
                            MigrSetNote(kMnDone, 8000);
                            Log("net: migration: joined the successor's server (token %u)", mp.token);
                        }
                        // kept only in a match (a client gone to the menu / kicked gets the old host's plans a while)
                        const DWORD inMatch = g_migInMatchTick;
                        if (g_mig.phase == kMigrIdle && (int)(g_mig.ignoreUntil - now) <= 0 && inMatch &&
                            now - inMatch <= 3000) {
                            if (!g_mig.planValid || g_mig.plan.succId != mp.succId || g_mig.plan.flags != mp.flags)
                                Log("net: migration: plan token %u successor %016llx flags %u (%s)", mp.token,
                                    (unsigned long long)mp.succId, mp.flags, fromBridge ? "Steam" : curSrvIp.c_str());
                            g_mig.plan = mp;
                            g_mig.planValid = true;
                            g_mig.planTick = now;
                            g_mig.planSrvIp = fromBridge ? std::string() : curSrvIp;
                        }
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetPropPkt) && *(const uint32_t*)rbuf == kVrPropMagic) {
                    VrNetPropPkt pkt;
                    memcpy(&pkt, rbuf, sizeof(pkt));
                    if (!ValidateAndSanitizePropPkt(pkt) || pkt.senderId == myId) continue;
                    if (!acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, pkt.senderId, false)) continue;
                    memcpy(rbuf, &pkt, sizeof(pkt));

                    {
                        std::lock_guard<std::mutex> lk(g_propMu);
                        bool updated = false;
                        for (auto& ent : g_remoteProps) {
                            if (ent.curr.senderId == pkt.senderId && ent.curr.propId == pkt.propId) {
                                ent.prev = ent.curr;
                                ent.prevTick = ent.currTick;
                                ent.curr = pkt;
                                ent.currTick = now;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated && g_remoteProps.size() < 64) {
                            NetRemoteProp ent;
                            ent.prev = pkt; ent.curr = pkt;
                            ent.prevTick = now; ent.currTick = now;
                            g_remoteProps.push_back(ent);
                        }
                        ++g_propRxCount;
                        InterlockedExchange(&g_remotePropCount, (long)g_remoteProps.size());
                    }
                    if (!loggedPropRx) {
                        loggedPropRx = true;
                        Log("net: prop RX active (%s, sender=%llu id=%08X state=%u)",
                            fromBridge ? "Steam" : "LAN", (unsigned long long)pkt.senderId, pkt.propId, pkt.state);
                    }
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetBossPkt) && *(const uint32_t*)rbuf == kVrBossMagic) {
                    VrNetBossPkt bp = {};
                    memcpy(&bp, rbuf, sizeof(bp));
                    if (!ValidateAndSanitizeBossPkt(bp)) continue;
                    if (!hostActive && acceptClientSrc(from, fromBridge)) {
                        {
                            std::lock_guard<std::mutex> lk(g_bossMu);
                            g_remoteBossPkt = bp;
                            g_remoteBossTick = now;
                            g_remoteBossFresh = true;
                            ++g_bossRxCount;
                        }
                        if (!loggedBossRx) {
                            loggedBossRx = true;
                            Log("net: boss RX active (%s, phase=%u hp=%.0f/%.0f boss='%s')",
                                fromBridge ? "Steam" : "LAN", bp.phase, bp.bossHp, bp.bossMaxHp, bp.bossName);
                        }
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetBossShotPkt) && *(const uint32_t*)rbuf == kVrBossShotMagic) {
                    VrNetBossShotPkt sp = {};
                    memcpy(&sp, rbuf, sizeof(sp));
                    if (!ValidateAndSanitizeBossShotPkt(sp)) continue;
                    if (!hostActive && acceptClientSrc(from, fromBridge)) {
                        {
                            std::lock_guard<std::mutex> lk(g_bossMu);
                            if (g_remoteBossShots.size() >= 32) g_remoteBossShots.erase(g_remoteBossShots.begin());
                            g_remoteBossShots.push_back(sp);
                            ++g_bossShotRxCount;
                        }
                        if (!loggedBossShotRx) {
                            loggedBossShotRx = true;
                            Log("net: boss shot RX active (%s, kind=%u spd=%.0f)",
                                fromBridge ? "Steam" : "LAN", (unsigned)sp.kind, sp.speed);
                        }
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetBossQtePkt) && *(const uint32_t*)rbuf == kVrBossInputMagic) {
                    VrNetBossQtePkt qp = {};
                    memcpy(&qp, rbuf, sizeof(qp));
                    if (qp.version == 1 && qp.kind == 1 && hostActive) {
                        {
                            std::lock_guard<std::mutex> lk(g_bossMu);
                            g_remoteBossQteVictim = qp.victimHash;
                            g_remoteBossQtePending = true;
                        }
                        Log("net: boss QTE escape RX (%s, victim=%08X)", fromBridge ? "Steam" : "LAN", qp.victimHash);
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetSdkSyncPkt) && *(const uint32_t*)rbuf == kVrSdkSyncMagic) {
                    VrNetSdkSyncPkt sp = {};
                    memcpy(&sp, rbuf, sizeof(sp));
                    if (sp.version == 1 && sp.senderId != myId) {
                        if (hostActive && !fromBridge && sp.senderId != 0) {
                            const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                            registerLanPeer(pKey, from, sp.senderId, false);
                        }
                        const bool fromSrv = !hostActive && acceptClientSrc(from, fromBridge) && ((sp.flags & kVrSdkFromHost) != 0);
                        sp.mapId[47] = 0; sp.modeId[47] = 0; sp.charId[47] = 0;
                        SdkOnRemoteNetSync(sp.senderId, fromSrv, sp.mapId, sp.modeId, sp.charId,
                                           sp.gravityScale, sp.speedScale, sp.damageScale, sp.healthScale,
                                           sp.primaryRgb, sp.secondaryRgb, sp.energonRgb, sp.charScale, sp.pawnLoc);
                    }
                    continue;
                }

                if (got != (int)sizeof(VrNetPosePkt) && got != (int)kVrPosePktV1Size) continue;
                const bool loopOk = (g_allowLoopbackUntil && (int)(g_allowLoopbackUntil - now) > 0);

                VrNetPosePkt pkt = {};
                memcpy(&pkt, rbuf, got);
                if (!ValidateAndSanitizePosePkt(pkt)) continue;
                if (pkt.senderId == myId && !loopOk) continue;

                if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                if (hostActive && !fromBridge && !(loopOk && pkt.senderId == myId)) {
                    if (!registerLanPeer(pKey, from, pkt.senderId, true)) continue;
                }
                if (got == (int)sizeof(VrNetPosePkt)) memcpy(rbuf, &pkt, sizeof(pkt));

                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    auto it = g_remotePoses.find(pkt.senderId);
                    if (it == g_remotePoses.end() && g_remotePoses.size() >= 16) continue;
                    auto& ent = g_remotePoses[pkt.senderId];
                    if (ent.currTick == 0) {
                        ent.prev = pkt;
                        ent.prevTick = now;
                    } else {
                        ent.prev = ent.curr;
                        ent.prevTick = ent.currTick;
                    }
                    ent.curr = pkt;
                    ent.currTick = now;
                    ++g_poseRxCount;
                    InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
                }
                if (!loggedPoseRx && !loopOk) {
                    loggedPoseRx = true;
                    Log("net: pose RX active (%s, sender=%llu flags=0x%02X crouch=%.2f)",
                        fromBridge ? "Steam" : "LAN", (unsigned long long)pkt.senderId, pkt.flags, pkt.crouchFrac);
                }

                if (loopOk) {
                    static DWORD lastLoopLog = 0;
                    if (now - lastLoopLog > 400) {
                        lastLoopLog = now;
                        Log("net: iktest loopback RX ok (seq=%u, standEyeM=%.2f, crouch=%.2f)",
                            pkt.seq, pkt.standEyeM, pkt.crouchFrac);
                    }
                }

                if (hostActive && !(loopOk && pkt.senderId == myId)) {
                    sendToLanPeers(rbuf, got, !fromBridge, pKey);
                    if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                }
            }

            if (now - lastSendTick >= 16) {
                lastSendTick = now;
                VrNetPosePkt sendPkt;
                bool doSend = false;
                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    if (g_localPoseFresh && (now - g_localPoseTick) < 250) {
                        sendPkt = g_localPose;
                        doSend = true;
                    }
                }
                if (doSend) {
                    sendPkt.magic = kVrPoseMagic;
                    sendPkt.version = 2;
                    sendPkt.seq = ++txSeq;
                    sendPkt.senderId = myId;
                    if (dispatchLocalCh2(&sendPkt, sizeof(sendPkt))) {
                        {
                            std::lock_guard<std::mutex> lk(g_poseMu);
                            ++g_poseTxCount;
                        }
                        if (!loggedPoseTx) {
                            loggedPoseTx = true;
                            Log("net: pose TX active (sender=%llu flags=0x%02X)", (unsigned long long)myId, sendPkt.flags);
                        }
                    }
                }
            }

            // Outbound pulled/thrown prop state packets (urgent immediate/repeat for throw/settle/reset, 16 ms throttle for motion)
            {
                std::vector<VrNetPropPkt> toSend;
                {
                    std::lock_guard<std::mutex> lk(g_propMu);
                    for (auto it = g_localProps.begin(); it != g_localProps.end(); ) {
                        LocalPropOut& o = it->second;
                        bool want = (o.urgentRepeats > 0 && (o.lastSendTick == 0 || now - o.lastSendTick >= 40)) ||
                                    (o.dirty && (o.lastSendTick == 0 || now - o.lastSendTick >= 16));
                        if (want) {
                            o.pkt.magic = kVrPropMagic;
                            o.pkt.version = 1;
                            o.pkt.seq = ++propTxSeq;
                            o.pkt.senderId = myId;
                            toSend.push_back(o.pkt);
                            o.lastSendTick = now;
                            o.dirty = false;
                            if (o.urgentRepeats > 0) --o.urgentRepeats;
                        }
                        if (o.urgentRepeats == 0 && !o.dirty && o.pkt.state == kVrPropReset && now - o.lastSendTick > 1000) {
                            it = g_localProps.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                for (const VrNetPropPkt& pkt : toSend) {
                    if (dispatchLocalCh2(&pkt, sizeof(pkt))) {
                        {
                            std::lock_guard<std::mutex> lk(g_propMu);
                            ++g_propTxCount;
                        }
                        if (!loggedPropTx) {
                            loggedPropTx = true;
                            Log("net: prop TX active (sender=%llu id=%08X state=%u)",
                                (unsigned long long)myId, pkt.propId, pkt.state);
                        }
                    }
                }
            }

            // Outbound Destroyer Boss Mode state packets (host -> all clients, ~20 Hz or immediate on dirty state change)
            if (hostActive) {
                VrNetBossPkt bp = {};
                bool sendBoss = false;
                {
                    std::lock_guard<std::mutex> lk(g_bossMu);
                    if (g_localBossFresh && (now - g_localBossTick) < 2000 &&
                        (g_localBossDirty || now - lastBossSendTick >= 50)) {
                        bp = g_localBossPkt;
                        g_localBossDirty = false;
                        sendBoss = true;
                    }
                }
                if (sendBoss) {
                    lastBossSendTick = now;
                    bp.magic = kVrBossMagic;
                    bp.version = 1;
                    bp.seq = ++bossTxSeq;
                    bp.senderId = myId;
                    if (dispatchLocalCh2(&bp, sizeof(bp))) {
                        {
                            std::lock_guard<std::mutex> lk(g_bossMu);
                            ++g_bossTxCount;
                        }
                        if (!loggedBossTx) {
                            loggedBossTx = true;
                            Log("net: boss TX active (sender=%llu phase=%u hp=%.0f/%.0f boss='%s')",
                                (unsigned long long)myId, bp.phase, bp.bossHp, bp.bossMaxHp, bp.bossName);
                        }
                    }
                }
                std::vector<VrNetBossShotPkt> shotsOut;
                {
                    std::lock_guard<std::mutex> lk(g_bossMu);
                    if (!g_localBossShots.empty()) shotsOut.swap(g_localBossShots);
                }
                for (VrNetBossShotPkt& sp : shotsOut) {
                    sp.magic = kVrBossShotMagic;
                    sp.version = 1;
                    sp.seq = ++bossShotTxSeq;
                    sp.senderId = myId;
                    if (dispatchLocalCh2(&sp, sizeof(sp))) {
                        {
                            std::lock_guard<std::mutex> lk(g_bossMu);
                            ++g_bossShotTxCount;
                        }
                        if (!loggedBossShotTx) {
                            loggedBossShotTx = true;
                            Log("net: boss shot TX active (kind=%u spd=%.0f)", (unsigned)sp.kind, sp.speed);
                        }
                    }
                }
            } else {
                uint32_t qteVictim = 0;
                bool sendQte = false;
                {
                    std::lock_guard<std::mutex> lk(g_bossMu);
                    if (g_localBossQteSendRem > 0) {
                        --g_localBossQteSendRem;
                        qteVictim = g_localBossQteVictim;
                        sendQte = true;
                    }
                }
                if (sendQte) {
                    VrNetBossQtePkt qp = {};
                    qp.magic = kVrBossInputMagic;
                    qp.version = 1;
                    qp.kind = 1;
                    qp.seq = ++bossShotTxSeq;
                    qp.senderId = myId;
                    qp.victimHash = qteVictim;
                    dispatchLocalCh2(&qp, sizeof(qp));
                }
            }
        }

        // Periodic SDK match & custom character state broadcast (every 350ms while active in match)
        {
            static DWORD lastSdkTxTick = 0;
            static uint16_t sdkTxSeq = 0;
            if (ps != INVALID_SOCKET && (hostActive || !curSrvIp.empty() || (!role.empty() && role != "IDLE")) &&
                now - lastSdkTxTick >= 350u) {
                lastSdkTxTick = now;
                VrNetSdkSyncPkt sp = {};
                sp.magic = kVrSdkSyncMagic;
                sp.version = 1;
                sp.flags = hostActive ? kVrSdkFromHost : 0;
                sp.seq = ++sdkTxSeq;
                sp.senderId = myId;
                SdkFillLocalNetSync(sp.mapId, sp.modeId, sp.charId,
                                    sp.gravityScale, sp.speedScale, sp.damageScale, sp.healthScale,
                                    sp.primaryRgb, sp.secondaryRgb, sp.energonRgb, sp.charScale, sp.pawnLoc);
                dispatchLocalCh2(&sp, sizeof(sp));
            }
        }

        // Host migration: the host's plan to its clients, a client's heartbeat to its host
        if (ps != INVALID_SOCKET) {
            const long leaveFlag = g_migLeaveFlag;
            const bool leaving = leaveFlag && g_migLeaveSent < 3;
            sockaddr_in bdst = {};
            bdst.sin_family = AF_INET;
            bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
            inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
            if (hostActive && migToken && now - lastPlanTick >= (leaving ? 40u : 1000u)) {
                lastPlanTick = now;
                // the successor: kept while its heartbeat goes on, else a random one of the live candidates
                uint64_t succ = 0;
                {
                    std::lock_guard<std::mutex> lk(g_migMu);
                    succ = g_mig.succId;
                }
                auto sit = migPeers.find(succ);
                if (succ && (sit == migPeers.end() || now - sit->second.lastTick > 4000)) succ = 0;
                if (!succ) {
                    std::vector<uint64_t> cands;
                    for (const auto& kv : migPeers) if (now - kv.second.lastTick <= 4000) cands.push_back(kv.first);
                    if (!cands.empty()) {
                        succ = cands[MigrRandom() % cands.size()];
                        Log("net: migration: successor %016llx (%s, of %d)", (unsigned long long)succ,
                            migPeers[succ].steam ? "Steam" : "LAN", (int)cands.size());
                    }
                    std::lock_guard<std::mutex> lk(g_migMu);
                    g_mig.succId = succ;
                }
                const NetHostOptions o = HostOptions();
                VrNetMigrPkt mp = {};
                mp.magic = kVrMigrMagic;
                mp.version = 1;
                mp.kind = kMigrPlan;
                mp.flags = (uint8_t)((leaving ? leaveFlag : 0) | (migSteamLobby ? kMigrSteam : 0));
                mp.access = (uint8_t)std::min(std::max(migAccess, 0), 2);
                mp.senderId = myId;
                mp.token = migToken;
                mp.succId = succ;
                auto sp = migPeers.find(succ);
                mp.succIp = (succ && sp != migPeers.end() && !sp->second.steam) ? sp->second.addr.sin_addr.s_addr : 0;
                mp.maxPlayers = (int16_t)o.maxPlayers;
                mp.timeLimit = (int16_t)o.timeLimit;
                mp.pointsToWin = (int16_t)std::min(o.pointsToWin, 32000);
                mp.seq = ++migSeq;
                strncpy_s(mp.mode, migMode.c_str(), _TRUNCATE);
                strncpy_s(mp.map, migMap.c_str(), _TRUNCATE);
                for (const auto& kv : migPeers) {
                    if (kv.second.steam || now - kv.second.lastTick > 10000) continue;
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                }
                if (bridgeOnline && role == "HOST")
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&bdst, sizeof(bdst));
                if (leaving) InterlockedIncrement(&g_migLeaveSent);
            }
            const bool joiningNow = (g_joiningUntil && (int)(g_joiningUntil - now) > 0);
            const bool inMatchNow = (g_migInMatchTick && now - g_migInMatchTick < 3000u);
            if (!hostActive && (inMatchNow || joiningNow) &&
                (lastBeatTick == 0 || now - lastBeatTick >= (joiningNow ? 350u : 1000u))) {
                lastBeatTick = now;
                VrNetMigrPkt mp = {};
                mp.magic = kVrMigrMagic;
                mp.version = 1;
                mp.kind = kMigrBeat;
                mp.senderId = myId;
                mp.seq = ++migSeq;
                in_addr ip = {};
                if (!curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &ip) == 1) {
                    sockaddr_in dst = {};
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
                    dst.sin_addr = ip;
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&dst, sizeof(dst));
                    if (!loggedBeatTx) {
                        loggedBeatTx = true;
                        Log("net: migr beat TX -> %s:%d (id=%llu)",
                            curSrvIp.c_str(), g_cfg.netPosePort, (unsigned long long)myId);
                    }
                }
                if (bridgeOnline && role == "CLIENT")
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&bdst, sizeof(bdst));
            }
        }

        if (now - lastPruneTick >= 500) {
            lastPruneTick = now;
            for (auto it = migPeers.begin(); it != migPeers.end();) {
                if (now - it->second.lastTick > 10000) it = migPeers.erase(it);
                else ++it;
            }
            for (auto it = lanPeers.begin(); it != lanPeers.end();) {
                if (now - it->second.lastTick > 10000) it = lanPeers.erase(it);
                else ++it;
            }
            {
                std::lock_guard<std::mutex> lk(g_poseMu);
                for (auto it = g_remotePoses.begin(); it != g_remotePoses.end();) {
                    if (now - it->second.currTick > 2500) it = g_remotePoses.erase(it);
                    else ++it;
                }
                InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
            }
            {
                std::lock_guard<std::mutex> lk(g_propMu);
                for (auto it = g_remoteProps.begin(); it != g_remoteProps.end();) {
                    const uint32_t age = now - it->currTick;
                    const bool drop = (it->curr.state == kVrPropReset && age > 4000) ||
                                      (it->curr.state != kVrPropSettled && it->curr.state != kVrPropReset && age > 5000) ||
                                      (age > 120000);
                    if (drop) it = g_remoteProps.erase(it);
                    else ++it;
                }
                InterlockedExchange(&g_remotePropCount, (long)g_remoteProps.size());
            }
        }
        Sleep((hostActive || !curSrvIp.empty() || bridgeOnline) ? 4 : 15);
    }

    if (ps != INVALID_SOCKET) closesocket(ps);
    WSACleanup();
    return 0;
}

}  // namespace

void NetMarkVoluntaryLeave(uint32_t durationMs)
{
    DWORD until = GetTickCount() + (durationMs ? durationMs : 5000u);
    if (!until) until = 1;
    g_voluntaryLeaveUntil = until;
}

void NetProtectLobbyEntry(uint32_t durationMs)
{
    DWORD until = GetTickCount() + durationMs;
    g_lobbyEntryUntil = until ? until : 1;
}

bool NetTcpDriverEnabled() { return g_tcpPatched; }

// Redirects Demonware's startup bdNet UDP socket from URL.Port (7777) to Demonware's default 3074 so UDP 7777
// stays free for IpDrv.TcpNetDriver when hosting (must run before OnlineSubsystemDemonware initializes at boot).
static void PatchDemonwarePort(bool useAltPort)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return;
    uint8_t* p = base + kRvaDwPortLoad;
    static const uint8_t kOrig[5] = { 0x66, 0x8B, 0x44, 0x24, 0x1C }; // mov ax, word ptr [esp+1Ch]
    static const uint8_t kAlt[5]  = { 0x66, 0xB8, 0x02, 0x0C, 0x90 }; // mov ax, 3074; nop
    const uint8_t* want = useAltPort ? kAlt : kOrig;
    const uint8_t* other = useAltPort ? kOrig : kAlt;
    if (!memcmp(p, want, 5)) return;
    if (memcmp(p, other, 5)) {
        Log("net: Demonware port patch skipped (unexpected bytes %02X %02X %02X %02X %02X at RVA +0x%X)",
            p[0], p[1], p[2], p[3], p[4], kRvaDwPortLoad);
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(p, want, 5);
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    Log("net: Demonware bdNet port %s",
        useAltPort ? "redirected 7777 -> 3074 (frees UDP 7777 for TcpNetDriver)" : "restored to URL.Port");
}

void NetEarlyPatches()
{
    if (g_cfg.netUseTcpDriver) PatchDemonwarePort(true);
}

bool NetSetTcpDriver(bool enable)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return false;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) {
        Log("net: unknown TWFC.exe timestamp %u - TcpNetDriver patch skipped", nt->FileHeader.TimeDateStamp);
        return false;
    }
    uint8_t* p1 = base + kRvaPushListen;
    uint8_t* p2 = base + kRvaPushPending;
    uint8_t* p3 = base + kRvaPushNamed;
    uint8_t* pCharLoad = base + kRvaCharLoadJne;
    uint32_t origVa = (uint32_t)(uintptr_t)(base + kRvaOrigNetDevStr);
    uint32_t tcpVa  = (uint32_t)(uintptr_t)kTcpNetDriverW;
    uint32_t wantVa = enable ? tcpVa : origVa;
    uint8_t  wantCharJmp = enable ? 0xEBu : 0x75u;

    if (p1[-1] != 0x68 || p2[-1] != 0x68 || p3[-1] != 0x68) {
        Log("net: unexpected opcode before NetworkDevice push (%02X, %02X, %02X)", p1[-1], p2[-1], p3[-1]);
        return false;
    }
    uint32_t cur1 = *(uint32_t*)p1, cur2 = *(uint32_t*)p2, cur3 = *(uint32_t*)p3;
    if ((cur1 != origVa && cur1 != tcpVa) || (cur2 != origVa && cur2 != tcpVa) || (cur3 != origVa && cur3 != tcpVa)) {
        Log("net: unexpected NetworkDevice operands %08X / %08X / %08X (expected %08X)", cur1, cur2, cur3, origVa);
        return false;
    }
    if (pCharLoad[1] != 0x05 || (pCharLoad[0] != 0x75 && pCharLoad[0] != 0xEB)) {
        Log("net: unexpected CharLoad bytes %02X %02X at RVA 0x%X", pCharLoad[0], pCharLoad[1], kRvaCharLoadJne);
        return false;
    }
    if (cur1 == wantVa && cur2 == wantVa && cur3 == wantVa && pCharLoad[0] == wantCharJmp) {
        g_tcpPatched = enable;
        return true;
    }
    for (uint8_t* p : { p1, p2, p3 }) {
        DWORD old = 0;
        if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
        *(uint32_t*)p = wantVa;
        VirtualProtect(p, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 4);
    }
    {
        DWORD old = 0;
        if (!VirtualProtect(pCharLoad, 2, PAGE_EXECUTE_READWRITE, &old)) return false;
        pCharLoad[0] = wantCharJmp;
        VirtualProtect(pCharLoad, 2, old, &old);
        FlushInstructionCache(GetCurrentProcess(), pCharLoad, 2);
    }
    g_tcpPatched = enable;
    PatchDemonwarePort(enable);
    if (enable) EngineDisableNetDownloads();
    Log("net: NetworkDevice switched to %s (Listen+Pending+Named+CharLoad patched)",
        enable ? "IpDrv.TcpNetDriver (UDP 7777)" : "engine-ini Demonware");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.tcpDriver = enable;
        g_ui.version++;
    }
    return true;
}

void NetStart()
{
    EnsureMapLists();
    InstallDisconnectHook();
    NativeUiStart();
    if (g_cfg.netUseTcpDriver) NetSetTcpDriver(true);
    g_hostInstanceId = GetCurrentProcessId() ^ GetTickCount();
    if (!g_hostInstanceId) g_hostInstanceId = 1;
    {
        uint64_t rnd = ((uint64_t)GetCurrentProcessId() << 32) ^ (uint64_t)GetTickCount();
        LARGE_INTEGER qp = {};
        QueryPerformanceCounter(&qp);
        rnd ^= (uint64_t)qp.QuadPart;
        HMODULE adv = LoadLibraryW(L"advapi32.dll");
        if (adv) {
            typedef BOOLEAN(WINAPI* RtlGenRandFn)(PVOID, ULONG);
            auto gen = (RtlGenRandFn)GetProcAddress(adv, "SystemFunction036");
            if (gen) gen(&rnd, sizeof(rnd));
            FreeLibrary(adv);
        }
        char tbuf[32];
        _snprintf_s(tbuf, _TRUNCATE, "%016llx", (unsigned long long)rnd);
        g_bridgeToken = tbuf;
    }
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_myPoseSenderId = ((uint64_t)GetCurrentProcessId() << 32) | (uint64_t)(GetTickCount() ^ 0xA519B3C7u);
        if (!g_myPoseSenderId) g_myPoseSenderId = 1;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.appId = (uint32_t)g_cfg.netSteamAppId;
        g_ui.tcpDriver = g_tcpPatched;
        g_ui.role = "IDLE";
    }
    if (!g_wakeEv) g_wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_thread) g_thread = CreateThread(nullptr, 0, NetThread, nullptr, 0, nullptr);
    if (!g_poseThread) g_poseThread = CreateThread(nullptr, 0, NetPoseThread, nullptr, 0, nullptr);
}

void NetShutdown()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
    }
    SetConnectedServerAddr("");
    g_stop = true;
    if (g_wakeEv) SetEvent(g_wakeEv);
    if (g_bridgeProc) {
        std::string resp;
        SendBridgeCmd("QUIT", resp, 150);
        if (WaitForSingleObject(g_bridgeProc, 600) == WAIT_TIMEOUT) TerminateProcess(g_bridgeProc, 0);
        CloseHandle(g_bridgeProc);
        g_bridgeProc = nullptr;
    }
    if (g_thread) { WaitForSingleObject(g_thread, 800); CloseHandle(g_thread); g_thread = nullptr; }
    if (g_poseThread) { WaitForSingleObject(g_poseThread, 800); CloseHandle(g_poseThread); g_poseThread = nullptr; }
    if (g_wakeEv) { CloseHandle(g_wakeEv); g_wakeEv = nullptr; }
}

NetUiState NetGetUiState()
{
    int gm = LiveGameNetMode();
    std::lock_guard<std::mutex> lk(g_mu);
    NetUiState st = g_ui;
    st.tcpDriver = g_tcpPatched;
    st.gameNetMode = gm;
    return st;
}

uint32_t NetUiVersion()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_ui.version;
}

void NetUiStepMode(int dir)
{
    const int n = std::max(1, ModeCount());
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.selMode = (g_ui.selMode + n + (dir >= 0 ? 1 : -1)) % n;
    g_ui.selMap = 0;
    g_ui.version++;
}

void NetUiStepMap(int dir)
{
    std::lock_guard<std::mutex> lk(g_mu);
    int cnt = 0;
    MapListForMode(g_ui.selMode, cnt);
    if (cnt > 0) g_ui.selMap = (g_ui.selMap + cnt + (dir >= 0 ? 1 : -1)) % cnt;
    g_ui.version++;
}

// the native menus' host settings: a mode by its settings tag (the listen one: "SV" = Escalation co-op)
int NetUiModeByTag(const char* tag)
{
    if (!tag || !*tag) return -1;
    const int n = ModeCount();
    for (int i = 0; i < n; ++i)
        if (ModeAt(i).listen && !_stricmp(ModeAt(i).tag, tag)) return i;
    return -1;
}

int NetUiMapCount(int modeIdx)
{
    int cnt = 0;
    MapListForMode(modeIdx, cnt);
    return cnt;
}

// mode (its map kept when it stays the same, else the first) and map (< 0: unchanged)
void NetUiSelect(int modeIdx, int mapIdx)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (modeIdx < 0 || modeIdx >= ModeCount()) return;
    if (g_ui.selMode != modeIdx) { g_ui.selMode = modeIdx; g_ui.selMap = 0; }
    if (mapIdx >= 0) {
        int cnt = 0;
        MapListForMode(modeIdx, cnt);
        g_ui.selMap = cnt > 0 ? std::min(mapIdx, cnt - 1) : 0;
    }
    g_ui.version++;
}

void NetUiStepLobby(int dir)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_ui.lobbies.empty()) { g_ui.selLobby = 0; return; }
    int n = (int)g_ui.lobbies.size();
    g_ui.selLobby = (g_ui.selLobby + n + (dir >= 0 ? 1 : -1)) % n;
    g_ui.version++;
}

void NetUiHost()
{
    int mode = 0, map = 0;
    {
        int sm = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            sm = std::max(0, std::min(g_ui.selMode, ModeCount() - 1));
        }
        if (ModeAt(sm).listen && InListenMpMap()) {
            Log("net: Host while already hosting a listen match - applying new mode/map in place");
            NetUiUpdateServer();
            return;
        }
    }
    NetClearRemoteProps();
    MigrForget();   // a client's old plan is void once it hosts
    std::string url;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        mode = std::max(0, std::min(g_ui.selMode, ModeCount() - 1));
        map = g_ui.selMap;
        url = BuildTravelUrl(mode, map);
        g_ui.busy = true;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0441\x043A \x043A\x0430\x0440\x0442\x044B...";
        g_ui.noteEn = L"Launching map...";
        g_ui.version++;
    }
    const ModeDef& md = ModeAt(mode);
    int cnt = 0;
    const MapDef* maps = MapListForMode(mode, cnt);
    int mi = std::max(0, std::min(map, cnt - 1));
    SdkCustomMode smd;
    const bool hasCustomMode = md.isCustom && SdkFindMode(md.tag, smd);
    const std::string chosenMapId = (hasCustomMode && !smd.forcedMapId.empty()) ? smd.forcedMapId : maps[mi].pkg;
    SdkSetActiveMapAndMode(SdkHasMap(chosenMapId) ? chosenMapId : "", md.isCustom ? md.tag : "");
    if (md.listen) {
        NetSetTcpDriver(true);
        g_voluntaryLeaveUntil = 0;
        NetProtectLobbyEntry(25000);
        SetConnectedServerAddr("");
    }
    Log("net: hosting \"%s\"", url.c_str());
    if (md.group == kMapBoss) GfxQueueDestroyerPreload();
    GfxQueueClientTravel(url.c_str());
    if (md.listen) {
        const NetHostOptions o = HostOptions();
        const int maxP = EffectiveMaxPlayers(mode, o);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            // the server's hand-over token: a successor keeps the old server's, a running server keeps its own
            if (g_migAdoptToken) g_migToken = g_migAdoptToken;
            else if (!g_hostBeaconActive || !g_migToken) g_migToken = MigrNewToken();
            g_migAdoptToken = 0;
            g_migReady = false;
            g_migTaggedLobby = 0;
            g_hostBeaconActive = true;
            g_hostModeTag = md.tag;
            g_hostMapPkg = maps[mi].pkg;
            g_hostMaxPlayers = maxP;
            g_hostAccess = o.access;
            g_hostTravelUrl = url;
            g_hostPlayers = 0;
            if (o.access >= 1) {   // no Steam lobby: the bridge gets no HOST (and its answer won't clear busy)
                g_ui.busy = false;
                g_ui.noteRu = o.access >= 2 ? L"\u0421\u0435\u0440\u0432\u0435\u0440 \u0437\u0430\u043F\u0443\u0449\u0435\u043D: \u0442\u043E\u043B\u044C\u043A\u043E \u043F\u043E IP"
                                            : L"\u0421\u0435\u0440\u0432\u0435\u0440 \u0437\u0430\u043F\u0443\u0449\u0435\u043D: LAN \u0438 IP, \u0431\u0435\u0437 Steam";
                g_ui.noteEn = o.access >= 2 ? L"Server started: IP only" : L"Server started: LAN and IP, no Steam";
                g_ui.version++;
            }
        }
        Log("net: host settings: max players %d, access %d, time limit %d, points %d", maxP, o.access, o.timeLimit,
            o.pointsToWin);
        if (o.access < 1) {
            char cmd[192];
            _snprintf_s(cmd, _TRUNCATE, "HOST %s %s %d", md.tag, maps[mi].pkg, maxP);
            QueueBridgeReq(cmd);
        }
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_migToken = 0;
        g_migAdoptToken = 0;
        g_migReady = false;
        g_ui.busy = false;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0449\x0435\x043D\x0430 \x0441\x043E\x043B\x043E-\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F";
        g_ui.noteEn = L"Solo Escalation started";
        g_ui.version++;
    }
}

bool NetIsHostingServer()
{
    std::lock_guard<std::mutex> lk(g_mu);
    // The local party menu also runs a listen world, even for a player browsing other servers.
    return g_hostBeaconActive || g_ui.role == "HOST";
}

std::string NetGetCurrentHostUrl()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_hostTravelUrl;
}

void NetUiUpdateServer()
{
    int mode = 0, map = 0;
    bool inListenWorld = InListenMpMap();
    bool hasLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        mode = std::max(0, std::min(g_ui.selMode, ModeCount() - 1));
        map = g_ui.selMap;
        hasLobby = (g_ui.role == "HOST" && g_ui.lobbyId != 0);
    }
    if (!ModeAt(mode).listen) {
        NetUiHost();
        return;
    }
    const ModeDef& md = ModeAt(mode);
    int cnt = 0;
    const MapDef* maps = MapListForMode(mode, cnt);
    int mi = std::max(0, std::min(map, cnt - 1));
    SdkCustomMode smd;
    const bool hasCustomMode = md.isCustom && SdkFindMode(md.tag, smd);
    const std::string chosenMapId = (hasCustomMode && !smd.forcedMapId.empty()) ? smd.forcedMapId : maps[mi].pkg;
    SdkSetActiveMapAndMode(SdkHasMap(chosenMapId) ? chosenMapId : "", md.isCustom ? md.tag : "");
    std::string url = BuildTravelUrl(mode, map);
    NetSetTcpDriver(true);
    SetConnectedServerAddr("");
    const NetHostOptions o = HostOptions();
    const int maxP = EffectiveMaxPlayers(mode, o);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_migToken) { g_migToken = MigrNewToken(); g_migReady = false; g_migTaggedLobby = 0; }
        g_hostBeaconActive = true;
        g_hostModeTag = md.tag;
        g_hostMapPkg = maps[mi].pkg;
        g_hostMaxPlayers = maxP;
        g_hostAccess = o.access;
        g_hostTravelUrl = url;
        g_ui.busy = o.access < 1;
        g_ui.noteRu = L"\x041E\x0431\x043D\x043E\x0432\x043B\x0435\x043D\x0438\x0435 \x0441\x0435\x0440\x0432\x0435\x0440\x0430: " +
                      std::wstring(md.ru) + L" \x00B7 " + maps[mi].ru;
        g_ui.noteEn = L"Updating server: " + std::wstring(md.en) + L" \x00B7 " + maps[mi].en;
        g_ui.version++;
    }
    Log("net: host settings: max players %d, access %d, time limit %d, points %d", maxP, o.access, o.timeLimit,
        o.pointsToWin);
    if (o.access < 1) {
        char cmd[192];
        _snprintf_s(cmd, _TRUNCATE, "%s %s %s %d", hasLobby ? "UPDATE" : "HOST", md.tag, maps[mi].pkg, maxP);
        QueueBridgeReq(cmd);
    } else if (hasLobby) {
        Log("net: access %d: the Steam lobby is left (LAN / IP only)", o.access);
        QueueBridgeReq("LEAVE");
    }
    g_voluntaryLeaveUntil = 0;
    NetProtectLobbyEntry(15000);
    if (md.group == kMapBoss) GfxQueueDestroyerPreload();
    if (inListenWorld) {
        Log("net: ServerTravel \"%s\" (in-place %s)", url.c_str(), hasLobby ? "UPDATE" : "HOST");
        GfxQueueServerTravel(url.c_str());
    } else {
        Log("net: hosting update ClientTravel \"%s\"", url.c_str());
        GfxQueueClientTravel(url.c_str());
    }
}

void NetUiRefreshServers()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.busy = true;
        g_ui.noteRu = L"\x041F\x043E\x0438\x0441\x043A \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432 (Steam / LAN / IP)...";
        g_ui.noteEn = L"Scanning servers (Steam / LAN / IP)...";
        g_ui.version++;
    }
    QueueBridgeReq("REFRESH_ALL");
}

void NetUiRefreshLobbies() { NetUiRefreshServers(); }

void NetUiSetServerFilter(int filter)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.serverFilter = std::max(0, std::min(filter, 3));
    g_ui.version++;
}

// Never under g_mu: NetSetTcpDriver and QueueBridgeReq take it themselves (std::mutex isn't recursive - a second
// lock throws std::system_error, which crashed the game on every join from the server list).
static bool ConnectServerEntry(const NetServerEntry& srv)
{
    if (!srv.map.empty() && srv.map != "?" && !MapPackageExists(srv.map.c_str())) {
        std::wstring wPkg = Utf8ToW(srv.map.c_str());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.noteRu = L"\x041D\x0435\x0442 \x043A\x0430\x0440\x0442\x044B: " + wPkg + L".xxx (\x043D\x0435\x0442 \x0432 TransGame\\CookedPC)";
            g_ui.noteEn = L"Missing map: " + wPkg + L".xxx (not in TransGame\\CookedPC)";
            g_ui.version++;
        }
        Log("net: blocked join to %s - missing map file %s.xxx", srv.id.c_str(), srv.map.c_str());
        return false;
    }
    NetClearRemoteProps();
    {
        SdkCustomMode smd;
        const std::string mapId = SdkHasMap(srv.map) ? srv.map : "";
        const std::string modeId = SdkFindMode(srv.mode, smd) ? smd.tag : "";
        SdkSetActiveMapAndMode(mapId, modeId);
    }
    if (srv.source == kSrvSteam) {
        const uint64_t lid = srv.lobbyId;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (srv.isLocalSelf) {
                g_ui.noteRu = L"\x0412\x044B \x0443\x0436\x0435 \x0445\x043E\x0441\x0442 \x044D\x0442\x043E\x0433\x043E Steam-\x043B\x043E\x0431\x0431\x0438";
                g_ui.noteEn = L"You are already hosting this Steam lobby";
                g_ui.version++;
                return false;
            }
            g_ui.busy = true;
            g_ui.noteRu = L"\x0412\x0445\x043E\x0434 \x0432 Steam-\x043B\x043E\x0431\x0431\x0438: " + Utf8ToW(srv.name.c_str());
            g_ui.noteEn = L"Joining Steam lobby: " + Utf8ToW(srv.name.c_str());
            g_ui.version++;
            g_joinModeTag = srv.mode;
        }
        NetSetTcpDriver(true);
        SetConnectedServerAddr("");
        char cmd[64];
        _snprintf_s(cmd, _TRUNCATE, "JOIN %llu", (unsigned long long)lid);
        QueueBridgeReq(cmd);
        Log("net: connecting Steam server id=%s lobby=%llu name=\"%s\"", srv.id.c_str(), (unsigned long long)lid, srv.name.c_str());
        return true;
    }
    std::string host, addr;
    int port = 7777;
    if (!NormalizeServerAddr(srv.address, g_cfg.netGamePort, host, port, addr)) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.noteRu = L"\x041D\x0435\x043A\x043E\x0440\x0440\x0435\x043A\x0442\x043D\x044B\x0439 \x0430\x0434\x0440\x0435\x0441 \x0441\x0435\x0440\x0432\x0435\x0440\x0430";
            g_ui.noteEn = L"Rejected unsafe or invalid server address";
            g_ui.version++;
        }
        Log("net: security: blocked connect to invalid addr \"%s\"", srv.address.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.noteRu = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.noteEn = L"Connecting: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.version++;
    }
    NetSetTcpDriver(true);
    NetProtectLobbyEntry(25000);
    SetConnectedServerAddr(addr.c_str());
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    const bool isDest = !_stricmp(srv.mode.c_str(), "DEST");
    InterlockedExchange(&g_clientJoinedBoss, isDest ? 1 : 0);
    if (isDest) GfxQueueDestroyerPreload();
    GfxQueueClientTravel((addr + TeamUrlOption(srv.mode) + (isDest ? "?BossMode=1" : "")).c_str());
    Log("net: connecting server id=%s addr=%s name=\"%s\"", srv.id.c_str(), addr.c_str(), srv.name.c_str());
    return true;
}

bool NetUiConnectServer(const std::string& serverId)
{
    MigrHostLeaving(kMigrNow);
    MigrForget();
    NetServerEntry pick;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& s : g_ui.servers)
            if (s.id == serverId) { pick = s; found = true; break; }
    }
    return found && ConnectServerEntry(pick);
}

bool NetUiConnectServerFiltered(int filteredIdx)
{
    MigrHostLeaving(kMigrNow);
    MigrForget();
    NetServerEntry pick;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        int k = 0;
        for (const auto& s : g_ui.servers) {
            if (g_ui.serverFilter == 1 && s.source != kSrvSteam) continue;
            if (g_ui.serverFilter == 2 && s.source != kSrvLan) continue;
            if (g_ui.serverFilter == 3 && s.source != kSrvSaved) continue;
            if (k == filteredIdx) { pick = s; found = true; break; }
            ++k;
        }
    }
    return found && ConnectServerEntry(pick);
}

bool NetUiAddSavedServer(const std::string& rawAddr, const std::string& rawName)
{
    std::string host, addr;
    int port = 7777;
    if (!NormalizeServerAddr(rawAddr, g_cfg.netGamePort, host, port, addr)) return false;
    EnsureSavedServersFile();
    auto existing = LoadSavedServers();
    for (const auto& e : existing) {
        if (_stricmp(e.addr.c_str(), addr.c_str()) == 0) {
            NetUiRefreshServers();
            return true;
        }
    }
    std::string nm = SanitizeQuotes(rawName, 48);
    if (nm.empty()) nm = addr;
    FILE* f = _wfopen(SavedServersPath().c_str(), L"ab");
    if (!f) return false;
    fprintf(f, "%s | %s\r\n", nm.c_str(), addr.c_str());
    fclose(f);
    Log("net: added saved server \"%s | %s\"", nm.c_str(), addr.c_str());
    NetUiRefreshServers();
    return true;
}

void NetUiJoinLobby()
{
    uint64_t lid = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_ui.lobbies.empty() || g_ui.selLobby < 0 || g_ui.selLobby >= (int)g_ui.lobbies.size()) {
            g_ui.noteRu = L"\x0421\x043F\x0438\x0441\x043E\x043A \x043B\x043E\x0431\x0431\x0438 \x043F\x0443\x0441\x0442";
            g_ui.noteEn = L"Lobby list empty - refresh first";
            g_ui.version++;
            return;
        }
        lid = g_ui.lobbies[g_ui.selLobby].lobbyId;
        g_ui.busy = true;
        g_ui.noteRu = L"\x0412\x0445\x043E\x0434 \x0432 Steam-\x043B\x043E\x0431\x0431\x0438...";
        g_ui.noteEn = L"Joining Steam lobby...";
        g_ui.version++;
    }
    NetSetTcpDriver(true);
    char cmd[64];
    _snprintf_s(cmd, _TRUNCATE, "JOIN %llu", (unsigned long long)lid);
    QueueBridgeReq(cmd);
}

void NetUiInvite()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_ui.lobbyId) {
            g_ui.noteRu = L"\x0421\x043D\x0430\x0447\x0430\x043B\x0430 \x0441\x043E\x0437\x0434\x0430\x0439\x0442\x0435 \x043B\x043E\x0431\x0431\x0438";
            g_ui.noteEn = L"Create a Steam lobby first";
            g_ui.version++;
            return;
        }
        g_ui.noteRu = L"\x041E\x0442\x043A\x0440\x044B\x0442\x0438\x0435 \x043E\x0432\x0435\x0440\x043B\x0435\x044F \x043F\x0440\x0438\x0433\x043B\x0430\x0448\x0435\x043D\x0438\x0439 Steam...";
        g_ui.noteEn = L"Opening Steam invite overlay...";
        g_ui.version++;
    }
    QueueBridgeReq("INVITE");
}

void NetUiDirectJoin()
{
    std::string host, addr;
    int port = 7777;
    const char* raw = g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777";
    if (!NormalizeServerAddr(raw, g_cfg.netGamePort, host, port, addr)) {
        Log("net: security: blocked invalid NetDirectAddr \"%s\"", raw);
        return;
    }
    MigrHostLeaving(kMigrNow);
    MigrForget();
    NetSetTcpDriver(true);
    NetProtectLobbyEntry(25000);
    SetConnectedServerAddr(addr.c_str());
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    GfxQueueClientTravel(addr.c_str());
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.noteRu = L"\x041F\x0440\x044F\x043C\x043E\x0435 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(addr.c_str());
    g_ui.noteEn = L"Direct connect: " + Utf8ToW(addr.c_str());
    g_ui.version++;
}

// netui's join watch: the server didn't answer, the engine's pending connection was cancelled
void NetJoinFailed()
{
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrJoining) {
            const DWORD now = GetTickCount();
            if ((int)(g_mig.deadline - now) > 0) {
                g_mig.phase = kMigrSeek;
                g_mig.nextSeek = now;
                Log("net: migration: the successor's server didn't answer, seeking again");
            } else {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnFail, 15000);
                Log("net: migration: the successor's server didn't answer, giving up");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.busy = false;
        g_ui.noteRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043D\x0435 \x043E\x0442\x0432\x0435\x0447\x0430\x0435\x0442: \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043E\x0442\x043C\x0435\x043D\x0435\x043D\x043E";
        g_ui.noteEn = L"No answer from the server: connection cancelled";
        g_ui.version++;
    }
    SetConnectedServerAddr("");
}

void NetUiLeave()
{
    InterlockedExchange(&g_clientJoinedBoss, 0);
    NetClearRemoteProps();
    MigrHostLeaving(kMigrNow);   // the host leaves: a random player takes the server over (NetUiStopServer: no)
    MigrForget();
    g_lobbyEntryUntil = 0;
    g_voluntaryLeaveUntil = GetTickCount() + 6000;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x0412\x044B\x0445\x043E\x0434 \x0432 \x0433\x043B\x0430\x0432\x043D\x043E\x0435 \x043C\x0435\x043D\x044E...";
        g_ui.noteEn = L"Returning to Main Menu...";
        g_ui.version++;
    }
    SetConnectedServerAddr("");
    QueueBridgeReq("LEAVE");
    GfxQueueClientTravel("UI_FrontEnd_m");
}

std::wstring NetModeLabel(int modeIdx, bool en)
{
    const ModeDef& md = ModeAt(modeIdx);
    return en ? md.en : md.ru;
}

std::wstring NetMapLabel(int modeIdx, int mapIdx, bool en)
{
    int cnt = 0;
    const MapDef* maps = MapListForMode(modeIdx, cnt);
    int mi = std::max(0, std::min(mapIdx, cnt - 1));
    return en ? maps[mi].en : maps[mi].ru;
}

std::string NetMapPackage(int modeIdx, int mapIdx)
{
    int cnt = 0;
    const MapDef* maps = MapListForMode(modeIdx, cnt);
    return maps[std::max(0, std::min(mapIdx, cnt - 1))].pkg;
}

bool NetHasMapPackage(const char* pkg)
{
    return MapPackageExists(pkg);
}

static const ModeDef& ModeRefAt(int modeIdx) { return ModeAt(modeIdx); }
std::string NetModeTag(int modeIdx) { return ModeRefAt(modeIdx).tag; }
bool NetModeHasTeams(const std::string& modeTag) { return IsTeamModeTag(modeTag); }
void NetSetTeamPref(int team) { g_teamPref = team == 0 || team == 1 ? team : -1; }
int NetTeamPref() { return g_teamPref; }

void NetInvalidateMapLists()
{
    {
        std::lock_guard<std::mutex> lk(g_listMu);
        g_mapsInitialized = false;
        g_modesInitialized = false;
    }
    EnsureModeList();
    EnsureMapLists();
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.version++;
}

void NetSetHostOptions(const NetHostOptions& o)
{
    {
        std::lock_guard<std::mutex> lk(g_optMu);
        g_hostOpt = o;
        g_hostOpt.access = std::max(0, std::min(o.access, 2));
        g_hostOpt.bossFaction = o.bossFaction ? 1 : 0;
        g_hostOpt.bossSelection = o.bossSelection ? 1 : 0;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.version++;
}

NetHostOptions NetGetHostOptions() { return HostOptions(); }
int NetModeMaxPlayers(int modeIdx) { return ModeAt(modeIdx).maxPlayers; }
bool NetModeIsEsc(int modeIdx) { return ModeAt(modeIdx).group == kMapEsc; }
bool NetModeIsPvp(int modeIdx) { return ModeAt(modeIdx).group == kMapPvp || ModeAt(modeIdx).group == kMapBoss; }
bool NetModeIsBoss(int modeIdx) { return ModeAt(modeIdx).group == kMapBoss; }
bool NetModeIsListen(int modeIdx) { return ModeAt(modeIdx).listen; }

NetHostInfo NetGetHostInfo()
{
    NetHostInfo h;
    h.active = NetIsHostingServer();
    std::lock_guard<std::mutex> lk(g_mu);
    h.modeTag = g_hostModeTag;
    h.mapPkg = g_hostMapPkg;
    h.maxPlayers = g_hostMaxPlayers;
    h.access = g_hostAccess;
    h.gamePort = g_cfg.netGamePort;
    h.queryPort = g_cfg.netQueryPort;
    h.steamLobby = g_ui.role == "HOST" && g_ui.lobbyId != 0;
    h.lobbyId = g_ui.lobbyId;
    return h;
}

void NetSetHostPlayerCount(int n) { g_hostPlayers = std::max(0, n); }
int NetModeCount() { return ModeCount(); }

std::string NetConnectedServerIp()
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    return g_connectedServerIp;
}


// netui's server control (the pause menu): max players / access changed on the running listen server. The LAN beacon
// answers with them at once; the Steam lobby gets its new size (UPDATE), is made (HOST) or left (LEAVE). No travel.
void NetApplyLiveHostOptions()
{
    const NetHostOptions o = HostOptions();
    std::string tag, pkg;
    int maxP = 0;
    bool hasLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hostBeaconActive) return;
        int mode = -1;
        const int n = ModeCount();
        for (int i = 0; i < n && mode < 0; i++)
            if (ModeAt(i).listen && !_stricmp(ModeAt(i).tag, g_hostModeTag.c_str())) mode = i;
        if (mode < 0) return;
        maxP = EffectiveMaxPlayers(mode, o);
        g_hostMaxPlayers = maxP;
        g_hostAccess = o.access;
        tag = g_hostModeTag;
        pkg = g_hostMapPkg;
        hasLobby = g_ui.role == "HOST" && g_ui.lobbyId != 0;
        g_ui.version++;
    }
    Log("net: live host settings: max players %d, access %d (%s)", maxP, o.access, hasLobby ? "Steam lobby" : "no Steam lobby");
    if (o.access < 1) {
        char cmd[192];
        _snprintf_s(cmd, _TRUNCATE, "%s %s %s %d", hasLobby ? "UPDATE" : "HOST", tag.c_str(), pkg.c_str(), maxP);
        QueueBridgeReq(cmd);
    } else if (hasLobby) {
        QueueBridgeReq("LEAVE");
    }
}

// ---- Host migration (net.h): the game thread's part ----

// NetThread (MIGR_SEEK): a migrating client lists the servers (its probes carry the server's token, so a successor
// serving "IP only" answers too) and joins the one with the server's token: LAN / saved before Steam
namespace {

void RunMigrSeek()
{
    uint32_t tok = 0;
    std::vector<std::string> ips;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.seekQueued = false;
        if (g_mig.phase != kMigrSeek) return;
        tok = g_mig.token;
        ips = g_mig.probeIps;
    }
    RunUnifiedRefresh(&ips, tok);
    NetServerEntry pick;
    bool found = false, inSteamLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& e : g_ui.servers) {
            if (e.migr != tok || e.isLocalSelf || !e.online) continue;
            if (!found || (pick.source == kSrvSteam && e.source != kSrvSteam)) { pick = e; found = true; }
        }
        inSteamLobby = g_ui.role == "CLIENT" && g_ui.lobbyId != 0;
    }
    if (!found) {
        Log("net: migration: the successor's server isn't up yet (token %u)", tok);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase != kMigrSeek || g_mig.token != tok) return;
        g_mig.phase = kMigrJoining;
        g_mig.joinAt = GetTickCount();
    }
    Log("net: migration: the successor's server: %s \"%s\" %s %s", pick.id.c_str(), pick.name.c_str(),
        pick.mode.c_str(), pick.map.c_str());
    // a LAN / IP join: the old Steam lobby (Steam handed it to a member) is left
    if (pick.source != kSrvSteam && inSteamLobby) QueueBridgeReq("LEAVE");
    const bool ok = ConnectServerEntry(pick);
    if (!ok) {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrJoining) g_mig.phase = kMigrSeek;
    }
}


uint64_t MigrMyIds(uint64_t& steamId)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        steamId = g_ui.steamId;
    }
    std::lock_guard<std::mutex> lk(g_poseMu);
    return g_myPoseSenderId;
}

// The successor: it hosts the plan's mode, map and options with the server's token
void MigrBecomeHost(const VrNetMigrPkt& plan)
{
    const int m = NetUiModeByTag(plan.mode);
    int mapIdx = -1;
    if (m >= 0 && ModeAt(m).listen) {
        int cnt = 0;
        const MapDef* maps = MapListForMode(m, cnt);
        for (int i = 0; i < cnt; ++i)
            if (!_stricmp(maps[i].pkg, plan.map)) { mapIdx = i; break; }
    }
    if (m < 0 || mapIdx < 0) {
        std::lock_guard<std::mutex> lk(g_migMu);
        MigrSetNote(kMnBad, 15000);
        Log("net: migration: the plan's mode/map \"%s\" \"%s\" can't be hosted", plan.mode, plan.map);
        return;
    }
    NetHostOptions o;
    o.maxPlayers = std::max(0, std::min((int)plan.maxPlayers, 16));
    o.access = std::max(0, std::min((int)plan.access, 2));
    o.timeLimit = std::max(0, std::min((int)plan.timeLimit, 240));
    o.pointsToWin = std::max(0, std::min((int)plan.pointsToWin, 9999));
    NetUiSelect(m, mapIdx);
    NetSetHostOptions(o);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_migAdoptToken = plan.token;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        MigrSetNote(kMnSucc, 15000);
    }
    Log("net: migration: the host left, we host the server now (%s %s, token %u, max %d, access %d)", plan.mode,
        plan.map, plan.token, o.maxPlayers, o.access);
    NetUiHost();
}

// The others: they look for the successor's server (its address as the old host saw it, the old server's, the LAN,
// the Steam lobbies), 90 s
void MigrStartSeek(const VrNetMigrPkt& plan, const std::string& oldSrvIp)
{
    std::vector<std::string> ips;
    if (plan.succIp) {
        in_addr a = {};
        a.s_addr = plan.succIp;
        char b[32] = "";
        inet_ntop(AF_INET, &a, b, sizeof b);
        if ((ntohl(plan.succIp) >> 24) != 127 && b[0]) ips.push_back(b);   // loopback: the old host's machine
    }
    if (!oldSrvIp.empty() && std::find(ips.begin(), ips.end(), oldSrvIp) == ips.end()) ips.push_back(oldSrvIp);
    const DWORD now = GetTickCount();
    std::string ipList;
    for (const auto& ip : ips) ipList += (ipList.empty() ? "" : ",") + ip;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.phase = kMigrSeek;
        g_mig.token = plan.token;
        g_mig.deadline = now + 90000;
        g_mig.nextSeek = now;
        g_mig.joinAt = 0;
        g_mig.seekQueued = false;
        g_mig.probeIps = ips;
        MigrSetNote(kMnSeek, 0);
    }
    Log("net: migration: the host left, seeking successor %016llx's server (token %u, probes %s)",
        (unsigned long long)plan.succId, plan.token, ipList.empty() ? "LAN/Steam" : ipList.c_str());
}

}  // namespace

void NetMigrTick()
{
    const DWORD now = GetTickCount();
    const int nm = LiveGameNetMode();
    if (nm == 3) g_migInMatchTick = now;

    // the host: its server is "up" for seeking clients once its map is loaded (the beacon's migr=, the lobby's tag)
    bool hosting = false, ready = false, roleHost = false;
    uint32_t tok = 0;
    int access = 0;
    uint64_t lobby = 0, tagged = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosting = g_hostBeaconActive;
        tok = g_migToken;
        ready = g_migReady;
        access = g_hostAccess;
        roleHost = g_ui.role == "HOST";
        lobby = g_ui.lobbyId;
        tagged = g_migTaggedLobby;
    }
    if (hosting && tok && !ready && nm == 2) {
        const uintptr_t pc = (uintptr_t)GamePlayerController();
        char path[256] = "";
        if (pc && IsLiveObject(pc) && ObjPath(pc, path, sizeof path) && !_strnicmp(path, "MP_", 3)) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_migToken == tok) g_migReady = true;
            }
            ready = true;
            Log("net: migration: the server is up (token %u)", tok);
        }
    }
    if (hosting && tok && ready && access < 1 && roleHost && lobby && lobby != tagged) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_migTaggedLobby = lobby;
        }
        char cmd[32];
        _snprintf_s(cmd, _TRUNCATE, "MIGR %u", tok);
        QueueBridgeReq(cmd);
    }

    // a client: the host's plan when the host leaves (kMigrNow) or goes silent
    bool act = false, queueSeek = false;
    VrNetMigrPkt plan = {};
    std::string planSrv;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrIdle && g_mig.planValid) {
            if (hosting || !g_migInMatchTick || now - g_migInMatchTick > 30000) {
                g_mig.planValid = false;   // not ours any more (it hosts, or it left the match long ago)
            } else if (g_mig.plan.flags & kMigrClosed) {
                g_mig.planValid = false;
                MigrSetNote(kMnClosed, 12000);
                Log("net: migration: the host stopped the server");
            } else if ((g_mig.plan.flags & kMigrNow) || now - g_mig.planTick > 6000) {
                act = true;
                plan = g_mig.plan;
                planSrv = g_mig.planSrvIp;
                g_mig.planValid = false;
                Log("net: migration: the host %s", (plan.flags & kMigrNow) ? "left" : "went silent 6 s");
            }
        }
        if (g_mig.phase == kMigrSeek) {
            if ((int)(now - g_mig.deadline) >= 0) {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnFail, 15000);
                Log("net: migration: the successor's server wasn't found in 90 s");
            } else if ((int)(now - g_mig.nextSeek) >= 0 && !g_mig.seekQueued) {
                g_mig.nextSeek = now + 3000;
                g_mig.seekQueued = true;
                queueSeek = true;
            }
        } else if (g_mig.phase == kMigrJoining) {
            if (nm == 3 && now - g_mig.joinAt > 20000) {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnDone, 8000);
                Log("net: migration: in the successor's match");
            } else if (now - g_mig.joinAt > 45000) {
                if ((int)(g_mig.deadline - now) > 0) {
                    g_mig.phase = kMigrSeek;
                    g_mig.nextSeek = now;
                } else {
                    g_mig.phase = kMigrIdle;
                    MigrSetNote(kMnFail, 15000);
                }
                Log("net: migration: no match 45 s after the join, %s", g_mig.phase == kMigrSeek ? "seeking again" : "giving up");
            }
        }
    }
    if (queueSeek) QueueBridgeReq("MIGR_SEEK");
    if (act) {
        uint64_t steamId = 0;
        const uint64_t myId = MigrMyIds(steamId);
        if (!plan.succId) {
            std::lock_guard<std::mutex> lk(g_migMu);
            MigrSetNote(kMnClosed, 12000);
            Log("net: migration: no successor (no other player's game sent the heartbeat), the server is over");
        } else if (plan.succId == myId || (steamId && plan.succId == steamId)) {
            MigrBecomeHost(plan);
        } else {
            MigrStartSeek(plan, planSrv);
        }
    }
}

// The host ends the server for everyone: its clients get kMigrClosed (no hand-over), then it leaves
void NetUiStopServer()
{
    MigrHostLeaving(kMigrClosed);
    NetUiLeave();
}

uint64_t NetMigrSuccessor()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hostBeaconActive || !g_migToken) return 0;
    }
    std::lock_guard<std::mutex> lk(g_migMu);
    return g_mig.succId;
}

std::wstring NetMigrNote(bool en)
{
    std::lock_guard<std::mutex> lk(g_migMu);
    int k = kMnNone;
    if (g_mig.phase == kMigrSeek) k = kMnSeek;
    else if (g_mig.phase == kMigrJoining) k = kMnJoin;
    else if (g_mig.note != kMnSeek && g_mig.note != kMnJoin && (int)(g_mig.noteUntil - GetTickCount()) > 0) k = g_mig.note;
    if (en) {
        switch (k) {
        case kMnSucc:   return L"Host left: you are now the host and admin";
        case kMnSeek:   return L"Host left: searching for new host's server...";
        case kMnJoin:   return L"Connecting to the new host's server...";
        case kMnFail:   return L"New host's server not found";
        case kMnDone:   return L"Server migrated to a new host";
        case kMnClosed: return L"Host stopped the server";
        case kMnBad:    return L"Server migration plan invalid";
        default:        return std::wstring();
        }
    }
    switch (k) {
    case kMnSucc:   return L"\u0425\u043E\u0441\u0442 \u0432\u044B\u0448\u0435\u043B: \u0442\u0435\u043F\u0435\u0440\u044C \u0432\u044B \u0445\u043E\u0441\u0442 \u0438 \u0430\u0434\u043C\u0438\u043D \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
    case kMnSeek:   return L"\u0425\u043E\u0441\u0442 \u0432\u044B\u0448\u0435\u043B: \u0438\u0449\u0435\u043C \u0441\u0435\u0440\u0432\u0435\u0440 \u043D\u043E\u0432\u043E\u0433\u043E \u0445\u043E\u0441\u0442\u0430...";
    case kMnJoin:   return L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u043A \u0441\u0435\u0440\u0432\u0435\u0440\u0443 \u043D\u043E\u0432\u043E\u0433\u043E \u0445\u043E\u0441\u0442\u0430...";
    case kMnFail:   return L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043D\u043E\u0432\u043E\u0433\u043E \u0445\u043E\u0441\u0442\u0430 \u043D\u0435 \u043D\u0430\u0439\u0434\u0435\u043D";
    case kMnDone:   return L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043F\u0435\u0440\u0435\u0448\u0451\u043B \u043A \u043D\u043E\u0432\u043E\u043C\u0443 \u0445\u043E\u0441\u0442\u0443";
    case kMnClosed: return L"\u0425\u043E\u0441\u0442 \u043E\u0441\u0442\u0430\u043D\u043E\u0432\u0438\u043B \u0441\u0435\u0440\u0432\u0435\u0440";
    case kMnBad:    return L"\u041F\u043B\u0430\u043D \u043F\u0435\u0440\u0435\u0434\u0430\u0447\u0438 \u0441\u0435\u0440\u0432\u0435\u0440\u0430 \u043D\u0435\u0433\u043E\u0434\u0435\u043D";
    default:        return std::wstring();
    }
}

std::wstring NetFormatServerModeMap(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en)
{
    std::wstring mLabel;
    if (!modeTag.empty()) {
        EnsureModeList();
        for (const ModeDef& md : g_modes) {
            if (!_stricmp(modeTag.c_str(), md.tag)) {
                mLabel = en ? md.en : md.ru;
                break;
            }
        }
        if (mLabel.empty()) mLabel = SdkModeDisplayName(modeTag, en);
        if (mLabel.empty()) mLabel = Utf8ToW(modeTag.c_str());
    }
    std::wstring mapLabel;
    if (!mapPkg.empty()) {
        mapLabel = SdkMapDisplayName(mapPkg, en);
        auto findIn = [&](const MapDef* arr, size_t n) {
            for (size_t i = 0; i < n; ++i)
                if (!_stricmp(mapPkg.c_str(), arr[i].pkg)) { mapLabel = en ? arr[i].en : arr[i].ru; return true; }
            return false;
        };
        if (mapLabel.empty() &&
            !findIn(kEscMapsAll, sizeof(kEscMapsAll) / sizeof(kEscMapsAll[0])) &&
            !findIn(kCoopMapsAll, sizeof(kCoopMapsAll) / sizeof(kCoopMapsAll[0])) &&
            !findIn(kPvpMapsAll, sizeof(kPvpMapsAll) / sizeof(kPvpMapsAll[0])) &&
            !findIn(kBossMapsAll, sizeof(kBossMapsAll) / sizeof(kBossMapsAll[0])))
            mapLabel = Utf8ToW(mapPkg.c_str());
    }
    if (!mLabel.empty() && !mapLabel.empty()) return mLabel + L" \x00B7 " + mapLabel;
    if (!mapLabel.empty()) return mapLabel;
    if (!mLabel.empty()) return mLabel;
    if (!fallbackAddr.empty()) return Utf8ToW(fallbackAddr.c_str());
    return en ? L"Direct IP" : L"\x041F\x0440\x044F\x043C\x043E\x0439 IP";
}

void NetPublishLocalVRPose(const VrNetPosePkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localPose = pkt;
    g_localPoseTick = GetTickCount();
    g_localPoseFresh = true;
}

bool NetHasRemotePoses() { return InterlockedCompareExchange(&g_remotePoseCount, 0, 0) > 0; }

int NetGetRemotePoses(NetRemotePose* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    int n = 0;
    for (const auto& kv : g_remotePoses) {
        if (now - kv.second.currTick > 2500) continue;
        if (n >= maxCount) break;
        out[n++] = kv.second;
    }
    return n;
}

int NetRemoteIkSimMode() { return (int)InterlockedCompareExchange(&g_ikSimMode, 0, 0); }

void NetPublishLocalProp(const VrNetPropPkt& pkt, bool important)
{
    if (!pkt.propId) return;
    std::lock_guard<std::mutex> lk(g_propMu);
    auto& o = g_localProps[pkt.propId];
    const uint8_t prevState = o.pkt.state;
    const DWORD lastTick = o.lastSendTick;
    o.pkt = pkt;
    o.lastSendTick = lastTick;
    if (important || prevState != pkt.state) {
        o.urgentRepeats = important ? 2 : 1;
        o.dirty = true;
    } else {
        o.dirty = true;
    }
}

bool NetHasRemoteProps() { return InterlockedCompareExchange(&g_remotePropCount, 0, 0) > 0; }

int NetGetRemoteProps(NetRemoteProp* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_propMu);
    int n = 0;
    for (const auto& ent : g_remoteProps) {
        if (now - ent.currTick > 120000) continue;
        if (n >= maxCount) break;
        out[n++] = ent;
    }
    return n;
}

void NetClearRemoteProps()
{
    {
        std::lock_guard<std::mutex> lk(g_propMu);
        g_localProps.clear();
        g_remoteProps.clear();
        InterlockedExchange(&g_remotePropCount, 0);
    }
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_remotePoses.clear();
        InterlockedExchange(&g_remotePoseCount, 0);
    }
    NetClearRemoteBossPacket();
}

void NetPublishBossPacket(const VrNetBossPkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    bool changed = !g_localBossFresh || g_localBossPkt.phase != pkt.phase ||
                   g_localBossPkt.flags != pkt.flags ||
                   g_localBossPkt.armorIntactMask != pkt.armorIntactMask ||
                   g_localBossPkt.grabVictimHash != pkt.grabVictimHash ||
                   fabsf(g_localBossPkt.bossHp - pkt.bossHp) > 1.0f ||
                   fabsf(g_localBossPkt.fuelCellHp - pkt.fuelCellHp) > 1.0f;
    g_localBossPkt = pkt;
    g_localBossTick = GetTickCount();
    g_localBossFresh = true;
    if (changed) g_localBossDirty = true;
}

bool NetGetRemoteBossPacket(VrNetBossPkt& out, unsigned long* outTick)
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    if (!g_remoteBossFresh || (GetTickCount() - g_remoteBossTick) > 8000u) return false;
    out = g_remoteBossPkt;
    if (outTick) *outTick = g_remoteBossTick;
    return true;
}

void NetClearRemoteBossPacket()
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    g_localBossPkt = {};
    g_localBossTick = 0;
    g_localBossFresh = false;
    g_localBossDirty = false;
    g_remoteBossPkt = {};
    g_remoteBossTick = 0;
    g_remoteBossFresh = false;
    g_localBossShots.clear();
    g_remoteBossShots.clear();
    g_localBossQteSendRem = 0;
    g_remoteBossQtePending = false;
}

void NetSendBossQteEscape(uint32_t victimHash)
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    g_localBossQteVictim = victimHash;
    g_localBossQteSendRem = 3;
}

bool NetConsumeBossQteEscape(uint32_t& outVictimHash)
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    if (!g_remoteBossQtePending) return false;
    g_remoteBossQtePending = false;
    outVictimHash = g_remoteBossQteVictim;
    return true;
}

void NetPublishBossShot(const VrNetBossShotPkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_bossMu);
    if (g_localBossShots.size() >= 24) g_localBossShots.erase(g_localBossShots.begin());
    g_localBossShots.push_back(pkt);
}

int NetPopRemoteBossShots(VrNetBossShotPkt* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_bossMu);
    int n = (int)std::min<size_t>((size_t)maxCount, g_remoteBossShots.size());
    for (int i = 0; i < n; ++i) out[i] = g_remoteBossShots[i];
    if (n > 0) g_remoteBossShots.erase(g_remoteBossShots.begin(), g_remoteBossShots.begin() + n);
    return n;
}

bool NetClientJoinedBossMode()
{
    return InterlockedCompareExchange(&g_clientJoinedBoss, 0, 0) != 0;
}

void NetMarkClientInMatch()
{
    g_migInMatchTick = GetTickCount();
}

void NetHandleCommand(const char* args)
{
    while (args && (*args == ' ' || *args == '\t')) args++;
    if (!args || !*args || !_stricmp(args, "status")) {
        NetUiState st = NetGetUiState();
        Log("net: tcp=%d netMode=%d bridge=%d appId=%u user=\"%s\" (%llu) role=%s lobby=%llu mem=%d/%d peers=%d tx=%llu rx=%llu",
            st.tcpDriver ? 1 : 0, st.gameNetMode, st.bridgeOnline ? 1 : 0, st.appId,
            st.steamName.c_str(), (unsigned long long)st.steamId, st.role.c_str(),
            (unsigned long long)st.lobbyId, st.members, st.maxMembers, st.peers,
            (unsigned long long)st.txPkts, (unsigned long long)st.rxPkts);
        return;
    }
    if (NativeUiCommand(args)) return;
    if (!_strnicmp(args, "tcp ", 4)) { NetSetTcpDriver(atoi(args + 4) != 0); return; }
    if (!_stricmp(args, "tab")) { VRDebugMenu("tab 4"); return; }
    if (!_stricmp(args, "servers")) { VRDebugNetView(0); NetUiRefreshServers(); return; }
    if (!_stricmp(args, "hostview")) { VRDebugNetView(1); return; }
    if (!_stricmp(args, "myserver")) { VRDebugNetView(2); return; }
    if (!_stricmp(args, "leave")) { NetUiLeave(); return; }
    if (!_stricmp(args, "refresh")) { NetUiRefreshServers(); return; }
    if (!_strnicmp(args, "filter ", 7)) {
        const char* f = args + 7;
        while (*f == ' ') ++f;
        int fi = !_stricmp(f, "steam") ? 1 : !_stricmp(f, "lan") ? 2 : (!_stricmp(f, "ip") || !_stricmp(f, "saved")) ? 3 : 0;
        NetUiSetServerFilter(fi);
        Log("net: server filter -> %d (%s)", fi, f);
        return;
    }
    if (!_strnicmp(args, "connect ", 8)) {
        int idx = atoi(args + 8);
        bool ok = NetUiConnectServerFiltered(idx);
        Log("net: connect filtered[%d] -> %d", idx, ok ? 1 : 0);
        return;
    }
    if (!_strnicmp(args, "srv ", 4)) {
        const char* sub = args + 4;
        while (*sub == ' ') ++sub;
        if (!_stricmp(sub, "list")) {
            NetUiState st = NetGetUiState();
            Log("net: srv list count=%d (steam=%d lan=%d saved=%d)",
                (int)st.servers.size(), st.countSteam, st.countLan, st.countSaved);
            for (size_t i = 0; i < st.servers.size(); ++i) {
                const auto& s = st.servers[i];
                Log("net: server[%d] id=%s name=\"%s\" mode=%s map=%s addr=%s players=%d/%d ping=%d online=%d",
                    (int)i, s.id.c_str(), s.name.c_str(), s.mode.c_str(), s.map.c_str(),
                    s.address.c_str(), s.players, s.maxPlayers, s.pingMs, s.online ? 1 : 0);
            }
            return;
        }
        if (!_strnicmp(sub, "add ", 4)) {
            const char* rest = sub + 4;
            while (*rest == ' ') ++rest;
            std::string s = rest, addr, name;
            size_t sp = s.find_first_of(" \t");
            if (sp == std::string::npos) { addr = s; name = s; }
            else { addr = s.substr(0, sp); name = TrimStr(s.substr(sp + 1)); }
            NetUiAddSavedServer(addr, name);
            return;
        }
        return;
    }
    if (!_strnicmp(args, "host ", 5) || !_strnicmp(args, "serverupdate ", 13)) {
        const bool isUpd = !_strnicmp(args, "serverupdate ", 13);
        const char* pArgs = args + (isUpd ? 13 : 5);
        char mTok[32] = "", mapTok[64] = "", opt3[32] = "", opt4[32] = "";
        sscanf_s(pArgs, "%31s %63s %31s %31s", mTok, (unsigned)sizeof(mTok), mapTok, (unsigned)sizeof(mapTok),
                 opt3, (unsigned)sizeof(opt3), opt4, (unsigned)sizeof(opt4));
        int modeIdx = -1;
        const int nModes = ModeCount();
        for (int i = 0; i < nModes; i++) {
            const ModeDef& md = ModeAt(i);
            if (!_stricmp(mTok, md.shortKey) || !_stricmp(mTok, md.tag)) { modeIdx = i; break; }
        }
        if (modeIdx < 0) { Log("net: unknown mode '%s'", mTok); return; }
        NetHostOptions ho = HostOptions();
        auto applyBossOpt = [&](const char* tok) {
            if (!tok || !*tok) return;
            if (!_stricmp(tok, "aut") || !_stricmp(tok, "autobot")) ho.bossFaction = 1;
            else if (!_stricmp(tok, "dec") || !_stricmp(tok, "decepticon")) ho.bossFaction = 0;
            else if (!_stricmp(tok, "rot") || !_stricmp(tok, "rotation")) ho.bossSelection = 1;
            else if (!_stricmp(tok, "host") || !_stricmp(tok, "alwayshost")) ho.bossSelection = 0;
        };
        applyBossOpt(opt3);
        applyBossOpt(opt4);
        NetSetHostOptions(ho);
        int cnt = 0, mapIdx = 0;
        const MapDef* maps = MapListForMode(modeIdx, cnt);
        if (mapTok[0]) {
            for (int i = 0; i < cnt; i++) {
                if (!_stricmp(mapTok, maps[i].shortKey) || !_stricmp(mapTok, maps[i].pkg)) { mapIdx = i; break; }
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.selMode = modeIdx;
            g_ui.selMap = mapIdx;
        }
        if (isUpd) NetUiUpdateServer();
        else NetUiHost();
        return;
    }
    if (!_stricmp(args, "ikstatus")) {
        DWORD now = GetTickCount();
        {
            std::lock_guard<std::mutex> lk(g_poseMu);
            Log("net: ikstatus senderId=%llu tx=%llu rx=%llu remotes=%d sim=%ld",
                (unsigned long long)g_myPoseSenderId, (unsigned long long)g_poseTxCount,
                (unsigned long long)g_poseRxCount, (int)g_remotePoses.size(), g_ikSimMode);
            for (const auto& kv : g_remotePoses) {
                const auto& p = kv.second.curr;
                Log("net:   remote %llu seq=%u age=%lums name=%08X eye=%.2f crouch=%.2f",
                    (unsigned long long)p.senderId, p.seq, now - kv.second.currTick,
                    p.nameHash, p.standEyeM, p.crouchFrac);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_propMu);
            Log("net: propstatus propTx=%llu propRx=%llu localProps=%d remoteProps=%d",
                (unsigned long long)g_propTxCount, (unsigned long long)g_propRxCount,
                (int)g_localProps.size(), (int)g_remoteProps.size());
            for (const auto& rp : g_remoteProps) {
                const auto& c = rp.curr;
                Log("net:   prop id=%08X cls=%08X state=%u age=%lums pos=(%.0f %.0f %.0f)",
                    c.propId, c.classHash, c.state, now - rp.currTick, c.pos[0], c.pos[1], c.pos[2]);
            }
        }
        return;
    }
    if (!_stricmp(args, "iktest")) {
        VrNetPosePkt tp = {};
        tp.magic = kVrPoseMagic;
        tp.version = 2;
        tp.flags = kVrPoseHeadOk | kVrPoseLeftOk | kVrPoseRightOk | kVrPoseTightCol;
        tp.seq = 777;
        {
            std::lock_guard<std::mutex> lk(g_poseMu);
            tp.senderId = g_myPoseSenderId ? g_myPoseSenderId : 1ULL;
        }
        tp.standEyeM = 1.72f;
        tp.crouchFrac = 0.25f;
        tp.headQ[3] = tp.handQ[0][3] = tp.handQ[1][3] = 1.0f;
        g_allowLoopbackUntil = GetTickCount() + 1500;
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            sendto(s, (const char*)&tp, sizeof(tp), 0, (const sockaddr*)&dst, sizeof(dst));
            closesocket(s);
        }
        Log("net: iktest sent VrNetPosePkt (%zu bytes) -> 127.0.0.1:%d", sizeof(tp), g_cfg.netPosePort);
        return;
    }
    if (!_strnicmp(args, "iksim ", 6)) {
        const char* sm = args + 6;
        while (*sm == ' ') ++sm;
        long m = !_stricmp(sm, "wave") ? 1 : !_stricmp(sm, "crouch") ? 2 : !_stricmp(sm, "tall") ? 3 : 0;
        InterlockedExchange(&g_ikSimMode, m);
        Log("net: iksim -> %ld (%s)", m, sm);
        return;
    }
    if (!_stricmp(args, "sectest")) {
        std::string h, a; int pt = 0;
        bool u1 = !NormalizeServerAddr("127.0.0.1?Game=Evil:7777", 7777, h, pt, a);
        bool u2 = !NormalizeServerAddr("evil.com/x:7777", 7777, h, pt, a);
        bool u3 = !NormalizeServerAddr("127.0.0.1:53", 7777, h, pt, a);
        bool u4 = !NormalizeServerAddr("../a:7777", 7777, h, pt, a);
        bool u5 = NormalizeServerAddr("127.0.0.1:7777", 7777, h, pt, a) && NormalizeServerAddr("26.123.45.67:7777", 7777, h, pt, a);
        bool urlOk = u1 && u2 && u3 && u4 && u5;

        VrNetPosePkt badNaN = {};
        badNaN.magic = kVrPoseMagic; badNaN.version = 2;
        badNaN.headQ[3] = badNaN.handQ[0][3] = badNaN.handQ[1][3] = 1.0f;
        badNaN.pawnLoc[0] = NAN;
        bool p1 = !ValidateAndSanitizePosePkt(badNaN);

        VrNetPosePkt badZeroQ = {};
        badZeroQ.magic = kVrPoseMagic; badZeroQ.version = 2;
        bool p2 = !ValidateAndSanitizePosePkt(badZeroQ);

        VrNetPosePkt bigP = {};
        bigP.magic = kVrPoseMagic; bigP.version = 2;
        bigP.flags = kVrPoseHeadOk | kVrPoseTightCol | kVrPoseClimbing;
        bigP.headQ[3] = bigP.handQ[0][3] = bigP.handQ[1][3] = 1.0f;
        bigP.standEyeM = 99.0f;
        bigP.handFromHeadM[0][0] = 50.0f;
        bool p3 = ValidateAndSanitizePosePkt(bigP) && fabsf(bigP.standEyeM - 2.00f) < 1e-4f &&
                  fabsf(bigP.handFromHeadM[0][0] - 1.35f) < 1e-4f &&
                  (bigP.flags & kVrPoseTightCol) && (bigP.flags & kVrPoseClimbing);

        VrNetPosePkt v1P = {};
        v1P.magic = kVrPoseMagic; v1P.version = 1; v1P.bodyYawRad = 1.25f;
        v1P.headQ[3] = v1P.handQ[0][3] = v1P.handQ[1][3] = 1.0f;
        bool p4 = ValidateAndSanitizePosePkt(v1P) && v1P.version == 2 && fabsf(v1P.pelvisYawRad - 1.25f) < 1e-4f;
        bool poseOk = p1 && p2 && p3 && p4;

        bool dlOk = EngineDisableNetDownloads();
        Log("net: sectest url=%d pose=%d netdl=%d", urlOk ? 1 : 0, poseOk ? 1 : 0, dlOk ? 1 : 0);
        if (urlOk && poseOk && dlOk) Log("net: sectest ALL PASS");
        return;
    }
    if (!_strnicmp(args, "join ", 5)) {
        const char* addrRaw = args + 5;
        while (*addrRaw == ' ') addrRaw++;
        std::string h, addr; int pt = 0;
        if (NormalizeServerAddr(addrRaw, g_cfg.netGamePort, h, pt, addr)) {
            NetClearRemoteProps();
            MigrHostLeaving(kMigrNow);
            MigrForget();
            NetSetTcpDriver(true);
            NetProtectLobbyEntry(25000);
            SetConnectedServerAddr(addr.c_str());
            NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
            GfxQueueClientTravel(addr.c_str());
        } else {
            Log("net: security: blocked invalid join addr \"%s\"", addrRaw);
        }
        return;
    }
    if (!_stricmp(args, "migr") || !_strnicmp(args, "migr ", 5)) {
        const char* sub = args + 4;
        while (*sub == ' ') sub++;
        if (!_strnicmp(sub, "fakeplan", 8)) {
            // "migr fakeplan self|other [now]": a plan as if from our server's host, the successor us or another
            const bool self = strstr(sub, "self") != nullptr;
            const bool nowFlag = strstr(sub, " now") != nullptr;
            uint64_t steamId = 0;
            const uint64_t myId = MigrMyIds(steamId);
            const NetHostOptions o = HostOptions();
            int m = 0, mi = 0;
            const int nModes = std::max(1, ModeCount());
            {
                std::lock_guard<std::mutex> lk(g_mu);
                m = std::max(0, std::min(g_ui.selMode, nModes - 1));
                mi = g_ui.selMap;
            }
            VrNetMigrPkt mp = {};
            mp.magic = kVrMigrMagic;
            mp.version = 1;
            mp.kind = kMigrPlan;
            mp.flags = nowFlag ? kMigrNow : 0;
            mp.access = (uint8_t)std::max(0, std::min(o.access, 2));
            mp.senderId = 0x7E57u;
            mp.token = MigrNewToken();
            mp.succId = self ? (steamId ? steamId : myId) : 0x1234u;
            in_addr lo = {};
            inet_pton(AF_INET, "127.0.0.1", &lo);
            mp.succIp = lo.s_addr;
            mp.maxPlayers = (int16_t)o.maxPlayers;
            mp.timeLimit = (int16_t)o.timeLimit;
            mp.pointsToWin = (int16_t)std::min(o.pointsToWin, 32000);
            strncpy_s(mp.mode, NetModeTag(m).c_str(), _TRUNCATE);
            strncpy_s(mp.map, NetMapPackage(m, mi).c_str(), _TRUNCATE);
            const DWORD now = GetTickCount();
            g_migInMatchTick = now;
            {
                std::lock_guard<std::mutex> lk(g_migMu);
                g_mig.phase = kMigrIdle;
                g_mig.plan = mp;
                g_mig.planValid = true;
                g_mig.planTick = now;
                g_mig.planSrvIp = "127.0.0.1";
                g_mig.ignoreUntil = 0;
            }
            Log("net: migr fakeplan: token %u successor %016llx (%s) %s %s flags %u", mp.token,
                (unsigned long long)mp.succId, self ? "us" : "another", mp.mode, mp.map, mp.flags);
            return;
        }
        uint64_t succ = NetMigrSuccessor();
        uint32_t tok = 0;
        bool ready = false;
        uint64_t tagged = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            tok = g_migToken;
            ready = g_migReady;
            tagged = g_migTaggedLobby;
        }
        std::lock_guard<std::mutex> lk(g_migMu);
        Log("net: migr host token=%u ready=%d tagged=%d successor=%016llx | client plan=%d (token %u succ %016llx "
            "flags %u age %lu ms) phase=%d seekToken=%u note=%d inMatchAge=%lu ms",
            tok, ready ? 1 : 0, tagged ? 1 : 0, (unsigned long long)succ, g_mig.planValid ? 1 : 0,
            g_mig.plan.token, (unsigned long long)g_mig.plan.succId, g_mig.plan.flags,
            g_mig.planValid ? (unsigned long)(GetTickCount() - g_mig.planTick) : 0ul, g_mig.phase, g_mig.token,
            g_mig.note, g_migInMatchTick ? (unsigned long)(GetTickCount() - g_migInMatchTick) : 0ul);
        return;
    }
    if (!_strnicmp(args, "steam ", 6)) {
        const char* sub = args + 6;
        while (*sub == ' ') sub++;
        if (!_stricmp(sub, "list")) NetUiRefreshLobbies();
        else if (!_stricmp(sub, "leave")) QueueBridgeReq("LEAVE");
        else if (!_stricmp(sub, "ping")) QueueBridgeReq("PING");
        else if (!_stricmp(sub, "selftest")) QueueBridgeReq("SELFTEST");
        return;
    }
    Log("net: unknown mp command '%s'", args);
}

namespace {

bool TuneReadU32(uintptr_t addr, uint32_t& out)
{
    __try {
        out = *(const uint32_t*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteU32(uintptr_t addr, uint32_t val)
{
    __try {
        *(uint32_t*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneReadI32(uintptr_t addr, int& out)
{
    __try {
        out = *(const int*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteI32(uintptr_t addr, int val)
{
    __try {
        *(int*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneReadF32(uintptr_t addr, float& out)
{
    __try {
        out = *(const float*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteF32(uintptr_t addr, float val)
{
    __try {
        *(float*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadGWorldTuneState(uintptr_t& outNetDrv, uintptr_t& outSrvConn,
                         uintptr_t& outCliData, int& outCliNum,
                         uintptr_t& outActorsData, int& outActorsNum,
                         uintptr_t& outWorldInfo, int& outNetMode,
                         uintptr_t& outGEngine)
{
    outNetDrv = outSrvConn = outCliData = outActorsData = outWorldInfo = outGEngine = 0;
    outCliNum = outActorsNum = 0;
    outNetMode = -1;
    __try {
        const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (!base) return false;
        auto nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
        if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return false;
        const uintptr_t ge = *(const uintptr_t*)(base + kRvaGEngine);
        if (ge >= 0x10000u) outGEngine = ge;
        const uintptr_t gw = *(const uintptr_t*)(base + kRvaGWorld);
        if (gw < 0x10000u) return false;
        const uintptr_t netDrv = *(const uintptr_t*)(gw + 0xBCu);
        if (netDrv >= 0x10000u) {
            outNetDrv = netDrv;
            outSrvConn = *(const uintptr_t*)(netDrv + 0x3Cu);
            outCliData = *(const uintptr_t*)(netDrv + 0x30u);
            outCliNum = *(const int*)(netDrv + 0x34u);
        }
        const uintptr_t level = *(const uintptr_t*)(gw + 0x40u);
        if (level >= 0x10000u) {
            outActorsData = *(const uintptr_t*)(level + 0x28u);
            outActorsNum = *(const int*)(level + 0x2Cu);
            if (outActorsData >= 0x10000u && outActorsNum > 0) {
                const uintptr_t wi = *(const uintptr_t*)outActorsData;
                if (wi >= 0x10000u) {
                    outWorldInfo = wi;
                    const uint8_t nm = *(const uint8_t*)(wi + 0x39Cu);
                    if (nm <= 3u) outNetMode = (int)nm;
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void NetTuneEngineRates(bool includeCdos)
{
    if (!EngineReady()) return;

    static uintptr_t s_lastNetDrv = 0;
    static int s_lastCliNum = -1;
    static DWORD s_lastCheck = 0;
    static bool s_cdoDone = false;

    uintptr_t netDrv = 0, srvConn = 0, cliData = 0, actorsData = 0, worldInfo = 0, gEngine = 0;
    int cliNum = 0, actorsNum = 0, nm = -1;
    ReadGWorldTuneState(netDrv, srvConn, cliData, cliNum, actorsData, actorsNum, worldInfo, nm, gEngine);

    const DWORD now = GetTickCount();
    const bool wantCdo = includeCdos || !s_cdoDone;
    if (!wantCdo && netDrv == s_lastNetDrv && cliNum == s_lastCliNum && now - s_lastCheck < 1000u) return;
    s_lastCheck = now;
    const bool newDrv = (netDrv && netDrv != s_lastNetDrv);
    s_lastNetDrv = netDrv;
    s_lastCliNum = cliNum;

    constexpr int   kWantNetSpeed         = 100000;
    constexpr int   kWantServerTick       = 120;
    constexpr float kWantNetClientTicks   = 1000.0f;
    constexpr int   kWantTotalBw          = 500000;
    constexpr int   kWantMinDynBw         = 50000;
    constexpr float kWantPlayerNetFreq    = 100.0f;
    constexpr float kWantPlayerMinNetFreq = 60.0f;
    constexpr float kWantAiNetFreq        = 60.0f;
    constexpr float kWantAiMinNetFreq     = 30.0f;

    static bool s_offInit = false;
    static int oCurNetSpeed = 0x30, oCfgInetSpeed = 0x34, oCfgLanSpeed = 0x38;
    static int oPcPlayer = -1, oWiGame = -1;
    static int oTotalBw = -1, oMaxDynBw = -1, oMinDynBw = -1;
    static int oNetFreq = -1, oMinNetFreq = -1, oPawnPri = -1;
    static int oLanTick = -1;
    static int oNetClientTicks = 0x42C;
    static int oNetMaxClient = 0x68, oNetMaxInet = 0x6C, oNetSrvTick = 0x70, oClampTick = 0x74;
    static uint32_t mClampTick = 1u;
    static uintptr_t clsNetDrv = 0, clsPlayer = 0, clsPawn = 0, clsEngine = 0, clsGameInfo = 0;
    if (!s_offInit) {
        s_offInit = true;
        int o = -1;
        if ((o = PropOffset("Engine.Player.CurrentNetSpeed")) >= 0) oCurNetSpeed = o;
        if ((o = PropOffset("Engine.Player.ConfiguredInternetSpeed")) >= 0) oCfgInetSpeed = o;
        if ((o = PropOffset("Engine.Player.ConfiguredLanSpeed")) >= 0) oCfgLanSpeed = o;
        oPcPlayer = PropOffset("Engine.PlayerController.Player");
        oWiGame = PropOffset("Engine.WorldInfo.Game");
        oTotalBw = PropOffset("Engine.GameInfo.TotalNetBandwidth");
        oMaxDynBw = PropOffset("Engine.GameInfo.MaxDynamicBandwidth");
        oMinDynBw = PropOffset("Engine.GameInfo.MinDynamicBandwidth");
        oNetFreq = PropOffset("Engine.Actor.NetUpdateFrequency");
        oMinNetFreq = PropOffset("Engine.Actor.MinNetUpdateFrequency");
        oPawnPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oLanTick = PropOffset("IpDrv.TcpNetDriver.LanServerMaxTickRate");
        if (oLanTick < 0) oLanTick = PropOffset("Engine.NetDriver.LanServerMaxTickRate");
        if ((o = PropOffset("Engine.Engine.NetClientTicksPerSecond")) >= 0) oNetClientTicks = o;
        if ((o = PropOffset("Engine.NetDriver.MaxClientRate")) >= 0) oNetMaxClient = o;
        if ((o = PropOffset("Engine.NetDriver.MaxInternetClientRate")) >= 0) oNetMaxInet = o;
        if ((o = PropOffset("Engine.NetDriver.NetServerMaxTickRate")) >= 0) oNetSrvTick = o;
        uint32_t m = 0;
        if ((o = PropOffset("Engine.NetDriver.bClampListenServerTickRate", &m)) >= 0 && m) {
            oClampTick = o;
            mClampTick = m;
        }
        uintptr_t cc = FindObject("Class");
        clsNetDrv   = cc ? FindObject("Engine.NetDriver", cc) : FindObject("Engine.NetDriver");
        clsPlayer   = cc ? FindObject("Engine.Player", cc)    : FindObject("Engine.Player");
        clsPawn     = cc ? FindObject("Engine.Pawn", cc)      : FindObject("Engine.Pawn");
        clsEngine   = cc ? FindObject("Engine.Engine", cc)    : FindObject("Engine.Engine");
        clsGameInfo = cc ? FindObject("Engine.GameInfo", cc)  : FindObject("Engine.GameInfo");
    }

    int oldDrvTick = 0, newDrvTick = 0;
    int oldMaxRate = 0, newMaxRate = 0;
    int oldInetRate = 0, newInetRate = 0;
    float oldCliTicks = 0.0f, newCliTicks = 0.0f;
    int clampVal = -1, dynBwVal = 0;
    int connsTuned = 0, pawnsTuned = 0;
    bool anyChanged = false;

    auto tuneEngineObj = [&](uintptr_t eng) {
        if (!eng || !IsLiveObject(eng) || oNetClientTicks < 0) return;
        float cur = 0.0f;
        if (TuneReadF32(eng + oNetClientTicks, cur) && isfinite(cur) && cur > 0.0f) {
            if (oldCliTicks <= 0.0f) oldCliTicks = cur;
            if (cur < kWantNetClientTicks && TuneWriteF32(eng + oNetClientTicks, kWantNetClientTicks)) {
                cur = kWantNetClientTicks;
                anyChanged = true;
            }
            newCliTicks = cur;
        }
    };

    auto tuneGameInfoObj = [&](uintptr_t game) {
        if (!game || !IsLiveObject(game)) return;
        int bw = 0;
        if (oTotalBw >= 0 && TuneReadI32(game + oTotalBw, bw) && bw < kWantTotalBw) {
            if (TuneWriteI32(game + oTotalBw, kWantTotalBw)) anyChanged = true;
        }
        if (oMaxDynBw >= 0 && TuneReadI32(game + oMaxDynBw, bw)) {
            if (bw < kWantNetSpeed && TuneWriteI32(game + oMaxDynBw, kWantNetSpeed)) {
                bw = kWantNetSpeed;
                anyChanged = true;
            }
            dynBwVal = bw;
        }
        if (oMinDynBw >= 0 && TuneReadI32(game + oMinDynBw, bw) && bw < kWantMinDynBw) {
            if (TuneWriteI32(game + oMinDynBw, kWantMinDynBw)) anyChanged = true;
        }
    };

    auto tuneNetDriver = [&](uintptr_t drv) {
        if (!drv || !IsLiveObject(drv)) return;
        int cur = 0;
        if (TuneReadI32(drv + oNetMaxClient, cur)) {
            if (!oldMaxRate) oldMaxRate = cur;
            if (cur < kWantNetSpeed && TuneWriteI32(drv + oNetMaxClient, kWantNetSpeed)) {
                cur = kWantNetSpeed;
                anyChanged = true;
            }
            newMaxRate = cur;
        }
        if (TuneReadI32(drv + oNetMaxInet, cur)) {
            if (!oldInetRate) oldInetRate = cur;
            if (cur < kWantNetSpeed && TuneWriteI32(drv + oNetMaxInet, kWantNetSpeed)) {
                cur = kWantNetSpeed;
                anyChanged = true;
            }
            newInetRate = cur;
        }
        if (TuneReadI32(drv + oNetSrvTick, cur)) {
            if (!oldDrvTick) oldDrvTick = cur;
            if (cur < kWantServerTick && TuneWriteI32(drv + oNetSrvTick, kWantServerTick)) {
                cur = kWantServerTick;
                anyChanged = true;
            }
            newDrvTick = cur;
        }
        if (oLanTick >= 0 && TuneReadI32(drv + oLanTick, cur) && cur < kWantServerTick) {
            if (TuneWriteI32(drv + oLanTick, kWantServerTick)) anyChanged = true;
        }
        uint32_t bits = 0;
        if (mClampTick && TuneReadU32(drv + oClampTick, bits)) {
            if ((bits & mClampTick) != 0 && TuneWriteU32(drv + oClampTick, bits & ~mClampTick)) {
                bits &= ~mClampTick;
                anyChanged = true;
            }
            clampVal = (bits & mClampTick) ? 1 : 0;
        }
    };

    auto tunePlayerObj = [&](uintptr_t pl) {
        if (!pl || !IsLiveObject(pl)) return;
        bool changed = false;
        int cur = 0;
        if (TuneReadI32(pl + oCfgInetSpeed, cur) && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCfgInetSpeed, kWantNetSpeed)) changed = true;
        }
        if (TuneReadI32(pl + oCfgLanSpeed, cur) && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCfgLanSpeed, kWantNetSpeed)) changed = true;
        }
        if (TuneReadI32(pl + oCurNetSpeed, cur) && cur > 0 && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCurNetSpeed, kWantNetSpeed)) changed = true;
        }
        if (changed) {
            ++connsTuned;
            anyChanged = true;
        }
    };

    if (wantCdo) {
        s_cdoDone = true;
        int cdoDrv = 0, cdoPl = 0, cdoEng = 0, cdoGame = 0;
        const uint32_t cnt = ObjCount();
        std::vector<int8_t> cidKind(0x1000, -1);
        for (uint32_t base = 0; base < cnt; base += 256) {
            uintptr_t objs[256];
            uint16_t cids[256];
            const uint32_t got = ObjRun(base, 256, objs, cids);
            for (uint32_t k = 0; k < got; ++k) {
                const uintptr_t o = objs[k];
                if (!o || !IsLiveObject(o)) continue;
                int kind = 0;
                const uint16_t cid = cids[k];
                if (cid < 0x1000) {
                    if (cidKind[cid] < 0) {
                        if (clsNetDrv && IsA(o, clsNetDrv)) cidKind[cid] = 1;
                        else if (clsPlayer && IsA(o, clsPlayer)) cidKind[cid] = 2;
                        else if (clsEngine && IsA(o, clsEngine)) cidKind[cid] = 3;
                        else if (clsGameInfo && IsA(o, clsGameInfo)) cidKind[cid] = 4;
                        else cidKind[cid] = 0;
                    }
                    kind = cidKind[cid];
                } else {
                    if (clsNetDrv && IsA(o, clsNetDrv)) kind = 1;
                    else if (clsPlayer && IsA(o, clsPlayer)) kind = 2;
                    else if (clsEngine && IsA(o, clsEngine)) kind = 3;
                    else if (clsGameInfo && IsA(o, clsGameInfo)) kind = 4;
                }
                if (kind == 1) { tuneNetDriver(o); ++cdoDrv; }
                else if (kind == 2) { tunePlayerObj(o); ++cdoPl; }
                else if (kind == 3) { tuneEngineObj(o); ++cdoEng; }
                else if (kind == 4) { tuneGameInfoObj(o); ++cdoGame; }
            }
        }
        if (gEngine) tuneEngineObj(gEngine);
        Log("net: CDO high-rate init (drivers=%d players=%d engines=%d games=%d tick=%d rate=%d cliTicks=%.0f->%.0f)",
            cdoDrv, cdoPl, cdoEng, cdoGame, kWantServerTick, kWantNetSpeed, oldCliTicks, newCliTicks);
    }

    if (gEngine) tuneEngineObj(gEngine);
    if (nm < 2 && !netDrv) return;

    if (netDrv && IsLiveObject(netDrv)) {
        tuneNetDriver(netDrv);
        if (srvConn) tunePlayerObj(srvConn);
        if (cliData >= 0x10000u && cliNum > 0 && cliNum <= 32) {
            for (int i = 0; i < cliNum; ++i) {
                uint32_t c = 0;
                if (TuneReadU32(cliData + (uintptr_t)i * 4u, c) && c >= 0x10000u)
                    tunePlayerObj((uintptr_t)c);
            }
        }
    }
    const uintptr_t pc = (uintptr_t)GamePlayerController();
    if (pc && oPcPlayer >= 0 && IsLiveObject(pc)) {
        const uintptr_t lp = ReadU32(pc + oPcPlayer);
        if (lp) tunePlayerObj(lp);
    }

    if (nm == 2 && worldInfo && IsLiveObject(worldInfo)) {
        const uintptr_t game = (oWiGame >= 0) ? ReadU32(worldInfo + oWiGame) : 0;
        if (game && IsLiveObject(game)) tuneGameInfoObj(game);
        if (clsPawn && oNetFreq >= 0 && actorsData >= 0x10000u && actorsNum > 0) {
            const int lim = std::min(actorsNum, 16384);
            for (int i = 0; i < lim; ++i) {
                uint32_t av = 0;
                if (!TuneReadU32(actorsData + (uintptr_t)i * 4u, av) || av < 0x10000u) continue;
                const uintptr_t a = (uintptr_t)av;
                if (!IsLiveObject(a) || !IsA(a, clsPawn)) continue;
                bool isPlayer = (oPawnPri >= 0 && ReadU32(a + oPawnPri) != 0);
                if (!isPlayer) {
                    char nmBuf[96] = "";
                    if (ObjName(a, nmBuf, sizeof nmBuf) && strstr(nmBuf, "Player")) isPlayer = true;
                }
                const float wantFreq = isPlayer ? kWantPlayerNetFreq : kWantAiNetFreq;
                const float wantMin  = isPlayer ? kWantPlayerMinNetFreq : kWantAiMinNetFreq;
                bool pChanged = false;
                float fv = 0.0f;
                if (TuneReadF32(a + oNetFreq, fv) && fv < wantFreq) {
                    if (TuneWriteF32(a + oNetFreq, wantFreq)) pChanged = true;
                }
                if (oMinNetFreq >= 0 && TuneReadF32(a + oMinNetFreq, fv) && fv < wantMin) {
                    if (TuneWriteF32(a + oMinNetFreq, wantMin)) pChanged = true;
                }
                if (pChanged) {
                    ++pawnsTuned;
                    anyChanged = true;
                }
            }
        }
    }

    if (anyChanged || newDrv) {
        Log("net: high-rate tuning (drvTick %d->%d maxRate %d->%d inet %d->%d clamp=%d dynBW=%d cliTicks=%.0f->%.0f cli=%d conns=%d pawns=%d)",
            oldDrvTick, newDrvTick, oldMaxRate, newMaxRate, oldInetRate, newInetRate,
            clampVal, dynBwVal, oldCliTicks, newCliTicks, cliNum, connsTuned, pawnsTuned);
    }
}
