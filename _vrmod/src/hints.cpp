// Context-aware VR button hints & procedural gesture icon triggers.
// Hooks GASStringManager::CreateStringNode (0x110B9520), the single choke-point reached from
// GFxValue2ASValue (0x1103A2E0), CreateString (0x110B9600), and CreateStringW (0x110B9630) for
// 100% of strings entering Scaleform HUD/tutorial/pause movies. Rewrites both EN and RU keyboard
// prompts into WFC VR controls/gestures and emits a procedural gesture icon badge (vricons.h).
#include "common.h"
#include "vrprompts.h"
#include "MinHook.h"
#include <string>
#include <set>
#include <mutex>
#include <atomic>

namespace {

const uintptr_t kCreateStringNode = 0x110B9520;
typedef void*(__fastcall* CreateStringNodeFn)(void* mgr, void* edx, const char* s, size_t len);
CreateStringNodeFn g_origCreateStringNode;

std::mutex g_logMutex;
std::set<std::wstring> g_unknown;
long g_rewrites;
std::atomic<int> g_lastIcon{ (int)kVRIcoNone };
std::atomic<int> g_lastHw{ (int)kHwNone };
std::atomic<DWORD> g_lastIconAt{ 0 };

void LogUnknown(const std::wstring& key)
{
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_unknown.size() < 64 && g_unknown.insert(key).second) Log("hints: no VR button for key '%ls'", key.c_str());
}

