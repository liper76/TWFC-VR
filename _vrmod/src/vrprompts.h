#pragma once
// Context-aware RU + EN VR prompt rewriter & dynamic Texture2D icon table for TWFC-VR.
// Rewrites both PC keyboard/mouse strings and Xbox gamepad button tokens ({ButtonA}, {a}, <img ...Gamepad_...>)
// into accurate TWFC VR controls & gestures, and maps UI_GFxGamepadButtons_p.* textures to crisp VR badges.
// All Cyrillic literals use exact UTF-16 hex escapes for MSVC code-page safety.
#include "common.h"
#include "vricons.h"
#include "vr_kenney_atlas.h"
#include <string>
#include <vector>
#include <regex>
#include <ctype.h>
#include <wctype.h>
#include <string.h>

enum VRIconProfile {
    kProfRobot = 0,
    kProfVehicle,
    kProfJet,
    kProfTurret,
};

enum VRBtnSlot {
    kSlotNone = -1,
    kSlotA = 0,
    kSlotB,
    kSlotX,
    kSlotY,
    kSlotLB,
    kSlotRB,
    kSlotLT,
    kSlotRT,
    kSlotL3,
    kSlotR3,
    kSlotLS,
    kSlotRS,
    kSlotDUp,
    kSlotDDown,
    kSlotDLeft,
    kSlotDRight,
    kSlotStart,
    kSlotBack,
};

enum VRHardwareInput {
    kHwNone = 0,
    kHwBtnA,
    kHwBtnB,
    kHwBtnX,
    kHwBtnY,
    kHwGripL,
    kHwGripR,
    kHwTrigL,
    kHwTrigR,
    kHwStickL,
    kHwStickLPress,
    kHwStickR,
    kHwStickRPress,
    kHwStickRVert,
    kHwMenu,
    kHwView,
    kHwGestureSwing,
    kHwGestureWrist,
    kHwGestureSpread,
    kHwGestureHandAim,
    kHwGestureLook,
    kHwCount
};

struct VRIconSpec {
    VRIconKind kind;
    VRHardwareInput hw;
    char handTag;
    const wchar_t* labelLarge;
    const wchar_t* labelSmall;
};

