#pragma once
// 1:1 Cybertronian (WFC) Server Browser, Quick Host & SDK Mod Manager overlay.
// Renders a crisp 1280x720 premultiplied-BGRA UI matching Transformers: War for Cybertron's
// Scaleform menus pixel-for-pixel in both VR (theater screen + laser + controllers) and -flat PC.
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>
#include <vector>

// Normalized 16:9 canvas dimensions (aspect-preserved inside any backbuffer).
static constexpr int   kServerBrowserW = 1280;
static constexpr int   kServerBrowserH = 720;
static constexpr float kServerBrowserU0 = 0.0f;
static constexpr float kServerBrowserV0 = 0.0f;
static constexpr float kServerBrowserU1 = 1.0f;
static constexpr float kServerBrowserV1 = 1.0f;

bool ServerBrowserIsOpen();
bool ServerBrowserIsDemoMode();
void ServerBrowserSetOpen(bool open);
void ServerBrowserSetDemoMode(bool on);
bool ServerBrowserConsumeCloseRequest();
bool ServerBrowserConsumeHostMenuRequest();

// Game-thread tick: drains queued UI actions, runs quiet auto-refresh, tracks join status.
void ServerBrowserGameTick();

// Input hooks (thread-safe)
void ServerBrowserPointer(float u, float v, bool pressed, float wheelDelta, bool active, bool drawCursor);
bool ServerBrowserPointerHover();
bool ServerBrowserHandleWndMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
void ServerBrowserFlatPoll(HWND hwnd);
bool ServerBrowserHandleGamepad(XINPUT_GAMEPAD& pad);
bool ServerBrowserConsumePostCloseGamepad(XINPUT_GAMEPAD& pad);
bool ServerBrowserConsumePostCloseKey(HWND hwnd, UINT msg, WPARAM wParam);

// Compute aspect-preserving normalized viewport rect (u0,v0)-(u1,v1) inside a bbW x bbH backbuffer.
void ServerBrowserViewportUV(int bbW, int bbH, float& u0, float& v0, float& u1, float& v1);

// Render thread: fills outBgra (kServerBrowserW x kServerBrowserH premultiplied BGRA) only when dirty.
bool ServerBrowserRenderPixels(std::vector<uint32_t>& outBgra, int& outW, int& outH, bool& outChanged);

// Debug / shortcut helpers ("mp sb ...")
void ServerBrowserSetTab(int tab);
void ServerBrowserSetSort(int col);
void ServerBrowserSetPage(int page);
bool ServerBrowserDumpBmp(const char* path);
