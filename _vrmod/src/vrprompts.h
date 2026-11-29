#pragma once
// Context-aware RU + EN VR prompt rewriter for TWFC-VR.
// Rewrites PC keyboard/mouse prompt strings entering Scaleform (GASStringManager::CreateStringNode)
// into accurate VR controller actions & gestures, matching WFC's robot / vehicle / turret controls,
// and identifies a matching procedural VR gesture icon (vricons.h).
#include "vricons.h"
#include <string>
#include <regex>
#include <wctype.h>

namespace vrprompt {

struct KeyMap {
    const wchar_t* key;
    const wchar_t* en;
    const wchar_t* ru;
    const wchar_t* enGrip;
    const wchar_t* ruGrip;
    VRIconKind icon;
};

// Matches both English and Russian PC key names that WFC emits inside <font color='#FF9333'>KEY</font> or plain hints
static const KeyMap kKeys[] = {
    // Jump / Boost / Fly up
    { L"Space",           L"A",            L"A",                     nullptr,   nullptr,              kVRIcoButtonA },
    { L"SpaceBar",        L"A",            L"A",                     nullptr,   nullptr,              kVRIcoButtonA },
    { L"\x041F\x0440\x043E\x0431\x0435\x043B", L"A", L"A",           nullptr,   nullptr,              kVRIcoButtonA }, // Пробел
    // Reload / Interact
    { L"E",               L"X",            L"X",                     nullptr,   nullptr,              kVRIcoGripX },
    { L"R",               L"X",            L"X",                     nullptr,   nullptr,              kVRIcoGripX },
    // Transform
    { L"F",               L"L Stick / Spread", L"L-\x0441\x0442\x0438\x043A / \x0420\x0430\x0437\x0432\x0435\x0441\x0442\x0438 \x0440\x0443\x043A\x0438",
      nullptr, nullptr, kVRIcoChestTransform },
    // Main Ability (RB) / Sprint
    { L"Shift",           L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"LeftShift",       L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"Left Shift",      L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"\x041B\x0435\x0432\x044B\x0439 Shift", L"Tap B", L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    // Second Ability (LB) / Crouch
    { L"Ctrl",            L"R Stick",      L"R-\x0441\x0442\x0438\x043A", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"Control",         L"R Stick",      L"R-\x0441\x0442\x0438\x043A", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"LeftControl",     L"R Stick",      L"R-\x0441\x0442\x0438\x043A", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"Left Ctrl",       L"R Stick",      L"R-\x0441\x0442\x0438\x043A", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"\x041B\x0435\x0432\x044B\x0439 Ctrl", L"R Stick", L"R-\x0441\x0442\x0438\x043A", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    // Grenade (belt or Y)
    { L"G",               L"Y / Belt",     L"Y / \x041F\x043E\x044F\x0441", L"B / Belt", L"B / \x041F\x043E\x044F\x0441", kVRIcoBeltGrenade },
    { L"V",               L"Y / Belt",     L"Y / \x041F\x043E\x044F\x0441", L"B / Belt", L"B / \x041F\x043E\x044F\x0441", kVRIcoBeltGrenade },
    { L"C",               L"A",            L"A",                           nullptr,   nullptr,                        kVRIcoButtonA },
    // Melee (physical swing)
    { L"Q",               L"Swing",        L"\x0412\x0437\x043C\x0430\x0445", nullptr, nullptr, kVRIcoSwing },
    { L"Middle Mouse",    L"Swing",        L"\x0412\x0437\x043C\x0430\x0445", nullptr, nullptr, kVRIcoSwing },
    { L"MiddleMouseButton", L"Swing",      L"\x0412\x0437\x043C\x0430\x0445", nullptr, nullptr, kVRIcoSwing },
    { L"Middle Mouse Button", L"Swing",    L"\x0412\x0437\x043C\x0430\x0445", nullptr, nullptr, kVRIcoSwing },
    { L"\x0421\x041A\x041C", L"Swing",     L"\x0412\x0437\x043C\x0430\x0445", nullptr, nullptr, kVRIcoSwing }, // СКМ
    // Fire (Right Trigger)
    { L"Left Mouse",      L"R Trigger",    L"R-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoTriggerFireRT },
    { L"LeftMouseButton", L"R Trigger",    L"R-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoTriggerFireRT },
    { L"Left Mouse Button", L"R Trigger",  L"R-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoTriggerFireRT },
    { L"LMB",             L"R Trigger",    L"R-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoTriggerFireRT },
    { L"\x041B\x041A\x041C", L"R Trigger", L"R-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoTriggerFireRT }, // ЛКМ
    // Aim / Boost / Secondary (Left Trigger)
    { L"Right Mouse",     L"L Trigger",    L"L-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoAimScopeLT },
    { L"RightMouseButton",L"L Trigger",    L"L-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoAimScopeLT },
    { L"Right Mouse Button", L"L Trigger", L"L-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoAimScopeLT },
    { L"RMB",             L"L Trigger",    L"L-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoAimScopeLT },
    { L"\x041F\x041A\x041C", L"L Trigger", L"L-\x043A\x0443\x0440\x043E\x043A", nullptr, nullptr, kVRIcoAimScopeLT }, // ПКМ
    // Weapon wheel / switch
    { L"Mouse Wheel",     L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", L"Y", L"Y", kVRIcoWeaponArc },
    { L"PageUp",          L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", L"Y", L"Y", kVRIcoWeaponArc },
    { L"Page Up",         L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", L"Y", L"Y", kVRIcoWeaponArc },
    { L"Page Up/Page Down", L"Hold B",     L"\x0423\x0434\x0435\x0440\x0436. B", L"Y", L"Y", kVRIcoWeaponArc },
    { L"\x041A\x043E\x043B\x0435\x0441\x043E \x043C\x044B\x0448\x0438", L"Hold B", L"\x0423\x0434\x0435\x0440\x0436. B", L"Y", L"Y", kVRIcoWeaponArc },
    // Menu / Movement
    { L"Escape",          L"Menu",         L"\x041C\x0435\x043D\x044E", nullptr, nullptr, kVRIcoNone },
    { L"Esc",             L"Menu",         L"\x041C\x0435\x043D\x044E", nullptr, nullptr, kVRIcoNone },
    { L"W",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"A",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"S",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"D",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"W, A, S, D",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"W, S, A, D",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"Arrow Keys",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoNone },
    { L"Mouse",           L"R Hand",       L"\x041F\x0440\x0430\x0432\x0430\x044F \x0440\x0443\x043A\x0430", nullptr, nullptr, kVRIcoNone },
};

inline bool HasCyrillic(const std::wstring& s)
{
    for (wchar_t c : s)
        if (c >= 0x0400 && c <= 0x04FF) return true;
    return false;
}

inline const wchar_t* MapKey(const std::wstring& key, bool ru, bool gripUse, bool gripAbilities,
                             bool vehicle, bool turret, bool transformGesture, VRIconKind& outIcon)
{
    if (gripUse && !_wcsicmp(key.c_str(), L"E")) {
        outIcon = turret ? kVRIcoTurretSteer : kVRIcoGripX;
        return ru ? L"\x0425\x0432\x0430\x0442" : L"Grip";   // Хват / Grip
    }
    if (!_wcsicmp(key.c_str(), L"F")) {
        outIcon = kVRIcoChestTransform;
        if (transformGesture)
            return ru ? L"L-\x0441\x0442\x0438\x043A / \x0440\x0430\x0437\x0432\x0435\x0441\x0442\x0438 \x0440\x0443\x043A\x0438"
                      : L"L Stick / Spread Hands";
        return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
    }
    if (vehicle && (!_wcsicmp(key.c_str(), L"Right Mouse") || !_wcsicmp(key.c_str(), L"RightMouseButton") ||
                    !_wcsicmp(key.c_str(), L"Right Mouse Button") || !_wcsicmp(key.c_str(), L"RMB") ||
                    !_wcsicmp(key.c_str(), L"\x041F\x041A\x041C"))) {
        outIcon = kVRIcoBoostSteerLT;
        return ru ? L"L-\x043A\x0443\x0440\x043E\x043A (\x0423\x0441\x043A\x043E\x0440\x0435\x043D\x0438\x0435)" : L"L Trigger (Boost)";
    }
    if (turret && (!_wcsicmp(key.c_str(), L"Mouse") || !_wcsicmp(key.c_str(), L"W, A, S, D"))) {
        outIcon = kVRIcoTurretSteer;
        return ru ? L"\x0420\x0443\x043A\x043E\x044F\x0442\x043A\x0438 \x0442\x0443\x0440\x0435\x043B\x0438" : L"Turret Handles";
    }
    for (const KeyMap& k : kKeys) {
        if (!_wcsicmp(k.key, key.c_str())) {
            if (k.icon != kVRIcoNone) outIcon = k.icon;
            if (gripAbilities && k.enGrip) return ru ? k.ruGrip : k.enGrip;
            return ru ? k.ru : k.en;
        }
    }
    return nullptr;
}

inline bool RewritePromptW(const std::wstring& w, std::wstring& out, VRIconKind& outIcon,
                           bool gripUse, bool gripAbilities, bool vehicle, bool turret,
                           bool transformGesture, bool englishPref,
                           void (*onUnknown)(const std::wstring&) = nullptr)
{
    out.clear();
    outIcon = kVRIcoNone;
    const bool hasCyr = HasCyrillic(w);
    const bool hasLat = w.find(L"Press ") != std::wstring::npos || w.find(L"Hold ") != std::wstring::npos ||
                        w.find(L" to ") != std::wstring::npos || w.find(L" for ") != std::wstring::npos;
    const bool ru = hasCyr || (!hasLat && !englishPref);
    bool changed = false;
    const int len = (int)w.size();
    const wchar_t* s = w.c_str();
    int i = 0;

    static const wchar_t* kVerbs[] = {
        L"Press ", L"Hold ", L"press ", L"hold ", L"Tap ", L"tap ",
        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 ",       // Нажмите
        L"\x043D\x0430\x0436\x043C\x0438\x0442\x0435 ",       // нажмите
        L"\x0423\x0434\x0435\x0440\x0436\x0438\x0432\x0430\x0439\x0442\x0435 ", // Удерживайте
        L"\x0443\x0434\x0435\x0440\x0436\x0438\x0432\x0430\x0439\x0442\x0435 ", // удерживайте
        L"\x0416\x043C\x0438\x0442\x0435 ",                   // Жмите
    };

    while (i < len) {
        if (!wcsncmp(s + i, L"<font ", 6)) {
            const wchar_t* gt = wcschr(s + i, L'>');
            const wchar_t* close = gt ? wcsstr(gt, L"</font>") : nullptr;
            if (gt && close && close - gt - 1 <= 28) {
                std::wstring key(gt + 1, close);
                VRIconKind ico = kVRIcoNone;
                if (const wchar_t* b = MapKey(key, ru, gripUse, gripAbilities, vehicle, turret, transformGesture, ico)) {
                    out.append(s + i, gt + 1);
                    out += b;
                    i = (int)(close - s);
                    if (outIcon == kVRIcoNone && ico != kVRIcoNone) outIcon = ico;
                    changed = true;
                    continue;
                }
                if (!key.empty() && onUnknown) onUnknown(key);
            }
        }
        bool matchedVerb = false;
        for (const wchar_t* verb : kVerbs) {
            size_t vl = wcslen(verb);
            if (i + (int)vl >= len || wcsncmp(s + i, verb, vl)) continue;
            if (i > 0 && iswalpha(s[i - 1])) continue;
            int k = i + (int)vl, e = k;
            while (e < len && s[e] != L' ' && s[e] != L'<' && s[e] != L',' && s[e] != L'.' && e - k < 16) e++;
            if (e > k) {
                VRIconKind ico = kVRIcoNone;
                if (const wchar_t* b = MapKey(std::wstring(s + k, s + e), ru, gripUse, gripAbilities, vehicle, turret, transformGesture, ico)) {
                    out.append(s + i, s + k);
                    out += b;
                    i = e;
                    if (outIcon == kVRIcoNone && ico != kVRIcoNone) outIcon = ico;
                    changed = true;
                    matchedVerb = true;
                    break;
                }
            }
        }
        if (matchedVerb) continue;
        out += s[i++];
    }

    if (changed && (out.find(L" or ") != std::wstring::npos || out.find(L" \x0438\x043B\x0438 ") != std::wstring::npos)) {
        static const std::wregex orSame(L"(<font[^>]*>([^<]+)</font>)( (?:or|\x0438\x043B\x0438) (?:use )?(?:the )?<font[^>]*>\\2</font>)+");
        static const std::wregex orSameParen(L"(<font[^>]*>([^<]+)</font>) \\((?:or|\x0438\x043B\x0438) <font[^>]*>\\2</font>(?: (?:or|\x0438\x043B\x0438) <font[^>]*>\\2</font>)*\\)");
        out = std::regex_replace(std::regex_replace(out, orSameParen, L"$1"), orSame, L"$1");
    }
    return changed;
}

}  // namespace vrprompt
