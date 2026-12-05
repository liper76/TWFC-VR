#pragma once
// CS 1.6-style Cybertronian Server Browser for TWFC-VR native Find Game UI.
// Renders a crisp 1120x620 premultiplied-BGRA multi-column server table styled
// to match Transformers: War for Cybertron's native menu, working seamlessly in
// both VR (theater screen + laser + controllers) and -flat PC (mouse + keyboard).
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>
#include <vector>

// Normalized screen rectangle (in 16:9 viewport space) where the 1120x620 panel sits.
static constexpr int   kServerBrowserW = 1120;
static constexpr int   kServerBrowserH = 620;
static constexpr float kServerBrowserU0 = 80.0f / 1280.0f;
static constexpr float kServerBrowserV0 = 50.0f / 720.0f;
static constexpr float kServerBrowserU1 = 1200.0f / 1280.0f;
static constexpr float kServerBrowserV1 = 670.0f / 720.0f;

bool ServerBrowserIsOpen();
bool ServerBrowserIsDemoMode();
void ServerBrowserSetOpen(bool open);
void ServerBrowserSetDemoMode(bool on);
bool ServerBrowserConsumeCloseRequest();

// Game-thread tick: drains queued UI actions, runs quiet auto-refresh, tracks join status.
void ServerBrowserGameTick();

// Input hooks (thread-safe)
void ServerBrowserPointer(float u, float v, bool pressed, float wheelDelta, bool active, bool drawCursor);
bool ServerBrowserPointerHover();
bool ServerBrowserHandleWndMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
bool ServerBrowserHandleGamepad(XINPUT_GAMEPAD& pad);

// Compute aspect-preserving normalized viewport rect (u0,v0)-(u1,v1) inside a bbW x bbH backbuffer.
void ServerBrowserViewportUV(int bbW, int bbH, float& u0, float& v0, float& u1, float& v1);

// Render thread: fills outBgra (kServerBrowserW x kServerBrowserH premultiplied BGRA) only when dirty.
bool ServerBrowserRenderPixels(std::vector<uint32_t>& outBgra, int& outW, int& outH, bool& outChanged);

// Debug helpers ("mp sb ...")
void ServerBrowserSetTab(int tab);
void ServerBrowserSetSort(int col);
bool ServerBrowserDumpBmp(const char* path);
