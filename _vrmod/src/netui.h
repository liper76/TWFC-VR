// TWFC-VR netplay in the game's own Scaleform front end (port of the TFOC-VR netui).
#pragma once
#include <stdint.h>

void NativeUiStart();                       // installs the UObject::ProcessEvent detour (from NetStart)
bool NativeUiCommand(const char* args);     // "mp ..." commands it owns (astrace, asfuncs, ...); true if handled
void NativeUiNoteJoin();                    // a join's ClientTravel queued: watch it (no answer -> cancelled)
bool EngineDebugConsoleCommand(const char* cmd);   // engine.cpp: a console command through the Scaleform debug binding