namespace vrprompt {

inline char HandTagForHardwareInput(VRHardwareInput hw, VRControllerType ctrl)
{
    if (ctrl == kCtrlIndex) {
        if (hw == kHwBtnA || hw == kHwBtnB) return 'R';
        if (hw == kHwBtnX || hw == kHwBtnY) return 'L';
    } else if (ctrl == kCtrlWMR) {
        if (hw == kHwBtnA) return 'R';
        if (hw == kHwBtnX) return 'L';
    }
    return 0;
}

inline KenneyGlyphId GlyphForHardwareInput(VRHardwareInput hw, VRControllerType ctrl)
{
    switch (hw) {
    case kHwGestureSwing:   return kKgGestureSwing;
    case kHwGestureSpread:  return kKgGestureSpread;
    case kHwGestureWrist:   return kKgGestureWrist;
    case kHwGestureHandAim: return kKgGestureHandAim;
    case kHwGestureLook:    return kKgGestureLook;
    default: break;
    }
    switch (ctrl) {
    case kCtrlIndex:
        switch (hw) {
        case kHwBtnA:        return kKgIndexA;
        case kHwBtnB:        return kKgIndexB;
        case kHwBtnX:        return kKgIndexA; // left hand A on Index
        case kHwBtnY:        return kKgIndexB; // left hand B on Index
        case kHwGripL:       return kKgFrameGripL;
        case kHwGripR:       return kKgFrameGripR;
        case kHwTrigL:       return kKgIndexTrigL;
        case kHwTrigR:       return kKgIndexTrigR;
        case kHwStickL:      return kKgIndexStickL;
        case kHwStickLPress: return kKgIndexStickLPress;
        case kHwStickR:      return kKgIndexStickR;
        case kHwStickRPress: return kKgIndexStickRPress;
        case kHwStickRVert:  return kKgIndexStickRVert;
        case kHwMenu:        return kKgIndexTrackPress;
        case kHwView:        return kKgIndexTrack;
        default:             return kKgNone;
        }
    case kCtrlPSVR2:
        switch (hw) {
        case kHwBtnA:        return kKgPsCross;
        case kHwBtnB:        return kKgPsCircle;
        case kHwBtnX:        return kKgPsSquare;
        case kHwBtnY:        return kKgPsTriangle;
        case kHwGripL:       return kKgPsL1;
        case kHwGripR:       return kKgPsR1;
        case kHwTrigL:       return kKgPsL2;
        case kHwTrigR:       return kKgPsR2;
        case kHwStickL:      return kKgPsStickL;
        case kHwStickLPress: return kKgPsStickLPress;
        case kHwStickR:      return kKgPsStickR;
        case kHwStickRPress: return kKgPsStickRPress;
        case kHwStickRVert:  return kKgPsStickRVert;
        case kHwMenu:        return kKgPsOptions;
        case kHwView:        return kKgPsCreate;
        default:             return kKgNone;
        }
    case kCtrlPico:
        switch (hw) {
        case kHwBtnA:        return kKgFrameA;
        case kHwBtnB:        return kKgFrameB;
        case kHwBtnX:        return kKgFrameX;
        case kHwBtnY:        return kKgFrameY;
        case kHwGripL:       return kKgFrameGripL;
        case kHwGripR:       return kKgFrameGripR;
        case kHwTrigL:       return kKgFrameTrigL;
        case kHwTrigR:       return kKgFrameTrigR;
        case kHwStickL:      return kKgFrameStickL;
        case kHwStickLPress: return kKgFrameStickLPress;
        case kHwStickR:      return kKgFrameStickR;
        case kHwStickRPress: return kKgFrameStickRPress;
        case kHwStickRVert:  return kKgFrameStickRVert;
        case kHwMenu:        return kKgFrameMenu;
        case kHwView:        return kKgFrameView;
        default:             return kKgNone;
        }
    case kCtrlWMR:
        switch (hw) {
        case kHwBtnA:        return kKgIndexTrackPress; // right trackpad click
        case kHwBtnB:        return kKgFrameMenu;       // right menu
        case kHwBtnX:        return kKgIndexTrackPress; // left trackpad click
        case kHwBtnY:        return kKgFrameStickLPress;
        case kHwGripL:       return kKgFrameGripL;
        case kHwGripR:       return kKgFrameGripR;
        case kHwTrigL:       return kKgFrameTrigL;
        case kHwTrigR:       return kKgFrameTrigR;
        case kHwStickL:      return kKgFrameStickL;
        case kHwStickLPress: return kKgFrameStickLPress;
        case kHwStickR:      return kKgFrameStickR;
        case kHwStickRPress: return kKgFrameStickRPress;
        case kHwStickRVert:  return kKgFrameStickRVert;
        case kHwMenu:        return kKgFrameMenu;
        case kHwView:        return kKgFrameView;
        default:             return kKgNone;
        }
    case kCtrlQuest:
    default:
        switch (hw) {
        case kHwBtnA:        return kKgQuestA;
        case kHwBtnB:        return kKgQuestB;
        case kHwBtnX:        return kKgQuestX;
        case kHwBtnY:        return kKgQuestY;
        case kHwGripL:       return kKgQuestGripL;
        case kHwGripR:       return kKgQuestGripR;
        case kHwTrigL:       return kKgQuestTrigL;
        case kHwTrigR:       return kKgQuestTrigR;
        case kHwStickL:      return kKgQuestStickL;
        case kHwStickLPress: return kKgQuestStickLPress;
        case kHwStickR:      return kKgQuestStickR;
        case kHwStickRPress: return kKgQuestStickRPress;
        case kHwStickRVert:  return kKgQuestStickRVert;
        case kHwMenu:        return kKgQuestMenu;
        case kHwView:        return kKgQuestMenu;
        default:             return kKgNone;
        }
    }
}

inline VRHardwareInput HardwareInputForIconKind(VRIconKind kind, bool gripUse, bool gripAbilities)
{
    switch (kind) {
    case kVRIcoButtonA:      return kHwBtnA;
    case kVRIcoBeltGrenade:  return gripAbilities ? kHwBtnB : kHwBtnY;
    case kVRIcoGripX:        return gripUse ? kHwGripR : kHwBtnX;
    case kVRIcoWeaponArc:    return gripAbilities ? kHwBtnY : kHwBtnB;
    case kVRIcoAbilityLB:    return gripAbilities ? kHwGripL : kHwStickRPress;
    case kVRIcoAbilityRB:    return gripAbilities ? kHwGripR : kHwBtnB;
    case kVRIcoDashSprint:   return gripAbilities ? kHwGripR : kHwBtnB;
    case kVRIcoAimScopeLT:   return kHwTrigL;
    case kVRIcoBoostSteerLT: return kHwTrigL;
    case kVRIcoTriggerFireRT:return kHwTrigR;
    case kVRIcoChestTransform:return kHwStickLPress;
    case kVRIcoSwing:        return kHwGestureSwing;
    case kVRIcoStickMove:    return kHwStickL;
    case kVRIcoStickTurn:    return kHwStickR;
    case kVRIcoStickCrouch:  return kHwBtnY;
    case kVRIcoWristWatch:   return kHwGestureWrist;
    case kVRIcoMenuStart:    return kHwMenu;
    case kVRIcoMenuBack:     return kHwView;
    case kVRIcoTurretSteer:  return kHwGestureHandAim;
    case kVRIcoTurretSteerL:
    case kVRIcoTurretSteerR: return kHwGripL;
    default:                 return kHwNone;
    }
}

inline const wchar_t* BtnNameW(VRHardwareInput hw, VRControllerType ctrl, bool ru)
{
    if (ctrl == kCtrlPSVR2) {
        switch (hw) {
        case kHwBtnA:        return L"\x00D7"; // ×
        case kHwBtnB:        return L"\x25CB"; // ○
        case kHwBtnX:        return L"\x25A1"; // □
        case kHwBtnY:        return L"\x25B3"; // △
        case kHwGripL:       return L"L1";
        case kHwGripR:       return L"R1";
        case kHwTrigL:       return L"L2";
        case kHwTrigR:       return L"R2";
        case kHwStickL:      return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
        case kHwStickLPress: return L"L3";
        case kHwStickR:      return ru ? L"R-\x0441\x0442\x0438\x043A" : L"R Stick";
        case kHwStickRPress: return L"R3";
        case kHwMenu:        return L"Options";
        case kHwView:        return L"Create";
        default:             return L"";
        }
    }
    if (ctrl == kCtrlIndex) {
        switch (hw) {
        case kHwBtnA:        return L"R-A";
        case kHwBtnB:        return L"R-B";
        case kHwBtnX:        return L"L-A";
        case kHwBtnY:        return L"L-B";
        case kHwGripL:       return ru ? L"L-\x0445\x0432\x0430\x0442" : L"L Grip";
        case kHwGripR:       return ru ? L"R-\x0445\x0432\x0430\x0442" : L"R Grip";
        case kHwTrigL:       return ru ? L"L-\x043A\x0443\x0440\x043E\x043A" : L"LT";
        case kHwTrigR:       return ru ? L"R-\x043A\x0443\x0440\x043E\x043A" : L"RT";
        case kHwStickL:      return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
        case kHwStickLPress: return L"L3";
        case kHwStickR:      return ru ? L"R-\x0441\x0442\x0438\x043A" : L"R Stick";
        case kHwStickRPress: return L"R3";
        case kHwMenu:        return L"L-Pad";
        case kHwView:        return L"L-Pad";
        default:             return L"";
        }
    }
    if (ctrl == kCtrlWMR) {
        switch (hw) {
        case kHwBtnA:        return L"R-Pad";
        case kHwBtnB:        return L"R-Menu";
        case kHwBtnX:        return L"L-Pad";
        case kHwBtnY:        return L"L3";
        case kHwGripL:       return ru ? L"L-\x0445\x0432\x0430\x0442" : L"L Grip";
        case kHwGripR:       return ru ? L"R-\x0445\x0432\x0442" : L"R Grip";
        case kHwTrigL:       return ru ? L"L-\x043A\x0443\x0440\x043E\x043A" : L"LT";
        case kHwTrigR:       return ru ? L"R-\x043A\x0443\x0440\x043E\x043A" : L"RT";
        case kHwStickL:      return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
        case kHwStickLPress: return L"L3";
        case kHwStickR:      return ru ? L"R-\x0441\x0442\x0438\x043A" : L"R Stick";
        case kHwStickRPress: return L"R3";
        case kHwMenu:        return L"L-Menu";
        case kHwView:        return L"L-Menu";
        default:             return L"";
        }
    }
    // Quest / Pico default
    switch (hw) {
    case kHwBtnA:        return L"A";
    case kHwBtnB:        return L"B";
    case kHwBtnX:        return L"X";
    case kHwBtnY:        return L"Y";
    case kHwGripL:       return ru ? L"L-\x0445\x0432\x0430\x0442" : L"L Grip";
    case kHwGripR:       return ru ? L"R-\x0445\x0432\x0430\x0442" : L"R Grip";
    case kHwTrigL:       return ru ? L"L-\x043A\x0443\x0440\x043E\x043A" : L"L Trigger";
    case kHwTrigR:       return ru ? L"R-\x043A\x0443\x0440\x043E\x043A" : L"R Trigger";
    case kHwStickL:      return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
    case kHwStickLPress: return L"L3";
    case kHwStickR:      return ru ? L"R-\x0441\x0442\x0438\x043A" : L"R Stick";
    case kHwStickRPress: return L"R3";
    case kHwMenu:        return ru ? L"\x041C\x0435\x043D\x044E" : L"Menu";
    case kHwView:        return ru ? L"\x041E\x0431\x0437\x043E\x0440" : L"View";
    default:             return L"";
    }
}

inline VRIconProfile ActiveVRIconProfile()
{
    if (WeaponsOnTurret()) return kProfTurret;
    if (IKPawnIsVehicle()) return IKVehicleIsJet() ? kProfJet : kProfVehicle;
    return kProfRobot;
}

// Accurate TWFC-VR hardware button specs for UI_GFxGamepadButtons_p.* replacement
inline VRIconSpec SpecForSlot(VRBtnSlot slot, VRIconProfile prof, bool gripUse, bool gripAbilities, bool en,
                              VRControllerType ctrl = kCtrlQuest)
{
    auto L = [&](const wchar_t* ru, const wchar_t* eng) { return en ? eng : ru; };
    auto mk = [&](VRIconKind k, VRHardwareInput hw, const wchar_t* lg, const wchar_t* sm) -> VRIconSpec {
        return { k, hw, HandTagForHardwareInput(hw, ctrl), lg, sm };
    };
    switch (slot) {
    case kSlotA:
        if (prof == kProfJet)
            return mk(kVRIcoButtonA, kHwBtnA, L(L"\x0412\x0412\x0415\x0420\x0425 A", L"UP A"), L"A");
        return mk(kVRIcoButtonA, kHwBtnA, L(L"\x041F\x0420\x042B\x0416. A", L"JUMP A"), L"A");
    case kSlotB:
        if (prof == kProfJet)
            return mk(kVRIcoStickCrouch, kHwBtnY, L(L"\x0412\x041D\x0418\x0417 Y", L"DOWN Y"), L"Y");
        if (gripAbilities)
            return mk(kVRIcoBeltGrenade, kHwBtnB, L(L"\x0413\x0420\x0410\x041D. B", L"GREN B"), L"B");
        return mk(kVRIcoBeltGrenade, kHwBtnY, L(L"\x0413\x0420\x0410\x041D. Y", L"GREN Y"), L"Y");
    case kSlotX:
        if (gripUse)
            return mk(kVRIcoGripX, kHwGripR, L(L"\x0425\x0412\x0410\x0422 / X", L"GRIP / X"), L"X");
        return mk(kVRIcoGripX, kHwBtnX, L(L"\x041A\x041D\x041E\x041F\x041A\x0410 X", L"HOLD X"), L"X");
    case kSlotY:
        if (gripAbilities)
            return mk(kVRIcoWeaponArc, kHwBtnY, L(L"\x041E\x0420\x0423\x0416. Y", L"WEAP Y"), L"Y");
        if (prof == kProfVehicle || prof == kProfJet)
            return mk(kVRIcoWeaponArc, kHwStickR, L(L"\x0421\x0422\x0418\x041A R", L"STICK R"), L"R");
        return mk(kVRIcoWeaponArc, kHwBtnB, L(L"\x0414\x0423\x0413\x0410 B", L"ARC B"), L"B");
    case kSlotLB:
        if (prof == kProfTurret)
            return mk(kVRIcoTurretSteerL, kHwStickL, L(L"\x041B\x0415\x0412\x041E L", L"LEFT L"), L"L");
        if (gripAbilities)
            return mk(kVRIcoAbilityLB, kHwGripL, L(L"\x0425\x0412\x0410\x0422 L", L"GRIP L"), L"LG");
        return mk(kVRIcoAbilityLB, kHwStickRPress, L(L"\x0410\x0411\x0418\x041B. R3", L"ABIL R3"), L"R3");
    case kSlotRB:
        if (prof == kProfTurret)
            return mk(kVRIcoTurretSteerR, kHwStickL, L(L"\x041F\x0420\x0410\x0412\x041E L", L"RIGHT L"), L"L");
        if (gripAbilities)
            return mk(kVRIcoAbilityRB, kHwGripR, L(L"\x0425\x0412\x0410\x0422 R", L"GRIP R"), L"RG");
        if (prof == kProfVehicle || prof == kProfJet)
            return mk(kVRIcoDashSprint, kHwBtnB, L(L"\x0422\x0423\x0420\x0411\x041E B", L"TURBO B"), L"B");
        return mk(kVRIcoAbilityRB, kHwBtnB, L(L"\x0423\x041C\x0415\x041D\x0418\x0415 B", L"ABIL B"), L"B");
    case kSlotLT:
        if (prof == kProfVehicle || prof == kProfJet)
            return mk(kVRIcoBoostSteerLT, kHwTrigL, L(L"\x0411\x0423\x0421\x0422 LT", L"BOOST LT"), L"LT");
        return mk(kVRIcoAimScopeLT, kHwTrigL, L(L"\x041F\x0420\x0418\x0426\x0415\x041B", L"AIM LT"), L"LT");
    case kSlotRT:
        return mk(kVRIcoTriggerFireRT, kHwTrigR, L(L"\x041E\x0413\x041E\x041D\x042C RT", L"FIRE RT"), L"RT");
    case kSlotL3:
        return mk(kVRIcoChestTransform, kHwStickLPress, L(L"\x0422\x0420\x0410\x041D\x0421\x0424.", L"TRANSF"), L"L3");
    case kSlotR3:
        return mk(kVRIcoSwing, kHwGestureSwing, L(L"\x0412\x0417\x041C\x0410\x0425", L"SWING"), nullptr);
    case kSlotLS:
        return mk(kVRIcoStickMove, kHwStickL, L(L"\x0425\x041E\x0414\x042C\x0411\x0410", L"MOVE"), L"L");
    case kSlotRS:
        return mk(kVRIcoStickTurn, kHwStickR, L(L"\x041F\x041E\x0412\x041E\x0420.", L"TURN"), L"R");
    case kSlotDLeft:
    case kSlotDRight:
    case kSlotDUp:
    case kSlotDDown:
        return mk(kVRIcoWristWatch, kHwBtnY, L(L"\x0417\x0410\x041F\x042F\x0421\x0422\x042C\x0415", L"WRIST"), L"Y");
    case kSlotStart:
        return mk(kVRIcoMenuStart, kHwMenu, L(L"\x041C\x0415\x041D\x042E", L"MENU"), nullptr);
    case kSlotBack:
        return mk(kVRIcoMenuBack, kHwView, L(L"\x041E\x0411\x0417\x041E\x0420", L"VIEW"), nullptr);
    default:
        return mk(kVRIcoButtonA, kHwBtnA, L"VR", L"VR");
    }
}

struct KeyMap {
    const wchar_t* key;
    const wchar_t* en;
    const wchar_t* ru;
    const wchar_t* enGrip;
    const wchar_t* ruGrip;
    VRIconKind icon;
};

// Matches both PC keyboard/mouse names and Xbox button token names inside <font>, {Token}, or plain prompts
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
    // Main Ability (RB)
    { L"Shift",           L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"LeftShift",       L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"Left Shift",      L"Tap B",        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    { L"\x041B\x0435\x0432\x044B\x0439 Shift", L"Tap B", L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B", L"R Grip", L"R-\x0445\x0432\x0430\x0442", kVRIcoAbilityRB },
    // Second Ability (LB)
    { L"Ctrl",            L"Hold R3",      L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"Control",         L"Hold R3",      L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"LeftControl",     L"Hold R3",      L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"Left Ctrl",       L"Hold R3",      L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    { L"\x041B\x0435\x0432\x044B\x0439 Ctrl", L"Hold R3", L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)", L"L Grip", L"L-\x0445\x0432\x0430\x0442", kVRIcoAbilityLB },
    // Grenade (Wrist dock or Y)
    { L"G",               L"Y / Wrist",    L"Y / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435", L"B / Wrist", L"B / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435", kVRIcoBeltGrenade },
    { L"V",               L"Y / Wrist",    L"Y / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435", L"B / Wrist", L"B / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435", kVRIcoBeltGrenade },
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
    // Misc keys that UE3 sometimes binds/emits on PC
    { L"Tab",             L"Menu",         L"\x041C\x0435\x043D\x044E", nullptr, nullptr, kVRIcoMenuBack },
    { L"Escape",          L"Menu",         L"\x041C\x0435\x043D\x044E", nullptr, nullptr, kVRIcoMenuStart },
    { L"Esc",             L"Menu",         L"\x041C\x0435\x043D\x044E", nullptr, nullptr, kVRIcoMenuStart },
    { L"W",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"A",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"S",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"D",               L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"W, A, S, D",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"W, S, A, D",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"Arrow Keys",      L"L Stick",      L"L-\x0441\x0442\x0438\x043A", nullptr, nullptr, kVRIcoStickMove },
    { L"Mouse",           L"R Hand",       L"\x041F\x0440\x0430\x0432\x0430\x044F \x0440\x0443\x043A\x0430", nullptr, nullptr, kVRIcoNone },
    { L"0",               L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", nullptr, nullptr, kVRIcoWeaponArc },
    { L"[",               L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", nullptr, nullptr, kVRIcoWeaponArc },
    { L"]",               L"Hold B",       L"\x0423\x0434\x0435\x0440\x0436. B", nullptr, nullptr, kVRIcoWeaponArc },
};

inline bool HasCyrillic(const std::wstring& s)
{
    for (wchar_t c : s)
        if (c >= 0x0400 && c <= 0x04FF) return true;
    return false;
}

inline VRBtnSlot SlotForToken(const std::wstring& tok)
{
    auto eq = [&](const wchar_t* s) { return !_wcsicmp(tok.c_str(), s); };
    if (eq(L"ButtonA") || eq(L"FaceButtonA") || eq(L"Gamepad_A") || eq(L"a")) return kSlotA;
    if (eq(L"ButtonB") || eq(L"FaceButtonB") || eq(L"Gamepad_B") || eq(L"b")) return kSlotB;
    if (eq(L"ButtonX") || eq(L"FaceButtonX") || eq(L"Gamepad_X") || eq(L"x")) return kSlotX;
    if (eq(L"ButtonY") || eq(L"FaceButtonY") || eq(L"Gamepad_Y") || eq(L"y")) return kSlotY;
    if (eq(L"ButtonL1") || eq(L"ButtonLB") || eq(L"LeftShoulder") || eq(L"Gamepad_L1") || eq(L"lb") || eq(L"l1")) return kSlotLB;
    if (eq(L"ButtonR1") || eq(L"ButtonRB") || eq(L"RightShoulder") || eq(L"Gamepad_R1") || eq(L"rb") || eq(L"r1")) return kSlotRB;
    if (eq(L"ButtonL2") || eq(L"ButtonLT") || eq(L"LeftTrigger") || eq(L"Gamepad_L2") || eq(L"lt") || eq(L"l2")) return kSlotLT;
    if (eq(L"ButtonR2") || eq(L"ButtonRT") || eq(L"RightTrigger") || eq(L"Gamepad_R2") || eq(L"rt") || eq(L"r2")) return kSlotRT;
    if (eq(L"ButtonL3") || eq(L"Gamepad_L3") || eq(L"LeftThumb") || eq(L"l3") || eq(L"ls_click")) return kSlotL3;
    if (eq(L"ButtonR3") || eq(L"Gamepad_R3") || eq(L"RightThumb") || eq(L"r3") || eq(L"rs_click")) return kSlotR3;
    if (eq(L"LStick") || eq(L"LeftStick") || eq(L"Gamepad_LS") || eq(L"ls")) return kSlotLS;
    if (eq(L"RStick") || eq(L"RightStick") || eq(L"Gamepad_RS") || eq(L"rs")) return kSlotRS;
    if (eq(L"DpadLeft") || eq(L"Gamepad_DLEFT") || eq(L"dleft")) return kSlotDLeft;
    if (eq(L"DpadRight") || eq(L"Gamepad_DRIGHT") || eq(L"dright")) return kSlotDRight;
    if (eq(L"DpadUp") || eq(L"Gamepad_DUP") || eq(L"dup")) return kSlotDUp;
    if (eq(L"DpadDown") || eq(L"Gamepad_DDOWN") || eq(L"ddown")) return kSlotDDown;
    if (eq(L"ButtonStart") || eq(L"Gamepad_START") || eq(L"start")) return kSlotStart;
    if (eq(L"ButtonBack") || eq(L"Gamepad_BACK") || eq(L"back")) return kSlotBack;
    return kSlotNone;
}

inline VRBtnSlot SlotForTexturePath(const char* path)
{
    if (!path || !*path) return kSlotNone;
    auto has = [&](const char* tok) {
        const size_t nl = strlen(tok);
        for (const char* p = path; *p; p++) {
            size_t j = 0;
            while (j < nl && p[j] && tolower((unsigned char)p[j]) == tolower((unsigned char)tok[j])) j++;
            if (j == nl) return true;
        }
        return false;
    };
    auto endsWithCI = [&](const char* sfx) {
        size_t pl = strlen(path), sl = strlen(sfx);
        if (pl < sl) return false;
        return !_stricmp(path + pl - sl, sfx);
    };
    if (has("ButtonStart") || has("Gamepad_START") || endsWithCI("_Start")) return kSlotStart;
    if (has("ButtonBack") || has("Gamepad_BACK") || endsWithCI("_Back")) return kSlotBack;
    if (has("GamepadButtonL3") || has("Gamepad_L3") || has("LeftThumb") || has("LStickClick") || endsWithCI("_L3")) return kSlotL3;
    if (has("GamepadButtonR3") || has("Gamepad_R3") || has("RightThumb") || has("RStickClick") || endsWithCI("_R3")) return kSlotR3;
    if (has("GamepadLeftStick") || has("Gamepad_LS") || has("LeftStick") || endsWithCI("_LS")) return kSlotLS;
    if (has("GamepadRightStick") || has("Gamepad_RS") || has("RightStick") || endsWithCI("_RS")) return kSlotRS;
    if (has("GamepadDpadLeft") || has("Gamepad_DLEFT") || has("DPad_Left")) return kSlotDLeft;
    if (has("GamepadDpadRight") || has("Gamepad_DRIGHT") || has("DPad_Right")) return kSlotDRight;
    if (has("GamepadDpadUp") || has("Gamepad_DUP") || has("DPad_Up")) return kSlotDUp;
    if (has("GamepadDpadDown") || has("Gamepad_DDOWN") || has("DPad_Down")) return kSlotDDown;
    if (has("FaceButtonA") || has("Gamepad_A") || has("ButtonA") || endsWithCI("_A")) return kSlotA;
    if (has("FaceButtonB") || has("Gamepad_B") || has("ButtonB") || endsWithCI("_B")) return kSlotB;
    if (has("FaceButtonX") || has("Gamepad_X") || has("ButtonX") || endsWithCI("_X")) return kSlotX;
    if (has("FaceButtonY") || has("Gamepad_Y") || has("ButtonY") || endsWithCI("_Y")) return kSlotY;
    if (has("ButtonLB") || has("Gamepad_L1") || has("LeftShoulder") || has("Bumper_L")) return kSlotLB;
    if (has("ButtonRB") || has("Gamepad_R1") || has("RightShoulder") || has("Bumper_R")) return kSlotRB;
    if (has("ButtonLT") || has("Gamepad_L2") || has("LeftTrigger") || has("Trigger_L")) return kSlotLT;
    if (has("ButtonRT") || has("Gamepad_R2") || has("RightTrigger") || has("Trigger_R")) return kSlotRT;
    return kSlotNone;
}

inline const wchar_t* LabelForSlotToken(VRBtnSlot slot, bool ru, bool gripUse, bool gripAbilities,
                                        bool vehicle, bool jet, bool turret, bool transformGesture, VRIconKind& outIcon)
{
    const VRControllerType ctrl = VRActiveController();
    switch (slot) {
    case kSlotA:
        outIcon = kVRIcoButtonA;
        if (jet) return (ctrl == kCtrlPSVR2) ? (ru ? L"\x00D7 (\x0412\x0432\x0435\x0440\x0445)" : L"\x00D7 (Ascend)")
                                             : (ru ? L"A (\x0412\x0432\x0435\x0440\x0445)" : L"A (Ascend)");
        return BtnNameW(kHwBtnA, ctrl, ru);
    case kSlotB:
        outIcon = kVRIcoBeltGrenade;
        if (jet) return (ctrl == kCtrlPSVR2) ? (ru ? L"\x25B3 / R-\x0441\x0442\x0438\x043A \x2193" : L"\x25B3 / R-Stick \x2193")
                                             : (ru ? L"Y / R-\x0441\x0442\x0438\x043A \x2193" : L"Y / R-Stick \x2193");
        if (ctrl == kCtrlPSVR2)
            return gripAbilities ? (ru ? L"\x25CB / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"\x25CB / Wrist")
                                 : (ru ? L"\x25B3 / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"\x25B3 / Wrist");
        return gripAbilities ? (ru ? L"B / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"B / Wrist")
                             : (ru ? L"Y / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"Y / Wrist");
    case kSlotX:
        outIcon = turret ? kVRIcoTurretSteer : kVRIcoGripX;
        if (ctrl == kCtrlPSVR2)
            return gripUse ? (ru ? L"R1 / \x25A1" : L"R1 / \x25A1") : L"\x25A1";
        return gripUse ? (ru ? L"\x0425\x0432\x0430\x0442 / X" : L"Grip / X") : BtnNameW(kHwBtnX, ctrl, ru);
    case kSlotY:
        outIcon = kVRIcoWeaponArc;
        if (gripAbilities) return BtnNameW(kHwBtnY, ctrl, ru);
        if (vehicle || jet) return ru ? L"R-\x0441\x0442\x0438\x043A \x2191/\x2193" : L"R-Stick \x2191/\x2193";
        if (ctrl == kCtrlPSVR2) return ru ? L"\x0423\x0434\x0435\x0440\x0436. \x25CB" : L"Hold \x25CB";
        return ru ? L"\x0423\x0434\x0435\x0440\x0436. B" : L"Hold B";
    case kSlotLB:
        outIcon = kVRIcoAbilityLB;
        if (gripAbilities) return BtnNameW(kHwGripL, ctrl, ru);
        return ru ? L"R3 (\x043A\x043B\x0438\x043A R-\x0441\x0442\x0438\x043A\x0430)" : L"Hold R3";
    case kSlotRB:
        outIcon = kVRIcoAbilityRB;
        if (gripAbilities) return BtnNameW(kHwGripR, ctrl, ru);
        if (ctrl == kCtrlPSVR2) return ru ? L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 \x25CB" : L"Tap \x25CB";
        return ru ? L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 B" : L"Tap B";
    case kSlotLT:
        outIcon = (vehicle || jet) ? kVRIcoBoostSteerLT : kVRIcoAimScopeLT;
        if (ctrl == kCtrlPSVR2)
            return (vehicle || jet) ? (ru ? L"L2 (\x0423\x0441\x043A\x043E\x0440\x0435\x043D\x0438\x0435)" : L"L2 (Boost)") : L"L2";
        if (vehicle || jet) return ru ? L"L-\x043A\x0443\x0440\x043E\x043A (\x0423\x0441\x043A\x043E\x0440\x0435\x043D\x0438\x0435)" : L"L Trigger (Boost)";
        return ru ? L"L-\x043A\x0443\x0440\x043E\x043A" : L"L Trigger";
    case kSlotRT:
        outIcon = kVRIcoTriggerFireRT;
        return BtnNameW(kHwTrigR, ctrl, ru);
    case kSlotL3:
        outIcon = kVRIcoChestTransform;
        if (transformGesture)
            return ru ? L"L-\x0441\x0442\x0438\x043A / \x0440\x0430\x0437\x0432\x0435\x0441\x0442\x0438 \x0440\x0443\x043A\x0438"
                      : L"L Stick / Spread Hands";
        return BtnNameW(kHwStickLPress, ctrl, ru);
    case kSlotR3:
        outIcon = kVRIcoSwing;
        return ru ? L"\x0412\x0437\x043C\x0430\x0445" : L"Swing";
    case kSlotLS:
        outIcon = kVRIcoStickMove;
        return BtnNameW(kHwStickL, ctrl, ru);
    case kSlotRS:
        outIcon = kVRIcoStickTurn;
        return ru ? L"R-\x0441\x0442\x0438\x043A / \x0413\x043E\x043B\x043E\x0432\x0430" : L"R Stick / Head";
    case kSlotDLeft: case kSlotDRight: case kSlotDUp: case kSlotDDown:
        outIcon = kVRIcoWristWatch;
        return (ctrl == kCtrlPSVR2) ? (ru ? L"\x25B3 / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"\x25B3 / Wrist")
                                    : (ru ? L"Y / \x0417\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"Y / Wrist");
    case kSlotStart:
        outIcon = kVRIcoMenuStart;
        return BtnNameW(kHwMenu, ctrl, ru);
    case kSlotBack:
        outIcon = kVRIcoMenuBack;
        return BtnNameW(kHwView, ctrl, ru);
    default:
        return nullptr;
    }
}

inline const wchar_t* MapKey(const std::wstring& key, bool ru, bool gripUse, bool gripAbilities,
                             bool vehicle, bool jet, bool turret, bool transformGesture, VRIconKind& outIcon)
{
    if (gripUse && !_wcsicmp(key.c_str(), L"E")) {
        outIcon = turret ? kVRIcoTurretSteer : kVRIcoGripX;
        return ru ? L"\x0425\x0432\x0430\x0442 / X" : L"Grip / X";
    }
    if (!_wcsicmp(key.c_str(), L"F")) {
        outIcon = kVRIcoChestTransform;
        if (transformGesture)
            return ru ? L"L-\x0441\x0442\x0438\x043A / \x0440\x0430\x0437\x0432\x0435\x0441\x0442\x0438 \x0440\x0443\x043A\x0438"
                      : L"L Stick / Spread Hands";
        return ru ? L"L-\x0441\x0442\x0438\x043A" : L"L Stick";
    }
    if ((vehicle || jet) && (!_wcsicmp(key.c_str(), L"Right Mouse") || !_wcsicmp(key.c_str(), L"RightMouseButton") ||
                             !_wcsicmp(key.c_str(), L"Right Mouse Button") || !_wcsicmp(key.c_str(), L"RMB") ||
                             !_wcsicmp(key.c_str(), L"\x041F\x041A\x041C"))) {
        outIcon = kVRIcoBoostSteerLT;
        return ru ? L"L-\x043A\x0443\x0440\x043E\x043A (\x0423\x0441\x043A\x043E\x0440\x0435\x043D\x0438\x0435)" : L"L Trigger (Boost)";
    }
    if (turret && (!_wcsicmp(key.c_str(), L"Mouse") || !_wcsicmp(key.c_str(), L"W, A, S, D"))) {
        outIcon = kVRIcoTurretSteer;
        return ru ? L"\x0420\x0443\x043A\x043E\x044F\x0442\x043A\x0438 \x0442\x0443\x0440\x0435\x043B\x0438" : L"Turret Handles";
    }
    VRBtnSlot tokSlot = SlotForToken(key);
    if (tokSlot != kSlotNone)
        return LabelForSlotToken(tokSlot, ru, gripUse, gripAbilities, vehicle, jet, turret, transformGesture, outIcon);

    for (const KeyMap& k : kKeys) {
        if (!_wcsicmp(k.key, key.c_str())) {
            if (k.icon != kVRIcoNone) outIcon = k.icon;
            if (gripAbilities && k.enGrip) return ru ? k.ruGrip : k.enGrip;
            return ru ? k.ru : k.en;
        }
    }
    return nullptr;
}

inline bool IsHudBitmapTokenKey(VRBtnSlot sl, const std::wstring& tok)
{
    if (!_wcsnicmp(tok.c_str(), L"Button", 6)) return false;   // rewrite descriptive {Button*} tokens while preserving {a},{lb},{DUP}
    switch (sl) {
    case kSlotA: case kSlotB: case kSlotX: case kSlotY:
    case kSlotLB: case kSlotRB: case kSlotLT: case kSlotRT:
    case kSlotDUp: case kSlotDDown: case kSlotDLeft: case kSlotDRight:
    case kSlotStart: case kSlotBack:
        return true;
    default:
        return false;   // {l3}/{r3}/{ls}/{rs} are not in Hud_GFX buttonIconArray, rewrite to VR label
    }
}

inline bool RewritePromptW(const std::wstring& w, std::wstring& out, VRIconKind& outIcon,
                           bool gripUse, bool gripAbilities, bool vehicle, bool jet, bool turret,
                           bool transformGesture, bool englishPref,
                           void (*onUnknown)(const std::wstring&) = nullptr)
{
    out.clear();
    outIcon = kVRIcoNone;
    // Never rewrite standalone Scaleform setImageSubstitutions lookup keys ("{lb}", "{a}", "{DUP}", etc.)
    {
        size_t a = 0, b = w.size();
        while (a < b && iswspace(w[a])) a++;
        while (b > a && iswspace(w[b - 1])) b--;
        if (b - a >= 3 && w[a] == L'{' && w[b - 1] == L'}') {
            bool single = true;
            for (size_t k = a + 1; k + 1 < b; k++) {
                if (w[k] == L'{' || w[k] == L'}' || iswspace(w[k])) { single = false; break; }
            }
            if (single) return false;
        }
    }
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
        L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435 ",
        L"\x043D\x0430\x0436\x043C\x0438\x0442\x0435 ",
        L"\x0423\x0434\x0435\x0440\x0436\x0438\x0432\x0430\x0439\x0442\x0435 ",
        L"\x0443\x0434\x0435\x0440\x0436\x0438\x0432\x0430\x0439\x0442\x0435 ",
        L"\x0416\x043C\x0438\x0442\x0435 ",
    };

    while (i < len) {
        if (s[i] == L'{') {
            const wchar_t* rb = wcschr(s + i, L'}');
            if (rb && rb - (s + i) > 1 && rb - (s + i) <= 24) {
                std::wstring tok(s + i + 1, rb);
                VRBtnSlot sl = SlotForToken(tok);
                if (sl != kSlotNone) {
                    VRIconKind ico = kVRIcoNone;
                    if (const wchar_t* b = LabelForSlotToken(sl, ru, gripUse, gripAbilities, vehicle, jet, turret, transformGesture, ico)) {
                        if (outIcon == kVRIcoNone && ico != kVRIcoNone) outIcon = ico;
                        if (IsHudBitmapTokenKey(sl, tok)) {
                            // Keep Scaleform's inline bitmap key intact so UI_GFxGamepadButtons_p SDF texture renders
                            out.append(s + i, rb + 1);
                            i = (int)(rb - s) + 1;
                            continue;
                        }
                        out += L"<font color='#6BE6FF'><b>[";
                        out += b;
                        out += L"]</b></font>";
                        i = (int)(rb - s) + 1;
                        changed = true;
                        continue;
                    }
                }
            }
        }
        if (!wcsncmp(s + i, L"<img ", 5) || !wcsncmp(s + i, L"<IMG ", 5)) {
            const wchar_t* gt = wcschr(s + i, L'>');
            if (gt && gt - (s + i) < 256) {
                std::wstring tag(s + i, gt + 1);
                char u8[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, tag.c_str(), -1, u8, sizeof u8, nullptr, nullptr);
                VRBtnSlot sl = SlotForTexturePath(u8);
                if (sl != kSlotNone) {
                    VRIconKind ico = kVRIcoNone;
                    if (const wchar_t* b = LabelForSlotToken(sl, ru, gripUse, gripAbilities, vehicle, jet, turret, transformGesture, ico)) {
                        out += L"<font color='#6BE6FF'><b>[";
                        out += b;
                        out += L"]</b></font>";
                        i = (int)(gt - s) + 1;
                        if (outIcon == kVRIcoNone && ico != kVRIcoNone) outIcon = ico;
                        changed = true;
                        continue;
                    }
                }
            }
        }
        if (!wcsncmp(s + i, L"<font ", 6) || !wcsncmp(s + i, L"<FONT ", 6)) {
            const wchar_t* gt = wcschr(s + i, L'>');
            const wchar_t* close = gt ? wcsstr(gt, L"</font>") : nullptr;
            if (!close && gt) close = wcsstr(gt, L"</FONT>");
            if (gt && close && close - gt - 1 <= 28) {
                std::wstring key(gt + 1, close);
                VRIconKind ico = kVRIcoNone;
                if (const wchar_t* b = MapKey(key, ru, gripUse, gripAbilities, vehicle, jet, turret, transformGesture, ico)) {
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
                if (const wchar_t* b = MapKey(std::wstring(s + k, s + e), ru, gripUse, gripAbilities, vehicle, jet, turret, transformGesture, ico)) {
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