// Fast pre-filter (runs for every string Scaleform allocates)
bool MaybeHint(const char* s, size_t len)
{
    if (len < 3 || len > 8192) return false;
    __try {
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c == '{' && i + 2 < len) return true;
            if (c == '<' && i + 5 <= len && (!memcmp(s + i, "<img ", 5) || !memcmp(s + i, "<IMG ", 5))) return true;
            if (i + 6 <= len) {
                if (c == '<' && i + 7 <= len && !memcmp(s + i, "</font>", 7)) return true;
                if ((c == 'P' || c == 'p') && !memcmp(s + i + 1, "ress ", 5)) return true;
                if ((c == 'H' || c == 'h') && !memcmp(s + i + 1, "old ", 4)) return true;
                if ((c == 'T' || c == 't') && !memcmp(s + i + 1, "ap ", 3)) return true;
                // UTF-8 Cyrillic verbs: "Нажм" / "нажм" (D0 9D / D0 BD), "Удерж" / "удерж" (D0 A3 / D1 83), "Жмит" (D0 96)
                if (c == 0xD0 && i + 4 <= len) {
                    unsigned char n = (unsigned char)s[i + 1];
                    if (n == 0x9D || n == 0xBD || n == 0xA3 || n == 0x96) return true;
                }
                if (c == 0xD1 && i + 4 <= len && (unsigned char)s[i + 1] == 0x83) return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Fast pre-filter for "Закрытая игра" / "Private Match" menu label rename (active in both VR and -flat)
bool MaybePrivateMatchLabel(const char* s, size_t len)
{
    if (len < 8 || len > 512) return false;
    __try {
        for (size_t i = 0; i + 4 <= len; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c == 0xD0) {
                unsigned char n = (unsigned char)s[i + 1];
                // UTF-8 'З' (D0 97), 'з' (D0 B7), 'Ч' (D0 A7)
                if (n == 0x97 || n == 0xB7 || n == 0xA7) return true;
            } else if (c == 0xD1 && (unsigned char)s[i + 1] == 0x87) {
                // UTF-8 'ч' (D1 87)
                return true;
            } else if ((c == 'P' || c == 'p') && i + 7 <= len && !_strnicmp(s + i, "private", 7)) {
                return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

bool RewritePrivateMatchLabelW(const std::wstring& in, std::wstring& out)
{
    struct Pair { const wchar_t* from; const wchar_t* to; };
    static const Pair kPairs[] = {
        // Russian ALL-CAPS (longest phrases first)
        { L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0417\u0410\u041A\u0420\u042B\u0422\u0423\u042E \u0418\u0413\u0420\u0423",
          L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0421\u0415\u0420\u0412\u0415\u0420" }, // СОЗДАТЬ ЗАКРЫТУЮ ИГРУ -> СОЗДАТЬ СЕРВЕР
        { L"\u041D\u0410\u0427\u0410\u0422\u042C \u0417\u0410\u041A\u0420\u042B\u0422\u0423\u042E \u0418\u0413\u0420\u0423",
          L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0421\u0415\u0420\u0412\u0415\u0420" }, // НАЧАТЬ ЗАКРЫТУЮ ИГРУ -> СОЗДАТЬ СЕРВЕР
        { L"\u0417\u0410\u041A\u0420\u042B\u0422\u0410\u042F \u0418\u0413\u0420\u0410",
          L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0421\u0415\u0420\u0412\u0415\u0420" }, // ЗАКРЫТАЯ ИГРА -> СОЗДАТЬ СЕРВЕР
        { L"\u0417\u0410\u041A\u0420\u042B\u0422\u042B\u0419 \u041C\u0410\u0422\u0427",
          L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0421\u0415\u0420\u0412\u0415\u0420" }, // ЗАКРЫТЫЙ МАТЧ -> СОЗДАТЬ СЕРВЕР
        { L"\u0427\u0410\u0421\u0422\u041D\u0410\u042F \u0418\u0413\u0420\u0410",
          L"\u0421\u041E\u0417\u0414\u0410\u0422\u042C \u0421\u0415\u0420\u0412\u0415\u0420" }, // ЧАСТНАЯ ИГРА -> СОЗДАТЬ СЕРВЕР
        { L"\u0417\u0410\u041A\u0420\u042B\u0422\u0423\u042E \u0418\u0413\u0420\u0423",
          L"\u0421\u0412\u041E\u0419 \u0421\u0415\u0420\u0412\u0415\u0420" },                   // ЗАКРЫТУЮ ИГРУ -> СВОЙ СЕРВЕР
        { L"\u0417\u0410\u041A\u0420\u042B\u0422\u041E\u0419 \u0418\u0413\u0420\u042B",
          L"\u0421\u0415\u0420\u0412\u0415\u0420\u0410" },                                      // ЗАКРЫТОЙ ИГРЫ -> СЕРВЕРА
        { L"\u0417\u0410\u041A\u0420\u042B\u0422\u041E\u0419 \u0418\u0413\u0420\u0415",
          L"\u0421\u0415\u0420\u0412\u0415\u0420\u0415" },                                      // ЗАКРЫТОЙ ИГРЕ -> СЕРВЕРЕ
        // Russian Title / Sentence case
        { L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0437\u0430\u043A\u0440\u044B\u0442\u0443\u044E \u0438\u0433\u0440\u0443",
          L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // Создать закрытую игру -> Создать сервер
        { L"\u041D\u0430\u0447\u0430\u0442\u044C \u0437\u0430\u043A\u0440\u044B\u0442\u0443\u044E \u0438\u0433\u0440\u0443",
          L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // Начать закрытую игру -> Создать сервер
        { L"\u0417\u0430\u043A\u0440\u044B\u0442\u0430\u044F \u0438\u0433\u0440\u0430",
          L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // Закрытая игра -> Создать сервер
        { L"\u0417\u0430\u043A\u0440\u044B\u0442\u044B\u0439 \u043C\u0430\u0442\u0447",
          L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // Закрытый матч -> Создать сервер
        { L"\u0427\u0430\u0441\u0442\u043D\u0430\u044F \u0438\u0433\u0440\u0430",
          L"\u0421\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // Частная игра -> Создать сервер
        { L"\u0437\u0430\u043A\u0440\u044B\u0442\u0430\u044F \u0438\u0433\u0440\u0430",
          L"\u0441\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // закрытая игра -> создать сервер
        { L"\u0437\u0430\u043A\u0440\u044B\u0442\u044B\u0439 \u043C\u0430\u0442\u0447",
          L"\u0441\u043E\u0437\u0434\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440" }, // закрытый матч -> создать сервер
        { L"\u0437\u0430\u043A\u0440\u044B\u0442\u0443\u044E \u0438\u0433\u0440\u0443",
          L"\u0441\u0432\u043E\u0439 \u0441\u0435\u0440\u0432\u0435\u0440" },                   // закрытую игру -> свой сервер
        { L"\u0437\u0430\u043A\u0440\u044B\u0442\u043E\u0439 \u0438\u0433\u0440\u044B",
          L"\u0441\u0435\u0440\u0432\u0435\u0440\u0430" },                                      // закрытой игры -> сервера
        { L"\u0437\u0430\u043A\u0440\u044B\u0442\u043E\u0439 \u0438\u0433\u0440\u0435",
          L"\u0441\u0435\u0440\u0432\u0435\u0440\u0435" },                                      // закрытой игре -> сервере
        // English
        { L"CREATE PRIVATE MATCH", L"CREATE SERVER" },
        { L"CREATE PRIVATE GAME",  L"CREATE SERVER" },
        { L"PRIVATE MATCH",        L"CREATE SERVER" },
        { L"PRIVATE GAME",         L"CREATE SERVER" },
        { L"Create Private Match", L"Create Server" },
        { L"Create Private Game",  L"Create Server" },
        { L"Private Match",        L"Create Server" },
        { L"Private Game",         L"Create Server" },
        { L"private match",        L"create server" },
        { L"private game",         L"create server" },
    };
    out = in;
    bool changed = false;
    for (const Pair& p : kPairs) {
        const size_t flen = wcslen(p.from);
        const size_t tlen = wcslen(p.to);
        size_t pos = 0;
        while ((pos = out.find(p.from, pos)) != std::wstring::npos) {
            out.replace(pos, flen, p.to, tlen);
            pos += tlen;
            changed = true;
        }
    }
    return changed;
}

void* __fastcall HookCreateStringNode(void* mgr, void* edx, const char* s, size_t len)
{
    if (s && MaybePrivateMatchLabel(s, len)) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, nullptr, 0);
        if (n > 0) {
            std::wstring w(n, L'\0'), r;
            MultiByteToWideChar(CP_UTF8, 0, s, (int)len, &w[0], n);
            if (RewritePrivateMatchLabelW(w, r)) {
                int m = WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), nullptr, 0, nullptr, nullptr);
                std::string u(m, '\0');
                WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), &u[0], m, nullptr, nullptr);
                return g_origCreateStringNode(mgr, edx, u.c_str(), u.size());
            }
        }
    }
    if (s && g_cfg.vrEnabled && g_cfg.vrControllers && g_cfg.buttonHints && MaybeHint(s, len)) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, nullptr, 0);
        if (n > 0) {
            std::wstring w(n, L'\0'), r;
            MultiByteToWideChar(CP_UTF8, 0, s, (int)len, &w[0], n);
            VRIconKind ico = kVRIcoNone;
            if (vrprompt::RewritePromptW(w, r, ico, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0,
                                         IKPawnIsVehicle(), IKVehicleIsJet(), WeaponsOnTurret(), g_cfg.transformGesture != 0,
                                         g_cfg.english != 0, LogUnknown)) {
                if (ico != kVRIcoNone && CameraPlayerView()) {
                    g_lastIcon.store((int)ico, std::memory_order_relaxed);
                    g_lastHw.store((int)vrprompt::HardwareInputForIconKind(ico, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0),
                                   std::memory_order_relaxed);
                    g_lastIconAt.store(GetTickCount() | 1, std::memory_order_relaxed);
                }
                int m = WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), nullptr, 0, nullptr, nullptr);
                std::string u(m, '\0');
                WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), &u[0], m, nullptr, nullptr);
                if (g_rewrites++ < 30 && g_cfg.logFps) Log("hints: '%.*s' -> '%s' (ico=%d)", (int)len, s, u.c_str(), (int)ico);
                return g_origCreateStringNode(mgr, edx, u.c_str(), u.size());
            }
        }
    }
    return g_origCreateStringNode(mgr, edx, s, len);
}

}   // namespace

int HintsActiveGestureIcon(DWORD maxAgeMs)
{
    DWORD at = g_lastIconAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount() - at > maxAgeMs) return (int)kVRIcoNone;
    return g_lastIcon.load(std::memory_order_relaxed);
}

int HintsActiveHardwareInput(DWORD maxAgeMs)
{
    DWORD at = g_lastIconAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount() - at > maxAgeMs) return (int)kHwNone;
    return g_lastHw.load(std::memory_order_relaxed);
}

