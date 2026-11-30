// TWFC-VR netplay in the game's own Scaleform front end (port of the TFOC-VR netui).
#pragma once
#include <stdint.h>

void NativeUiStart();                       // installs the UObject::ProcessEvent detour (from NetStart)
bool NativeUiCommand(const char* args);     // "mp ..." commands it owns (astrace, asfuncs, ...); true if handled
