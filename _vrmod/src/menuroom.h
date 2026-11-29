#pragma once
#include <d3d11.h>

struct MenuRoomEye {
    float pos[3];                 // OpenXR LOCAL eye position (m)
    float quat[4];                // OpenXR LOCAL eye orientation (x,y,z,w)
    float tanL, tanR, tanU, tanD; // tan(fov.angleLeft/Right/Up/Down)
    ID3D11RenderTargetView* rtv;
    UINT width, height;
};

struct MenuRoomHands {
    bool valid[2];
    float pos[2][3];              // aimPose position in OpenXR LOCAL space (m)
    float fwd[2][3];              // aimPose -Z forward direction in LOCAL space
    int activeHand;               // 0 or 1
    bool showEmitters;            // true in Main Menu when no video is playing
};

bool MenuRoomInit(ID3D11Device* dev);
void MenuRoomShutdown();
bool MenuRoomHasTheme(int themeIdx);
bool MenuRoomRenderEye(ID3D11Device* dev, ID3D11DeviceContext* imm,
                       const MenuRoomEye& eye, const MenuRoomHands& hands,
                       int themeIdx, float floorY, float timeSec, bool linearize);