void HintsDebugTest(const char* utf8Text)
{
    if (!utf8Text || !*utf8Text) {
        static const char* kSamples[] = {
            "Press <font color='#FF9333'>Q</font> to Melee Attack",
            "Press <font color='#FF9333'>F</font> to Transform",
            "Hold <font color='#FF9333'>E</font> to Activate",
            "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 <font color='#FF9333'>Space</font> \xD0\xB4\xD0\xBB\xD1\x8F \xD0\xBF\xD1\x80\xD1\x8B\xD0\xB6\xD0\xBA\xD0\xB0",
            "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonR3} \xD0\xB8\xD0\xBB\xD0\xB8 {ButtonLB} / {ButtonRB}",
            "Hold {ButtonY} to swap weapons or {ButtonB} for Grenade"
        };
        for (const char* sample : kSamples) HintsDebugTest(sample);
        return;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8Text, -1, nullptr, 0);
    if (n <= 1) return;
    std::wstring w((size_t)(n - 1), L'\0'), r;
    MultiByteToWideChar(CP_UTF8, 0, utf8Text, -1, &w[0], n);
    if (RewritePrivateMatchLabelW(w, r)) {
        int m = WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), nullptr, 0, nullptr, nullptr);
        std::string u(m, '\0');
        WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), &u[0], m, nullptr, nullptr);
        Log("hints: test changed=1 menu '%s' -> '%s'", utf8Text, u.c_str());
        return;
    }
    VRIconKind ico = kVRIcoNone;
    bool ch = vrprompt::RewritePromptW(w, r, ico, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0,
                                       IKPawnIsVehicle(), IKVehicleIsJet(), WeaponsOnTurret(), g_cfg.transformGesture != 0,
                                       g_cfg.english != 0, nullptr);
    if (ch && ico != kVRIcoNone) {
        g_lastIcon.store((int)ico, std::memory_order_relaxed);
        g_lastHw.store((int)vrprompt::HardwareInputForIconKind(ico, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0),
                       std::memory_order_relaxed);
        g_lastIconAt.store(GetTickCount() | 1, std::memory_order_relaxed);
    }
    int m = WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), nullptr, 0, nullptr, nullptr);
    std::string u(m, '\0');
    WideCharToMultiByte(CP_UTF8, 0, r.c_str(), (int)r.size(), &u[0], m, nullptr, nullptr);
    Log("hints: test changed=%d ico=%d '%s' -> '%s'", ch ? 1 : 0, (int)ico, utf8Text, u.c_str());
}

void HintsInstall()
{
    bool ok = MH_CreateHook((void*)kCreateStringNode, (void*)HookCreateStringNode, (void**)&g_origCreateStringNode) == MH_OK &&
              MH_EnableHook((void*)kCreateStringNode) == MH_OK;
    Log("hints: Scaleform string hook (RU+EN + gesture icons) %s", ok ? "installed" : "FAILED");
}
